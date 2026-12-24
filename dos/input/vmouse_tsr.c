/*
 * vmouse_tsr.c - VMOUSE.EXE: a DOS mouse driver that IS the INT 33h handler,
 * fed by a virtio-input device.
 *
 * Why this is worth having: on a q35 machine (and in QEMU generally) the
 * legacy PS/2 mouse is emulated, but a DOS program that wants a *virtio*
 * mouse - the device whose events the pack already drives for Windows 9x - has
 * had nothing to talk to.  This is the DOS half of virtio-input: a resident
 * INT 33h driver whose movement, buttons and mickeys come out of the device's
 * event queue.
 *
 * How it is put together:
 *
 *   - bring-up is dos/common/vinput.c (the front end) on top of
 *     dos/common/virtio1.c (the modern transport): virtio-input is
 *     modern-only, so the device's configuration windows live in a memory BAR
 *     above 1 MB and every access goes through the unreal-mode window in
 *     dos/common/flat16.asm;
 *   - the INT 33h vector points at _mouse_stub (dos/input/vmouse_int.asm),
 *     which copies the caller's registers into a block, runs this file's
 *     handler on its own stack, and iret's with whatever the handler left in
 *     the block;
 *   - the device is polled *inside* the INT 33h handler, on demand.  No
 *     interrupt is installed: a mouse-aware program calls INT 33h several
 *     times per frame (position, motion counters), so movement is picked up
 *     when it is asked for, and nothing in this driver can fire in the middle
 *     of somebody else's interrupt handler.  (Polling from the timer tick,
 *     INT 1Ch, is the obvious next step for programs that draw their own
 *     cursor without calling INT 33h at all - see docs/dos-mouse.md.)
 *
 * What is deliberately not here yet: drawing the cursor.  A full driver hooks
 * INT 10h and paints a cursor block in whatever video mode is current; this
 * one reports position, buttons and mickeys, which is what a program that
 * draws its own pointer needs, and what the test can prove.
 *
 * The functions implemented are the ones a program actually uses: 0/0x21
 * (reset), 1/2 (show/hide), 3/4 (position), 5/6 (button presses/releases),
 * 7/8 (range), 0x0B (motion counters), 0x0F/0x1A/0x1B (sensitivity), 0x0C
 * (register a user handler) and the identity calls 0x24/0x25.  Callers of the
 * "get but don't reset" halves (0x14-0x17) get their own counters, because
 * forgetting to keep them would silently break every application that uses
 * them.
 */
#include "v9x.h"
#include "dosdev.h"
#include "virtio.h"

u16 my_ds;

/* ---- the register block and stack in dos/input/vmouse_int.asm ---------- */
extern u16 m_r_ax, m_r_bx, m_r_cx, m_r_dx, m_r_si, m_r_di, m_r_bp;
extern u16 m_r_ds, m_r_es, m_r_flags, m_installed;
/* _m_depth and the caller's saved SS:SP live in the code segment, where the
 * entry stub can reach them before DS is switched to the C data segment; the
 * stub owns them, so the C side does not touch them. */
extern void __cdecl mouse_stub(void);
extern void __cdecl m_set_dseg(void);

/* the DOS call frame dos_int21() wants */
typedef struct {
    u16 ax, bx, cx, dx, si, di, es, flags;
} dregs;

void __cdecl dos_int21(dregs *frame);
void __cdecl mouse_hook(void);

#define BTN_LEFT    0x01
#define BTN_RIGHT   0x02
#define BTN_MIDDLE  0x04

/* ---- the pointer state ------------------------------------------------- */
static u16 xmin = 0, xmax = 639;
static u16 ymin = 0, ymax = 199;
static u16 cur_x, cur_y;
static u16 cur_x_mick, cur_y_mick;      /* mickeys since the last 0x0B */
static u16 xsens = 8, ysens = 8;        /* mickeys per 8 pixels */
static u16 dbl_speed = 64;
static u8  cur_buttons;
static u8  shown;
static u16 press_count[3], release_count[3];
static u16 last_press_x, last_press_y, last_press_btn;
static u16 last_release_x, last_release_y, last_release_btn;

/* absolute devices (a virtio tablet) report a position, not a delta: the
 * last one seen is remembered and turned into movement */
static s32 abs_x_min, abs_x_max, abs_y_min, abs_y_max;

/* a user handler registered with function 0x0C: stored, and it is what a
 * program that wants its own callback would find working (see the note in
 * docs/dos-mouse.md on calling it from the handler) */
static u16 user_h_off, user_h_seg, user_mask;
static u16 alt_h_off, alt_h_seg;

static u8  i_abs_ok;
static u8  in_poll;

/* ------------------------------------------------------------------ *
 * movement
 * ------------------------------------------------------------------ */
