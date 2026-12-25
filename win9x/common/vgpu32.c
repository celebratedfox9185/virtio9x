/*
 * vgpu32.c - the virtio-gpu command layer, 32-bit (Windows 95/98/Me).
 *
 * The 32-bit sibling of dos/common/vgpu.c, and the same three-part shape:
 *
 *   1. the *request builders* - the wire layout, byte by byte.  There are no
 *      packed C structs here on purpose: the compiler's idea of alignment is
 *      not the wire's, and the 9x build is a different compiler again.
 *   2. the *round trip* (gpu_round) - one 24-byte header, a body, a response
 *      buffer, the used ring polled.  Every command below is a few lines on
 *      top of it, which is what makes the 3D commands as cheap to have as the
 *      2D ones.
 *   3. the *2D path* and the *3D plumbing* (the capset probe, contexts,
 *      RESOURCE_CREATE_3D, a fenced SUBMIT_3D, the blob commands).
 *
 * Two things the 16-bit core gets from its caller and this one gets from the
 * driver instead:
 *
 *   * **the request and response buffers are the driver's memory, as physical
 *     addresses.**  A DOS driver's own data segment is physical memory it can
 *     work out by hand (`OWN_PHYS`); a VxD's ring-0 pages are mapped, so the
 *     driver allocates a page-locked contiguous block and passes the addresses
 *     v32_gpu_set_buffers().  The device reads and writes *guest physical*
 *     memory, so that is the only form it can use.
 *   * **the queue arena comes from the same block** (v32_arena) - the rings
 *     are handed to the device as physical addresses as well.
 *
 * Everything else - the command numbers, the response checks, the fence rule
 * ("a submission is complete when the call returns"), the format table and
 * every field of the state - comes from vgpu_wire.h, the one header both
 * guests share.
 */
#include "v9x32.h"
#include "vgpu32.h"

vgpu_state vgpu;

static u32 req_phys, req_len;
static u32 resp_phys, resp_len;
static vdev32_t *gdev;
static u32 gpu_ctx;                     /* hdr.ctx_id: 0 for every 2D command */
static u32 gpu_fence;

/* ------------------------------------------------------------------ *
 * the log (v9x_log is the driver's; the numbers are ours)
 * ------------------------------------------------------------------ */
static void glogd(u32 v)
{
    char b[12];
    int i = 11;

    b[i] = 0;
    do {
        b[--i] = (char)('0' + (v % 10));
        v /= 10;
    } while (v && i > 0);
    v9x_log(&b[i]);
}

static void glogh(u32 v, int digits)
{
    char b[10];
    int i;

    for (i = 0; i < digits; i++)
        b[i] = "0123456789ABCDEF"[(v >> ((digits - 1 - i) * 4)) & 0xF];
    b[digits] = 0;
    v9x_log(b);
}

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

static u8 *req_lin(void)
{
    return (u8 *)(v32_lin(req_phys));
}

static u8 *resp_lin(void)
{
    return (u8 *)(v32_lin(resp_phys));
}

/* ------------------------------------------------------------------ *
 * the round trip
 * ------------------------------------------------------------------ */
#define VGPU_HDR32  24

static int gpu_round(u32 type, u32 flags, const u8 *body, u32 blen, u32 *got)
{
    vbuf32_t b[2];
    u8 *req = req_lin();
    u32 total = VGPU_HDR32 + blen;
    u32 ulen = 0;
    int rc;

    if (!vgpu.ok || !gdev)
        return -1;
    if (total > req_len)
        return -1;

    put32(req + 0, type);
    put32(req + 4, flags);
    put64(req + 8, 0, 0);               /* fence id (SUBMIT_3D fills it) */
    put32(req + 16, gpu_ctx);
    put32(req + 20, 0);                 /* ring_idx / padding */
    if (blen)
        memcpy32(req + VGPU_HDR32, body, blen);

    b[0].addr = req_phys;
    b[0].len = total;
    b[0].writable = 0;
    b[1].addr = resp_phys;
    b[1].len = resp_len;
    b[1].writable = 1;

    rc = v32_submit(gdev, &gdev->q[0], b, 2, &ulen);
    if (rc) {
        vgpu.errors++;
        v9x_log("VGPU9X: control queue failed (");
        glogd((u32)(-rc));
        v9x_log(") on command 0x");
        glogh(type, 4);
        v9x_log("\r\n");
        return -2;
    }
    vgpu.cmds++;
    if (ulen < VGPU_HDR32) {
        vgpu.errors++;
        v9x_log("VGPU9X: a response shorter than the header\r\n");
        return -3;
    }
    if (got)
        *got = ulen;
    return 0;
}

