/*
 * vserial32.c - virtio-console / virtio-serial front end (32-bit, Windows 9x).
 *
 * The twin of dos/common/vserial.c.  A virtio console device is the simplest
 * virtio device there is: two queues, 0 for host -> guest and 1 for guest ->
 * host, and *raw bytes* - no header in front of the data, no request format,
 * nothing to negotiate beyond the queue sizes.  A virtio-serial device has a
 * control queue and a port list; we do not use the control queue (a guest that
 * never sends a control message simply sees the ports the host configured),
 * and the port list in configuration space says how many ports there are,
 * which is all the "virtio-serial and virtio-console" distinction comes down
 * to for a driver that just wants a byte pipe.
 *
 * Receive: one buffer stays posted, so a line the host sends while nobody is
 * looking is waiting in the used ring when the guest reads.  The buffer is the
 * caller's, named by physical address - the driver owns the page-locked block.
 */
#include "v9x32.h"

int v32_console_attach(vdev32_t *v)
{
    if (v32_q_setup(v, VCON_Q_RX, &v->q[0]) < 0)
        return -1;
    if (v32_q_setup(v, VCON_Q_TX, &v->q[1]) < 0)
        return -2;
    return 0;
}

/* Post the receive buffer (chain of one descriptor, always descriptor 0 of
 * queue 0, so any used entry on that queue belongs to us). */
int v32_console_post(vdev32_t *v, u32 rxbuf_phys, u32 len)
{
    vbuf32_t b;

    b.addr = rxbuf_phys;
    b.len = len;
    b.writable = 1;
    return v32_submit_at(v, &v->q[VCON_Q_RX], 0, &b, 1);
}

/* Poll for host -> guest bytes; returns how many were copied into dst (0 when
 * there were none), and re-posts the buffer when data did arrive. */
int v32_console_read(vdev32_t *v, u32 rxbuf_phys, void *dst, u32 max)
{
    u32 len = 0;
    u16 id = 0;

    if (v32_poll_used(v, &v->q[VCON_Q_RX], &len, &id))
        return 0;
    if (id != 0)
        return 0;                       /* not our chain */
    if (len > max)
        len = max;
    if (len)
        memcpy32(dst, (const void *)v32_lin(rxbuf_phys), len);
    /* the device is done with the buffer, so it goes straight back on the
     * queue with the length it was posted with */
    v32_console_post(v, rxbuf_phys, max);
    return (int)len;
}

/* Guest -> host.  The bytes are copied through a staging buffer inside the
 * page-locked block so the device sees a physical address. */
int v32_console_write(vdev32_t *v, const void *src, u32 len)
{
    static u32 stage_phys;
    vbuf32_t b;
    u8 *stage;

    if (!stage_phys) {
        stage_phys = v32_arena(1024);
        if (!stage_phys)
            return -1;
    }
    if (!len || len > 1024)
        return -1;
    stage = (u8 *)v32_lin(stage_phys);
    memcpy32(stage, src, len);
    b.addr = stage_phys;
    b.len = len;
    b.writable = 0;
    return v32_submit(v, &v->q[VCON_Q_TX], &b, 1, 0);
}