static void clamp_x(void)
{
    if (cur_x < xmin)
        cur_x = xmin;
    if (cur_x > xmax)
        cur_x = xmax;
}

static void clamp_y(void)
{
    if (cur_y < ymin)
        cur_y = ymin;
    if (cur_y > ymax)
        cur_y = ymax;
}

/* one relative step: mickeys in, pixels out (the classic default sensitivity
 * is 8 mickeys per 8 pixels, i.e. 1:1) */
static void move_rel(s32 dx, s32 dy)
{
    s32 px, py;

    cur_x_mick = (u16)(cur_x_mick + (u16)dx);
    cur_y_mick = (u16)(cur_y_mick + (u16)dy);

    px = (xsens ? (dx * 8) / (s32)xsens : dx);
    py = (ysens ? (dy * 8) / (s32)ysens : dy);
    cur_x = (u16)((s32)cur_x + px);
    cur_y = (u16)((s32)cur_y + py);
    clamp_x();
    clamp_y();
}

/* an absolute position from a tablet: the axis range comes from the device's
 * own config window, so the pointer lands where the host put it */
static void move_abs(u16 code, s32 value)
{
    s32 span, target;

    if (code == VINPUT_ABS_X) {
        if (abs_x_max > abs_x_min) {
            span = abs_x_max - abs_x_min;
            target = xmin + ((value - abs_x_min) * (s32)(xmax - xmin)) / span;
            cur_x = (u16)target;
            clamp_x();
        }
        return;
    }
    if (code == VINPUT_ABS_Y) {
        if (abs_y_max > abs_y_min) {
            span = abs_y_max - abs_y_min;
            target = ymin + ((value - abs_y_min) * (s32)(ymax - ymin)) / span;
            cur_y = (u16)target;
            clamp_y();
        }
    }
}

/* what the API reports is the button *number* (0 left, 1 right, 2 middle),
 * while the state is a bit mask - the two must not be confused: function 5
 * with BX = 0 asks about the left button, and answering BX = 1 (the bit)
 * would tell the caller it was the right one */
static void button_event(u16 code, s32 down)
{
    u8 bit;
    u16 n;

    switch (code) {
    case VINPUT_BTN_LEFT:   bit = BTN_LEFT;   n = 0; break;
    case VINPUT_BTN_RIGHT:  bit = BTN_RIGHT;  n = 1; break;
    case VINPUT_BTN_MIDDLE: bit = BTN_MIDDLE; n = 2; break;
    default: return;
    }
    if (down) {
        cur_buttons |= bit;
        if (press_count[n] < 0xFFFF)
            press_count[n]++;
        last_press_x = cur_x;
        last_press_y = cur_y;
        last_press_btn = n;
    } else {
        cur_buttons = (u8)(cur_buttons & ~bit);
        if (release_count[n] < 0xFFFF)
            release_count[n]++;
        last_release_x = cur_x;
        last_release_y = cur_y;
        last_release_btn = n;
    }
}

/* drain the device's event queue into the pointer state */
static void poll_events(void)
{
    static vinput_event ev[VINPUT_MAX_EVENTS];
    int n, i;

    if (in_poll)
        return;
    in_poll = 1;
    for (;;) {
        n = vinput_poll(ev, VINPUT_MAX_EVENTS);
        if (n <= 0)
            break;
        for (i = 0; i < n; i++) {
            switch (ev[i].type) {
            case VINPUT_EV_REL:
                if (ev[i].code == VINPUT_REL_X)
                    move_rel(ev[i].value, 0);
                else if (ev[i].code == VINPUT_REL_Y)
                    move_rel(0, ev[i].value);
                break;
            case VINPUT_EV_ABS:
                if (i_abs_ok)
                    move_abs(ev[i].code, ev[i].value);
                break;
            case VINPUT_EV_KEY:
                button_event(ev[i].code, ev[i].value);
                break;
            default:
                break;                  /* EV_SYN and the rest: nothing to do */
            }
        }
        if (n < VINPUT_MAX_EVENTS)
            break;                      /* drained */
    }
    in_poll = 0;
}

/* ------------------------------------------------------------------ *
 * the INT 33h handler
 * ------------------------------------------------------------------ */
