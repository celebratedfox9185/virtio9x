/*
 * vgpu.h - virtio-gpu for DOS (16-bit real mode): the protocol, and the
 * driver-side state the core in dos/common/vgpu.c keeps.
 *
 * virtio-gpu is a *command* device: one control queue (queue 0) carries
 * request/response pairs, and everything the guest wants done - create a
 * 2D resource, tell the host where its pixels are, put it on a scanout, let
 * the host see what changed - is a command on that queue.  A second queue
 * (cursor) exists for a hardware cursor and is not used here.
 *
 *   +------------------+        controlq (queue 0)          +--------+
 *   | dos/gpu/vgpu_tsr |  ---- request  ------------------> |        |
 *   | dos/tools/vgputest|  <--- response ------------------- |  QEMU  |
 *   +------------------+                                     +--------+
 *          |  pixels (guest RAM, contiguous, page aligned)
 *          +------------------- TRANSFER_TO_HOST_2D --------> the resource
 *                                                     ... and RESOURCE_FLUSH
 *                                                         puts it on the screen
 *
 * Three things about this device shape everything below:
 *
 * 1. **It is modern-only.**  QEMU's virtio-gpu-pci (and virtio-vga) does not
 *    have the 0.9.5 I/O window at all: the device is reached through the four
 *    PCI capability windows, which live in a memory BAR.  The DOS side
 *    therefore uses the virtio 1.0 transport (dos/common/virtio1.c) and the
 *    unreal-mode window above 1 MB (dos/common/flat16.asm), the same path
 *    virtio-input forced into the tree.  A transitional virtio-gpu (86Box's,
 *    an older emulator's) is still driven through the legacy calls, so the
 *    front end does not care which one it found.
 * 2. **The pixels live in guest memory, and they are copied, not mapped.**
 *    A 2D resource is a host-side object; the guest attaches *its own* memory
 *    to it (RESOURCE_ATTACH_BACKING) and afterwards TRANSFER_TO_HOST_2D is
 *    what moves bytes across.  The alternative - a *blob* resource that the
 *    host maps into a BAR the guest writes directly (what a 3D driver wants,
 *    and what virtio-gpu was extended with for Windows/Linux guests) - is in
 *    the command layer here as well, but it needs the host to have udmabuf or
 *    rutabaga, which is a *runtime property*: see vgpu.engine below.
 * 3. **The 3D half is a context, not a different device.**  The same control
 *    queue carries CTX_CREATE / RESOURCE_CREATE_3D / SUBMIT_3D, and the
 *    device advertises what it can speak through GET_CAPSET_INFO (capset
 *    VIRGL for a Gallium command stream, VENUS for Vulkan, CROSS_DOMAIN for a
 *    Windows guest's).  So a driver that already drives 2D over this queue is
 *    one context away from 3D - which is exactly how this file is laid out:
 *    the 2D path is the same gpu_cmd() the 3D path uses, and the state below
 *    records both what the device offers and what we negotiated (docs/
 *    virtio-gpu.md is the design, including where venus/`d7vk` would plug in).
 *
 * The formats: 9x and DOS both want a *spectrum* of pixel layouts, so the
 * format is negotiated (vdev_fmt_* below carry the masks a VBE mode info or a
 * DIB need).  QEMU's 2D device implements the 32-bit formats only, which is
 * why the pack's DOS modes are 32bpp (see docs/virtio-gpu.md §2).
 */
#ifndef VGPU_H
#define VGPU_H

#include "v9x.h"

/* ------------------------------------------------------------------ *
 * the DOS front end's own interface (VGPU.EXE, docs/virtio-gpu.md §3)
 *
 * The VBE calls below cover what a DOS program needs from a display driver;
 * these are what a program needs from *this* one - which device it found,
 * what it negotiated, and how to make the host look at the framebuffer now.
 * They are 4FF0..4FF2 (VBE's 0400-04FF range is "vendor specific"), and the
 * tool in dos/tools/vgputest.c is their first user.
 *
 *   4FF0  present: move the window and the dirty rectangle to the host and
 *         flush it (VBE has no such call - SET DISPLAY START is the closest
 *         thing, and that is what 4F07 does here too)
 *   4FF1  ES:DI -> a vbe_if block (the struct below)
 *   4FF2  present a rectangle: CX = x, DX = y, SI = width, DI = height
 * ------------------------------------------------------------------ */
#define VBE_IF_MAGIC    0x39504756UL    /* 'VGP9' */
#define VBE_IF_VERSION  1

