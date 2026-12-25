/*
 * cdtest.c (CDTEST.EXE) - the MSCDEX side of the CD-ROM test.
 *
 * MSCDEX.EXE is not on a FreeDOS boot floppy, so this program plays the part
 * it plays, in the order it plays it, using only the interfaces Microsoft's
 * "MS-DOS CD-ROM Extensions, Hardware Dependent Device Driver Specification"
 * defines:
 *
 *   1. open the driver's device name, IOCTL-read (INT 21h AX=4402h) the
 *      control block function 0 - "return address of device header" - and take
 *      the strategy and interrupt entry points out of the header it names;
 *   2. call those entry points directly with a request header, which is what
 *      MSCDEX does for everything after the first IOCTL;
 *   3. the IOCTL input group: device status (6), sector size (7), volume size
 *      (8), media changed (9);
 *   4. READ LONG (command 128) with High Sierra addressing and cooked mode;
 *   5. read the ISO-9660 Primary Volume Descriptor off the disc through (4)
 *      and print what it says - and cross-check the volume size the driver
 *      reports against the one the file system claims, which is the number a
 *      wrong block length would get wrong.
 *
 * A CD's sectors are 2048 bytes, and that is the point of the test: a driver
 * that answered READ LONG with 512 byte sectors would return the first quarter
 * of the volume descriptor, and nothing in it would say "CD001".
 */
#include "v9x.h"
#include "dosdev.h"

typedef struct {
    u16 ax, bx, cx, dx, si, di, es, flags;
} dregs;

void __cdecl dos_int21(dregs *frame);

/* asm16.asm: our own data segment (the request header and the control block
 * live there, and the driver reads them through the far pointer we hand it) */
extern u16 __cdecl seg_ds(void);

/* dos/tools/drvcall.asm */
extern void __cdecl call_far_esbx(u16 off, u16 seg, u16 es, u16 bx);

/* the driver's entry points, all offsets inside the driver's segment */
static u16 my_ds;
static u16 hdr_seg, strat_off, intr_off;
static u8  req[0x20];               /* a device request header */
static u8  cbuf[8];                 /* a control block (IOCTL in) */
static u16 xseg;                    /* the transfer buffer, from DOS */
static char dev_name[9] = "VCDROM1 ";

/* ---- request header helpers ------------------------------------------- */
static void req_init(u8 cmd, u8 unit)
{
    u16 i;

    for (i = 0; i < sizeof(req); i++)
        req[i] = 0;
    req[RH_LEN] = 0x1A;
    req[RH_UNIT] = unit;
    req[RH_CMD] = cmd;
}

static void req_setptr(u16 off, u16 seg, u16 o)
{
    req[off] = (u8)o;
    req[off + 1] = (u8)(o >> 8);
    req[off + 2] = (u8)seg;
    req[off + 3] = (u8)(seg >> 8);
}

static u16 req_status(void)
{
    return (u16)(req[RH_STATUS] | (req[RH_STATUS + 1] << 8));
}

/* MSCDEX's call: the strategy entry, then the interrupt entry, both with
 * ES:BX pointing at the request header */
static void drv_call(void)
{
    req[RH_STATUS] = 0;
    req[RH_STATUS + 1] = 0;
    dbg_puts("  strategy...");
    call_far_esbx(strat_off, hdr_seg, my_ds, (u16)(u32)req);
    dbg_puts(" ok, interrupt...");
    call_far_esbx(intr_off, hdr_seg, my_ds, (u16)(u32)req);
    dbg_puts(" ok\n");
}

/* ---- 1. find the driver ----------------------------------------------- */
static int find_driver(void)
{
    dregs r;
    u16 handle;
    u32 hdr_phys;

    r.ax = 0x3D00;                  /* DOS open, read only */
    r.dx = (u16)(u32)dev_name;
    r.flags = 0;
    dos_int21(&r);
    if (r.flags & 1)
        return -1;
    handle = r.ax;

    cbuf[0] = 0;                    /* control block function 0 */
    r.ax = 0x4402;                  /* IOCTL read: 5 bytes, the header address */
    r.bx = handle;
    r.cx = 5;
    r.dx = (u16)(u32)cbuf;
    r.flags = 0;
    dos_int21(&r);
    {
        int fail = (r.flags & 1) ? 1 : 0;

        r.ax = 0x3E00;
        r.bx = handle;
        dos_int21(&r);
        if (fail || cbuf[0] != 0)
            return -1;
    }
    hdr_seg = (u16)(cbuf[3] | (cbuf[4] << 8));
    hdr_phys = ((u32)hdr_seg << 4) | (u32)(cbuf[1] | (cbuf[2] << 8));
    if (!hdr_seg)
        return -1;
    strat_off = lin_getw(hdr_phys + 6);
    intr_off = lin_getw(hdr_phys + 8);
    dbg_puts("CDTEST: device header ");
    dbg_hex16(hdr_seg);
    dbg_puts(":0 strategy ");
    dbg_hex16(strat_off);
    dbg_puts(" interrupt ");
    dbg_hex16(intr_off);
    dbg_nl();
    return 0;
}

