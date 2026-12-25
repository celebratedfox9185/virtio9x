/*
 * vgpu.c - the virtio-gpu core (16-bit DOS).
 *
 * One control queue, one request/response pair per command, everything
 * polled: the same shape as the rest of the pack, and the same reason (a
 * guest whose interrupt routing was never programmed still works, and a
 * command that has to be finished before the caller returns cannot be
 * half-done).  The transport is virtio 1.0 (the device is modern-only) and
 * lives in dos/common/virtio1.c; a transitional device is driven through the
 * legacy calls, so the front end does not care which it found.
 *
 * The file is deliberately split in three:
 *
 *   1. the *request builders* - the wire layout, byte by byte.  There are no
 *      packed C structs here on purpose: a 16-bit compiler's idea of
 *      alignment is not the wire's, and the pack has been bitten by that
 *      before (see docs/86box-virtio-bugs.md).  put32/put64 into a byte
 *      buffer is dull and correct.
 *   2. the *round trip* (gpu_round) - one header, a body, a response buffer,
 *      a timeout.  Every command below is a few lines on top of it, which is
 *      what makes the 3D commands as cheap to have as the 2D ones.
 *   3. the *2D path* (create/attach/scanout/transfer/flush) and the *3D
 *      plumbing* (capset probe, contexts, blobs, SUBMIT_3D) that a 3D front
 *      end would drive.  The 2D driver uses only the former, but the state
 *      machine and the command layer are shared, so adding a virgl or a
 *      venus context is not a redesign - docs/virtio-gpu.md is that design.
 *
 * Two properties of the device that the code below depends on, both
 * measured on QEMU 10:
 *
 *   - **The scanout is not the resource.**  SET_SCANOUT says "show this
 *     resource on this scanout"; RESOURCE_FLUSH says "the resource changed".
 *     A driver that transfers pixels but never flushes shows nothing, and one
 *     that flushes without a scanout shows nothing either.
 *   - **The backing memory has to be page aligned.**  QEMU refuses a
 *     RESOURCE_ATTACH_BACKING entry whose address has low bits set, so the
 *     front end's buffer is aligned up (vgpu_attach_backing does not hide
 *     that: the caller passes the aligned physical address it has, and
 *     vgpu_backing_for() below works out what an arbitrary paragraph-aligned
 *     DOS block can give).
 */
#include "v9x.h"
#include "virtio.h"
#include "vgpu.h"

vgpu_state vgpu;

/* the front end owns this (a DOS driver's data segment; OWN_PHYS needs it) */
extern u16 my_ds;

#define VGPU_HDR        24          /* virtio_gpu_ctrl_hdr, in bytes */
#define VGPU_REQ_MAX    256         /* the biggest request body we build */
#define VGPU_RESP_MAX   512         /* the biggest response we read whole */

static u8 gpu_req[VGPU_HDR + VGPU_REQ_MAX];
static u8 gpu_resp[VGPU_RESP_MAX];
static vdev_t *gdev;
static u32 gpu_fence;               /* a fence id per submission, for the log */
static u32 gpu_ctx;                 /* hdr.ctx_id: the context a command
                                     * belongs to (0 for every 2D command,
                                     * the context's own id for the 3D ones) */

/* ------------------------------------------------------------------ *
 * the wire: little endian, byte at a time
 * ------------------------------------------------------------------ */
static void put32(u8 *p, u32 v)
{
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
    p[2] = (u8)(v >> 16);
    p[3] = (u8)(v >> 24);
}

static void put64(u8 *p, u32 lo, u32 hi)
{
    put32(p, lo);
    put32(p + 4, hi);
}

