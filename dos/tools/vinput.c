/*
 * vinput.c (virtio-input test tool, VINPUT.EXE) - what does the virtio-input
 * device deliver to DOS, and is it a mouse or a tablet?
 *
 * virtio-input is the one device a headless test cannot talk to by itself: no
 * test program can move the host's mouse.  So the events a real mouse would
 * produce are injected from the host over QMP (the harness's --inject-input),
 * the device hands them to this program through the event queue, and what
 * comes out is printed decoded on COM1:
 *
 *      VINPUT: virtio-input at 0:4.0 (modern transport)
 *      VINPUT: device name "QEMU Virtio Mouse"
 *      VINPUT: event bits 00000003 rel=1 abs=0
 *      VINPUT: polling
 *      VINPUT EV_REL X value=5
 *      VINPUT EV_REL Y value=-3
 *      VINPUT EV_KEY BTN_LEFT value=1
 *      VINPUT EV_SYN SYN_REPORT value=0
 *      VINPUT EV_KEY BTN_LEFT value=0
 *      VINPUTRESULT dev=1 name=1 rel=1 abs=0 events=6 syn=2 btn=2
 *      VINPUT: done
 *
 * which is the whole chain for the case that has no other driver in the pack:
 * PCI capability walk, the unreal-mode window above 1 MB, the virtio 1.0
 * handshake, two queues, the configuration request window, the event queue -
 * and, with --role input=tablet, the absolute axis range a tablet reports
 * instead of EV_REL deltas.
 */
#include "v9x.h"
#include "dosdev.h"
#include "virtio.h"

u16 my_ds;

extern int  __cdecl vinput_probe(void);
extern u32  __cdecl vinput_relbits(void);
extern u32  __cdecl vinput_absbits(void);
extern int  __cdecl vinput_is_rel(void);
extern int  __cdecl vinput_is_abs(void);
extern int  __cdecl vinput_absinfo(u8 axis, s32 *min, s32 *max, s32 *res);
extern u32  __cdecl flat_base_get(void);

static vinput_event evs[VINPUT_MAX_EVENTS];

static void put_ev_name(u16 type, u16 code)
{
    switch (type) {
    case VINPUT_EV_SYN:
        dbg_puts("EV_SYN ");
        if (code == 0)
            dbg_puts("SYN_REPORT");
        else
            dbg_puts("SYN_?");
        break;
    case VINPUT_EV_REL:
        dbg_puts("EV_REL ");
        if (code == VINPUT_REL_X)
            dbg_puts("X");
        else if (code == VINPUT_REL_Y)
            dbg_puts("Y");
        else if (code == VINPUT_REL_WHEEL)
            dbg_puts("WHEEL");
        else {
            dbg_puts("code");
            dbg_dec(code);
        }
        break;
    case VINPUT_EV_ABS:
        dbg_puts("EV_ABS ");
        if (code == VINPUT_ABS_X)
            dbg_puts("X");
        else if (code == VINPUT_ABS_Y)
            dbg_puts("Y");
        else {
            dbg_puts("code");
            dbg_dec(code);
        }
        break;
    case VINPUT_EV_KEY:
        dbg_puts("EV_KEY ");
        if (code == VINPUT_BTN_LEFT)
            dbg_puts("BTN_LEFT");
        else if (code == VINPUT_BTN_RIGHT)
            dbg_puts("BTN_RIGHT");
        else if (code == VINPUT_BTN_MIDDLE)
            dbg_puts("BTN_MIDDLE");
        else {
            dbg_puts("key");
            dbg_dec(code);
        }
        break;
    default:
        dbg_puts("EV_");
        dbg_dec(type);
        dbg_puts(" code");
        dbg_dec(code);
        break;
    }
}