/* ---- 3. the IOCTL group ----------------------------------------------- */
static int ioctl_in(u8 fn, u16 count)
{
    req_init(CMD_IOCTLIN, 0);
    cbuf[0] = fn;
    /* the input fields of a control block (a read mode, an audio channel, a
     * track number) are zero unless the function takes one */
    cbuf[1] = 0;
    cbuf[2] = 0;
    cbuf[3] = 0;
    cbuf[4] = 0;
    cbuf[5] = 0;
    req_setptr(RH_XFER, my_ds, (u16)(u32)cbuf);
    req[RH_COUNT] = (u8)count;
    req[RH_COUNT + 1] = (u8)(count >> 8);
    drv_call();
    if (req_status() & ST_ERROR) {
        dbg_puts("CDTEST: ioctl ");
        dbg_dec(fn);
        dbg_puts(" failed, status ");
        dbg_hex16(req_status());
        dbg_nl();
        return -1;
    }
    return 0;
}

/* ---- 4. READ LONG ------------------------------------------------------ */
static int read_long(u32 lba, u16 count, u8 mode)
{
    req_init(0x80, 0);
    req[0x0D] = mode;               /* addressing mode: 0 HSG, 1 Red Book */
    req_setptr(RH_XFER, xseg, 0);   /* the transfer buffer, at its start */
    req[RH_COUNT] = (u8)count;
    req[RH_COUNT + 1] = (u8)(count >> 8);
    req[0x14] = (u8)lba;
    req[0x15] = (u8)(lba >> 8);
    req[0x16] = (u8)(lba >> 16);
    req[0x17] = (u8)(lba >> 24);
    req[0x18] = 0;                  /* data read mode: cooked */
    drv_call();
    if (req_status() & ST_ERROR)
        return -1;
    return 0;
}

/* does the command line contain `want'?  (one word, upper or lower case) */
static int cmdline_has(const char *want)
{
    u32 psp = (u32)dos_getpsp() << 4;
    u16 n = (u16)lin_getb(psp + 0x80);
    u16 i = 1;

    while (i <= n) {
        u16 j = 0;
        u16 start;

        while (i <= n && lin_getb(psp + 0x80 + i) == ' ')
            i++;
        start = i;
        while (i <= n && lin_getb(psp + 0x80 + i) != ' ')
            i++;
        for (j = 0; want[j]; j++) {
            if (start + j >= i)
                break;
            if (cmpi((char)lin_getb(psp + 0x80 + start + j)) != cmpi(want[j]))
                break;
        }
        if (!want[j])
            return 1;
    }
    return 0;
}

