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
 * format is negotiated, and `vgpu_fmt()` (declared here, implemented by the
 * core) turns the one the device took into the masks a VBE mode info - or a
 * 9x DIB - needs.  QEMU's 2D device implements the 32-bit formats only, which
 * is why the pack's DOS modes are 32bpp (see docs/virtio-gpu.md §2).
 *
 * The device's half of all of this - the commands, the responses, the formats,
 * the capsets, the blobs and the state a core keeps - is in vgpu_wire.h, which
 * the 9x header includes as well: one protocol, two cores.  What is below is
 * the DOS front end's own interface and the core's prototypes.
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

#include "vgpu_wire.h"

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
