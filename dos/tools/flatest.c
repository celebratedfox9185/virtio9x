/*
 * flatest.c - can a 16-bit real-mode program reach memory above 1 MB, and
 * what is a segment base worth after the switch?
 *
 * This is the measurement behind dos/common/flat16.asm, and the reason the
 * virtio 1.0 transport is possible from DOS at all: a modern (1.0) virtio
 * device has no I/O BAR, so its configuration windows sit in a memory BAR far
 * above 1 MB (0xFE000000 on the QEMU rig), which real mode cannot reach with
 * a 16-bit offset.  The answer is the classic "unreal mode" window, and what
 * has to be established on the machine rather than assumed is:
 *
 *   - that the window works at all, i.e. that the descriptor's 4 GB limit
 *     survives the return to real mode (a V86 task - DOS under EMM386 - cannot
 *     do the switch, and flat_init() says so instead of taking the machine
 *     down);
 *   - what a segment base is worth in real mode afterwards, which is either
 *     the flat descriptor's base (0) or the real-mode value of the selector
 *     (0x10 << 4).  flat_init() decides between the two by reading a dword of
 *     its own code through the window; the number here is the one it picked.
 *
 * Two things are worth knowing about the tests below:
 *
 *   - the *window* is the only way to touch memory above 1 MB in this build.
 *     The project's lin_get... / lin_put... helpers work out a segment as
 *     high*4096 | low>>4 in a 16-bit register, so their segment arithmetic
 *     truncates above 1 MB - they were written for DOS buffers, which never
 *     live there.  So the pattern is written and read back through the
 *     window, and the cross-check against memory the BIOS wrote is what pins
 *     the addressing down: the BIOS data area at 0x00000413 holds the memory
 *     size in KB, and the same word read through the window at 0x413 has to
 *     come back with the same value.  If the window's addresses were shifted
 *     by a non-zero segment base, that read would not match.
 */
#include "v9x.h"
#include "dosdev.h"
#include "virtio.h"             /* seg_ds()/seg_cs() and the linear helpers */

u16 my_ds;

extern int  __cdecl flat_init(void);
extern u32  __cdecl flat_base_get(void);
extern u8   __cdecl mm_rd8(u32 phys);
extern u16  __cdecl mm_rd16(u32 phys);
extern u32  __cdecl mm_rd32(u32 phys);
extern void __cdecl mm_wr8(u32 phys, u16 val);
extern void __cdecl mm_wr16(u32 phys, u16 val);
extern void __cdecl mm_wr32(u32 phys, u32 val);
extern void __cdecl flat_fill(u32 dst, u16 val, u32 len);
extern void __cdecl flat_copy(u32 dst, u32 src, u32 len);

/* one place above 1 MB and one far above it: write, read back, compare */
static int pattern(u32 at, u32 value)
{
    mm_wr32(at, value);
    if (mm_rd32(at) != value) {
        dbg_puts("FLATEST: pattern at ");
        dbg_hex32(at);
        dbg_puts(" failed\n");
        return 0;
    }
    return 1;
}

