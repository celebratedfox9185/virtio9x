/*
 * util.c - debug output, memory helpers, DOS services, timing.
 *
 * Everything here avoids the C library on purpose: the resident drivers link
 * no run-time library at all, so the .SYS image stays small and self
 * contained and starts without any start-up code.
 */
#include <conio.h>
#include "v9x.h"

/* ------------------------------------------------------------------ *
 * debug output
 * ------------------------------------------------------------------ */
u16 dbg_port = 0x3F8;
u8  dbg_level = 1;

static void uart_init(u16 base)
{
    io_outb(base + 1, 0x00);        /* no interrupts                     */
    io_outb(base + 3, 0x80);        /* DLAB on                            */
    io_outb(base + 0, 0x01);        /* divisor 1 = 115200 baud            */
    io_outb(base + 1, 0x00);
    io_outb(base + 3, 0x03);        /* 8 bits, no parity, 1 stop          */
    io_outb(base + 2, 0x07);        /* FIFO on, clear, trigger 1          */
    io_outb(base + 4, 0x03);        /* DTR + RTS                          */
}

void dbg_setup(u16 base)
{
    dbg_port = base;
    if (base)
        uart_init(base);
}

void dbg_putc(char c)
{
    u16 base = dbg_port;
    u16 guard;

    if (!base)
        return;
    if (c == '\n') {
        dbg_putc('\r');
    }
    guard = 0x8000;
    while (!(io_inb(base + 5) & 0x20) && guard--)
        ;
    io_outb(base + 0, (unsigned)c);
}

void dbg_puts(const char *s)
{
    if (!dbg_port)
        return;
    while (*s)
        dbg_putc(*s++);
}

void dbg_str(const char __far *s)
{
    if (!dbg_port)
        return;
    while (*s)
        dbg_putc(*s++);
}

void dbg_hex8(u8 v)
{
    static const char hex[] = "0123456789ABCDEF";
    dbg_putc(hex[(v >> 4) & 15]);
    dbg_putc(hex[v & 15]);
}

void dbg_hex16(u16 v)
{
    dbg_hex8((u8)(v >> 8));
    dbg_hex8((u8)v);
}

void dbg_hex32(u32 v)
{
    dbg_hex16((u16)(v >> 16));
    dbg_hex16((u16)v);
}

/* 32-bit unsigned division by shift and subtract: the C run-time helpers
 * (__U4M/__U4D) are not linked into the resident drivers, so anything that
 * needs real 32-bit arithmetic brings its own. */
u32 u32_div(u32 num, u32 den, u32 *rem)
{
    u32 q = 0;
    u32 r = 0;
    int i;

    if (!den) {
        if (rem)
            *rem = 0;
        return 0;
    }
    for (i = 31; i >= 0; i--) {
        r = (r << 1) | ((num >> i) & 1UL);
        if (r >= den) {
            r -= den;
            q |= (1UL << i);
        }
    }
    if (rem)
        *rem = r;
    return q;
}

void dbg_dec(u32 v)
{
    char buf[12];
    int i = 0;

    if (!dbg_port)
        return;
    if (v == 0) {
        dbg_putc('0');
        return;
    }
    while (v && i < 11) {
        u32 r;
        v = u32_div(v, 10, &r);
        buf[i++] = (char)('0' + (u8)r);
    }
    while (i--)
        dbg_putc(buf[i]);
}

void dbg_nl(void)
{
    dbg_putc('\n');
}

/* ------------------------------------------------------------------ *
 * memory and string helpers (near memory: our own data segment)
 * ------------------------------------------------------------------ */
void zero_bytes(void *p, u16 n)
{
    u8 *d = (u8 *)p;
    while (n--)
        *d++ = 0;
}

void copy_bytes(void *dst, const void *src, u16 n)
{
    u8 *d = (u8 *)dst;
    const u8 *s = (const u8 *)src;
    while (n--)
        *d++ = *s++;
}

u16 str_len(const char *s)
{
    u16 n = 0;
    while (s[n])
        n++;
    return n;
}

