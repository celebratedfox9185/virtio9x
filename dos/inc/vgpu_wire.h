/*
 * vgpu_wire.h - the virtio-gpu protocol, and the driver-side state a core
 * keeps, in the one place both guests read.
 *
 * This file is included by the 16-bit DOS header (dos/inc/vgpu.h) *and* by the
 * 32-bit Windows one (win9x/inc/vgpu32.h): the wire is the wire whatever the
 * guest is, and the state below is the same state machine with different
 * integers.  Keeping it in one file is the point - a second copy is a second
 * thing to get wrong, and the whole reason the 3D half of this device is
 * "already there" (docs/virtio-gpu.md §4) is that the command layer, the
 * capset model and the fence rule do not depend on which guest is asking.
 *
 * What is *not* here: the front end.  A DOS VBE provider's blocks and its
 * 4FFxh calls live in dos/inc/vgpu.h, a 9x driver's DDI in win9x/gpu/, and the
 * 32-bit command layer in win9x/inc/vgpu32.h - each next to the guest it
 * serves.
 *
 * Nothing below uses a type a 16-bit and a 32-bit compiler disagree about:
 * u8/u16/u32 and the two typedefs that carry them.  A 64-bit field on the wire
 * is passed as two 32-bit halves rather than as `long long`, which is C
 * library territory on a 16-bit target and unnecessary on a 32-bit one.
 */
#ifndef VGPU_WIRE_H
#define VGPU_WIRE_H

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

#endif /* VGPU_WIRE_H */