int main(void);
int main(void)
{
    u32 xphys;
    u32 volsize = 0, pvd_volsize = 0, pvd_lblk = 0;
    u16 secsize = 0;
    u8  status_ok = 0, mediach = 0xFF, pvd_ok = 0, term_ok = 0;
    u16 i;

    my_ds = seg_ds();
    dbg_setup(0x3F8);
    dbg_puts("CDTEST: a CD-ROM driver, the way MSCDEX drives one\n");

    /* an optional command line argument renames the device to look for */
    if (cmdline_has("NAME")) {
        u32 psp = (u32)dos_getpsp() << 4;
        u16 n = (u16)lin_getb(psp + 0x80);
        u16 p, k;

        for (p = 1; p < n; p++) {
            if (cmpi((char)lin_getb(psp + 0x80 + p)) != 'N')
                continue;
            if (p + 4 < n &&
                cmpi((char)lin_getb(psp + 0x80 + p + 1)) == 'A' &&
                cmpi((char)lin_getb(psp + 0x80 + p + 2)) == 'M' &&
                cmpi((char)lin_getb(psp + 0x80 + p + 3)) == 'E' &&
                lin_getb(psp + 0x80 + p + 4) == '=') {
                p += 5;
                for (k = 0; k < 8 && p + k < n; k++) {
                    u8 c = lin_getb(psp + 0x80 + p + k);

                    if (c == ' ')
                        break;
                    dev_name[k] = (char)cmpi((char)c);
                }
                for (; k < 8; k++)
                    dev_name[k] = ' ';
            }
            break;
        }
    }

    if (find_driver() < 0) {
        dbg_puts("CDTEST: no CD-ROM driver found\n");
        dbg_puts("CDRESULT found=0\n");
        dos_exit(1);
        return 1;
    }

    /* the transfer buffer: DOS memory at offset 0, so a 2048 byte sector is
     * one contiguous run the device can be handed in one address (a buffer
     * straddling the end of a segment would have to be split, and this test
     * is about the driver, not about that) */
    xseg = dos_alloc(2048 / 16);
    if (!xseg) {
        dbg_puts("CDTEST: no memory for the transfer buffer\n");
        dbg_puts("CDRESULT found=1 buf=0\n");
        dos_exit(1);
        return 1;
    }
    xphys = (u32)xseg << 4;
    dbg_puts("CDTEST: transfer buffer ");
    dbg_hex16(xseg);
    dbg_puts(":0000\n");

    /* ---- IOCTL 6: device status ---- */
    if (ioctl_in(6, 5) == 0) {
        status_ok = 1;
        dbg_puts("CDTEST: ioctl 6 status ");
        dbg_hex32((u32)cbuf[1] | ((u32)cbuf[2] << 8) |
                  ((u32)cbuf[3] << 16) | ((u32)cbuf[4] << 24));
        dbg_nl();
    }

    /* ---- IOCTL 7: sector size, cooked ---- */
    if (ioctl_in(7, 4) == 0) {
        secsize = (u16)((u16)cbuf[2] | ((u16)cbuf[3] << 8));
        dbg_puts("CDTEST: ioctl 7 sector size ");
        dbg_dec(secsize);
        dbg_nl();
    }

    /* ---- IOCTL 9: media changed ---- */
    if (ioctl_in(9, 2) == 0) {
        mediach = cbuf[1];
        dbg_puts("CDTEST: ioctl 9 media changed ");
        dbg_dec(mediach);
        dbg_nl();
    }

    /* ---- IOCTL 8: volume size (in 2048 byte sectors) ---- */
    if (ioctl_in(8, 5) == 0) {
        volsize = (u32)cbuf[1] | ((u32)cbuf[2] << 8) |
                  ((u32)cbuf[3] << 16) | ((u32)cbuf[4] << 24);
        dbg_puts("CDTEST: ioctl 8 volume size ");
        dbg_dec(volsize);
        dbg_puts(" sectors of 2048\n");
    }

    /* ---- the disc itself: the Primary Volume Descriptor is at sector 16 */
    if (read_long(16, 1, 0) == 0) {
        u8 c0 = lin_getb(xphys + 0);
        u8 c1 = lin_getb(xphys + 1);
        char id[33];

        dbg_puts("CDTEST: sector 16 type ");
        dbg_dec(c0);
        dbg_puts(" magic ");
        for (i = 1; i <= 5; i++)
            dbg_putc((char)lin_getb(xphys + i));
        dbg_nl();
        if (c0 == 1 && c1 == 'C') {
            /* the volume identifier is a blank padded 32 byte field, so
             * print it without the padding */
            for (i = 0; i < 32; i++) {
                u8 c = lin_getb(xphys + 40 + i);

                id[i] = (c >= 32 && c < 127) ? (char)c : ' ';
            }
            id[32] = 0;
            for (i = 32; i > 0; i--) {
                if (id[i - 1] != ' ')
                    break;
                id[i - 1] = 0;
            }
            pvd_lblk = (u32)lin_getb(xphys + 128) |
                       ((u32)lin_getb(xphys + 129) << 8);
            pvd_volsize = (u32)lin_getb(xphys + 80) |
                          ((u32)lin_getb(xphys + 81) << 8) |
                          ((u32)lin_getb(xphys + 82) << 16) |
                          ((u32)lin_getb(xphys + 83) << 24);
            dbg_puts("CDTEST: volume id \"");
            dbg_puts(id);
            dbg_puts("\" space ");
            dbg_dec(pvd_volsize);
            dbg_puts(" blocks of ");
            dbg_dec(pvd_lblk);
            dbg_nl();
            pvd_ok = 1;
        }
    } else {
        dbg_puts("CDTEST: READ LONG of sector 16 failed\n");
    }

    /* ---- and the terminator at sector 17 ---- */
    if (read_long(17, 1, 0) == 0) {
        if (lin_getb(xphys + 0) == 0xFF && lin_getb(xphys + 1) == 'C')
            term_ok = 1;
    }

    /* ---- the cross-check that matters: the driver's volume size is the
     *      file system's, which a wrong block length would not be ---- */
    dbg_puts("CDRESULT found=1 header=1 status=");
    dbg_dec(status_ok);
    dbg_puts(" secsize=");
    dbg_dec(secsize);
    dbg_puts(" volsize=");
    dbg_dec(volsize);
    dbg_puts(" pvd=");
    dbg_dec(pvd_ok);
    dbg_puts(" pvdblocks=");
    dbg_dec(pvd_volsize);
    dbg_puts(" lblk=");
    dbg_dec(pvd_lblk);
    dbg_puts(" term=");
    dbg_dec(term_ok);
    dbg_puts(" mediach=");
    dbg_dec(mediach);
    dbg_puts(" match=");
    dbg_dec((volsize && volsize == pvd_volsize) ? 1 : 0);
    dbg_nl();
    dbg_puts("CDTEST: done\n");
    dos_exit(0);
    return 0;
}
