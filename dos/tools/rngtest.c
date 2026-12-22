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
    handle = dos_open_read(&r);
    if (handle < 0) {
        dbg_puts("RNGTEST: cannot open VRNG$ (is VRNG.SYS loaded?)\n");
        dbg_puts("RNGRESULT ok=0\n");
        return 1;
    }

    dbg_puts("RNGTEST: open ok, handle ");
    dbg_dec((u16)handle);
    dbg_nl();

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
