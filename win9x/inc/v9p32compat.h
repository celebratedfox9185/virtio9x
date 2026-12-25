/*
 * v9p32compat.h - what the DOS 9P/vfs/vfat sources need to compile as 32-bit.
 *
 * The host-directory stack is one piece of code with two guests on it:
 *
 *     dos/common/v9p.c     the 9P2000.L client (the protocol, one queue)
 *     dos/common/vfs.c     "what is in this directory / give me bytes from it"
 *     dos/common/vfat.c    the FAT16 volume synthesised from that
 *
 * On DOS those three sit on the 16-bit transport (dos/common/virtio1.c and
 * vq.c: vdev_setup / vq_setup / vq_submit).  On Windows 9x the same three
 * files are compiled again - by the same compiler, for a different target - on
 * the 32-bit transport (win9x/common/virtio32.c: v32_setup / v32_q_setup /
 * v32_submit), which is the virtio core the 9x input, console and GPU drivers
 * already use.
 *
 * This header is what makes that a *recompile* rather than a second copy: the
 * 9x build force-includes it (-fi), and it gives those files the DOS names they
 * use, mapped onto the 9x core.  Nothing in the protocol, the FAT layout or the
 * file/directory logic changes, and a bug fixed in one guest is fixed in both -
 * which is the whole point.  (The GPU side gets the same property from a shared
 * header instead of a shim: see dos/inc/vgpu_wire.h.)
 *
 * Three things it deliberately does *not* hide:
 *
 *   - V9X_H and VIRTIO_H are defined here *before* anything is included, so the
 *     DOS definitions of those two headers are compiled out of this build.  They
 *     are the 16-bit world (segments, real-mode pointers, DOS services, an `int`
 *     that is 16 bits), and one stray include of them would be a quiet disaster
 *     rather than a loud error.
 *   - the message buffers have to be memory the device can be pointed at.  On
 *     DOS they are the client's own arrays in the driver's segment (OWN_PHYS
 *     names them); here they are two blocks of the driver's page-locked,
 *     page-contiguous memory, handed in with v9p_set_buffers() before
 *     v9p_init().  So OWN_PHYS() below is a real function, not a macro over a
 *     segment.
 *   - the logging is the 9x drivers' logging (COM1, through v9x_log), so the
 *     host-directory bring-up on 98 reads exactly like it does on DOS.
 */
#ifndef V9P32COMPAT_H
#define V9P32COMPAT_H

/* the DOS headers, compiled out of this build - see above */
#define V9X_H
#define VIRTIO_H

#include "v9x32.h"

/* ---- types the DOS headers carry and this build needs ----------------- */
typedef signed short s16;

#define PATH_MAXLEN     128
#define MAX_UNITS       8

/* ---- the 16-bit transport's names, on the 32-bit core -----------------
 * The 9x core does both transports inside one call (v32_setup negotiates
 * features over whichever one the function has: the 0.9.5 window in BAR0, or
 * the virtio 1.0 capability windows), so `vdev_setup` and `vdev1_setup` - the
 * two arms of the DOS client's own if - are the same call here.  The queue and
 * the submission are the same shape in both cores: a queue, an array of
 * buffers, one round trip. */
#define __cdecl                     /* the DOS prototypes' calling convention */
#define vdev_t      vdev32_t
#define vq_t        vq32_t
#define vbuf_t      vbuf32_t

#define vdev_setup(v, want)         v32_setup((v), (u32)(want))
#define vdev_ready(v)               v32_ready((v))
#define vq_setup(v, sel, q)         v32_q_setup((v), (u16)(sel), (q))
#define vq_submit(v, q, b, n, o)    v32_submit((v), (q), (b), (n), (o))

#define vdev1_setup(v, want)        v32_setup((v), (u32)(want))
#define vdev1_ready(v)              v32_ready((v))
#define vq1_setup(v, sel, q)        v32_q_setup((v), (u16)(sel), (q))
#define vq1_submit(v, q, b, n, o)   v32_submit((v), (q), (b), (n), (o))
#define vdev1_cfg_read8(v, off)     v32_cfg_read8((v), (off))
#define vdev1_cfg_read16(v, off)    v32_cfg_read16((v), (off))

/* a legacy device's device-specific configuration is the I/O window in BAR0,
 * which is what the DOS client reads through io_inb() */
#define io_inb(p)                   x_inb((u16)(p))

/* the DOS core walks the PCI functions it found with vdev_count()/vdev_get()
 * (dos/common/vdev.c keeps them in an array of its own); the 9x core keeps
 * them in vx.dev[] with vx.ndev, so these two read that instead
 * (win9x/common/doscompat32.c) */
int        v9p_ndev(void);
vdev32_t  *v9p_dev(int i);
#define vdev_count()                v9p_ndev()
#define vdev_get(i)                 v9p_dev(i)

/* ---- the helpers of dos/common/util.c, the 9x way --------------------
 * (win9x/common/doscompat32.c implements the ones that are not one-liners) */
#define copy_bytes(d, s, n)  memcpy32((d), (s), (u32)(n))
#define zero_bytes(d, n)     memset32((d), 0, (u32)(n))
#define str_len(s)           strlen32(s)
int  ci_eq(const char *a, const char *b, u16 maxlen);

/* the DOS core logs with dbg_*; on 9x every driver logs with v9x_log (COM1),
 * so the same lines come out of the same code on both guests */
void dbg_puts(const char *s);
void dbg_putc(char c);
void dbg_dec(u32 v);
void dbg_hex8(u8 v);
void dbg_hex16(u16 v);
void dbg_hex32(u32 v);
void dbg_nl(void);

/* ---- the two guests' own headers, on top of the definitions above ----
 * Both are the DOS files (one definition, two guests - the same rule
 * dos/inc/vgpu_wire.h follows), and the names they use are the ones mapped
 * above: `vdev_t`, `__cdecl`, the dbg_* loggers. */
#include "v9p_api.h"        /* -I dos/inc: the 9P client's prototype list */
#include "vfs.h"            /* -I dos/inc: the entry types and the FAT API */

/* ---- the physical address of a buffer --------------------------------
 * The device reads and writes *guest physical* memory, so every buffer handed
 * to it is named that way.  The driver's own block is the only memory it can be
 * pointed at, and v9p_own_phys() turns a pointer inside it into its physical
 * address (win9x/common/doscompat32.c). */
u32  v9p_own_phys(const void *p);
#define OWN_PHYS(p)                 v9p_own_phys((const void *)(p))

#endif /* V9P32COMPAT_H */
