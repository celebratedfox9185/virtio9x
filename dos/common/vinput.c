/*
 * vinput.c - virtio-input front end for DOS (16-bit).
 *
 * virtio-input is not a request/response device: the device keeps a queue of
 * *events* - 8 bytes each, type / code / value, the same numbering the Linux
 * input layer uses - and the driver's job is to keep a buffer posted and to
 * read what came back:
 *
 *      queue 0 (eventq):  device -> driver, one or more events per used entry
 *      queue 1 (statusq): driver -> device, for LED state on a keyboard.  Set
 *                         up because the device expects the queue to exist;
 *                         nothing is ever posted on it.
 *
 * The device specific configuration space is a request window rather than a
 * register block: the driver writes a selector (1 = the device's name, 2 =
 * an absolute axis's range, 0x11 = the event bits it supports) plus a
 * sub-selector, reads a length, and then reads the answer at offset 8.  That
 * is where a tablet's coordinate range comes from - and it is how a driver
 * tells a mouse from a tablet from a keyboard, which matters because a mouse
 * delivers EV_REL (a delta) and a tablet EV_ABS (a position).
 *
 * virtio-input is modern-only (QEMU: 1af4:1052 with disable-legacy=on), so
 * this front end is the first user of the DOS virtio 1.0 transport
 * (dos/common/virtio1.c) and of the unreal-mode window above 1 MB
 * (dos/common/flat16.asm) it needs.
 *
 * The same front end serves the test tool (dos/tools/vinput.c -> VINPUT.EXE,
 * which prints what it receives) and the INT 33h mouse driver
 * (dos/input/vmouse_tsr.c -> VMOUSE.EXE), so the two cannot disagree about
 * what the device said.
 */
#include "v9x.h"
#include "virtio.h"

#define VINPUT_NAME_LEN     128

/* The configuration selectors (the virtio-input spec's numbering, which is
 * also what QEMU's virtio-input-hid.c answers to).  Note the two that are
 * easy to get wrong: the absolute axis range is 0x12 (not 2 - that is the
 * serial number string) and EV_BITS is answered *per event type* through
 * subsel, so "does this device report EV_REL?" is select 0x11 subsel 2 and
 * the answer is the bitmap of REL_* codes, with a length of 0 when the
 * device does not report that class of event at all. */
#define VINPUT_CFG_ID_NAME      1
#define VINPUT_CFG_ID_SERIAL    2
#define VINPUT_CFG_ID_DEVIDS    3
#define VINPUT_CFG_PROP_BITS    0x10
#define VINPUT_CFG_EVBITS       0x11
#define VINPUT_CFG_ABS_INFO     0x12

static vdev_t *idev;
static u8      i_ok;
static u8      i_rel;               /* the device reports EV_REL (a mouse) */
static u8      i_abs;               /* ... or EV_ABS (a tablet) */
static u8      i_key;               /* ... and EV_KEY (buttons/keys) */
static u32     i_relbits;
static u32     i_absbits;

/* The event buffers the device writes into, one per posted descriptor.
 *
 * The layout matters and is not what one would guess: the device pops *one
 * queue element per event*, not one per report.  A mouse report is two
 * events (EV_REL X and the EV_SYN the device adds), so a driver that posts a
 * single buffer has its whole report dropped - QEMU's virtio_input_send()
 * pops an element per queued event, and if any pop fails it un-pops all of
 * them and the report is gone (that is the virtio_input_queue_full trace).
 * Sixteen descriptors are posted for that reason: a report plus a burst of
 * movement fits with room to spare, and each buffer is one event long, which
 * is all the device ever writes into one (iov_from_buf at offset 0).
 *
 * The buffers are in our own data segment - resident for a driver and for a
 * TSR alike - and DOS conventional memory is identity mapped, so the
 * physical address the descriptor needs is the linear one. */
#define VINPUT_BUFS     16
#define VINPUT_EV_SIZE  8

static u8 evbuf[VINPUT_BUFS * VINPUT_EV_SIZE];


int __cdecl vinput_ready(void)
{
    return i_ok;
}

/* the configuration window: write the selector, read the length, then read */
static void input_select(u8 select, u8 subsel)
{
    if (idev->modern) {
        vdev1_cfg_write8(idev, 0, select);
        vdev1_cfg_write8(idev, 1, subsel);
    } else {
        /* a legacy virtio-input does not exist in QEMU, but a transitional
         * one would keep the same block after the windows in BAR0 */
        io_outb((u16)(idev->iobase + VQ_CONFIG + 0), select);
        io_outb((u16)(idev->iobase + VQ_CONFIG + 1), subsel);
    }
}