/* check that a command that expects a particular OK response got one */
static int expect(u32 want)
{
    u32 t = get32(resp_lin());

    vgpu.last_resp = t;
    if (t == want)
        return 0;
    vgpu.errors++;
    v9x_log("VGPU9X: command answered 0x");
    glogh(t, 4);
    v9x_log(", wanted 0x");
    glogh(want, 4);
    v9x_log("\r\n");
    return (int)(t >= VGPU_RESP_ERR_UNSPEC ? -2 : -3);
}

/* ------------------------------------------------------------------ *
 * bring-up
 * ------------------------------------------------------------------ */
int v32_gpu_set_buffers(u32 rq_phys, u32 rq_len, u32 rs_phys, u32 rs_len)
{
    if (!rq_phys || !rq_len || !rs_phys || !rs_len)
        return -1;
    req_phys = rq_phys;
    req_len = rq_len;
    resp_phys = rs_phys;
    resp_len = rs_len;
    return 0;
}

int v32_gpu_attach(vdev32_t *v, int want_3d)
{
    u32 want = 0;

    memset32(&vgpu, 0, sizeof(vgpu));
    if (!v || !req_phys)
        return -1;
    gdev = v;
    vgpu.modern = v->modern;
    vgpu.engine = VGPU_ENGINE_NONE;

    /* the same feature choice the 16-bit core makes: the EDID always (it
     * costs nothing), the 3D block only when the caller really will drive a
     * context (the transport intersects this with the host's own word) */
    want = (1UL << VGPU_F_EDID);
    if (want_3d) {
        want |= (1UL << VGPU_F_VIRGL);
        want |= (1UL << VGPU_F_RESOURCE_UUID);
        want |= (1UL << VGPU_F_RESOURCE_BLOB);
        want |= (1UL << VGPU_F_CONTEXT_INIT);
    }
    if (v32_setup(v, want) < 0) {
        v9x_log("VGPU9X: the transport did not come up\r\n");
        return -1;
    }

    vgpu.f_virgl    = (u8)((v->features >> VGPU_F_VIRGL) & 1);
    vgpu.f_edid     = (u8)((v->features >> VGPU_F_EDID) & 1);
    vgpu.f_uuid     = (u8)((v->features >> VGPU_F_RESOURCE_UUID) & 1);
    vgpu.f_blob     = (u8)((v->features >> VGPU_F_RESOURCE_BLOB) & 1);
    vgpu.f_ctx_init = (u8)((v->features >> VGPU_F_CONTEXT_INIT) & 1);

    if (v32_q_setup(v, 0, &v->q[0]) < 0) {
        v9x_log("VGPU9X: the control queue did not come up\r\n");
        return -1;
    }
    v32_ready(v);
    vgpu.ok = 1;

    /* --- what is on the scanouts --- */
    if (gpu_round(VGPU_CMD_GET_DISPLAY_INFO, 0, 0, 0, 0) == 0 &&
        get32(resp_lin()) == VGPU_RESP_OK_DISPLAY_INFO) {
        int i;

        vgpu.last_resp = VGPU_RESP_OK_DISPLAY_INFO;
        vgpu.scanouts = 0;
        for (i = 0; i < VGPU_MAX_SCANOUTS; i++) {
            const u8 *p = resp_lin() + VGPU_HDR32 + (u32)i * 24;
            u16 w = (u16)get32(p + 8);
            u16 h = (u16)get32(p + 12);

            if (!get32(p + 16))
                continue;
            vgpu.scanouts++;
            if (i == 0) {
                vgpu.disp_w = w;
                vgpu.disp_h = h;
            }
        }
    }

    /* --- what a 3D context could speak (asked for even in a 2D driver: it is
     * the honest answer to "what would 3D need here", and it is two commands) */
    {
        u32 i;

        for (i = 0; i < VGPU_MAX_CAPSETS; i++) {
            u32 id = 0, ver = 0, size = 0;

            if (v32_gpu_capset_info(i, &id, &ver, &size) < 0)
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

void v32_gpu_detach(void)
{
    gdev = 0;
    vgpu.ok = 0;
}

int v32_gpu_cmd(u32 type, const u8 *body, u32 blen, u32 *got)
{
    return gpu_round(type, 0, body, blen, got);
}

/* ------------------------------------------------------------------ *
 * the 2D path
 * ------------------------------------------------------------------ */
int v32_gpu_create_2d(u32 res_id, u32 fmt, u32 w, u32 h)
{
    u8 body[16];

    put32(body + 0, res_id);
    put32(body + 4, fmt);
    put32(body + 8, w);
    put32(body + 12, h);
    if (gpu_round(VGPU_CMD_RESOURCE_CREATE_2D, 0, body, 16, 0) < 0)
        return -1;
    if (expect(VGPU_RESP_OK_NODATA) < 0)
        return -1;
    vgpu.res_id = res_id;
    vgpu.fmt = fmt;
    vgpu.width = w;
    vgpu.height = h;
    return 0;
}

/* `phys` has to be page aligned: the device refuses a backing entry whose
 * address has low bits set */
int v32_gpu_attach_backing(u32 res_id, u32 phys, u32 len)
{
    u8 body[8 + 16];

    put32(body + 0, res_id);
    put32(body + 4, 1);                 /* nr_entries */
    put64(body + 8, phys, 0);
    put32(body + 16, len);
    put32(body + 20, 0);
    if (gpu_round(VGPU_CMD_RESOURCE_ATTACH_BACKING, 0, body, 24, 0) < 0)
        return -1;
    if (expect(VGPU_RESP_OK_NODATA) < 0)
        return -1;
    vgpu.back_phys = phys;
    vgpu.back_len = len;
    return 0;
}

int v32_gpu_detach_backing(u32 res_id)
{
    u8 body[8];

    put32(body + 0, res_id);
    put32(body + 4, 0);
    if (gpu_round(VGPU_CMD_RESOURCE_DETACH_BACKING, 0, body, 8, 0) < 0)
        return -1;
    return expect(VGPU_RESP_OK_NODATA);
}

int v32_gpu_set_scanout(u32 res_id, u16 x, u16 y, u16 w, u16 h)
{
    u8 body[24];

    put32(body + 0, x);
    put32(body + 4, y);
    put32(body + 8, w);
    put32(body + 12, h);
    put32(body + 16, 0);                /* scanout 0 */
    put32(body + 20, res_id);
    if (gpu_round(VGPU_CMD_SET_SCANOUT, 0, body, 24, 0) < 0)
        return -1;
    if (expect(VGPU_RESP_OK_NODATA) < 0)
        return -1;
    vgpu.cur_scanout = 0;
    return 0;
}

int v32_gpu_transfer_to_host(u32 res_id, u16 x, u16 y, u16 w, u16 h, u32 off)
{
    u8 body[32];

    put32(body + 0, x);
    put32(body + 4, y);
    put32(body + 8, w);
    put32(body + 12, h);
    put64(body + 16, off, 0);           /* where in the resource */
    put32(body + 24, res_id);
    put32(body + 28, 0);
    if (gpu_round(VGPU_CMD_TRANSFER_TO_HOST_2D, 0, body, 32, 0) < 0)
        return -1;
    return expect(VGPU_RESP_OK_NODATA);
}

int v32_gpu_flush(u32 res_id, u16 x, u16 y, u16 w, u16 h)
{
    u8 body[24];

    put32(body + 0, x);
    put32(body + 4, y);
    put32(body + 8, w);
    put32(body + 12, h);
    put32(body + 16, res_id);
    put32(body + 20, 0);
    if (gpu_round(VGPU_CMD_RESOURCE_FLUSH, 0, body, 24, 0) < 0)
        return -1;
    return expect(VGPU_RESP_OK_NODATA);
}

int v32_gpu_unref(u32 res_id)
{
    u8 body[8];

    put32(body + 0, res_id);
    put32(body + 4, 0);
    if (gpu_round(VGPU_CMD_RESOURCE_UNREF, 0, body, 8, 0) < 0)
        return -1;
    return expect(VGPU_RESP_OK_NODATA);
}

/* the pair that puts a rectangle on the screen: the guest's pixels are already
 * in the resource's backing memory, so this is "the host's copy is stale" then
 * "the screen is stale".  The resource is a packed framebuffer, so its stride
 * comes from the format the device took - not from an assumption about bpp. */
int v32_gpu_present(u32 res_id, u16 x, u16 y, u16 w, u16 h)
{
    vgpu_fmt_info fi;

    if (v32_gpu_fmt(vgpu.fmt, &fi) < 0)
        return -1;
    vgpu.stride = vgpu.width * (u32)(fi.bpp / 8);
    if (v32_gpu_transfer_to_host(res_id, x, y, w, h,
                                 (u32)y * vgpu.stride +
                                 (u32)x * (u32)(fi.bpp / 8)))
        return -1;
    return v32_gpu_flush(res_id, x, y, w, h);
}

/* ------------------------------------------------------------------ *
 * the 3D path: what the host can speak, and the plumbing to speak it
 * ------------------------------------------------------------------ */
int v32_gpu_capset_info(u32 index, u32 *id, u32 *ver, u32 *size)
{
    u8 body[8];
    u32 t;

    put32(body + 0, index);
    put32(body + 4, 0);
    if (gpu_round(VGPU_CMD_GET_CAPSET_INFO, 0, body, 8, 0) < 0)
        return -1;
    /* an error answer here is not a failure: asking for capset N of a host
     * with fewer than N capsets is how the list is walked */
    t = get32(resp_lin());
    vgpu.last_resp = t;
    if (t != VGPU_RESP_OK_CAPSET_INFO)
        return -1;
    if (id)
        *id = get32(resp_lin() + VGPU_HDR32 + 0);
    if (ver)
        *ver = get32(resp_lin() + VGPU_HDR32 + 4);
    if (size)
        *size = get32(resp_lin() + VGPU_HDR32 + 8);
    return (id && *id) ? 0 : -1;
}

/* the capset blob itself: kilobytes for virgl, tens of kilobytes for venus, so
 * the caller brings the buffer - and its physical address, because the device
 * writes the answer into the caller's memory */
int v32_gpu_capset(u32 capset_id, u32 ver, u32 phys, u32 len, u32 *got)
{
    u8 body[16];
    u32 save = resp_phys, savelen = resp_len;
    int rc;

    put32(body + 0, capset_id);
    put32(body + 4, ver);
    put32(body + 8, len);
    put32(body + 12, 0);
    resp_phys = phys;
    resp_len = len;
    rc = gpu_round(VGPU_CMD_GET_CAPSET, 0, body, 16, got);
    resp_phys = save;
    resp_len = savelen;
    return rc;
}

int v32_gpu_ctx_create(u32 ctx_id, u32 capset_id)
{
    u8 body[8 + 16];
    static const char name[] = "virtio9x";
    u32 nlen = 8;

    put32(body + 0, nlen);
    put32(body + 4, vgpu.f_ctx_init ? (capset_id & VGPU_CTX_INIT_CAPSET_MASK) : 0);
    memcpy32(body + 8, (void *)name, nlen);
    /* the header's ctx_id *is* the new context for CTX_CREATE */
    gpu_ctx = ctx_id;
    if (gpu_round(VGPU_CMD_CTX_CREATE, 0, body, 8 + nlen, 0) < 0)
        return -1;
    return expect(VGPU_RESP_OK_NODATA);
}

int v32_gpu_ctx_destroy(u32 ctx_id)
{
    u8 body[4];

    put32(body + 0, 0);
    gpu_ctx = ctx_id;
    if (gpu_round(VGPU_CMD_CTX_DESTROY, 0, body, 4, 0) < 0)
        return -1;
    return expect(VGPU_RESP_OK_NODATA);
}

int v32_gpu_ctx_attach(u32 ctx_id, u32 res_id)
{
    u8 body[8];

    put32(body + 0, res_id);
    put32(body + 4, 0);
    gpu_ctx = ctx_id;
    if (gpu_round(VGPU_CMD_CTX_ATTACH_RESOURCE, 0, body, 8, 0) < 0)
        return -1;
    return expect(VGPU_RESP_OK_NODATA);
}

int v32_gpu_ctx_detach(u32 ctx_id, u32 res_id)
{
    u8 body[8];

    put32(body + 0, res_id);
    put32(body + 4, 0);
    gpu_ctx = ctx_id;
    if (gpu_round(VGPU_CMD_CTX_DETACH_RESOURCE, 0, body, 8, 0) < 0)
        return -1;
    return expect(VGPU_RESP_OK_NODATA);
}

int v32_gpu_create_3d(u32 res_id, u32 fmt, u32 bind, u32 w, u32 h, u32 depth,
                      u32 flags)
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
    if (gpu_round(VGPU_CMD_RESOURCE_CREATE_3D, 0, body, 40, 0) < 0)
        return -1;
    return expect(VGPU_RESP_OK_NODATA);
}

/*
 * SUBMIT_3D: the command stream is a *separate* descriptor, not part of the
 * request body - that is how a stream of more than one queue buffer's worth is
 * submitted at all.  `phys` is the stream's own physical address, which is
 * what a real front end has (a command stream lives in the driver's memory).
 *
 * The fence: a 3D stream finishes asynchronously, so the command carries
 * VIRTIO_GPU_FLAG_FENCE and an id - and the host only answers when the fence
 * is done, which is what keeps the "everything completes before the entry
 * point returns" property this whole pack is built on.
 */
int v32_gpu_submit_3d(u32 ctx_id, u32 phys, u32 len)
{
    vbuf32_t b[3];
    u8 *req = req_lin();
    u32 ulen = 0;
    int rc;

    if (!vgpu.ok || !gdev)
        return -1;
    if (!phys)
        return -1;

    put32(req + 0, VGPU_CMD_SUBMIT_3D);
    put32(req + 4, VGPU_FLAG_FENCE);
    put64(req + 8, gpu_fence++, 0);
    put32(req + 16, ctx_id);
    put32(req + 20, 0);
    put32(req + VGPU_HDR32 + 0, len);
    put32(req + VGPU_HDR32 + 4, 0);

    b[0].addr = req_phys;
    b[0].len = VGPU_HDR32 + 8;
    b[0].writable = 0;
    b[1].addr = phys;
    b[1].len = len;
    b[1].writable = 0;
    b[2].addr = resp_phys;
    b[2].len = resp_len;
    b[2].writable = 1;
    rc = v32_submit(gdev, &gdev->q[0], b, 3, &ulen);
    if (rc) {
        vgpu.errors++;
        return -1;
    }
    vgpu.cmds++;
    return expect(VGPU_RESP_OK_NODATA);
}

/* a blob: host memory the guest may map and write directly.  Whether a host
 * can do it is a runtime property (QEMU only offers the feature with udmabuf
 * or rutabaga), so the driver asks and records - see docs/virtio-gpu.md §4. */
int v32_gpu_blob_create(u32 res_id, u32 mem, u32 flags, u32 size_lo,
                        u32 size_hi, u32 id_lo, u32 id_hi)
{
    u8 body[24 + 16];

    put32(body + 0, res_id);
    put32(body + 4, mem);
    put32(body + 8, flags);
    put32(body + 12, 0);                /* nr_entries: none, host memory */
    put64(body + 16, id_lo, id_hi);
    put64(body + 24, size_lo, size_hi);
    if (gpu_round(VGPU_CMD_RESOURCE_CREATE_BLOB, 0, body, 40, 0) < 0)
        return -1;
    return expect(VGPU_RESP_OK_NODATA);
}

int v32_gpu_blob_map(u32 res_id, u32 *off_lo, u32 *off_hi)
{
    u8 body[8];

    put32(body + 0, res_id);
    put32(body + 4, 0);
    if (gpu_round(VGPU_CMD_RESOURCE_MAP_BLOB, 0, body, 8, 0) < 0)
        return -1;
    if (expect(VGPU_RESP_OK_MAP_INFO) < 0)
        return -1;
    vgpu.blob_off_lo = get32(resp_lin() + VGPU_HDR32 + 0);
    vgpu.blob_off_hi = get32(resp_lin() + VGPU_HDR32 + 4);
    if (off_lo)
        *off_lo = vgpu.blob_off_lo;
    if (off_hi)
        *off_hi = vgpu.blob_off_hi;
    return 0;
}

int v32_gpu_blob_unmap(u32 res_id)
{
    u8 body[16];

    put32(body + 0, vgpu.blob_off_lo);  /* the mapping's own offset, as the
                                         * device handed it out */
    put32(body + 4, vgpu.blob_off_hi);
    put32(body + 8, res_id);
    put32(body + 12, 0);
    if (gpu_round(VGPU_CMD_RESOURCE_UNMAP_BLOB, 0, body, 16, 0) < 0)
        return -1;
    return expect(VGPU_RESP_OK_NODATA);
}

int v32_gpu_set_scanout_blob(u32 res_id, u16 w, u16 h, u32 fmt)
{
    u8 body[72];
    vgpu_fmt_info fi;
    u32 stride;

    if (v32_gpu_fmt(fmt, &fi) < 0)
        return -1;
    stride = (u32)w * fi.bpp / 8;

    memset32(body, 0, sizeof(body));
    put32(body + 8, w);
    put32(body + 12, h);
    put32(body + 20, res_id);
    put32(body + 24, w);
    put32(body + 28, h);
    put32(body + 32, fmt);
    put32(body + 40, stride);           /* strides[0] */
    if (gpu_round(VGPU_CMD_SET_SCANOUT_BLOB, 0, body, 72, 0) < 0)
        return -1;
    return expect(VGPU_RESP_OK_NODATA);
}

/* `buf_phys` is the caller's buffer as a physical address (a driver takes it
 * from the same page-locked block as everything else): the EDID body can be up
 * to 8 blocks, far more than a response area, so for this one command the
 * response descriptor is pointed at the caller's memory. */
int v32_gpu_edid(u32 buf_phys, u32 buflen, u32 *got)
{
    u8 body[8];
    u32 save, savelen, ulen = 0;
    int rc;

    if (!vgpu.f_edid)
        return -1;
    if (!buf_phys || buflen < VGPU_HDR32 + 8)
        return -1;
    put32(body + 0, 0);                 /* scanout 0 */
    put32(body + 4, 0);
    save = resp_phys;
    savelen = resp_len;
    resp_phys = buf_phys;
    resp_len = buflen;
    rc = gpu_round(VGPU_CMD_GET_EDID, 0, body, 8, &ulen);
    resp_phys = save;
    resp_len = savelen;
    if (rc < 0)
        return -1;
    if (get32((const u8 *)v32_lin(buf_phys)) != VGPU_RESP_OK_EDID)
        return -1;
    if (got)
        *got = (ulen > 8 ? ulen - 8 : 0);
    return 0;
}

/* ------------------------------------------------------------------ *
 * formats: the same table the 16-bit core has, from the same header's names
 * ------------------------------------------------------------------ */
int v32_gpu_fmt(u32 fmt, vgpu_fmt_info *out)
{
    vgpu_fmt_info f;

    memset32(&f, 0, sizeof(f));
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
 * the log: the same lines the 16-bit core prints, so the two guests'
 * bring-ups read the same way
 * ------------------------------------------------------------------ */
void v32_gpu_dump(void)
{
    u32 i;

    v9x_log("VGPU9X: virtio-gpu ");
    v9x_log(vgpu.modern ? "modern" : "legacy");
    v9x_log(" transport, control queue num=");
    glogd(gdev ? gdev->q[0].num : 0);
    v9x_log("\r\nVGPU9X: features virgl=");
    glogd(vgpu.f_virgl);
    v9x_log(" edid=");
    glogd(vgpu.f_edid);
    v9x_log(" uuid=");
    glogd(vgpu.f_uuid);
    v9x_log(" blob=");
    glogd(vgpu.f_blob);
    v9x_log(" ctxinit=");
    glogd(vgpu.f_ctx_init);
    v9x_log("\r\nVGPU9X: display scanouts=");
    glogd(vgpu.scanouts);
    v9x_log(" scanout0=");
    glogd(vgpu.disp_w);
    v9x_log("x");
    glogd(vgpu.disp_h);
    v9x_log("\r\nVGPU9X: capsets=");
    glogd(vgpu.capsets);
    for (i = 0; i < vgpu.capsets; i++) {
        v9x_log(" [id=");
        glogd(vgpu.capset_id[i]);
        v9x_log(" v=");
        glogd(vgpu.capset_ver[i]);
        v9x_log(" size=");
        glogd(vgpu.capset_size[i]);
        v9x_log("]");
    }
    if (!vgpu.capsets)
        v9x_log(" (none: this host has no 3D device)");
    v9x_log("\r\nVGPU9X: engine=");
    switch (vgpu.engine) {
    case VGPU_ENGINE_2D:    v9x_log("2D transfer");      break;
    case VGPU_ENGINE_BLOB:  v9x_log("blob (host BAR)");  break;
    case VGPU_ENGINE_VIRGL: v9x_log("virgl context");    break;
    case VGPU_ENGINE_VENUS: v9x_log("venus context");    break;
    default:                v9x_log("none");             break;
    }
    v9x_log(" commands=");
    glogd(vgpu.cmds);
    v9x_log(" errors=");
    glogd(vgpu.errors);
    v9x_log("\r\n");
}
