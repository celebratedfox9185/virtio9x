/*
 * rngtest.c - read from VRNG$ and prove the bytes came from elsewhere.
 *
 *   RNGTEST [n]      reads n bytes (default 32) from the device "VRNG$" and
 *                    prints them, then reports
 *
 *      RNGDATA <hex bytes>
 *      RNGRESULT ok=1
 *
 * The check is deliberately weak - the bytes are not all identical and not a
 * simple counter - because a real randomness test belongs on the host side of
 * this test rig, not in a DOS program.
 */
#include "v9x.h"
#include "dosdev.h"
#include "virtio.h"   /* seg_ds() and friends are declared __cdecl here */

typedef struct {
    u16 ax, bx, cx, dx, si, di, es, flags;
} dregs;

void __cdecl dos_int21(dregs *frame);

u16 my_ds;
static char name[] = "VRNG$";

/* The same trace on the screen as on COM1.  A headless run can only read
 * COM1, but a run that *stops* can only be looked at with a screendump - and
 * this is the trace that showed where the flake below stopped: at FreeDOS's
 * "(A)bort, (I)gnore, (R)etry, (F)ail?" prompt, waiting for a key. */
static void scr(const char *s)
{
    dregs r;

    zero_bytes(&r, (u16)sizeof(dregs));
    r.ax = 0x0900;
    r.dx = (u16)(u32)s;
    dos_int21(&r);
}

static int dos_open_read(dregs *r)
{
    zero_bytes(r, (u16)sizeof(dregs));
    r->ax = 0x3D00;                        /* open, read only */
    r->dx = (u16)(u32)name;
    dos_int21(r);
    return (r->flags & 1) ? -1 : (int)r->ax;
}

int main(void)
{
    dregs r;
    u8 buf[256];
    u16 want = 32;
    u16 i;
    int handle;
    u16 got = 0;
    u8 all_same = 1;
    rmaddr cmd;

    my_ds = seg_ds();
    dbg_setup(0x3F8);

    /* optional count from the command line */
    {
        u16 psp = (u16)dos_getpsp();

        cmd = RMK(psp, 0x80);
        {
            u16 len = (u16)rm_getb(cmd, 0);
            u16 n = 0;
            u16 j;

            for (j = 1; j <= len; j++) {
                u8 c = rm_getb(cmd, j);
                if (c < '0' || c > '9') {
                    if (n)
                        break;
                    continue;
                }
                n = (u16)(n * 10 + (c - '0'));
            }
            if (n >= 1 && n <= (u16)sizeof(buf))
                want = n;
        }
    }

    dbg_puts("\nRNGTEST: opening VRNG$\n");
    scr("\r\nRNGTEST: opening VRNG$\r\n$");
    handle = dos_open_read(&r);
    if (handle < 0) {
        dbg_puts("RNGTEST: cannot open VRNG$ (is VRNG.SYS loaded?)\n");
        dbg_puts("RNGRESULT ok=0\n");
        return 1;
    }

    dbg_puts("RNGTEST: open ok, handle ");
    dbg_dec((u16)handle);
    dbg_nl();

    /* Put the handle into binary (raw) mode before reading it.
     *
     * This is the whole of the flake this test used to have, and it was not
     * the driver's: a character device read through INT 21h is *cooked* by
     * default, which means DOS reads it one byte at a time through
     * C_NDREAD/C_INPUT and interprets what comes back.  In FreeDOS
     * (kernel/chario.c, kernel/break.c) two of those interpretations are
     * fatal for an entropy source:
     *
     *   0x1A  CTL_Z - cooked_read() stops and returns a *short* read, so
     *                 RNGDATA came out with 5 or 11 or 25 bytes and
     *                 RNGRESULT ok=0 while the device had completed every
     *                 request;
     *   0x03  CTL_C - read_char_sft_dev() calls handle_break(), which flushes
     *                 the device (cmd 7), writes "^C\r\n" *to the device*
     *                 (cmd 8, through cooked_write's check_handle_break),
     *                 and raises INT 23h - and our driver refuses a write to
     *                 an entropy source (E_CMD, "unknown command given to
     *                 driver"), so DOS raises a critical error and the guest
     *                 sits at the (A)bort/(R)etry prompt, waiting for a key
     *                 that a headless run never sends.  That is the shape
     *                 with no output after "open ok": the CPU state in the
     *                 harness's screendump is an INT 16h wait in the BIOS.
     *
     * With random bytes on both sides of a 32-byte read, one or the other hit
     * roughly one boot in three - which is what a test that is only ever run
     * once per round could not say.  The DEBUG run of vrng.sys was expected to
     * choose between a device time-out and a mis-read completion; it printed
     * neither, and the three commands in the log are the three above.
     *
     * IOCTL 4401h with bit 5 (SFT_FBINARY) set is how a program says "raw
     * stream".  DOS then issues one C_INPUT for the whole request and copies
     * the bytes out unexamined - so this also turns the read into one device
     * round trip instead of one per byte. */
    zero_bytes(&r, (u16)sizeof(dregs));
    r.ax = 0x4400;                         /* get device information */
    r.bx = (u16)handle;
    dos_int21(&r);
    if (!(r.flags & 1)) {
        u16 info = r.dx;

        zero_bytes(&r, (u16)sizeof(dregs));
        r.ax = 0x4401;                     /* set device information */
        r.bx = (u16)handle;
        r.dx = (u16)((info & 0x00FF) | 0x0020);   /* bit 5 = binary/raw */
        dos_int21(&r);
        dbg_puts("RNGTEST: handle set to binary (raw) mode\n");
    }
    scr("RNGTEST: open ok, reading\r\n$");

    zero_bytes(&r, (u16)sizeof(dregs));
    r.ax = 0x3F00;                         /* read */
    r.bx = (u16)handle;
    r.cx = want;
    r.dx = (u16)(u32)buf;
    dos_int21(&r);
    if (r.flags & 1) {
        dbg_puts("RNGTEST: read failed\n");
        dbg_puts("RNGRESULT ok=0\n");
        return 1;
    }
    got = r.ax;
    dbg_puts("RNGTEST: read returned\n");
    scr("RNGTEST: read returned\r\n$");

    zero_bytes(&r, (u16)sizeof(dregs));
    r.ax = 0x3E00;                         /* close */
    r.bx = (u16)handle;
    dos_int21(&r);

    dbg_puts("RNGDATA ");
    for (i = 0; i < got; i++) {
        dbg_hex8(buf[i]);
        if (buf[i] != buf[0])
            all_same = 0;
    }
    dbg_nl();
    dbg_puts("RNGTEST: read ");
    dbg_dec(got);
    dbg_puts(" of ");
    dbg_dec(want);
    dbg_puts(" bytes\n");

    if (got == want && !all_same) {
        dbg_puts("RNGRESULT ok=1\n");
        return 0;
    }
    dbg_puts("RNGRESULT ok=0\n");
    return 1;
}
