/*
 * vgpu32.h - virtio-gpu, 32-bit (Windows 95/98/Me).
 *
 * The 32-bit sibling of dos/inc/vgpu.h: the same device, the same commands,
 * the same state machine - what differs is the transport underneath (a VxD
 * maps the device's memory BAR windows with _MapPhysToLinear, and hands the
 * core a page-locked, page-contiguous block whose physical addresses it uses
 * for everything the *device* reads and writes).
 *
 * Both headers include vgpu_wire.h, which is where the protocol, the formats,
 * the capsets, the blobs and the state a core keeps actually live - one file,
 * two guests, because the wire is the wire and a second copy would be a second
 * thing to get wrong (see its header, and docs/virtio-gpu.md §1).
 *
 * The API mirrors the 16-bit one function for function, deliberately:
 * vgpu_create_2d/v32_gpu_create_2d, vgpu_submit_3d/v32_gpu_submit_3d, and so
 * on.  So the 3D plumbing (a capset probe, a context, a fenced SUBMIT_3D, the
 * blob commands) is as available to a 9x front end as it is to a DOS one, and
 * a front end for either guest is a *client* of this file rather than a change
 * to it.
 */
#ifndef VGPU32_H
#define VGPU32_H

#include "v9x32.h"
#include "vgpu_wire.h"

/* the driver hands the core the memory the *device* reads and writes: the
 * request staging area and the response buffer, as physical addresses.  That
 * memory has to be page-locked and contiguous (a VxD takes it from
 * _PageAllocate(PageContig | PageFixed | PageLocked)), and for the pages this
 * pack's drivers allocate the linear address is usable as the physical one -
 * vinput9x.vxd measures that rather than assuming it, and so does this. */
int  v32_gpu_set_buffers(u32 req_phys, u32 req_len, u32 resp_phys, u32 resp_len);

/* find the control queue and read what the host offers: the display info, and
 * (always, it costs two commands) the capsets a 3D context could speak.
 * `want_3d` asks for the 3D features as well - a 2D driver must not negotiate
 * VIRGL and then never use it. */
int  v32_gpu_attach(vdev32_t *v, int want_3d);
void v32_gpu_detach(void);

/* one control queue round trip: req/reqlen in, the response out */
int  v32_gpu_cmd(u32 type, const u8 *body, u32 blen, u32 *got);

/* the 2D path */
int  v32_gpu_create_2d(u32 res_id, u32 fmt, u32 w, u32 h);
int  v32_gpu_attach_backing(u32 res_id, u32 phys, u32 len);
int  v32_gpu_detach_backing(u32 res_id);
int  v32_gpu_set_scanout(u32 res_id, u16 x, u16 y, u16 w, u16 h);
int  v32_gpu_transfer_to_host(u32 res_id, u16 x, u16 y, u16 w, u16 h, u32 off);
int  v32_gpu_flush(u32 res_id, u16 x, u16 y, u16 w, u16 h);
int  v32_gpu_unref(u32 res_id);

/* a rectangle */
int  v32_gpu_present(u32 res_id, u16 x, u16 y, u16 w, u16 h);

/* the 3D path, as far as a 2D driver can go without a Gallium/Vulkan front
 * end: what the host can speak, and the context/stream plumbing a front end
 * would drive (the same calls the 16-bit core has) */
int  v32_gpu_capset_info(u32 index, u32 *id, u32 *ver, u32 *size);
int  v32_gpu_capset(u32 capset_id, u32 ver, u32 phys, u32 len, u32 *got);
int  v32_gpu_ctx_create(u32 ctx_id, u32 capset_id);
int  v32_gpu_ctx_destroy(u32 ctx_id);
int  v32_gpu_ctx_attach(u32 ctx_id, u32 res_id);
int  v32_gpu_ctx_detach(u32 ctx_id, u32 res_id);
int  v32_gpu_create_3d(u32 res_id, u32 fmt, u32 bind, u32 w, u32 h, u32 depth,
                       u32 flags);
int  v32_gpu_submit_3d(u32 ctx_id, u32 phys, u32 len);
int  v32_gpu_blob_create(u32 res_id, u32 mem, u32 flags, u32 size_lo,
                         u32 size_hi, u32 id_lo, u32 id_hi);
int  v32_gpu_blob_map(u32 res_id, u32 *off_lo, u32 *off_hi);
int  v32_gpu_blob_unmap(u32 res_id);
int  v32_gpu_set_scanout_blob(u32 res_id, u16 w, u16 h, u32 fmt);

/* the EDID of scanout 0 (feature VGPU_F_EDID), into the caller's buffer - a
 * *physical* address, like every other buffer the device writes into */
int  v32_gpu_edid(u32 buf_phys, u32 buflen, u32 *got);

/* the layout of a format, for a DIB or a mode table */
int  v32_gpu_fmt(u32 fmt, vgpu_fmt_info *out);

/* what the driver found, on COM1 (the same lines the DOS core prints) */
void v32_gpu_dump(void);

#endif /* VGPU32_H */