int main(void)
{
    vdev_t *v;
    char name[80];
    int i, n, total = 0, syn = 0, btn = 0;
    int saw_x = 0, saw_y = 0, saw_press = 0, saw_release = 0;
    u32 start;
    int bits;

    my_ds = seg_ds();
    dbg_setup(0x3F8);

    dbg_puts("\nVINPUT: virtio-input from DOS\n");

    vdev_scan();
    v = vdev_find_type(VTYPE_INPUT, 0);
    if (!v) {
        dbg_puts("VINPUT: no virtio-input on the PCI bus\n");
        dbg_puts("VINPUTRESULT dev=0 name=0 rel=0 abs=0 events=0\n");
        dos_exit(1);
        return 1;
    }
    dbg_puts("VINPUT: virtio-input at ");
    dbg_dec(v->bus);
    dbg_putc(':');
    dbg_dec(v->dev);
    dbg_putc('.');
    dbg_dec(v->fn);
    dbg_puts(v->modern ? " (modern transport)" : " (legacy transport)");
    dbg_nl();

    if (vinput_init(v) < 0) {
        dbg_puts("VINPUT: bring-up failed\n");
        dbg_puts("VINPUTRESULT dev=1 name=0 rel=0 abs=0 events=0\n");
        dos_exit(1);
        return 1;
    }

    name[0] = 0;
    i = vinput_name(name, (u16)sizeof(name));
    dbg_puts("VINPUT: device name \"");
    dbg_puts(name);
    dbg_puts("\"");
    dbg_nl();

    /* the device id block: bustype/vendor/product/version, 4 words.  QEMU
     * reports product 1 for a keyboard, 2 for a mouse, 3 for a tablet, so
     * this is the machine-readable half of "what is this?" (the config
     * selectors are 0x03 = the id block, 0x11 = the event bits) */
    dbg_puts("VINPUT: devids bustype=");
    dbg_dec((u32)vinput_cfg8(VINPUT_CFG_ID_DEVIDS, 0, 9));
    dbg_puts(" vendor=");
    dbg_dec(((u32)vinput_cfg8(VINPUT_CFG_ID_DEVIDS, 0, 11) << 8) |
            (u32)vinput_cfg8(VINPUT_CFG_ID_DEVIDS, 0, 10));
    dbg_puts(" product=");
    dbg_dec(((u32)vinput_cfg8(VINPUT_CFG_ID_DEVIDS, 0, 13) << 8) |
            (u32)vinput_cfg8(VINPUT_CFG_ID_DEVIDS, 0, 12));
    dbg_nl();

    bits = vinput_probe();
    dbg_puts("VINPUT: event classes ");
    dbg_hex16((u16)bits);
    dbg_puts(" rel=");
    dbg_dec((u32)vinput_is_rel());
    dbg_puts(" abs=");
    dbg_dec((u32)vinput_is_abs());
    dbg_puts(" relbits=");
    dbg_hex32(vinput_relbits());
    dbg_puts(" absbits=");
    dbg_hex32(vinput_absbits());
    dbg_nl();

    if (vinput_is_abs()) {
        s32 mn = 0, mx = 0, res = 0;

        if (vinput_absinfo(VINPUT_ABS_X, &mn, &mx, &res) == 0) {
            dbg_puts("VINPUT: abs X ");
            dbg_dec((u32)mn);
            dbg_puts("..");
            dbg_dec((u32)mx);
            dbg_puts(" res ");
            dbg_dec((u32)res);
            dbg_nl();
        }
    }

    /* post the buffer and tell the harness we are listening: it injects the
     * events only after it sees this line, which is what makes the test
     * deterministic (an event that arrives before anything is posted is
     * dropped by the device) */
    if (vinput_post() < 0) {
        dbg_puts("VINPUT: could not post the event buffer\n");
        dbg_puts("VINPUTRESULT dev=1 name=1 rel=0 abs=0 events=0\n");
        dos_exit(1);
        return 1;
    }
    dbg_puts("VINPUT: polling\n");

    /* Poll until the interesting events have all been seen, or for 20 s.
     * (The device is polled, never interrupted: same rule as every other
     * driver here.) */
    start = ticks();
    for (;;) {
        n = vinput_poll(evs, VINPUT_MAX_EVENTS);
        if (n > 0) {
            for (i = 0; i < n; i++) {
                dbg_puts("VINPUT ");
                put_ev_name(evs[i].type, evs[i].code);
                dbg_puts(" value=");
                if (evs[i].value & 0x80000000UL) {
                    dbg_putc('-');
                    dbg_dec((u32)(-(s32)evs[i].value));
                } else {
                    dbg_dec(evs[i].value);
                }
                dbg_nl();
                total++;
                if (evs[i].type == VINPUT_EV_SYN)
                    syn++;
                if (evs[i].type == VINPUT_EV_KEY &&
                    (evs[i].code == VINPUT_BTN_LEFT ||
                     evs[i].code == VINPUT_BTN_RIGHT ||
                     evs[i].code == VINPUT_BTN_MIDDLE)) {
                    btn++;
                    if (evs[i].value)
                        saw_press = 1;
                    else
                        saw_release = 1;
                }
                if (evs[i].type == VINPUT_EV_REL && evs[i].code == VINPUT_REL_X)
                    saw_x = 1;
                if (evs[i].type == VINPUT_EV_REL && evs[i].code == VINPUT_REL_Y)
                    saw_y = 1;
                if (evs[i].type == VINPUT_EV_ABS)
                    saw_x = 1;
            }
            /* motion plus a full button cycle is what the harness injects;
             * a mouse needs all of it, a keyboard only a key or two */
            if ((saw_x && saw_y && saw_press && saw_release) ||
                (btn >= 2 && !vinput_is_rel()))
                break;
        } else {
            ms_sleep(10);
        }
        if (ms_expired(start, 20000))
            break;
    }

    dbg_puts("VINPUTRESULT dev=1 name=");
    dbg_dec((u32)(name[0] != 0));
    dbg_puts(" rel=");
    dbg_dec((u32)vinput_is_rel());
    dbg_puts(" abs=");
    dbg_dec((u32)vinput_is_abs());
    dbg_puts(" events=");
    dbg_dec((u32)total);
    dbg_puts(" syn=");
    dbg_dec((u32)syn);
    dbg_puts(" btn=");
    dbg_dec((u32)btn);
    dbg_puts(" flat=");
    dbg_hex32(flat_base_get());
    dbg_nl();
    dbg_puts("VINPUT: done\n");
    dos_exit(0);
    return 0;
}
