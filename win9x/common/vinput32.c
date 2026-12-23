/*
 * vinput32.c - virtio-input front end (32-bit, Windows 9x).
 *
 * virtio-input is the odd one out: it is not a request-response device.  The
 * device keeps a queue of *events* - 8 bytes each, type / code / value, the
 * same numbering the Linux input layer uses - and the driver's job is to keep
 * buffers posted and to read what comes back:
 *
 *      queue 0 (eventq): device -> driver, one or more `virtio_input_event`s
 *                        per used entry
 *      queue 1 (statusq): driver -> device, for LED state; set up because the
 *                        device expects it to exist, nothing posted on it
 *
 * Configuration space is a small request window rather than a register block:
 * you write a selector (0 = the device's name, 1 = event bits, 2 = an absolute
 * axis's range) into the first two bytes and read the answer from offset 8.
 * That is where a mouse gets its coordinate range (min/max/res), which is what
 * turns an absolute, tablet-style device into x/y the guest can use.
 *
 * The 9x driver (win9x/input/vinput9x.c) logs the events on COM1; the DOS side
 * (the INT 33h mouse driver) will use the same front end, 16-bit, so the two
 * stay comparable like the other devices in this pack.
 */
#include "v9x32.h"

/* the event type, the event/button codes and the absolute-range structure are
 * in win9x/inc/v9x32.h (they are part of the front end's interface, and the
 * DOS side of virtio-input uses the same numbering) */

/* the configuration selectors this file uses (the window is a request/answer
 * pair, not a register block) */
#define VINPUT_CFG_ID_NAME  1
#define VINPUT_CFG_ABS_INFO 2

int v32_input_attach(vdev32_t *v)
{
    if (v32_q_setup(v, 0, &v->q[0]) < 0)       /* eventq */
        return -1;
    if (v32_q_setup(v, 1, &v->q[1]) < 0)       /* statusq */
        return -2;
    return 0;
}

/* the configuration window: write the selector, read the size, read the data.
 * Through v32_cfg_read8() so it is the same code for a legacy window and for
 * a modern device's device-configuration BAR (which is where a virtio-input
 * device lives: it has no legacy interface at all). */
static void input_select(vdev32_t *v, u8 select, u8 subsel)
{
    /* the offsets below are inside the device configuration space: 0 select,
     * 1 subsel, 2 size, 8 the 128-byte answer.  They are NOT the legacy I/O
     * window's VQ_CONFIG (0x14) base - v32_cfg_* adds that for a legacy
     * device and nothing for a modern one. */
    v32_cfg_write8(v, 0, select);
    v32_cfg_write8(v, 1, subsel);
}

int v32_input_name(vdev32_t *v, char *dst, u32 max)
{
    u32 size, i;

    input_select(v, VINPUT_CFG_ID_NAME, 0);
    size = v32_cfg_read8(v, 2);
    if (!size || size > 128)
        size = 128;
    if (size >= max)
        size = max - 1;
    for (i = 0; i < size; i++)
        dst[i] = (char)v32_cfg_read8(v, 8 + i);
    dst[size] = 0;
    return (int)size;
}

int v32_input_absinfo(vdev32_t *v, u8 axis, vinput_absinfo32_t *info)
{
    u32 i;

    input_select(v, VINPUT_CFG_ABS_INFO, axis);
    if (v32_cfg_read8(v, 2) < sizeof(*info))
        return -1;
    for (i = 0; i < sizeof(*info); i++)
        ((u8 *)info)[i] = v32_cfg_read8(v, 8 + i);
    return 0;
}

/* Post the event buffer.  One buffer, always descriptor 0 of queue 0, so any
 * used entry that comes back with id 0 belongs to us. */
int v32_input_post(vdev32_t *v, u32 buf_phys, u32 len)
{
    vbuf32_t b;

    b.addr = buf_phys;
    b.len = len;
    b.writable = 1;
    return v32_submit_at(v, &v->q[0], 0, &b, 1);
}

/* Take the events the device wrote, copy up to `max` of them into `out`, and
 * put the buffer back on the queue.  Returns the number of events, 0 when
 * nothing arrived. */
int v32_input_poll(vdev32_t *v, u32 buf_phys, u32 buflen,
                   vinput_event32_t *out, int max)
{
    u32 len = 0;
    u16 id = 0;
    u32 n, i;
    const u8 *p;

    if (v32_poll_used(v, &v->q[0], &len, &id))
        return 0;
    if (id != 0)
        return 0;                       /* not a chain we posted: skip it */
    if (len >= sizeof(vinput_event32_t)) {
        n = len / sizeof(vinput_event32_t);
        if (n > (u32)max)
            n = (u32)max;
        p = (const u8 *)v32_lin(buf_phys);
        for (i = 0; i < n; i++) {
            out[i].type = *(const u16 *)(p + i * 8 + 0);
            out[i].code = *(const u16 *)(p + i * 8 + 2);
            out[i].value = *(const u32 *)(p + i * 8 + 4);
        }
    } else {
        n = 0;
    }
    /* the device is done with it: straight back on the queue, so the next
     * event is not lost */
    v32_input_post(v, buf_phys, buflen);
    return (int)n;
}