static u8 input_cfg8(u16 off)
{
    if (idev->modern)
        return vdev1_cfg_read8(idev, off);
    return io_inb((u16)(idev->iobase + VQ_CONFIG + off));
}

/* ------------------------------------------------------------------ *
 * bring-up
 * ------------------------------------------------------------------ */
int __cdecl vinput_init(vdev_t *v)
{
    if (!v)
        return -1;
    idev = v;
    i_rel = 0;
    i_abs = 0;

    if (v->modern) {
        if (vdev1_setup(v, 0) < 0) {
            dbg_puts("VINPUT: the modern transport did not come up\n");
            return -1;
        }
    } else {
        if (vdev_setup(v, 0) < 0) {
            dbg_puts("VINPUT: the legacy transport did not come up\n");
            return -1;
        }
    }

    if (v->modern) {
        if (vq1_setup(v, 0, &v->q[0]) < 0) {
            dbg_puts("VINPUT: eventq setup failed\n");
            return -1;
        }
        if (vq1_setup(v, 1, &v->q[1]) < 0) {
            dbg_puts("VINPUT: statusq setup failed\n");
            return -1;
        }
    } else {
        if (vq_setup(v, 0, &v->q[0]) < 0) {
            dbg_puts("VINPUT: eventq setup failed\n");
            return -1;
        }
        if (vq_setup(v, 1, &v->q[1]) < 0) {
            dbg_puts("VINPUT: statusq setup failed\n");
            return -1;
        }
    }
    v->num_queues = 2;

    if (v->modern)
        vdev1_ready(v);
    else
        vdev_ready(v);

    zero_bytes(evbuf, (u16)sizeof(evbuf));
    i_ok = 1;
    return 0;
}

/* ------------------------------------------------------------------ *
 * what kind of device is this, and what does it call itself
 * ------------------------------------------------------------------ */
int __cdecl vinput_name(char *dst, u16 max)
{
    u16 size, i;

    if (!i_ok || !dst || !max)
        return -1;                      /* max == 0 used to underflow below */
    input_select(VINPUT_CFG_ID_NAME, 0);
    size = input_cfg8(2);
    if (!size)
        return -1;
    if (size > VINPUT_NAME_LEN)
        size = VINPUT_NAME_LEN;
    if (size >= max)
        size = (u16)(max - 1);
    for (i = 0; i < size; i++)
        dst[i] = (char)input_cfg8((u16)(8 + i));
    dst[size] = 0;
    return (int)size;
}

/* the raw configuration window, for whatever this front end does not wrap */
u8 __cdecl vinput_cfg8(u8 select, u8 subsel, u16 off)
{
    if (!i_ok)
        return 0;
    input_select(select, subsel);
    return input_cfg8(off);
}

/* What kind of device is this?  Two questions, one per event class the
 * device might report, each asked through subsel: a mouse reports EV_REL (and
 * for a wheel, REL_WHEEL in the second byte of the bitmap), a tablet reports
 * EV_ABS as well as the wheel's EV_REL, a keyboard only EV_KEY/EV_LED.  The
 * length of the answer is what says supported: an unsupported class has no
 * configuration entry at all, so the device answers a zero length. */
u32 __cdecl vinput_evbits(u8 evtype, u32 *out)
{
    u32 size, i, bits = 0;

    if (!i_ok)
        return 0;
    input_select(VINPUT_CFG_EVBITS, evtype);
    size = input_cfg8(2);
    if (size > 32)
        size = 32;
    for (i = 0; i < size; i++) {
        /* bit (n % 8) of byte n; a bitmap wider than a byte (the keyboard's
         * EV_KEY codes go up to BTN_* and KEY_*) is truncated to the first
         * byte here, which is all a mouse driver needs */
        if (i < 4)
            bits |= (u32)input_cfg8((u16)(8 + i)) << (8 * i);
    }
    if (out)
        *out = bits;
    return size;
}

u32 __cdecl vinput_relbits(void)
{
    return i_relbits;
}

u32 __cdecl vinput_absbits(void)
{
    return i_absbits;
}