u8 cmpi(char c)
{
    if (c >= 'a' && c <= 'z')
        return (u8)(c - 32);
    return (u8)c;
}

int ci_eq(const char *a, const char *b, u16 maxlen)
{
    u16 i;
    for (i = 0; i < maxlen; i++) {
        u8 ca = cmpi(a[i]);
        u8 cb = cmpi(b[i]);
        if (ca != cb)
            return 0;
        if (!ca)
            return 1;
    }
    return 1;
}

/* ------------------------------------------------------------------ *
 * far (linear addressed) memory
 * ------------------------------------------------------------------ */
rmaddr rm_mk(u16 seg, u16 off)
{
    rmaddr a;

    a.seg = seg;
    a.off = off;
    return a;
}

u32 rm_phys(u16 seg, u16 off)
{
    return phys_of(seg, off);
}

/* Advance a segment:offset pointer by a byte count.
 *
 * The linear address is what the caller - and the device, which is handed a
 * physical address and a length - actually means, so the pointer is kept
 * normalised (the offset never grows past 15) and adding bytes can never wrap
 * a 64K boundary.  Callers that instead do `off += bytes` inside one segment
 * have to test for the wrap themselves, and one of them got it wrong (the
 * block driver's disk_io returns -2 rather than reading past the end of the
 * caller's segment); this is the primitive that has no such case. */
void rm_add(rmaddr *a, u32 bytes)
{
    u32 lin = phys_of(a->seg, a->off) + bytes;

    a->seg = (u16)(lin >> 4);
    a->off = (u16)(lin & 0x0F);
}

/* How many bytes of a transfer buffer at seg:off can go into one virtio
 * request?  Limited by (a) the 64K segment wrap, (b) the 1M line (memory
 * above it is not ours to hand to a device while DOS has paging set up),
 * (c) the per-request cap, and rounded down to whole 512 byte sectors.
 * Returns 0 when the buffer cannot be described at all (above 1M), which
 * tells the caller to bounce it. */
u32 xfer_chunk(u16 seg, u16 off, u32 want)
{
    u32 room = 0x10000UL - off;
    u32 phys = phys_of(seg, off);

    if (phys >= 0x100000UL)
        return 0;
    if (room > 0x100000UL - phys)
        room = 0x100000UL - phys;
    if (want > room)
        want = room;
    if (want > XFER_CHUNK_MAX)
        want = XFER_CHUNK_MAX;
    return want & ~511UL;
}

/* The same limits as xfer_chunk, without the rounding to whole 512-byte
 * sectors - for a device whose request is a *byte stream* rather than a disk.
 *
 * This distinction is not cosmetic: virtio-rng's natural request is 32 bytes,
 * xfer_chunk rounds that down to 0, and rng_read() then falls back to one byte
 * per request - 32 device round trips for one read of the entropy pool.  That
 * is where "a read of 32 bytes returned 5" came from (each byte is its own
 * submission, so one request timing out truncates the read), and the test for
 * it was flaky until this existed: `RNGDATA FA8E62871A` / `read 5 of 32`.
 * Sector-aligned callers (vblk, vscsi) keep using xfer_chunk.
 * Returns 0 when the buffer cannot be described at all (above 1M). */
u32 xfer_room(u16 seg, u16 off, u32 want)
{
    u32 room = 0x10000UL - off;
    u32 phys = phys_of(seg, off);

    if (phys >= 0x100000UL)
        return 0;
    if (room > 0x100000UL - phys)
        room = 0x100000UL - phys;
    if (want > room)
        want = room;
    if (want > XFER_CHUNK_MAX)
        want = XFER_CHUNK_MAX;
    return want;
}

