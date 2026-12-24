/*
 * mousetest.c (MOUSTEST.EXE) - does a DOS program see the virtio mouse?
 *
 * This is the client half of the INT 33h driver (dos/input/vmouse_tsr.c): it
 * calls the mouse API the way an application does and prints what comes back,
 * so the whole chain can be checked from COM1 while the host injects the
 * events (the harness's --inject-input):
 *
 *      MOUSTEST: driver AX=FFFF buttons=3
 *      MOUSTEST: range x 0..639 y 0..199
 *      MOUSTEST: starting at 100,100
 *      MOUSTEST: polling
 *      MOUSTEST: moved to 105,100 buttons 0
 *      MOUSTEST: mickeys 5,0
 *      MOUSTEST: moved to 105,97 buttons 0
 *      MOUSTEST: mickeys 0,-3
 *      MOUSTEST: pressed button 0 at 105,97 (1 press)
 *      MOUSTEST: moved to 105,97 buttons 1
 *      MOUSTEST: released button 0 at 105,97 (1 release)
 *      MOUSERESULT driver=1 range=1 moved=1 moved_x=1 moved_y=1 press=1 \
 *                  release=1 mickeys=1
 *      MOUSTEST: done
 *
 * The injected sequence is the one the 9x VxD test uses (relative motion on
 * both axes, then a left button press and release), which is what makes the
 * two sides comparable: same device, same events, one guest each.
 */
#include "v9x.h"
#include "dosdev.h"
#include "virtio.h"

u16 my_ds;

/* INT 33h, with the arguments and the results as plain values: the interrupt
 * itself is in dos/tools/mouseint.asm, because a C compiler cannot be asked
 * to load four specific registers and issue an int - and the interrupt hands
 * its answers back in AX/BX/CX/DX. */
extern u16 __cdecl mouse_int33(u16 ax, u16 bx, u16 cx, u16 dx,
                               u16 *out_bx, u16 *out_cx, u16 *out_dx);

#define FN_RESET    0x00
#define FN_GETPOS   0x03
#define FN_SETPOS   0x04
#define FN_PRESS    0x05
#define FN_RELEASE  0x06
#define FN_XRANGE   0x07
#define FN_YRANGE   0x08
#define FN_MICKEYS  0x0B

static u16 m33(u16 ax, u16 bx, u16 cx, u16 dx,
               u16 *obx, u16 *ocx, u16 *odx)
{
    static u16 dummy;

    return mouse_int33(ax, bx, cx, dx,
                       obx ? obx : &dummy,
                       ocx ? ocx : &dummy,
                       odx ? odx : &dummy);
}

static void put_signed(u16 v)
{
    if (v & 0x8000) {
        dbg_putc('-');
        dbg_dec((u32)(-(s16)v));
    } else {
        dbg_dec(v);
    }
}