typedef struct {
    u32 magic;
    u16 version;
    u16 ok;
    /* the mode on the scanout right now (0 = none) */
    u16 mode;
    u16 width, height, bpp;
    u32 stride;
    u32 lfb_phys;                   /* what the mode info advertises */
    u32 back_phys, back_len;        /* the shadow behind the resource */
    /* the device, as negotiated */
    u8  engine, modern, scanouts, capsets;
    u8  f_virgl, f_edid, f_blob, f_uuid, f_ctx_init;
    u16 disp_w, disp_h;
    u32 capset_id[4];               /* the same four the core records */
    u32 capset_ver[4];
    u32 capset_size[4];
    /* the front end's own state */
    u32 win_seg, win_size;
    u16 bank, banks, sync;
    u32 res_id, fmt;
    u32 cmds, errors, presents;
} vbe_if;


/* ------------------------------------------------------------------ *
 * device features (virtio-gpu 1.2, "Feature bits")
 * ------------------------------------------------------------------ */
#define VGPU_F_VIRGL            0     /* the 3D command set is there */
#define VGPU_F_EDID             1     /* GET_EDID answers */
#define VGPU_F_RESOURCE_UUID    2     /* a resource can be given an identity */
#define VGPU_F_RESOURCE_BLOB    3     /* blob resources (host-visible memory) */
#define VGPU_F_CONTEXT_INIT     4     /* a context says which capset it speaks */

/* ------------------------------------------------------------------ *
 * control queue commands and responses
 * ------------------------------------------------------------------ */
#define VGPU_CMD_GET_DISPLAY_INFO       0x0100
#define VGPU_CMD_RESOURCE_CREATE_2D     0x0101
#define VGPU_CMD_RESOURCE_UNREF         0x0102
#define VGPU_CMD_SET_SCANOUT            0x0103
#define VGPU_CMD_RESOURCE_FLUSH         0x0104
#define VGPU_CMD_TRANSFER_TO_HOST_2D    0x0105
#define VGPU_CMD_RESOURCE_ATTACH_BACKING 0x0106
#define VGPU_CMD_RESOURCE_DETACH_BACKING 0x0107
#define VGPU_CMD_GET_CAPSET_INFO        0x0108
#define VGPU_CMD_GET_CAPSET             0x0109
#define VGPU_CMD_GET_EDID               0x010a
#define VGPU_CMD_RESOURCE_ASSIGN_UUID   0x010b
#define VGPU_CMD_RESOURCE_CREATE_BLOB   0x010c
#define VGPU_CMD_SET_SCANOUT_BLOB       0x010d

#define VGPU_CMD_CTX_CREATE             0x0200
#define VGPU_CMD_CTX_DESTROY            0x0201
#define VGPU_CMD_CTX_ATTACH_RESOURCE    0x0202
#define VGPU_CMD_CTX_DETACH_RESOURCE    0x0203
#define VGPU_CMD_RESOURCE_CREATE_3D     0x0204
#define VGPU_CMD_TRANSFER_TO_HOST_3D    0x0205
#define VGPU_CMD_TRANSFER_FROM_HOST_3D  0x0206
#define VGPU_CMD_SUBMIT_3D              0x0207
#define VGPU_CMD_RESOURCE_MAP_BLOB      0x0208
#define VGPU_CMD_RESOURCE_UNMAP_BLOB    0x0209

#define VGPU_CMD_UPDATE_CURSOR          0x0300
#define VGPU_CMD_MOVE_CURSOR            0x0301

#define VGPU_RESP_OK_NODATA             0x1100
#define VGPU_RESP_OK_DISPLAY_INFO       0x1101
#define VGPU_RESP_OK_CAPSET_INFO        0x1102
#define VGPU_RESP_OK_CAPSET             0x1103
#define VGPU_RESP_OK_EDID               0x1104
#define VGPU_RESP_OK_RESOURCE_UUID      0x1105
#define VGPU_RESP_OK_MAP_INFO           0x1106

#define VGPU_RESP_ERR_UNSPEC            0x1200
#define VGPU_RESP_ERR_OUT_OF_MEMORY     0x1201
#define VGPU_RESP_ERR_INVALID_SCANOUT_ID 0x1202
#define VGPU_RESP_ERR_INVALID_RESOURCE_ID 0x1203
#define VGPU_RESP_ERR_INVALID_CONTEXT_ID 0x1204
#define VGPU_RESP_ERR_INVALID_PARAMETER 0x1205

/* the request header's flag word */
#define VGPU_FLAG_FENCE                 0x00000001UL

