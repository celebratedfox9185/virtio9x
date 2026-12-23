/*
 * vsertest.c - prove the VIRTCON$ pipe in both directions, through DOS.
 *
 *   VSERTEST [text]     writes "text" (default: PING) plus CRLF to VIRTCON$,
 *                       then polls for an answer for a few seconds and prints
 *
 *      VSERTX <the text it sent>
 *      VSERDATA <what came back>
 *      VSERESULT tx=1 rx=1        (or tx=0/rx=0)
 *
 * The host side of the test rig (tests/dos_harness.py --role serial) answers
 * every line it sees, so rx=1 means the whole path - DOS, the driver, both
 * virtqueues, the host - worked.
 */
#include "v9x.h"
#include "dosdev.h"
#include "virtio.h"

typedef struct {
    u16 ax, bx, cx, dx, si, di, es, flags;
} dregs;

void __cdecl dos_int21(dregs *frame);

u16 my_ds;
static char name[] = "VIRTCON$";
static u8 buf[128];
static u8 reply[192];

static void call21(dregs *r)
{
    r->flags = 0;
    dos_int21(r);
}

static u16 open_dev(void)
{
    dregs r;

    zero_bytes(&r, (u16)sizeof(r));
    r.ax = 0x3D02;                      /* open, read/write */
    r.dx = (u16)(u32)name;              /* DS is already ours: dos_int21 leaves
                                           it alone on purpose */
    call21(&r);
    if (r.flags & 1)
        return 0xFFFF;
    return r.ax;
}

static u16 write_dev(u16 h, const u8 *p, u16 n)
{
    dregs r;

    zero_bytes(&r, (u16)sizeof(r));
    r.ax = 0x4000;
    r.bx = h;
    r.cx = n;
    r.dx = (u16)(u32)p;
    call21(&r);
    if (r.flags & 1)
        return 0;
    return r.ax;
}

static u16 read_dev(u16 h, u8 *p, u16 n)
{
    dregs r;

    zero_bytes(&r, (u16)sizeof(r));
    r.ax = 0x3F00;
    r.bx = h;
    r.cx = n;
    r.dx = (u16)(u32)p;
    call21(&r);
    if (r.flags & 1)
        return 0;
    return r.ax;
}

static void close_dev(u16 h)
{
    dregs r;

    zero_bytes(&r, (u16)sizeof(r));
    r.ax = 0x3E00;
    r.bx = h;
    call21(&r);
}

static void put_str(const char *s)
{
    dbg_puts(s);
}

int main(void)
{
    u8 tail[128];
    u8 *p = tail;
    u16 i, n, h;
    u16 got = 0;
    u16 wait;

    my_ds = seg_ds();
    dbg_setup(0x3F8);

    /* the command tail (PSP:0x81) */
    {
        u16 psp = dos_getpsp();

        for (i = 0; i < (u16)sizeof(tail) - 1; i++) {
            tail[i] = rm_getb(RMK(psp, 0x81), i);
            if (!tail[i])
                break;
        }
        tail[sizeof(tail) - 1] = 0;
    }
    while (*p == ' ' || *p == '\t')
        p++;

    put_str("\nVSERTEST: virtio-console round trip\n");

    h = open_dev();
    if (h == 0xFFFF) {
        put_str("VSERTEST: cannot open VIRTCON$ (is VIRTCON.SYS loaded?)\n");
        put_str("VSERESULT tx=0 rx=0\n");
        dos_exit(1);
        return 1;
    }

    n = 0;
    put_str("VSERTX ");
    if (*p) {
        while (*p && n < 100)
            buf[n++] = *p++;
    } else {
        const char *d = "PING";

        while (*d && n < 100)
            buf[n++] = (u8)*d++;
    }
    buf[n++] = '\r';
    buf[n++] = '\n';
    {
        u16 k;

        for (k = 0; k < n; k++)
            dbg_putc((char)(buf[k] == '\r' ? ' ' : buf[k]));
    }
    dbg_nl();

    if (!write_dev(h, buf, n)) {
        put_str("VSERTEST: write failed\n");
        close_dev(h);
        put_str("VSERESULT tx=0 rx=0\n");
        dos_exit(1);
        return 1;
    }

    /* poll for the answer: the host side of the rig replies to every line */
    for (wait = 0; wait < 400 && got < sizeof(reply) - 1; wait++) {
        u16 n2 = read_dev(h, reply + got, (u16)(sizeof(reply) - 1 - got));

        if (n2) {
            got = (u16)(got + n2);
            if (reply[got - 1] == '\n')
                break;
        } else {
            delay_io(400);              /* ~ a few ms, then look again */
        }
    }
    close_dev(h);

    put_str("VSERDATA ");
    {
        u16 k;

        for (k = 0; k < got; k++) {
            u8 c = reply[k];

            dbg_putc((c >= 32 && c < 127) ? (char)c :
                     (c == '\r' ? ' ' : (c == '\n' ? ' ' : '.')));
        }
    }
    dbg_nl();
    put_str("VSERESULT tx=1 rx=");
    dbg_dec(got ? 1 : 0);
    dbg_nl();
    dos_exit(0);
    return 0;
}
