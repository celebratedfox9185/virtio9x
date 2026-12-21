/*
 * vmap.c - dump what DOS itself thinks about drives, without touching media.
 *
 * Reads the List of Lists (INT 21h AH=52h), walks the DPB chain and the CDS
 * array, and prints what each drive letter is bound to: which DPB, for which
 * device header, with which geometry.  This is the diagnostic for "DOS gives
 * my installable block device a letter, but the letter points at something
 * else" kind of problems: it never performs a media access, so it cannot hang
 * on a floppy change prompt.
 *
 *   VMAP            - dump the chain
 */
#include "v9x.h"
#include "virtio.h"
#include "dosdev.h"

typedef struct {
    u16 ax, bx, cx, dx, si, di, es, flags;
} dregs;

void __cdecl dos_int21(dregs *frame);
void __cdecl dos_getlol(u16 *pseg, u16 *poff);

u16 my_ds;

/* struct dpb (FreeDOS / MS-DOS 4+ layout, see the kernel's hdr/dcb.h) */
#define DPB_UNIT        0x00
#define DPB_SUBUNIT     0x01
#define DPB_SECSIZE     0x02
#define DPB_CLSMASK     0x04
#define DPB_SHFT        0x05
#define DPB_FATSTRT     0x06
#define DPB_FATS        0x08
#define DPB_DIRENTS     0x09
#define DPB_DATA        0x0B
#define DPB_SIZE        0x0D
#define DPB_FATSIZE     0x0F
#define DPB_DIRSTRT     0x11
#define DPB_DEVICE      0x13    /* far pointer */
#define DPB_MDB         0x17
#define DPB_FLAGS       0x18
#define DPB_NEXT        0x19    /* far pointer */

/* struct cds */
#define CDS_FLAGS       0x43
#define CDS_DPB         0x45    /* far pointer */
#define CDS_SIZE        0x58

static rmaddr farptr_at(rmaddr base, u16 off)
{
    return RMK(rm_get16(base, (u16)(off + 2)), rm_get16(base, (u16)off));
}

static void puts_far(rmaddr a, u16 maxlen)
{
    u16 i;

    for (i = 0; i < maxlen; i++) {
        u8 c = rm_getb(a, i);
        if (!c)
            break;
        dbg_putc((char)c);
    }
}

int main(void)
{
    dregs r;
    rmaddr lol, dpb, cds;
    u16 nblkdev, lastdrive, i, d;

    my_ds = seg_ds();
    dbg_setup(0x3F8);

    {
        u16 seg = 0, off = 0;
        dos_getlol(&seg, &off);
        lol = RMK(seg, off);
    }
    /* frame self test: AH=30h must give the DOS version in AX */
    zero_bytes(&r, (u16)sizeof(r));
    r.ax = 0x3000;
    dos_int21(&r);
    dbg_puts("VMAP: frame test AH=30 -> ax=");
    dbg_hex16(r.ax);
    dbg_puts(" flags=");
    dbg_hex16(r.flags);
    dbg_nl();
    nblkdev = rm_getb(lol, 0x20);
    lastdrive = rm_getb(lol, 0x21);
    dbg_puts("VMAP: LoL ");
    dbg_hex16(lol.seg);
    dbg_putc(':');
    dbg_hex16(lol.off);
    dbg_puts(" nblkdev=");
    dbg_dec(nblkdev);
    dbg_puts(" lastdrive=");
    dbg_putc((char)('A' + lastdrive));
    dbg_nl();

    /* --- DPB chain: this is the drive letter order ------------------- */
    dpb = farptr_at(lol, 0x00);
    dbg_puts("VMAP: DPB chain\n");
    for (i = 0; i < 32; i++) {
        rmaddr dev;
        if (RM_IS_NULL(dpb))
            break;
        dev = farptr_at(dpb, DPB_DEVICE);
        dbg_puts("  ");
        dbg_putc((char)('A' + i));
        dbg_puts(": dpbat=");
        dbg_hex16(dpb.seg);
        dbg_putc(':');
        dbg_hex16(dpb.off);
        dbg_puts(" unit=");
        dbg_dec(rm_getb(dpb, DPB_UNIT));
        dbg_puts(" sub=");
        dbg_dec(rm_getb(dpb, DPB_SUBUNIT));
        dbg_puts(" dev=");
        dbg_hex16(dev.seg);
        dbg_putc(':');
        dbg_hex16(dev.off);
        dbg_puts(" sec=");
        dbg_dec(rm_get16(dpb, DPB_SECSIZE));
        dbg_puts(" clsmask=");
        dbg_dec(rm_getb(dpb, DPB_CLSMASK));
        dbg_puts(" nclus=");
        dbg_dec(rm_get16(dpb, DPB_SIZE) - 1);
        dbg_puts(" mdb=");
        dbg_hex8(rm_getb(dpb, DPB_MDB));
        dbg_puts(" flags=");
        dbg_hex8(rm_getb(dpb, DPB_FLAGS));
        dbg_puts(" name=");
        puts_far(dev, 8);
        dbg_nl();
        dpb = farptr_at(dpb, DPB_NEXT);
    }

    /* --- CDS array: what AH=36h (and the FS) actually uses ----------- */
    cds = farptr_at(lol, 0x16);
    dbg_puts("VMAP: CDS array at ");
    dbg_hex16(cds.seg);
    dbg_putc(':');
    dbg_hex16(cds.off);
    dbg_nl();
    for (d = 0; d <= lastdrive && d < 26; d++) {
        rmaddr e = RMK(cds.seg, (u16)(cds.off + d * CDS_SIZE));
        rmaddr dp = farptr_at(e, CDS_DPB);

        dbg_puts("  ");
        dbg_putc((char)('A' + d));
        dbg_puts(": flags=");
        dbg_hex16(rm_get16(e, CDS_FLAGS));
        dbg_puts(" dpb=");
        dbg_hex16(dp.seg);
        dbg_putc(':');
        dbg_hex16(dp.off);
        dbg_puts(" path=");
        puts_far(e, 40);
        if (!RM_IS_NULL(dp)) {
            rmaddr ddev = farptr_at(dp, DPB_DEVICE);
            dbg_puts(" [dpb unit=");
            dbg_dec(rm_getb(dp, DPB_UNIT));
            dbg_puts(" sub=");
            dbg_dec(rm_getb(dp, DPB_SUBUNIT));
            dbg_puts(" dev=");
            dbg_hex16(ddev.seg);
            dbg_putc(':');
            dbg_hex16(ddev.off);
            dbg_puts(" mdb=");
            dbg_hex8(rm_getb(dp, DPB_MDB));
            dbg_puts("]");
        }
        dbg_nl();
    }
    dbg_puts("VMAP: done\n");
    return 0;
}