static u32 get32(const u8 *p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

/* ------------------------------------------------------------------ *
 * the round trip
 *
 * `body` is everything after the 24 byte header, which this function writes.
 * `resp_phys` is where the device may write the response (a physical address:
 * the device reads and writes *guest* memory, so a buffer has to be described
 * the way the DMA sees it, not the way DOS does).
 * ------------------------------------------------------------------ */
static int gpu_round(u32 type, u32 flags, const u8 *body, u32 blen,
                     u32 resp_phys, u32 resplen, u32 *got)
{
    vbuf_t b[3];
    u32 ulen = 0;
    u32 total = VGPU_HDR + blen;
    int rc;

    if (!vgpu.ok || !gdev)
        return -1;
    if (total > (u32)sizeof(gpu_req))
        return -1;

    put32(gpu_req + 0, type);
    put32(gpu_req + 4, flags);
    put64(gpu_req + 8, 0, 0);           /* fence id */
    put32(gpu_req + 16, gpu_ctx);       /* the context, when there is one */
    put32(gpu_req + 20, 0);             /* ring_idx / padding */
    if (blen)
        copy_bytes(gpu_req + VGPU_HDR, body, (u16)blen);

    b[0].addr = OWN_PHYS(gpu_req);
    b[0].len = total;
    b[0].writable = 0;
    b[1].addr = resp_phys;
    b[1].len = resplen;
    b[1].writable = 1;

    if (gdev->modern)
        rc = vq1_submit(gdev, &gdev->q[0], b, 2, &ulen);
    else
        rc = vq_submit(gdev, &gdev->q[0], b, 2, &ulen);
    if (rc) {
        vgpu.errors++;
        dbg_puts("VGPU: control queue failed (");
        dbg_dec((u32)(-rc));
        dbg_puts(") on command ");
        dbg_hex16((u16)(type & 0xFFFF));
        dbg_nl();
        return -2;
    }
    vgpu.cmds++;
    if (ulen < VGPU_HDR) {
        vgpu.errors++;
        dbg_puts("VGPU: a response shorter than the header\n");
        return -3;
    }
    /* the response is in the caller's buffer; the type is the only part the
     * core insists on understanding */
    if (got)
        *got = ulen;
    return 0;
}

/* the same, with the core's own response buffer */
static int gpu_round_here(u32 type, const u8 *body, u32 blen, u32 *got)
{
    return gpu_round(type, 0, body, blen, OWN_PHYS(gpu_resp),
                     (u32)sizeof(gpu_resp), got);
}

static u32 resp_type(const u8 *resp)
{
    return get32(resp);
}

/* check that a command that expects a particular OK response got one */
static int expect(u32 want)
{
    u32 t = get32(gpu_resp);

    vgpu.last_resp = t;
    if (t == want)
        return 0;
    vgpu.errors++;
    dbg_puts("VGPU: command answered ");
    dbg_hex16((u16)(t & 0xFFFF));
    dbg_puts(", wanted ");
    dbg_hex16((u16)(want & 0xFFFF));
    dbg_nl();
    return (int)(t >= VGPU_RESP_ERR_UNSPEC ? -2 : -3);
}

/* ------------------------------------------------------------------ *
 * bring-up
 * ------------------------------------------------------------------ */
int vgpu_attach(vdev_t *v, int want_3d)
{
    u32 want = 0;

    zero_bytes(&vgpu, (u16)sizeof(vgpu));
    if (!v)
        return -1;
    gdev = v;
    vgpu.modern = v->modern;
    vgpu.engine = VGPU_ENGINE_NONE;

    /*
     * Features.  A 2D driver asks for the EDID (it costs nothing and gives
     * the guest a 4F15 answer with the host's own monitor data); a 3D driver
     * adds the 3D block.  VIRTIO_GPU_F_VIRGL is what makes the 3D commands
     * legal, so it is only asked for when the caller really wants to drive a
     * context - a 2D driver that negotiated it and then never created one
     * would still be lying about what it supports.
     *
     * The mask is what we *would* use, not what the device offers: the
     * transport intersects it with the host's own feature word itself
     * (vdev1_setup does `guest = host & want`), and reading host_features
     * before that call is reading a field nobody has filled in yet - the
     * first version of this asked for exactly nothing for that reason and the
     * device log said `features host=30000002 guest=00000000`.
     */
    want = (1UL << VGPU_F_EDID);
    if (want_3d) {
        want |= (1UL << VGPU_F_VIRGL);
        want |= (1UL << VGPU_F_RESOURCE_UUID);
        want |= (1UL << VGPU_F_RESOURCE_BLOB);
        want |= (1UL << VGPU_F_CONTEXT_INIT);
    }
    if (v->modern) {
        if (vdev1_setup(v, want) < 0) {
            dbg_puts("VGPU: the modern transport did not come up\n");
            return -1;
        }
    } else {
        /* a transitional virtio-gpu: the legacy transport, same queue */
        if (vdev_setup(v, want) < 0) {
            dbg_puts("VGPU: the legacy transport did not come up\n");
            return -1;
        }
    }

    vgpu.f_virgl    = (u8)((v->features >> VGPU_F_VIRGL) & 1);
    vgpu.f_edid     = (u8)((v->features >> VGPU_F_EDID) & 1);
    vgpu.f_uuid     = (u8)((v->features >> VGPU_F_RESOURCE_UUID) & 1);
    vgpu.f_blob     = (u8)((v->features >> VGPU_F_RESOURCE_BLOB) & 1);
    vgpu.f_ctx_init = (u8)((v->features >> VGPU_F_CONTEXT_INIT) & 1);

    v->num_queues = 1;
    if (v->modern) {
        if (vq1_setup(v, 0, &v->q[0]) < 0) {
            dbg_puts("VGPU: the control queue did not come up\n");
            return -1;
        }
        vdev1_ready(v);
    } else {
        if (vq_setup(v, 0, &v->q[0]) < 0) {
            dbg_puts("VGPU: the control queue did not come up\n");
            return -1;
        }
        vdev_ready(v);
    }
    vgpu.ok = 1;

    /* --- what is on the scanouts --- */
    if (gpu_round_here(VGPU_CMD_GET_DISPLAY_INFO, 0, 0, 0) == 0 &&
        resp_type(gpu_resp) == VGPU_RESP_OK_DISPLAY_INFO) {
        int i;

        vgpu.last_resp = VGPU_RESP_OK_DISPLAY_INFO;
        vgpu.scanouts = 0;
        for (i = 0; i < VGPU_MAX_SCANOUTS; i++) {
            const u8 *p = gpu_resp + VGPU_HDR + (u32)i * 24;
            u16 w = (u16)get32(p + 8);
            u16 h = (u16)get32(p + 12);
            u32 en = get32(p + 16);

            if (!en)
                continue;
            vgpu.scanouts++;
            if (i == 0) {
                vgpu.disp_w = w;
                vgpu.disp_h = h;
            }
        }
    }

    /* --- what a 3D context could speak (asked for even when this driver is
     * 2D only: it is the honest answer to "what would 3D need here", and it
     * is two commands) --- */
    {
        u32 i;

        for (i = 0; i < VGPU_MAX_CAPSETS; i++) {
            u32 id = 0, ver = 0, size = 0;

            if (vgpu_capset_info(i, &id, &ver, &size) < 0)
                break;
            vgpu.capset_id[vgpu.capsets] = id;
            vgpu.capset_ver[vgpu.capsets] = ver;
            vgpu.capset_size[vgpu.capsets] = size;
            vgpu.capsets++;
        }
    }

    vgpu.engine = VGPU_ENGINE_2D;       /* the path every host can do */
    return 0;
}

void vgpu_detach(void)
{
    gdev = 0;
    vgpu.ok = 0;
}

/* ------------------------------------------------------------------ *
 * the 2D path
 * ------------------------------------------------------------------ */
int vgpu_res_create_2d(u32 res_id, u32 fmt, u32 w, u32 h)
{
    u8 body[16];

    put32(body + 0, res_id);
    put32(body + 4, fmt);
    put32(body + 8, w);
    put32(body + 12, h);
    if (gpu_round_here(VGPU_CMD_RESOURCE_CREATE_2D, body, 16, 0) < 0)
        return -1;
    if (expect(VGPU_RESP_OK_NODATA) < 0)
        return -1;
    vgpu.res_id = res_id;
    vgpu.fmt = fmt;
    vgpu.width = w;
    vgpu.height = h;
    return 0;
}

/* the guest memory behind a resource.  `phys` has to be page aligned (the
 * device refuses anything else); one entry is all a framebuffer needs. */
int vgpu_attach_backing(u32 res_id, u32 phys, u32 len)
{
    u8 body[8 + 16];

    put32(body + 0, res_id);
    put32(body + 4, 1);                 /* nr_entries */
    put64(body + 8, phys, 0);
    put32(body + 16, len);
    put32(body + 20, 0);
    if (gpu_round_here(VGPU_CMD_RESOURCE_ATTACH_BACKING, body, 24, 0) < 0)
        return -1;
    if (expect(VGPU_RESP_OK_NODATA) < 0)
        return -1;
    vgpu.back_phys = phys;
    vgpu.back_len = len;
    return 0;
}

int vgpu_detach_backing(u32 res_id)
{
    u8 body[8];

    put32(body + 0, res_id);
    put32(body + 4, 0);
    if (gpu_round_here(VGPU_CMD_RESOURCE_DETACH_BACKING, body, 8, 0) < 0)
        return -1;
    return expect(VGPU_RESP_OK_NODATA);
}

int vgpu_set_scanout(u32 res_id, u16 x, u16 y, u16 w, u16 h)
{
    u8 body[24];

    put32(body + 0, x);
    put32(body + 4, y);
    put32(body + 8, w);
    put32(body + 12, h);
    put32(body + 16, 0);                /* scanout 0 */
    put32(body + 20, res_id);
    if (gpu_round_here(VGPU_CMD_SET_SCANOUT, body, 24, 0) < 0)
        return -1;
    if (expect(VGPU_RESP_OK_NODATA) < 0)
        return -1;
    vgpu.cur_scanout = 0;
    return 0;
}

int vgpu_transfer_to_host(u32 res_id, u16 x, u16 y, u16 w, u16 h, u32 off)
{
    u8 body[32];

    put32(body + 0, x);
    put32(body + 4, y);
    put32(body + 8, w);
    put32(body + 12, h);
    put64(body + 16, off, 0);           /* where in the resource */
    put32(body + 24, res_id);
    put32(body + 28, 0);
    if (gpu_round_here(VGPU_CMD_TRANSFER_TO_HOST_2D, body, 32, 0) < 0)
        return -1;
    return expect(VGPU_RESP_OK_NODATA);
}

int vgpu_flush(u32 res_id, u16 x, u16 y, u16 w, u16 h)
{
    u8 body[24];

    put32(body + 0, x);
    put32(body + 4, y);
    put32(body + 8, w);
    put32(body + 12, h);
    put32(body + 16, res_id);
    put32(body + 20, 0);
    if (gpu_round_here(VGPU_CMD_RESOURCE_FLUSH, body, 24, 0) < 0)
        return -1;
    return expect(VGPU_RESP_OK_NODATA);
}

int vgpu_unref(u32 res_id)
{
    u8 body[8];

    put32(body + 0, res_id);
    put32(body + 4, 0);
    if (gpu_round_here(VGPU_CMD_RESOURCE_UNREF, body, 8, 0) < 0)
        return -1;
    return expect(VGPU_RESP_OK_NODATA);
}

/* ------------------------------------------------------------------ *
 * the 3D path: what the host can speak, and the plumbing to speak it
 * ------------------------------------------------------------------ */
int vgpu_capset_info(u32 index, u32 *id, u32 *ver, u32 *size)
{
    u8 body[8];
    u32 t;

    put32(body + 0, index);
    put32(body + 4, 0);
    if (gpu_round_here(VGPU_CMD_GET_CAPSET_INFO, body, 8, 0) < 0)
        return -1;
    /* an error *answer* here is not a failure: asking for capset N of a host
     * with fewer than N capsets is how the list is walked, and the device
     * says so with an error response.  So the type is checked without going
     * through expect(), which would count it in the error total and make a
     * clean 2D run look like it had failed at something */
    t = get32(gpu_resp);
    vgpu.last_resp = t;
    if (t != VGPU_RESP_OK_CAPSET_INFO)
        return -1;
    if (id)
        *id = get32(gpu_resp + VGPU_HDR + 0);
    if (ver)
        *ver = get32(gpu_resp + VGPU_HDR + 4);
    if (size)
        *size = get32(gpu_resp + VGPU_HDR + 8);
    /* a capset id of 0 is "there is no such capset" - QEMU answers an
     * out-of-range index with an error, and a device that answers zeroes
     * means the same thing */
    return (id && *id) ? 0 : -1;
}

/* the capset blob itself.  The response is as big as the capset (kilobytes
 * for virgl, tens of kilobytes for venus), so the caller brings the buffer
 * and its *physical* address - a 3D front end would keep it in its own
 * memory anyway. */
int vgpu_capset(u32 capset_id, u32 ver, u32 phys, u32 len, u32 *got)
{
    u8 body[16];

    put32(body + 0, capset_id);
    put32(body + 4, ver);
    put32(body + 8, len);               /* how much we can take */
    put32(body + 12, 0);
    return gpu_round(VGPU_CMD_GET_CAPSET, 0, body, 16, phys, len, got);
}

/* a context: the thing a 3D command stream is submitted to.  With
 * VIRTIO_GPU_F_CONTEXT_INIT the "context_init" byte says which capset the
 * context speaks, which is how one device serves a GL guest and a Vulkan
 * guest at the same time */
int vgpu_ctx_create(u32 ctx_id, u32 capset_id)
{
    u8 body[8 + 16];
    const char *name = "virtio9x";
    u32 nlen = 8;

    put32(body + 0, nlen);
    put32(body + 4, vgpu.f_ctx_init ? (capset_id & VGPU_CTX_INIT_CAPSET_MASK) : 0);
    copy_bytes(body + 8, name, (u16)nlen);
    /* the header's ctx_id *is* the new context for CTX_CREATE - the command
     * names the context it creates, rather than naming an existing one */
    gpu_ctx = ctx_id;
    if (gpu_round_here(VGPU_CMD_CTX_CREATE, body, 8 + nlen, 0) < 0)
        return -1;
    return expect(VGPU_RESP_OK_NODATA);
}

int vgpu_ctx_destroy(u32 ctx_id)
{
    u8 body[4];

    put32(body + 0, 0);
    gpu_ctx = ctx_id;
    if (gpu_round_here(VGPU_CMD_CTX_DESTROY, body, 4, 0) < 0)
        return -1;
    return expect(VGPU_RESP_OK_NODATA);
}

int vgpu_ctx_attach(u32 ctx_id, u32 res_id)
{
    u8 body[8];

    put32(body + 0, res_id);
    put32(body + 4, 0);
    gpu_ctx = ctx_id;
    if (gpu_round_here(VGPU_CMD_CTX_ATTACH_RESOURCE, body, 8, 0) < 0)
        return -1;
    return expect(VGPU_RESP_OK_NODATA);
}

int vgpu_ctx_detach(u32 ctx_id, u32 res_id)
{
    u8 body[8];

    put32(body + 0, res_id);
    put32(body + 4, 0);
    gpu_ctx = ctx_id;
    if (gpu_round_here(VGPU_CMD_CTX_DETACH_RESOURCE, body, 8, 0) < 0)
        return -1;
    return expect(VGPU_RESP_OK_NODATA);
}

int vgpu_res_create_3d(u32 res_id, u32 fmt, u32 bind, u32 w, u32 h,
                       u32 depth, u32 flags)
{
    u8 body[40];

    put32(body + 0, res_id);
    put32(body + 4, fmt);
    put32(body + 8, bind);
    put32(body + 12, w);
    put32(body + 16, h);
    put32(body + 20, depth ? depth : 1);
    put32(body + 24, 1);                /* array size */
    put32(body + 28, 0);                /* last level */
    put32(body + 32, 0);                /* nr samples */
    put32(body + 36, flags);
    if (gpu_round_here(VGPU_CMD_RESOURCE_CREATE_3D, body, 40, 0) < 0)
        return -1;
    return expect(VGPU_RESP_OK_NODATA);
}

/*
 * SUBMIT_3D: the command stream is a *separate* descriptor, not part of the
 * request body, which is how a stream of more than one queue buffer's worth
 * is submitted at all (and how Linux does it).  `phys` is the stream's
 * physical address, and it is device-readable.
 *
 * The fence: a 3D stream finishes asynchronously, so the command carries
 * VIRTIO_GPU_FLAG_FENCE and an id.  We still wait for the *response*, which
 * the host only sends once the fence is done - that is what keeps the
 * "everything completes before the entry point returns" property the rest of
 * the pack is built on, and it is why the driver needs no fence ring.
 */
int vgpu_submit_3d(u32 ctx_id, const u8 *cmd, u32 phys, u32 len)
{
    vbuf_t b[3];
    u32 ulen = 0;
    u32 uoff;
    int rc;
    u32 i;

    if (!vgpu.ok || !gdev)
        return -1;

    /* the stream has to be addressable by the device.  Two ways: the caller
     * hands the physical address of its own buffer (what a real front end
     * does - a Gallium command stream lives in the driver's memory), or the
     * stream is small enough to be copied into the request's own tail, which
     * is what a bring-up tool will use. */
    uoff = VGPU_HDR + 8;
    if (!phys) {
        if (!cmd || len > (u32)sizeof(gpu_req) - uoff)
            return -1;
        for (i = 0; i < len; i++)
            gpu_req[uoff + i] = cmd[i];
        phys = OWN_PHYS(gpu_req) + uoff;
    }

    put32(gpu_req + 0, VGPU_CMD_SUBMIT_3D);
    put32(gpu_req + 4, VGPU_FLAG_FENCE);
    put64(gpu_req + 8, gpu_fence++, 0);
    put32(gpu_req + 16, ctx_id);
    put32(gpu_req + 20, 0);
    put32(gpu_req + VGPU_HDR + 0, len);
    put32(gpu_req + VGPU_HDR + 4, 0);

    b[0].addr = OWN_PHYS(gpu_req);
    b[0].len = VGPU_HDR + 8;
    b[0].writable = 0;
    b[1].addr = phys;
    b[1].len = len;
    b[1].writable = 0;
    b[2].addr = OWN_PHYS(gpu_resp);
    b[2].len = (u32)sizeof(gpu_resp);
    b[2].writable = 1;
    if (gdev->modern)
        rc = vq1_submit(gdev, &gdev->q[0], b, 3, &ulen);
    else
        rc = vq_submit(gdev, &gdev->q[0], b, 3, &ulen);
    if (rc) {
        vgpu.errors++;
        return -1;
    }
    vgpu.cmds++;
    return expect(VGPU_RESP_OK_NODATA);
}

/*
 * A blob: host memory the guest is allowed to map and write directly, which is
 * the path a 3D driver wants (the host's copy of a resource is then the guest's
 * copy, and no transfer is needed).  Whether a *host* can do it is a runtime
 * property - QEMU only offers the feature when it has udmabuf or rutabaga, and
 * both of the machines this pack has been tested on answer
 * "need rutabaga or udmabuf for blob resources" at device creation time, i.e.
 * RESOURCE_BLOB is not even in the feature word.  The code is here because the
 * driver must *ask* rather than assume (docs/virtio-gpu.md §4).
 *
 * The 64-bit fields are passed as two halves: see the note in vgpu.h.
 */
int vgpu_blob_create(u32 res_id, u32 mem, u32 flags,
                     u32 size_lo, u32 size_hi, u32 id_lo, u32 id_hi)
{
    /* virtio_gpu_resource_create_blob is 32 bytes: resource_id, blob_mem,
     * blob_flags, nr_entries, blob_id (u64), size (u64).  This said 24 + 16 =
     * 40 and submitted all 40, so the last 8 bytes on the wire were whatever
     * was on the stack - the blob path is never taken on the rigs (no host has
     * RESOURCE_BLOB), which is exactly why nothing noticed. */
    u8 body[32];

    put32(body + 0, res_id);
    put32(body + 4, mem);
    put32(body + 8, flags);
    put32(body + 12, 0);                /* nr_entries: none, host memory */
    put64(body + 16, id_lo, id_hi);
    put64(body + 24, size_lo, size_hi);
    if (gpu_round_here(VGPU_CMD_RESOURCE_CREATE_BLOB, body, 32, 0) < 0)
        return -1;
    return expect(VGPU_RESP_OK_NODATA);
}

int vgpu_blob_map(u32 res_id, u32 *off_lo, u32 *off_hi)
{
    u8 body[8];

    put32(body + 0, res_id);
    put32(body + 4, 0);
    if (gpu_round_here(VGPU_CMD_RESOURCE_MAP_BLOB, body, 8, 0) < 0)
        return -1;
    if (expect(VGPU_RESP_OK_MAP_INFO) < 0)
        return -1;
    vgpu.blob_off_lo = get32(gpu_resp + VGPU_HDR + 0);
    vgpu.blob_off_hi = get32(gpu_resp + VGPU_HDR + 4);
    if (off_lo)
        *off_lo = vgpu.blob_off_lo;
    if (off_hi)
        *off_hi = vgpu.blob_off_hi;
    return 0;
}

int vgpu_blob_unmap(u32 res_id, u32 off_lo, u32 off_hi)
{
    u8 body[16];

    put32(body + 0, off_lo);
    put32(body + 4, off_hi);
    put32(body + 8, res_id);
    put32(body + 12, 0);
    if (gpu_round_here(VGPU_CMD_RESOURCE_UNMAP_BLOB, body, 16, 0) < 0)
        return -1;
    return expect(VGPU_RESP_OK_NODATA);
}

/* a blob put straight on a scanout: the strides and offsets of the four
 * planes are part of the command, so the host can be told how the guest's
 * memory is laid out rather than having to assume */
int vgpu_set_scanout_blob(u32 res_id, u16 w, u16 h, u32 fmt)
{
    u8 body[72];
    vgpu_fmt_info fi;
    u32 stride;

    if (vgpu_fmt(fmt, &fi) < 0)
        return -1;
    stride = (u32)w * fi.bpp / 8;

    put32(body + 0, 0);                 /* rect.x */
    put32(body + 4, 0);
    put32(body + 8, w);
    put32(body + 12, h);
    put32(body + 16, 0);                /* scanout 0 */
    put32(body + 20, res_id);
    put32(body + 24, w);
    put32(body + 28, h);
    put32(body + 32, fmt);
    put32(body + 36, 0);
    put32(body + 40, stride);           /* strides[0] */
    put32(body + 44, 0);
    put32(body + 48, 0);
    put32(body + 52, 0);
    put32(body + 56, 0);                /* offsets[0] */
    put32(body + 60, 0);
    put32(body + 64, 0);
    put32(body + 68, 0);
    if (gpu_round_here(VGPU_CMD_SET_SCANOUT_BLOB, body, 72, 0) < 0)
        return -1;
    return expect(VGPU_RESP_OK_NODATA);
}

int vgpu_edid(u8 *buf, u16 buflen, u16 *got)
{
    u8 body[8];
    u32 ulen = 0;

    if (!vgpu.f_edid)
        return -1;
    if (buflen < VGPU_HDR + 8)
        return -1;
    put32(body + 0, 0);                 /* scanout 0 */
    put32(body + 4, 0);
    /* the EDID body goes into the caller's own buffer, because it can be up
     * to 8 blocks (1 KB) and a driver's static response area is smaller */
    if (gpu_round(VGPU_CMD_GET_EDID, 0, body, 8, OWN_PHYS(buf), buflen, &ulen) < 0)
        return -1;
    if (resp_type(buf) != VGPU_RESP_OK_EDID)
        return -1;
    if (got)
        *got = (u16)(ulen > 8 ? ulen - 8 : 0);
    return 0;
}

/* ------------------------------------------------------------------ *
 * formats
 * ------------------------------------------------------------------ */
/*
 * The masks of a format, in the form a VBE mode info and a 9x DIB both want
 * (a shift and a width per channel).  The *names* are the virtio spec's,
 * which are the D3D convention: the memory bytes of B8G8R8X8_UNORM are
 * B,G,R,X, so red is at bit 16 - the same layout VBE calls
 * RedMaskPosition 16 / BlueMaskPosition 0, and the same one a Windows DIB
 * section reports as BI_BITFIELDS.  Getting this backwards is the classic
 * "the picture is blue" bug, so the table is written out rather than
 * computed.
 */
int vgpu_fmt(u32 fmt, vgpu_fmt_info *out)
{
    vgpu_fmt_info f;

    zero_bytes(&f, (u16)sizeof(f));
    switch (fmt) {
    case VGPU_FMT_B8G8R8A8_UNORM:
        f.bpp = 32; f.r_pos = 16; f.r_size = 8; f.g_pos = 8;  f.g_size = 8;
        f.b_pos = 0;  f.b_size = 8; f.a_size = 8; break;
    case VGPU_FMT_B8G8R8X8_UNORM:
        f.bpp = 32; f.r_pos = 16; f.r_size = 8; f.g_pos = 8;  f.g_size = 8;
        f.b_pos = 0;  f.b_size = 8; break;
    case VGPU_FMT_A8R8G8B8_UNORM:
        f.bpp = 32; f.r_pos = 8;  f.r_size = 8; f.g_pos = 16; f.g_size = 8;
        f.b_pos = 24; f.b_size = 8; f.a_size = 8; break;
    case VGPU_FMT_X8R8G8B8_UNORM:
        f.bpp = 32; f.r_pos = 8;  f.r_size = 8; f.g_pos = 16; f.g_size = 8;
        f.b_pos = 24; f.b_size = 8; break;
    case VGPU_FMT_R8G8B8A8_UNORM:
        f.bpp = 32; f.r_pos = 0;  f.r_size = 8; f.g_pos = 8;  f.g_size = 8;
        f.b_pos = 16; f.b_size = 8; f.a_size = 8; break;
    case VGPU_FMT_X8B8G8R8_UNORM:
        f.bpp = 32; f.r_pos = 24; f.r_size = 8; f.g_pos = 16; f.g_size = 8;
        f.b_pos = 8;  f.b_size = 8; break;
    case VGPU_FMT_A8B8G8R8_UNORM:
        f.bpp = 32; f.r_pos = 24; f.r_size = 8; f.g_pos = 16; f.g_size = 8;
        f.b_pos = 8;  f.b_size = 8; f.a_size = 8; break;
    case VGPU_FMT_R8G8B8X8_UNORM:
        f.bpp = 32; f.r_pos = 0;  f.r_size = 8; f.g_pos = 8;  f.g_size = 8;
        f.b_pos = 16; f.b_size = 8; break;
    case VGPU_FMT_B5G6R5_UNORM:
        f.bpp = 16; f.r_pos = 11; f.r_size = 5; f.g_pos = 5;  f.g_size = 6;
        f.b_pos = 0;  f.b_size = 5; break;
    case VGPU_FMT_B5G5R5A1_UNORM:
        f.bpp = 16; f.r_pos = 10; f.r_size = 5; f.g_pos = 5;  f.g_size = 5;
        f.b_pos = 0;  f.b_size = 5; f.a_size = 1; break;
    case VGPU_FMT_B4G4R4A4_UNORM:
        f.bpp = 16; f.r_pos = 8;  f.r_size = 4; f.g_pos = 4;  f.g_size = 4;
        f.b_pos = 0;  f.b_size = 4; f.a_size = 4; break;
    default:
        return -1;
    }
    *out = f;
    return 0;
}

/* ------------------------------------------------------------------ *
 * the log
 * ------------------------------------------------------------------ */
void vgpu_dump(void)
{
    u32 i;

    dbg_puts("VGPU: virtio-gpu ");
    dbg_puts(vgpu.modern ? "modern" : "legacy");
    dbg_puts(" transport, control queue num=");
    dbg_dec((u32)(gdev ? gdev->q[0].num : 0));
    dbg_nl();

    dbg_puts("VGPU: features virgl=");
    dbg_dec((u32)vgpu.f_virgl);
    dbg_puts(" edid=");
    dbg_dec((u32)vgpu.f_edid);
    dbg_puts(" uuid=");
    dbg_dec((u32)vgpu.f_uuid);
    dbg_puts(" blob=");
    dbg_dec((u32)vgpu.f_blob);
    dbg_puts(" ctxinit=");
    dbg_dec((u32)vgpu.f_ctx_init);
    dbg_nl();

    dbg_puts("VGPU: display scanouts=");
    dbg_dec((u32)vgpu.scanouts);
    dbg_puts(" scanout0=");
    dbg_dec((u32)vgpu.disp_w);
    dbg_putc('x');
    dbg_dec((u32)vgpu.disp_h);
    dbg_nl();

    dbg_puts("VGPU: capsets=");
    dbg_dec((u32)vgpu.capsets);
    for (i = 0; i < (u32)vgpu.capsets; i++) {
        dbg_puts(" [");
        dbg_dec((u32)i);
        dbg_puts("] id=");
        dbg_dec(vgpu.capset_id[i]);
        dbg_puts(" v=");
        dbg_dec(vgpu.capset_ver[i]);
        dbg_puts(" size=");
        dbg_dec(vgpu.capset_size[i]);
    }
    if (!vgpu.capsets)
        dbg_puts(" (none: this host has no 3D device)");
    dbg_nl();

    dbg_puts("VGPU: engine=");
    switch (vgpu.engine) {
    case VGPU_ENGINE_2D:    dbg_puts("2D transfer");    break;
    case VGPU_ENGINE_BLOB:  dbg_puts("blob (host BAR)"); break;
    case VGPU_ENGINE_VIRGL: dbg_puts("virgl context");  break;
    case VGPU_ENGINE_VENUS: dbg_puts("venus context");  break;
    default:                dbg_puts("none");           break;
    }
    dbg_puts(" commands=");
    dbg_dec(vgpu.cmds);
    dbg_puts(" errors=");
    dbg_dec(vgpu.errors);
    dbg_nl();
}
