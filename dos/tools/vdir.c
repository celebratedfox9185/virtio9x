/*
 * vdir.c - list the volumes DOS knows about, through DOS itself.
 *
 * This is the "does the driver really work" test: it asks DOS (not the
 * driver, not the BIOS) which drives exist, how big they are and what is in
 * their root directories, and prints the answers on COM1.  If a virtio disk
 * shows up here with the right contents, then the block device registered by
 * VBLK.SYS is a first class DOS drive.
 *
 *   VDIR            - every drive DOS has, with its root directory
 */
#include "v9x.h"
#include "dosdev.h"
#include "virtio.h"

/* the DOS call frame used by asm16.asm's dos_int21() */
typedef struct {
    u16 ax, bx, cx, dx, si, di, es, flags;
} dregs;

void __cdecl dos_int21(dregs *frame);

u16 my_ds;
static u16 psp;
static u8   dta_buf[64];            /* our own DTA (see list_root) */

static void put_hex16(u16 v) { dbg_hex16(v); }

static void put_size(u32 v)
{
    dbg_dec(v);
    dbg_putc(' ');
}

static void put_name(const char *name)
{
    u16 i, end;

    /* FAT name: 8 characters, 3 characters, both blank padded */
    end = 0;
    for (i = 0; i < 8; i++)
        if (name[i] != ' ')
            end = (u16)(i + 1);
    for (i = 0; i < end; i++)
        dbg_putc(name[i]);
    end = 0;
    for (i = 8; i < 11; i++)
        if (name[i] != ' ')
            end = (u16)(i + 1);
    if (end) {
        dbg_putc('.');
        for (i = 8; i < end; i++)
            dbg_putc(name[i]);
    }
}

static int drive_exists(u8 drv)
{
    dregs r;

    dbg_puts("  ask36 ");
    dbg_putc((char)('A' + drv));
    dbg_nl();
    zero_bytes(&r, (u16)sizeof(r));
    r.ax = 0x3600;                  /* get free space */
    r.dx = (u16)(drv + 1);          /* AH=36h wants 1=A, 2=B, ... 0=current */
    dos_int21(&r);
    dbg_puts("  got36 ");
    dbg_putc((char)('A' + drv));
    dbg_puts(" ax=");
    dbg_hex16(r.ax);
    dbg_nl();
    return r.ax != 0xFFFF;
}

static void list_root(u8 drv)
{
    static char pat[8];
    dregs r;
    u16 found = 0;
    rmaddr dta;
    u16 seen = 0;

    pat[0] = (char)('A' + drv);
    pat[1] = ':';
    pat[2] = '\\';
    pat[3] = '*';
    pat[4] = '.';
    pat[5] = '*';
    pat[6] = 0;

    /* Point DOS's DTA at our own buffer: find-next continues from whatever
     * is in the DTA, so keeping it in our own segment makes both calls
     * unambiguous (and the PSP's default DTA is shared with the batch file
     * that started us). */
    zero_bytes(dta_buf, (u16)sizeof(dta_buf));
    zero_bytes(&r, (u16)sizeof(r));
    r.ax = 0x1A00;
    r.dx = (u16)(u32)dta_buf;
    dos_int21(&r);

    zero_bytes(&r, (u16)sizeof(r));
    r.ax = 0x4E00;                  /* find first */
    r.cx = 0x0010;                  /* normal files + directories */
    r.dx = (u16)(u32)pat;
    dos_int21(&r);
    if (r.flags & 1) {
        dbg_puts("      (empty or unreadable)\n");
        return;
    }
    dta = RMK(my_ds, (u16)(u32)dta_buf);
    for (found = 0; found < 200; ) {
        char name[13];
        u16 i;
        u32 size = (u32)rm_get16(dta, 0x1A) |
                   ((u32)rm_get16(dta, 0x1C) << 16);

        /* the 8.3 name is eleven bytes; the two that follow it in the DTA are
         * the entry's attribute and its next field, and printing them past the
         * end of the name is how this used to show a file as "HELLO.TX.T" */
        for (i = 0; i < 11; i++)
            name[i] = (char)rm_getb(dta, (u16)(0x1E + i));
        name[11] = 0;
        name[12] = 0;
        if (name[0] == (char)0xE5)
            name[0] = 0;                /* a deleted entry */
        if (name[0] && name[0] != '.') {
            dbg_puts("      ");
            put_name(name);
            if (size) {
                dbg_putc(' ');
                dbg_dec(size);
                dbg_putc(' ');
            }
            dbg_puts(" [attr ");
            dbg_hex8(rm_getb(dta, 0x15));
            dbg_puts("]\n");
            found++;
        }
        if (++seen > 250) {
            dbg_puts("      (giving up)\n");
            break;
        }
        zero_bytes(&r, (u16)sizeof(r));
        r.ax = 0x4F00;              /* find next (same DTA as find-first) */
        r.dx = (u16)(u32)dta_buf;
        dos_int21(&r);
        if (r.flags & 1)
            break;
    }
    if (found >= 200)
        dbg_puts("      (stopped after 200 entries)\n");
    if (!found)
        dbg_puts("      (no files)\n");
}

int main(void)
{
    u8 drv;
    dregs r;
    int n = 0;
    int only = -1;                      /* optional "VDIR E" -> only drive E */
    rmaddr cmd;

    dbg_setup(0x3F8);
    dbg_level = 1;
    my_ds = seg_ds();
    psp = (u16)dos_getpsp();
    cmd = RMK(psp, 0x80);
    {
        u16 i;
        u16 len = (u16)rm_getb(cmd, 0);

        for (i = 1; i <= len; i++) {
            u8 c = rm_getb(cmd, i);

            if (c == ' ' || c == 9)
                continue;
            if (c >= 'a' && c <= 'z')
                c = (u8)(c - 32);
            if (c >= 'A' && c <= 'Z') {
                only = c - 'A';
                break;
            }
        }
    }

    dbg_puts("\nVDIR: drives DOS reports (via INT 21h)\n");
    if (only >= 0) {
        dbg_puts("VDIR: only drive ");
        dbg_putc((char)('A' + only));
        dbg_nl();
    }
    for (drv = 0; drv < 26; drv++) {
        u32 total, free, per_cluster, secsize;

        if (only >= 0 && drv != (u8)only)
            continue;
        if (!drive_exists(drv))
            continue;
        zero_bytes(&r, (u16)sizeof(r));
        r.ax = 0x3600;
        r.dx = (u16)(drv + 1);      /* 1 = A: */
        dos_int21(&r);
        per_cluster = r.ax;
        secsize = r.cx;
        free = (u32)r.bx;
        total = (u32)r.dx;
        if (total == 0xFFFFUL)
            total = 0xFFFFFFFFUL;
        dbg_putc((char)('A' + drv));
        dbg_puts(": cluster ");
        dbg_dec(per_cluster);
        dbg_puts(" bytes/sector ");
        dbg_dec(secsize);
        dbg_puts(" total ");
        if (total == 0xFFFFFFFFUL)
            dbg_puts("?");
        else
            dbg_dec(total);
        dbg_puts(" free ");
        dbg_dec(free);
        dbg_puts(" clusters\n");
        list_root(drv);
        n++;
    }
    dbg_puts("VDIR: ");
    dbg_dec(n);
    dbg_puts(" drive(s)\n");
    return 0;
}
