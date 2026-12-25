/*
 * v9p_api.h - the virtio-9p client's interface (dos/common/v9p.c).
 *
 * A 9P2000.L client over one virtqueue: attach to the host directory QEMU's
 * `-virtfs` serves, walk it, read it, list it.  One request/reply pair at a
 * time, no interrupts.
 *
 * This list lives in a file of its own because *two* guests call it - the DOS
 * tools and drivers through dos/inc/virtio.h, and the 9x build of the same
 * source file through win9x/inc/v9p32compat.h.  One definition, two guests:
 * the same rule dos/inc/vgpu_wire.h follows for the GPU protocol, for the same
 * reason (a second copy is a second thing to get wrong).
 */
#ifndef V9P_API_H
#define V9P_API_H

#include "v9x.h"

/* one message: 4096 bytes of msize plus the 7-byte header and slack.  It is
 * also the size of *each* of the two buffers the client works in - on 9x the
 * driver takes them out of its page-locked block and hands them in with
 * v9p_set_buffers() below, so the number has to be part of this interface. */
#define V9P_BUF     4200
#define V9P_MSIZE   4096

int  __cdecl v9p_init(vdev_t *v);
const char *__cdecl v9p_mount_tag(void);
int  __cdecl v9p_version(void);
int  __cdecl v9p_attach(u32 fid, const char *aname);
int  __cdecl v9p_walk(u32 fid, u32 newfid, const char *name);
int  __cdecl v9p_open(u32 fid, u32 flags);
int  __cdecl v9p_read(u32 fid, u32 off, void *dst, u32 count, u16 max);
int  __cdecl v9p_readdir(u32 fid, u32 off_lo, u32 off_hi, void *dst, u32 count,
                         u16 max);
int  __cdecl v9p_clunk(u32 fid);
int  __cdecl v9p_walkpath(u32 fid, u32 newfid, const char *path);
int  __cdecl v9p_getattr(u32 fid, u32 *mode, u32 *size, u32 *mtime);
int  __cdecl v9p_is_modern(void);
u16  __cdecl v9p_dirent(const u8 *p, const u8 **name, u16 *name_len);
u32  __cdecl v9p_dirent_offset(const u8 *p);
u32  __cdecl v9p_dirent_offset_hi(const u8 *p);

/* The two message buffers (a request and a reply, V9P_BUF each) have to be
 * memory the *device* can be pointed at.  On DOS they are this file's own
 * arrays: a driver's data segment is physical memory, and OWN_PHYS() names it.
 * On 9x they cannot be - a VxD's static data is not guest physical memory at a
 * known address - so the driver brings them out of its page-locked block and
 * hands them in here before v9p_init().  Both guests end up with the same
 * client; only the address of its memory differs, and the caller hands it in
 * with this one call (which a DOS build simply never makes). */
void __cdecl v9p_set_buffers(void *req, void *rep);

#endif /* V9P_API_H */