int main(void)
{
    int rc, ok = 1;
    u16 bda_real, bda_win;

    my_ds = seg_ds();
    dbg_setup(0x3F8);

    dbg_puts("\nFLATEST: 16-bit real mode above 1 MB\n");
    rc = flat_init();
    dbg_puts("FLATEST: flat_init=");
    dbg_dec((u32)rc);
    dbg_puts(" base=");
    dbg_hex32(flat_base_get());
    dbg_nl();

    if (rc) {
        dbg_puts("FLATEST: no window here (a V86 task / EMM386?)\n");
        dbg_puts("FLATRESULT ok=0 phys=0 rw=0\n");
        dos_exit(1);
        return 1;
    }

    /* 1. the same word the BIOS put in the data area, read twice: once with
     *    the ordinary real-mode path (below 1 MB, where lin_get* is exact)
     *    and once through the window.  Equal means the window's addresses are
     *    the physical ones, which is what a device BAR needs. */
    bda_real = rm_get16(RMK(0x0040, 0x0000), 0x0013);
    bda_win = mm_rd16(0x00000413UL);
    dbg_puts("FLATEST: bda mem size kb real=");
    dbg_dec((u32)bda_real);
    dbg_puts(" window=");
    dbg_dec((u32)bda_win);
    dbg_nl();
    if (bda_real != bda_win)
        ok = 0;

    /* 2. read and write above 1 MB: 1 MB, just under 2 MB, 4 MB and 16 MB.
     *    (The harness boots with 32 MB, so all of them are RAM.) */
    if (!pattern(0x00100000UL, 0xDEADBEEFUL))
        ok = 0;
    if (!pattern(0x001FFFFCUL, 0x0BADF00DUL))
        ok = 0;
    if (!pattern(0x00400000UL, 0x12345678UL))
        ok = 0;
    if (!pattern(0x00FFFFF8UL, 0x5A5AA5A5UL))
        ok = 0;

    /* 3. the widths a device register block is read at, plus an unaligned
     *    one inside a dword we just planted */
    mm_wr8(0x00100005UL, 0x5A);
    mm_wr16(0x00100010UL, 0xBEEF);
    dbg_puts("FLATEST: widths b8=");
    dbg_hex8(mm_rd8(0x00100005UL));
    dbg_puts(" w16=");
    dbg_hex16(mm_rd16(0x00100010UL));
    dbg_puts(" mid-dword=");
    dbg_hex8(mm_rd8(0x001FFFFDUL));
    dbg_nl();
    if (mm_rd8(0x00100005UL) != 0x5A || mm_rd16(0x00100010UL) != 0xBEEF ||
        mm_rd8(0x001FFFFDUL) != 0xF0)
        ok = 0;

    /* 4. the bulk moves - flat_fill and flat_copy - which is how the display
     *    driver (dos/gpu/vgpu_tsr.c) carries a framebuffer between the banked
     *    window in conventional memory and the shadow above 1 MB.  One 256 KB
     *    block filled, copied to another place above 1 MB, then copied down
     *    into a conventional-memory buffer and back: the first and last dword
     *    of each copy is checked, because an off-by-one in a `rep stosd` or
     *    `rep movsd` count shows up at the tail and nowhere else. */
    {
        static u8 low[256];
        u32 bad = 0;

        flat_fill(0x00400000UL, 0xA5, 0x00040000UL);
        flat_copy(0x00800000UL, 0x00400000UL, 0x00040000UL);
        if (mm_rd32(0x00400000UL) != 0xA5A5A5A5UL || mm_rd32(0x0043FFFCUL) != 0xA5A5A5A5UL)
            bad++;
        if (mm_rd32(0x00800000UL) != 0xA5A5A5A5UL || mm_rd32(0x0083FFFCUL) != 0xA5A5A5A5UL)
            bad++;
        /* an odd length and an odd start: bytes, not dwords */
        flat_fill(0x00400001UL, 0x33, 3);
        if (mm_rd8(0x00400001UL) != 0x33 || mm_rd8(0x00400003UL) != 0x33 ||
            mm_rd8(0x00400004UL) != 0xA5)
            bad++;
        /* conventional memory <-> above 1 MB, both directions */
        {
            /* the near buffer's linear address is segment*16 + its offset */
            u32 src = ((u32)my_ds << 4) + (u32)(u16)(u32)low;
            u16 k;

            for (k = 0; k < (u16)sizeof(low); k++)
                low[k] = 0x5A;
            flat_copy(0x00800000UL, src, sizeof(low));      /* low -> high */
            if (mm_rd32(0x00800000UL) != 0x5A5A5A5AUL)
                bad++;
            flat_fill(0x00800000UL, 0x77, sizeof(low));
            flat_copy(src, 0x00800000UL, sizeof(low));      /* high -> low */
            if (low[0] != 0x77 || low[sizeof(low) - 1] != 0x77)
                bad++;
        }
        dbg_puts("FLATEST: bulk fill/copy mismatches=");
        dbg_dec(bad);
        dbg_nl();
        if (bad)
            ok = 0;
    }

    dbg_puts("FLATRESULT ok=");
    dbg_dec((u32)ok);
    dbg_puts(" phys=");
    dbg_dec((u32)(bda_real == bda_win));
    dbg_puts(" rw=1\n");
    if (ok) {
        dbg_puts("FLATEST: done\n");
        dos_exit(0);
        return 0;
    }
    dos_exit(1);
    return 1;
}