void __cdecl mouse_hook(void)
{
    u16 ax = m_r_ax, bx = m_r_bx, cx = m_r_cx, dx = m_r_dx;
    u16 fn = (u16)(ax & 0xFF);

    /* a re-entry never gets here: the entry stub holds a depth counter and
     * answers those itself (dos/input/vmouse_int.asm) */
    poll_events();

    switch (fn) {
    case 0x00:                          /* reset: driver present, buttons */
    case 0x21:
        cur_x = (u16)((xmin + xmax) / 2);
        cur_y = (u16)((ymin + ymax) / 2);
        cur_x_mick = 0;
        cur_y_mick = 0;
        cur_buttons = 0;
        shown = 1;
        press_count[0] = press_count[1] = press_count[2] = 0;
        release_count[0] = release_count[1] = release_count[2] = 0;
        ax = 0xFFFF;                    /* "there is a mouse driver" */
        bx = 3;                         /* left, right, middle */
        break;

    case 0x01:                          /* show cursor */
        shown = 1;
        break;

    case 0x02:                          /* hide cursor */
        shown = 0;
        break;

    case 0x03:                          /* get position and button state */
        bx = cur_buttons;
        cx = cur_x;
        dx = cur_y;
        break;

    case 0x04:                          /* set position */
        cur_x = cx;
        cur_y = dx;
        clamp_x();
        clamp_y();
        break;

    case 0x05:                          /* a button was pressed */
    {
        u8 bit = BTN_LEFT;
        u16 n = 0;

        if (bx == 1) { bit = BTN_RIGHT;  n = 1; }
        if (bx == 2) { bit = BTN_MIDDLE; n = 2; }
        if (bx == 3) { bit = 0; }
        if (bit) {
            ax = press_count[n];
            press_count[n] = 0;         /* "was pressed" is a one-shot */
        } else {
            /* BX = 3 asks about any button */
            ax = (u16)(press_count[0] + press_count[1] + press_count[2]);
            press_count[0] = press_count[1] = press_count[2] = 0;
        }
        bx = last_press_btn;
        cx = last_press_x;
        dx = last_press_y;
        break;
    }

    case 0x06:                          /* a button was released */
    {
        u8 bit = BTN_LEFT;
        u16 n = 0;

        if (bx == 1) { bit = BTN_RIGHT;  n = 1; }
        if (bx == 2) { bit = BTN_MIDDLE; n = 2; }
        if (bx == 3) { bit = 0; }
        if (bit) {
            ax = release_count[n];
            release_count[n] = 0;
        } else {
            ax = (u16)(release_count[0] + release_count[1] + release_count[2]);
            release_count[0] = release_count[1] = release_count[2] = 0;
        }
        bx = last_release_btn;
        cx = last_release_x;
        dx = last_release_y;
        break;
    }

    case 0x07:                          /* horizontal range */
        cx = xmin;
        dx = xmax;
        break;

    case 0x08:                          /* vertical range */
        cx = ymin;
        dx = ymax;
        break;

    case 0x0B:                          /* motion counters, and reset them */
        cx = cur_x_mick;
        dx = cur_y_mick;
        cur_x_mick = 0;
        cur_y_mick = 0;
        break;

    case 0x0C:                          /* register a user event handler */
        user_h_off = dx;
        user_h_seg = (u16)m_r_es;
        user_mask = cx;
        break;

    case 0x0F:                          /* mickeys per 8 pixels */
        if (cx)
            xsens = cx;
        if (dx)
            ysens = dx;
        break;

    case 0x13:                          /* double speed threshold */
        dbl_speed = dx;
        ax = 0;
        bx = 0;
        break;

    case 0x14:                          /* the "don't reset" variants: the
                                         * counters are returned and kept */
    case 0x15:
        cx = cur_x_mick;
        dx = cur_y_mick;
        break;

    case 0x16:
    case 0x17:
        cx = cur_x_mick;
        dx = cur_y_mick;
        break;

    case 0x1A:                          /* set sensitivity */
        if (bx)
            xsens = bx;
        if (cx)
            ysens = cx;
        if (dx)
            dbl_speed = dx;
        break;

    case 0x1B:                          /* get sensitivity */
        bx = xsens;
        cx = ysens;
        dx = dbl_speed;
        break;

    case 0x24:                          /* mouse information: driver version
                                         * and mouse type.  There is no
                                         * interrupt: the device is polled */
        bx = 0x0800;                    /* 8.00 */
        cx = 0;
        dx = 0;
        break;

    case 0x25:                          /* the alternate (9x) handler */
        alt_h_off = dx;
        alt_h_seg = (u16)m_r_es;
        break;

    case 0x31:                          /* get the user handler */
        dx = user_h_off;
        m_r_es = user_h_seg;
        cx = user_mask;
        break;

    default:
        /* an unsupported function: the convention is to say so */
        ax = 0;
        break;
    }

    m_r_ax = ax;
    m_r_bx = bx;
    m_r_cx = cx;
    m_r_dx = dx;

}

/* ------------------------------------------------------------------ *
 * install
 * ------------------------------------------------------------------ */