int __cdecl vinput_probe(void)
{
    u32 bits = 0;

    if (!i_ok)
        return -1;
    if (vinput_evbits(VINPUT_EV_REL, &bits) > 0) {
        i_rel = 1;
        i_relbits = bits;
    }
    if (vinput_evbits(VINPUT_EV_ABS, &bits) > 0) {
        i_abs = 1;
        i_absbits = bits;
    }
    if (vinput_evbits(VINPUT_EV_KEY, &bits) == 0)
        i_key = 0;
    else
        i_key = 1;
    return (int)((i_rel ? 1 : 0) | (i_abs ? 2 : 0) | (i_key ? 4 : 0));
}

int __cdecl vinput_is_rel(void)
{
    return i_rel;
}

int __cdecl vinput_is_abs(void)
{
    return i_abs;
}

/* the absolute axis range: min/max/value/fuzz/flat/res, 4 bytes each.  A
 * tablet is only usable when the driver knows its max. */
int __cdecl vinput_absinfo(u8 axis, s32 *min, s32 *max, s32 *res)
{
    u32 i;

    if (!i_ok)
        return -1;
    input_select(VINPUT_CFG_ABS_INFO, axis);
    if (input_cfg8(2) < sizeof(s32) * 5)
        return -1;
    {
        u32 v[5];

        for (i = 0; i < 5; i++) {
            u16 o = (u16)(8 + i * 4);

            v[i] = (u32)input_cfg8(o) | ((u32)input_cfg8((u16)(o + 1)) << 8) |
                   ((u32)input_cfg8((u16)(o + 2)) << 16) |
                   ((u32)input_cfg8((u16)(o + 3)) << 24);
        }
        *min = (s32)v[0];
        *max = (s32)v[1];
        *res = (s32)v[4];
    }
    return 0;
}

/* ------------------------------------------------------------------ *
 * posting and polling the event queue
 *
 * One buffer always sits at descriptor 0 of queue 0, so any used entry that
 * comes back with id 0 is ours.  The device is done with the buffer when the
 * used entry appears; it goes straight back on the queue, so an event that
 * arrives while the driver is busy is not lost.
 * ------------------------------------------------------------------ */
/* post descriptor `slot` with its own one-event buffer */
static int post_slot(u16 slot)
{
    vbuf_t b;

    b.addr = OWN_PHYS(evbuf) + (u32)slot * VINPUT_EV_SIZE;
    b.len = VINPUT_EV_SIZE;
    b.writable = 1;
    if (idev->modern)
        return vq1_submit_at(idev, &idev->q[0], slot, &b, 1);
    return vq_submit_nowait(idev, &idev->q[0], &b, 1);
}

/* post every slot: the device takes one element per event, so a report (an
 * EV_REL pair plus its EV_SYN) needs two of them live at once */
int __cdecl vinput_post(void)
{
    u16 i;

    if (!i_ok)
        return -1;
    zero_bytes(evbuf, (u16)sizeof(evbuf));
    for (i = 0; i < VINPUT_BUFS; i++) {
        if (post_slot(i) < 0)
            return -1;
    }
    return 0;
}

static void ev_from(const u8 *p, vinput_event *e)
{
    e->type  = (u16)(p[0] | ((u16)p[1] << 8));
    e->code  = (u16)(p[2] | ((u16)p[3] << 8));
    e->value = (u32)p[4] | ((u32)p[5] << 8) | ((u32)p[6] << 16) |
               ((u32)p[7] << 24);
}

/* Drain what the device has finished with.  One used entry per event, each
 * naming the descriptor (and so the buffer) it belongs to; a buffer is
 * posted again straight away, which is what keeps a burst from being cut. */
int __cdecl vinput_poll(vinput_event *out, int max)
{
    u32 len = 0;
    u16 id = 0;
    int n = 0;

    if (!i_ok)
        return -1;
    while (n < max) {
        if (idev->modern) {
            if (vq1_poll_used(idev, &idev->q[0], &len, &id) < 0)
                break;
        } else {
            if (vq_poll_used(idev, &idev->q[0], &len) < 0)
                break;
            id = 0;
        }
        if (id >= VINPUT_BUFS)
            continue;                   /* not a slot we posted */
        if (len >= VINPUT_EV_SIZE)
            ev_from(evbuf + (u16)id * VINPUT_EV_SIZE, &out[n++]);
        post_slot(id);
    }
    return n;
}