/* ------------------------------------------------------------------ *
 * pixel formats
 *
 * The byte order matters and is the reason these are named rather than
 * numbered at the call sites: B8G8R8X8_UNORM is a little-endian dword whose
 * bytes in memory are B,G,R,X - which is what a VBE mode info with
 * RedMaskPosition 16 / BlueMaskPosition 0 describes, and what the masks in
 * vgpu_fmt() say.
 * ------------------------------------------------------------------ */
#define VGPU_FMT_B8G8R8A8_UNORM         1
#define VGPU_FMT_B8G8R8X8_UNORM         2
#define VGPU_FMT_A8R8G8B8_UNORM         3
#define VGPU_FMT_X8R8G8B8_UNORM         4
#define VGPU_FMT_R8G8B8A8_UNORM         67
#define VGPU_FMT_X8B8G8R8_UNORM         68
#define VGPU_FMT_A8B8G8R8_UNORM         69
#define VGPU_FMT_B5G6R5_UNORM           131
#define VGPU_FMT_B5G5R5A1_UNORM         132
#define VGPU_FMT_B4G4R4A4_UNORM         133
#define VGPU_FMT_R8G8B8X8_UNORM         134

/* capsets: what a 3D context can speak */
#define VGPU_CAPSET_VIRGL               1
#define VGPU_CAPSET_VIRGL2              2
#define VGPU_CAPSET_VENUS               3
#define VGPU_CAPSET_CROSS_DOMAIN        4

/* how a context is created (VIRTIO_GPU_F_CONTEXT_INIT) */
#define VGPU_CTX_INIT_CAPSET_MASK       0x0F
#define VGPU_CTX_INIT_FENCE_RING        0x10

/* blob resources: where the memory is, and what may be done with it */
#define VGPU_BLOB_MEM_GUEST             0x0001
#define VGPU_BLOB_MEM_HOST              0x0002
#define VGPU_BLOB_MEM_HOST3D            0x0003
#define VGPU_BLOB_MEM_HOST3D_GMEM       0x0004
#define VGPU_BLOB_FLAG_MAPPABLE         0x0001
#define VGPU_BLOB_FLAG_SHARED           0x0002
#define VGPU_BLOB_FLAG_CROSS_DEVICE     0x0004

/* 3D resource bind flags (RESOURCE_CREATE_3D) */
#define VGPU_BIND_RENDER_TARGET         0x01
#define VGPU_BIND_SAMPLER_VIEW          0x02
#define VGPU_BIND_VERTEX_BUFFER         0x04
#define VGPU_BIND_INDEX_BUFFER          0x08
#define VGPU_BIND_CONSTANT_BUFFER       0x10
#define VGPU_BIND_DISPLAY_TARGET        0x20

/* how many scanouts / capsets we bother to record */
#define VGPU_MAX_SCANOUTS               4
#define VGPU_MAX_CAPSETS                4

/* ------------------------------------------------------------------ *
 * a rectangle, and the display's own geometry
 * ------------------------------------------------------------------ */
typedef struct {
    u16 x, y, w, h;
} vgpu_rect;

typedef struct {
    u16 x, y, w, h;
    u16 enabled;
    u32 flags;
} vgpu_scanout_info;

/* what a pixel format is worth to a VBE mode info / a DIB: the layout */
typedef struct {
    u8  bpp;                /* bits per pixel, the form both guests use */
    u8  r_pos, r_size;
    u8  g_pos, g_size;
    u8  b_pos, b_size;
    u8  a_size;             /* 0 when the format has no alpha channel */
} vgpu_fmt_info;

/* ------------------------------------------------------------------ *
 * the engines
 *
 * The front end asks the core for a way to get pixels to the host, and the
 * core answers with the best one this device and this host can do.  The 2D
 * transfer path works everywhere; a blob needs a host that can share memory
 * (udmabuf/rutabaga, measured not assumed); the 3D engines need a context,
 * which is a 3D front end's business - the 2D driver stops at VGPU_ENGINE_2D
 * but the same state machine carries the rest (docs/virtio-gpu.md).
 * ------------------------------------------------------------------ */
#define VGPU_ENGINE_NONE        0
#define VGPU_ENGINE_2D          1     /* guest memory + TRANSFER_TO_HOST_2D */
#define VGPU_ENGINE_BLOB        2     /* host-visible blob, written through a BAR */
#define VGPU_ENGINE_VIRGL       3     /* a virgl (OpenGL/Gallium) context */
#define VGPU_ENGINE_VENUS       4     /* a venus (Vulkan) context */