/* How many paragraphs of the block DOS handed this .EXE actually have to
 * stay resident.
 *
 * A .EXE is given the whole free block and puts its stack at the top of it,
 * so PS:0002 (the segment past the block) is megabytes, not the program.  What
 * has to stay is everything from the PSP up to just above the live stack
 * pointer: the PSP, the code, DGROUP - and no more.  Handing DOS back the
 * rest matters here for a very practical reason: a driver that keeps all of
 * memory stops AUTOEXEC from loading anything else (the first version of this
 * did exactly that, and MOUSTEST.EXE was never reached).
 *
 * The handler runs on its own stack inside DGROUP (_m_stack in
 * dos/input/vmouse_int.asm), so once this returns nothing uses the .EXE's
 * stack again - but the slack is kept anyway, because AH=31h terminates the
 * process through DOS's own code. */
extern u32 __cdecl ss_sp_lin(void);

static u16 resident_paras(void)
{
    u16 psp = dos_getpsp();
    u32 top = ss_sp_lin() + 0x200;      /* just above the stack pointer */
    u32 keep = (top >> 4) - psp;

    if (keep < 0x100)                   /* a nonsense answer: keep a floor */
        keep = 0x100;
    if (keep > 0xFFF0UL)
        keep = 0xFFF0UL;
    return (u16)keep;
}

static void tsr(void)
{
    dregs r;
    u16 keep = resident_paras();

    /* give the memory above us back to DOS first (AH=4Ah: ES = the block,
     * BX = the paragraphs to keep), then stay resident (AH=31h) */
    zero_bytes(&r, (u16)sizeof(r));
    r.ax = 0x4A00;
    r.es = dos_getpsp();
    r.bx = keep;
    dos_int21(&r);

    zero_bytes(&r, (u16)sizeof(r));
    r.ax = 0x3100;
    r.dx = keep;
    dos_int21(&r);
}

int main(void)
{
    vdev_t *v;
    char name[80];
    int bits;
    u16 seg = 0, off = 0;

    my_ds = seg_ds();
    /* tell the entry stub which segment the C globals are in: it runs with
     * the *caller's* DS, and the C handler needs its own */
    m_set_dseg();
    dbg_setup(0x3F8);

    dbg_puts("\nVMOUSE: virtio-input as a DOS INT 33h mouse driver\n");

    vdev_scan();
    v = vdev_find_type(VTYPE_INPUT, 0);
    if (!v) {
        dbg_puts("VMOUSE: no virtio-input device; not staying resident\n");
        dos_exit(1);
        return 1;
    }
    if (vinput_init(v) < 0) {
        dbg_puts("VMOUSE: the device did not come up\n");
        dos_exit(1);
        return 1;
    }

    name[0] = 0;
    vinput_name(name, (u16)sizeof(name));
    bits = vinput_probe();
    dbg_puts("VMOUSE: device \"");
    dbg_puts(name);
    dbg_puts("\" rel=");
    dbg_dec((u32)vinput_is_rel());
    dbg_puts(" abs=");
    dbg_dec((u32)vinput_is_abs());
    dbg_puts(" classes=");
    dbg_hex16((u16)bits);
    dbg_nl();

    if (!vinput_is_rel() && !vinput_is_abs()) {
        dbg_puts("VMOUSE: not a pointer device (no EV_REL and no EV_ABS)\n");
        dos_exit(1);
        return 1;
    }

    if (vinput_is_abs()) {
        s32 mn = 0, mx = 0, res = 0;

        i_abs_ok = 1;
        if (vinput_absinfo(VINPUT_ABS_X, &mn, &mx, &res) == 0) {
            abs_x_min = mn;
            abs_x_max = mx;
            dbg_puts("VMOUSE: abs X ");
            dbg_dec((u32)mn);
            dbg_puts("..");
            dbg_dec((u32)mx);
            dbg_nl();
        }
        if (vinput_absinfo(VINPUT_ABS_Y, &mn, &mx, &res) == 0) {
            abs_y_min = mn;
            abs_y_max = mx;
        }
    }

    cur_x = (u16)((xmin + xmax) / 2);
    cur_y = (u16)((ymin + ymax) / 2);

    if (vinput_post() < 0) {
        dbg_puts("VMOUSE: could not post the event buffers\n");
        dos_exit(1);
        return 1;
    }

    dos_getvect(0x33, &seg, &off);
    if (seg || off)
        dbg_puts("VMOUSE: INT 33h already points somewhere; taking it over\n");
    dos_setvect(0x33, seg_cs(), (u16)(u32)&mouse_stub);
    m_installed = 1;

    dbg_puts("VMOUSE: resident (INT 33h), ");
    dbg_dec((u32)resident_paras());
    dbg_puts(" paragraphs kept\n");
    dbg_puts("VMOUSE: installed\n");

    tsr();
    return 0;                           /* not reached */
}