void rmcpy(rmaddr dst, rmaddr src, u32 len)
{
    while (len) {
        unsigned n = (len > 0x4000UL) ? 0x4000 : (unsigned)len;
        lin_copy(phys_of(dst.seg, dst.off), phys_of(src.seg, src.off), n);
        dst.off = (u16)(dst.off + n);
        if (dst.off < n) {
            /* wrapped the segment: move the segment on.  Only possible for
             * buffers whose caller does not care about segment identity.
             * Landing exactly on 0 means the bytes consumed ended at the
             * boundary, so the next paragraph is one segment on - `n / 16`
             * (what this said) is short by the old offset and would continue
             * the copy `off` bytes low. */
            if (dst.off)
                return;         /* give up rather than corrupt anything */
            dst.seg = (u16)(dst.seg + 0x1000);
        }
        src.off = (u16)(src.off + n);
        if (src.off < n) {
            if (src.off)
                return;
            src.seg = (u16)(src.seg + 0x1000);
        }
        len -= n;
    }
}

void rmfill(rmaddr dst, u8 val, u32 len)
{
    while (len) {
        unsigned n = (len > 0x4000UL) ? 0x4000 : (unsigned)len;
        lin_fill(phys_of(dst.seg, dst.off), val, n);
        dst.off = (u16)(dst.off + n);
        if (dst.off < n) {
            if (dst.off)
                return;
            dst.seg = (u16)(dst.seg + n / 16);
        }
        len -= n;
    }
}

int rmeq(rmaddr a, rmaddr b, u32 len)
{
    while (len--) {
        if (lin_getb(phys_of(a.seg, a.off)) != lin_getb(phys_of(b.seg, b.off)))
            return 0;
        a.off++;
        b.off++;
        if (!a.off || !b.off)
            return 0;               /* wrapped: treat as different */
    }
    return 1;
}

u8 rm_getb(rmaddr a, u16 off)
{
    return lin_getb(phys_of(a.seg, (u16)(a.off + off)));
}

u16 rm_get16(rmaddr a, u16 off)
{
    return lin_getw(phys_of(a.seg, (u16)(a.off + off)));
}

void rm_put8(rmaddr a, u16 off, u8 v)
{
    lin_putb(phys_of(a.seg, (u16)(a.off + off)), v);
}

void rm_put16(rmaddr a, u16 off, u16 v)
{
    lin_putw(phys_of(a.seg, (u16)(a.off + off)), v);
}

/* ------------------------------------------------------------------ *
 * DOS memory
 * ------------------------------------------------------------------ */
u16 dos_mem_alloc(u16 paras, u16 *out_alloc_seg, u16 *out_alloc_paras)
{
    u16 need = (u16)(paras + 256);      /* + 4K so we can page-align */
    u16 seg = (u16)dos_alloc(need);
    u16 base;

    *out_alloc_seg = 0;
    *out_alloc_paras = 0;
    if (dbg_level >= 2) {
        dbg_puts("    alloc ");
        dbg_dec(need);
        dbg_puts(" paras -> seg ");
        dbg_hex16(seg);
        dbg_nl();
    }
    if (!seg)
        return 0;
    /* find the first paragraph inside the block whose physical address is
     * a multiple of 4096: seg % 256 == 0 */
    base = seg;
    while ((base & 0x00FF) != 0)
        base++;
    if ((u32)(base - seg) + paras > need) {
        dos_free(seg);
        return 0;
    }
    *out_alloc_seg = seg;
    *out_alloc_paras = need;
    return base;
}

void dos_mem_free(u16 seg)
{
    if (seg)
        dos_free(seg);
}

/* ------------------------------------------------------------------ *
 * timing
 * ------------------------------------------------------------------ */
u32 ticks(void)
{
    return *(volatile u32 __far *)0x0040006CL;
}

int ms_expired(u32 start, u32 ms)
{
    u32 now = ticks();
    u32 elapsed = (now - start) & 0x00FFFFFFUL;
    u32 need;

    /* The BIOS tick is 1/18.2 s = 54.9 ms, and the run-time library's 32-bit
     * multiply/divide helpers are not linked in, so the division is done by
     * hand (u32_div) rather than by a 32-bit multiply. */
    need = u32_div(ms, 55, 0) + 1;
    return elapsed >= need;
}

void ms_sleep(u16 ms)
{
    u32 start = ticks();
    while (!ms_expired(start, ms))
        ;
}

void io_delay(void)
{
    delay_io(4);
}