typedef struct {
    /* --- the device, as found and brought up --- */
    u8  ok;                       /* the control queue works */
    u8  modern;                   /* 1: virtio 1.0 transport, 0: legacy */
    u8  engine;                   /* VGPU_ENGINE_* */

    /* --- what the host offers (the low 32 feature bits) --- */
    u8  f_virgl, f_edid, f_uuid, f_blob, f_ctx_init;

    /* --- the capsets the host answered with (3D: what could speak) --- */
    u8  capsets;
    u32 capset_id[VGPU_MAX_CAPSETS];
    u32 capset_ver[VGPU_MAX_CAPSETS];
    u32 capset_size[VGPU_MAX_CAPSETS];

    /* --- the display --- */
    u8  scanouts;
    u16 disp_w, disp_h;           /* scanout 0's rect, 0 when nothing is on it */
    u16 cur_scanout;

    /* --- the resource in use, and the guest memory behind it --- */
    u32 res_id;
    u32 fmt;
    u32 width, height;
    u32 stride;                   /* bytes per line */
    u32 bytes;                    /* how much guest memory it needs */
    u32 back_phys, back_len;      /* its backing, as the descriptors see it */
    /* a blob's offset inside the device's BAR, if one is up.  Two halves
     * rather than a 64-bit local: a 16-bit target's `long long` arithmetic
     * is C library territory, and the pack links no C library */
    u32 blob_off_lo, blob_off_hi;

    /* --- the last response, for the driver's own diagnostics --- */
    u32 last_resp;
    u32 cmds, errors;
} vgpu_state;

extern vgpu_state vgpu;

/* ------------------------------------------------------------------ *
 * the core (dos/common/vgpu.c)
 * ------------------------------------------------------------------ */
/* find the device, bring the transport and the control queue up, read what
 * the host offers.  want_3d asks for the 3D features as well (VGPU_F_VIRGL
 * and friends) and probes the capsets; a 2D driver passes 0 and can still
 * *read* what a 3D driver would get (that is what the probe reports) */
int  vgpu_attach(vdev_t *v, int want_3d);
void vgpu_detach(void);

/* one control queue round trip: req/reqlen in, resp/resplen out */
int  vgpu_cmd(u32 type, const u8 *req, u32 reqlen, u8 *resp, u32 resplen,
              u32 *got);

/* the 2D path */
int  vgpu_res_create_2d(u32 res_id, u32 fmt, u32 w, u32 h);
int  vgpu_attach_backing(u32 res_id, u32 phys, u32 len);
int  vgpu_detach_backing(u32 res_id);
int  vgpu_set_scanout(u32 res_id, u16 x, u16 y, u16 w, u16 h);
int  vgpu_transfer_to_host(u32 res_id, u16 x, u16 y, u16 w, u16 h, u32 off);
int  vgpu_flush(u32 res_id, u16 x, u16 y, u16 w, u16 h);
int  vgpu_unref(u32 res_id);

/* the 3D path, as far as a 2D driver can go without a Gallium/Vulkan
 * front end: what the host can speak, and the context/command plumbing a
 * front end would drive.  Every one of these is the same round trip */
int  vgpu_capset_info(u32 index, u32 *id, u32 *ver, u32 *size);
int  vgpu_capset(u32 capset_id, u32 ver, u32 phys, u32 len, u32 *got);
int  vgpu_ctx_create(u32 ctx_id, u32 capset_id);
int  vgpu_ctx_destroy(u32 ctx_id);
int  vgpu_ctx_attach(u32 ctx_id, u32 res_id);
int  vgpu_ctx_detach(u32 ctx_id, u32 res_id);
int  vgpu_res_create_3d(u32 res_id, u32 fmt, u32 bind, u32 w, u32 h,
                        u32 depth, u32 flags);
int  vgpu_submit_3d(u32 ctx_id, const u8 *cmd, u32 phys, u32 len);
int  vgpu_blob_create(u32 res_id, u32 mem, u32 flags,
                      u32 size_lo, u32 size_hi, u32 id_lo, u32 id_hi);
int  vgpu_blob_map(u32 res_id, u32 *off_lo, u32 *off_hi);
int  vgpu_blob_unmap(u32 res_id, u32 off_lo, u32 off_hi);
int  vgpu_set_scanout_blob(u32 res_id, u16 w, u16 h, u32 fmt);

/* the EDID of a scanout (feature VGPU_F_EDID): 128 bytes plus extension
 * blocks, which is what a VBE 0x4F15 implementation hands out */
int  vgpu_edid(u8 *buf, u16 buflen, u16 *got);

/* the layout of a format, so the guest's mode/DIB tables can describe it */
int  vgpu_fmt(u32 fmt, vgpu_fmt_info *out);

/* what the driver found, for the log and for the probe tool */
void vgpu_dump(void);

#endif /* VGPU_H */
