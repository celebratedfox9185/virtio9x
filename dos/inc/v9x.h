/*
 * v9x.h - base definitions for the virtio drivers for DOS (16-bit real mode)
 *
 * Targets: FreeDOS, MS-DOS 3.x - 7.x, and anything else that runs 16-bit
 * real-mode code on a PCI machine.
 *
 * Memory model: small (-ms).  Code and data live in ONE segment, which is
 * exactly what a DOS device driver (.SYS) needs because DOS loads a driver
 * into a single segment.  Caller buffers, virtqueues and ring memory are
 * therefore always addressed through the *linear* address model (a buffer is
 * described by seg*16+off and every access goes through asm16.asm), so
 * nothing depends on how the compiler treats pointers and no access can
 * silently go wrong when a buffer straddles a 64K segment boundary.
 *
 * No C run-time library is linked into the drivers.
 */
#ifndef V9X_H
#define V9X_H

typedef unsigned char   u8;
typedef unsigned short  u16;
typedef unsigned long   u32;      /* Watcom 16-bit: long is 32 bits */
typedef signed char     s8;
typedef signed short    s16;
typedef signed long     s32;

/* ------------------------------------------------------------------ *
 * segment:offset address (a real-mode pointer)
 * ------------------------------------------------------------------ */
typedef struct {
    u16 off;
    u16 seg;
} rmaddr;

#define RMK(se, of)     rm_mk((u16)(se), (u16)(of))
#define RM_IS_NULL(a)   ((a).seg == 0 && (a).off == 0)

/* ------------------------------------------------------------------ *
 * limits
 * ------------------------------------------------------------------ */
#define MAX_QUEUE_SIZE      1024     /* refuse to drive a queue larger */
#define MAX_UNITS           8        /* block devices per driver */
#define MAX_VDEVS           8        /* virtio PCI functions we drive */
#define XFER_CHUNK_MAX      0x8000u  /* bytes per virtio request (32K) */
#define IO_TIMEOUT_MS       30000ul  /* per request, in ms */
#define PATH_MAXLEN         128

/* ------------------------------------------------------------------ *
 * linear memory access (implemented in asm16.asm)
 * ------------------------------------------------------------------ */
u32 __cdecl   phys_of(u16 seg, u16 off);
u8 __cdecl    lin_getb(u32 lin);
u16 __cdecl   lin_getw(u32 lin);
u32 __cdecl   lin_getl(u32 lin);
void __cdecl  lin_putb(u32 lin, u16 val);
void __cdecl  lin_putw(u32 lin, u16 val);
void __cdecl  lin_putl(u32 lin, u32 val);
void __cdecl  lin_copy(u32 dst, u32 src, u16 len);
void __cdecl  lin_fill(u32 dst, u16 val, u16 len);

/* port I/O (asm16.asm; Watcom's own 32-bit port helpers only exist for the
 * 32-bit compilers) */
u8  __cdecl io_inb(u16 port);
void __cdecl io_outb(u16 port, u16 val);
u16 __cdecl io_inw(u16 port);
void __cdecl io_outw(u16 port, u16 val);
u32 __cdecl io_ind(u16 port);
void __cdecl io_outd(u16 port, u32 val);

/* DOS services */
u16 __cdecl dos_alloc(u16 paras);
u16 __cdecl dos_free(u16 seg);
void __cdecl dos_setvect(u16 vec, u16 seg, u16 off);
void __cdecl dos_getvect(u16 vec, u16 *pseg, u16 *poff);
u16 __cdecl dos_getpsp(void);
void __cdecl dos_exit(u16 code);
u16 __cdecl dos_version(void);
u16      dos_mem_alloc(u16 paras, u16 *out_alloc_seg, u16 *out_alloc_paras);
void     dos_mem_free(u16 seg);

/* BIOS disk services: the return value carries the BIOS status in the high
 * byte and the carry flag in bit 0 (see I13_OK/I13_STATUS) */
u16 __cdecl i13_reset(u16 dl);
u16 __cdecl i13_params(u16 dl, u16 *pcx, u16 *pdx);
u16 __cdecl i13_chs(u16 op, u16 drive, u16 cylinder, u16 head, u16 sector,
                    u16 count, u16 bufseg, u16 bufoff);
u16 __cdecl i13_ext(u16 op, u16 dl, u16 dapoff);
#define I13_OK(r)     (((r) & 1) == 0)
#define I13_STATUS(r) ((u8)((r) >> 8))

void io_delay(void);
void __cdecl delay_io(u16 loops);

/* ------------------------------------------------------------------ *
 * debug output (COM1 by default, settable at load time)
 * ------------------------------------------------------------------ */
extern u16 dbg_port;      /* 0 disables output */
extern u8  dbg_level;     /* 0 quiet, 1 normal, 2 verbose */
void dbg_setup(u16 base);
void dbg_putc(char c);
void dbg_puts(const char *s);
void dbg_str(const char __far *s);
void dbg_hex8(u8 v);
void dbg_hex16(u16 v);
void dbg_hex32(u32 v);
void dbg_dec(u32 v);
void dbg_nl(void);

/* ------------------------------------------------------------------ *
 * helpers (no C library)
 * ------------------------------------------------------------------ */
void  zero_bytes(void *p, u16 n);
void  copy_bytes(void *dst, const void *src, u16 n);
u16   str_len(const char *s);
u8    cmpi(char c);
int   ci_eq(const char *a, const char *b, u16 maxlen);
u32   u32_div(u32 num, u32 den, u32 *rem);
u32   ticks(void);
int   ms_expired(u32 start, u32 ms);
void  ms_sleep(u16 ms);

/* far memory, described by segment:offset */
rmaddr rm_mk(u16 seg, u16 off);
u32   rm_phys(u16 seg, u16 off);
void  rm_add(rmaddr *a, u32 bytes);
u32   xfer_chunk(u16 seg, u16 off, u32 want);
u32   xfer_room(u16 seg, u16 off, u32 want);   /* like xfer_chunk, byte-granular */
void  rmcpy(rmaddr dst, rmaddr src, u32 len);
void  rmfill(rmaddr dst, u8 val, u32 len);
int   rmeq(rmaddr a, rmaddr b, u32 len);
u8    rm_getb(rmaddr a, u16 off);
u16   rm_get16(rmaddr a, u16 off);
void  rm_put8(rmaddr a, u16 off, u8 v);
void  rm_put16(rmaddr a, u16 off, u16 v);

#endif /* V9X_H */