int main(void)
{
    u16 bx = 0, cx = 0, dx = 0;
    u16 ax;
    u32 start;
    int saw_x = 0, saw_y = 0, saw_press = 0, saw_release = 0, saw_mick = 0;
    int range_ok = 0;
    u16 last_x, last_y;

    my_ds = seg_ds();
    dbg_setup(0x3F8);

    dbg_puts("\nMOUSTEST: the DOS mouse API (INT 33h) from a program\n");

    /* function 0: is a driver resident?  AX = 0xFFFF, BX = button count */
    ax = m33(FN_RESET, 0, 0, 0, &bx, &cx, &dx);
    dbg_puts("MOUSTEST: driver AX=");
    dbg_hex16(ax);
    dbg_puts(" buttons=");
    dbg_dec(bx);
    dbg_nl();
    if (ax != 0xFFFF) {
        dbg_puts("MOUSTEST: no INT 33h driver resident\n");
        dbg_puts("MOUSERESULT driver=0\n");
        dos_exit(1);
        return 1;
    }

    /* functions 7 and 8: the coordinate range the driver reports */
    m33(FN_XRANGE, 0, 0, 0, &bx, &cx, &dx);
    dbg_puts("MOUSTEST: range x ");
    dbg_dec(cx);
    dbg_puts("..");
    dbg_dec(dx);
    if (dx > cx)
        range_ok = 1;
    m33(FN_YRANGE, 0, 0, 0, &bx, &cx, &dx);
    dbg_puts(" y ");
    dbg_dec(cx);
    dbg_puts("..");
    dbg_dec(dx);
    dbg_nl();
    if (dx <= cx)
        range_ok = 0;

    /* ask for the range explicitly (an application does exactly this before
     * using a mouse), then put the pointer at 100,100 so movement in both
     * directions is visible in the log */
    m33(FN_XRANGE, 0, 0, 639, &bx, &cx, &dx);
    m33(FN_YRANGE, 0, 0, 199, &bx, &cx, &dx);
    m33(FN_SETPOS, 0, 100, 100, &bx, &cx, &dx);
    m33(FN_GETPOS, 0, 0, 0, &bx, &cx, &dx);
    dbg_puts("MOUSTEST: starting at ");
    dbg_dec(cx);
    dbg_putc(',');
    dbg_dec(dx);
    dbg_nl();
    last_x = cx;
    last_y = dx;

    /* the harness injects the events when it sees this line: an event that
     * arrives before the driver is resident has nowhere to go */
    dbg_puts("MOUSTEST: polling\n");

    start = ticks();
    for (;;) {
        u16 nb = 0, nx = 0, ny = 0;

        /* function 3: where is the pointer, and what is pressed */
        m33(FN_GETPOS, 0, 0, 0, &nb, &nx, &ny);
        if (nx != last_x || ny != last_y) {
            dbg_puts("MOUSTEST: moved to ");
            dbg_dec(nx);
            dbg_putc(',');
            dbg_dec(ny);
            dbg_puts(" buttons ");
            dbg_dec(nb);
            dbg_nl();
            if (nx != last_x)
                saw_x = 1;
            if (ny != last_y)
                saw_y = 1;
            last_x = nx;
            last_y = ny;
        }

        /* function 0x0B: the motion counters, which is how a game reads the
         * mouse - mickeys since the previous call */
        m33(FN_MICKEYS, 0, 0, 0, &bx, &cx, &dx);
        if (cx || dx) {
            dbg_puts("MOUSTEST: mickeys ");
            put_signed(cx);
            dbg_putc(',');
            put_signed(dx);
            dbg_nl();
            saw_mick = 1;
        }

        /* function 5: a button went down since the last call (BX = 3 asks
         * about any button), with the position it happened at */
        ax = m33(FN_PRESS, 3, 0, 0, &bx, &cx, &dx);
        if (ax > 0) {
            dbg_puts("MOUSTEST: pressed button ");
            dbg_dec(bx);
            dbg_puts(" at ");
            dbg_dec(cx);
            dbg_putc(',');
            dbg_dec(dx);
            dbg_puts(" (");
            dbg_dec(ax);
            dbg_puts(" press)\n");
            saw_press = 1;
        }

        /* function 6: and a button went up */
        ax = m33(FN_RELEASE, 3, 0, 0, &bx, &cx, &dx);
        if (ax > 0) {
            dbg_puts("MOUSTEST: released button ");
            dbg_dec(bx);
            dbg_puts(" at ");
            dbg_dec(cx);
            dbg_putc(',');
            dbg_dec(dx);
            dbg_puts(" (");
            dbg_dec(ax);
            dbg_puts(" release)\n");
            saw_release = 1;
        }

        if (saw_x && saw_y && saw_press && saw_release && saw_mick)
            break;
        if (ms_expired(start, 20000))
            break;
        ms_sleep(20);
    }

    dbg_puts("MOUSERESULT driver=1 range=");
    dbg_dec((u32)range_ok);
    dbg_puts(" moved=");
    dbg_dec((u32)(saw_x && saw_y));
    dbg_puts(" moved_x=");
    dbg_dec((u32)saw_x);
    dbg_puts(" moved_y=");
    dbg_dec((u32)saw_y);
    dbg_puts(" press=");
    dbg_dec((u32)saw_press);
    dbg_puts(" release=");
    dbg_dec((u32)saw_release);
    dbg_puts(" mickeys=");
    dbg_dec((u32)saw_mick);
    dbg_nl();
    dbg_puts("MOUSTEST: done\n");
    dos_exit(0);
    return 0;
}
