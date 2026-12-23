/*
 * i13read.c - read sectors through INT 13h and report what answered.
 *
 * This is the acceptance test for the INT 13h hook in VBLK.SYS/VSCSI.SYS: with
 * `device=vblk.sys /I13` the driver installs its own INT 13h handler and
 * claims the drive numbers of the virtio disks it brought up.  A disk that the
 * harness hot-plugged after the firmware enumerated the bus is a drive the BIOS
 * has never seen, so a successful read through INT 13h can only have come from
 * the driver - which is exactly what FDISK, SYS and a boot sector tool need in
 * order to work on a virtio disk from real mode.
 *
 *   I13READ <drive> [lba]      - defaults: drive 0x80, lba 0
 *
 * Prints the BIOS status, the geometry the handler reports and the first 32
 * bytes of the sector on COM1.
 */
#include "v9x.h"
#include "dosdev.h"
#include "virtio.h"

u16 my_ds;          /* the *data* segment: the read buffer lives here */
u16 my_psp;
static u8 buf[512];
static u8 dap[0x20];

static u8 hexval(u8 c)
{
    if (c >= '0' && c <= '9')
        return (u8)(c - '0');
    if (c >= 'A' && c <= 'F')
        return (u8)(c - 'A' + 10);
    if (c >= 'a' && c <= 'f')
        return (u8)(c - 'a' + 10);
    return 0xFF;
}

/* "80" -> 0x80; returns 0xFFFF when there is no argument left */
static u16 arghex(u8 **pp, u16 dflt)
{
    u8 *p = *pp;
    u16 v = 0;
    u8 d;
    u8 any = 0;

    while (*p == ' ' || *p == '\t')
        p++;
    while ((d = hexval(*p)) != 0xFF) {
        v = (u16)((v << 4) | d);
        p++;
        any = 1;
    }
    *pp = p;
    return any ? v : dflt;
}

static u32 argdec(u8 **pp, u32 dflt)
{
    u8 *p = *pp;
    u32 v = 0;
    u8 any = 0;

    while (*p == ' ' || *p == '\t')
        p++;
    while (*p >= '0' && *p <= '9') {
        v = v * 10 + (u32)(*p - '0');
        p++;
        any = 1;
    }
    *pp = p;
    return any ? v : dflt;
}

int main(void)
{
    u8 tail[128];
    u8 *p = tail;
    u16 drive, rc, cx = 0, dx = 0;
    u32 lba;
    u16 i;

    /* the buffer is in DGROUP, which for this .EXE is *not* the code segment
     * (using seg_cs() here made the driver write the sector over the program's
     * own code, and the tool then jumped to the Watcom trap at offset 0 - the
     * "hang" this test was written for), and the command tail comes from the
     * PSP, which is neither */
    my_ds = seg_ds();
    my_psp = dos_getpsp();
    dbg_setup(0x3F8);

    for (i = 0; i < (u16)sizeof(tail) - 1; i++) {
        tail[i] = rm_getb(RMK(my_psp, 0x81), i);
        if (!tail[i])
            break;
    }
    tail[sizeof(tail) - 1] = 0;

    drive = arghex(&p, 0x0080);
    lba = argdec(&p, 0);

    dbg_puts("\nI13READ: int 13h from real mode\n  drive ");
    dbg_hex8((u8)drive);
    dbg_puts(" lba ");
    dbg_dec(lba);
    dbg_nl();

    /* AH=08h, drive parameters: what geometry does the handler report? */
    rc = i13_params(drive, &cx, &dx);
    dbg_puts("  AH=08 -> ");
    dbg_hex16(rc);
    dbg_puts(" cx=");
    dbg_hex16(cx);
    dbg_puts(" dx=");
    dbg_hex16(dx);
    dbg_nl();

    /* AH=42h, LBA read of one sector into buf */
    zero_bytes(dap, 0x20);
    dap[0] = 0x10;                              /* packet size */
    dap[1] = 0;
    dap[2] = 1;                                 /* one sector */
    dap[3] = 0;
    dap[4] = (u8)(u16)(u32)buf;                  /* buffer off */
    dap[5] = (u8)((u16)(u32)buf >> 8);
    dap[6] = (u8)my_ds;                          /* buffer seg */
    dap[7] = (u8)(my_ds >> 8);
    dap[8]  = (u8)lba;
    dap[9]  = (u8)(lba >> 8);
    dap[10] = (u8)(lba >> 16);
    dap[11] = (u8)(lba >> 24);
    zero_bytes(buf, 512);

    rc = i13_ext(0x42, drive, (u16)(u32)dap);
    dbg_puts("  AH=42 read -> ");
    dbg_hex16(rc);
    dbg_puts(" data:");
    for (i = 0; i < 32; i++) {
        dbg_putc(' ');
        dbg_hex8(buf[i]);
    }
    dbg_nl();

    if (I13_OK(rc))
        dbg_puts("I13RESULT ok=1\n");
    else
        dbg_puts("I13RESULT ok=0\n");
    dos_exit(0);
    return 0;
}
