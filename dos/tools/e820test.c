/*
 * e820test.c (E820TEST.EXE) - what does this machine's firmware say about its
 * memory?
 *
 * A DOS display driver has to find a contiguous, page aligned buffer above
 * 1 MB for the framebuffer, and the only API that answers "where is there RAM"
 * is INT 15h AX=E820h (with the older E801h as the fallback).  The call is
 * fiddly enough - a continuation value, a 24-byte entry, two 32-bit registers
 * that the 32-bit BIOS side reads in full - that having a small tool for it is
 * worth the file: when the display driver reports "no room above 1 MB", this
 * is what says whether that is the machine's answer or the driver's.
 *
 * The three methods, in the order a driver should try them:
 *
 *   E820 (24-byte entry)  the modern map: base, length, type per entry
 *   E820 (20-byte entry)  the same call as an older BIOS or a memory manager
 *                         expects it (a 20-byte entry is what DOS-era code
 *                         advertised)
 *   E801                  AX = KB between 1 and 16 MB, BX = KB above 16 MB
 *
 * and the codes the asm layer returns are the interesting part:
 *
 *   0 = an entry was produced, 1 = the firmware set carry (end of list, or the
 *   call is not there), 2 = it answered, but not with 'SMAP' (i.e. it is not
 *   an E820 BIOS at all).
 */
#include "v9x.h"

u16 my_ds;
static u8 buf[24];

extern u16 __cdecl e820_next_n(u32 *cont, u8 *buf, u16 buflen);
extern u16 __cdecl e820_next(u32 *cont, u8 *buf);
extern u16 __cdecl e801(u32 *kb_1_16, u32 *kb_above_16);
extern u16 __cdecl seg_ds(void);

static u32 rd32(const u8 *p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

/* one walk of the map, with the entry length the caller asks for.  Returns the
 * biggest usable block above 1 MB (base and length through the pointers). */
static u16 walk(u16 len, u32 *best_base, u32 *best_len)
{
    u32 cont = 0;
    u16 n = 0;
    u16 code;

    *best_base = 0;
    *best_len = 0;
    for (;;) {
        u32 base, l, type;

        if (n > 64) {
            dbg_puts("E820TEST: the list does not end (64 entries)\n");
            break;
        }
        code = (len == 24) ? e820_next(&cont, buf)
                           : e820_next_n(&cont, buf, len);
        if (code) {
            dbg_puts("E820TEST: ");
            dbg_dec((u32)len);
            dbg_puts(" byte entry: call " );
            dbg_dec((u32)code);
            dbg_puts(n ? " after " : " on the first entry");
            if (n)
                dbg_dec((u32)n);
            dbg_nl();
            break;
        }
        base = rd32(buf + 0);
        l = rd32(buf + 8);
        type = rd32(buf + 16);
        n++;
        dbg_puts("E820TEST: ");
        dbg_hex32(base);
        dbg_puts(" + ");
        dbg_hex32(l);
        dbg_puts(" type ");
        dbg_dec(type);
        dbg_nl();
        if (type == 1 && base >= 0x100000UL && l > *best_len) {
            *best_base = base;
            *best_len = l;
        }
        if (!cont)
            break;
    }
    return n;
}

int main(void)
{
    u32 best = 0, best_len = 0, kb1 = 0, kb2 = 0;
    u16 n = 0, method = 0;

    my_ds = seg_ds();
    dbg_setup(0x3F8);
    dbg_puts("\nE820TEST: the firmware's memory map\n");

    dbg_puts("E820TEST: --- E820, 24 byte entries\n");
    n = walk(24, &best, &best_len);
    if (n)
        method = 1;

    if (!n) {
        dbg_puts("E820TEST: --- E820, 20 byte entries\n");
        n = walk(20, &best, &best_len);
        if (n)
            method = 2;
    }

    if (!n) {
        dbg_puts("E820TEST: --- E801\n");
        if (e801(&kb1, &kb2) == 0) {
            dbg_puts("E820TEST: 1-16 MB ");
            dbg_dec(kb1);
            dbg_puts(" KB, above 16 MB ");
            dbg_dec(kb2);
            dbg_puts(" KB\n");
            method = 3;
            /* the 1-16 MB block starts at 1 MB: its top is 1 MB + kb1 */
            if (kb1 >= 1024) {
                best = 0x100000UL;
                best_len = kb1 * 1024UL;
            }
        } else {
            dbg_puts("E820TEST: E801 is not there either\n");
        }
    }

    dbg_puts("E820RESULT method=");
    dbg_dec((u32)method);
    dbg_puts(" entries=");
    dbg_dec((u32)n);
    dbg_puts(" best=");
    dbg_hex32(best);
    dbg_putc('+');
    dbg_hex32(best_len);
    dbg_puts(" top=");
    dbg_hex32(best ? (best + best_len) : 0);
    dbg_nl();
    dbg_puts("E820TEST: done\n");
    return 0;
}
