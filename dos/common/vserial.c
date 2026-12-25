/*
 * vserial.c - virtio-serial (console) front end for the DOS drivers.
 *
 * virtio-console is the simplest way to get bytes between guest and host with
 * no network at all: the device has two virtqueues - 0 carries host to guest,
 * 1 carries guest to host - and the payload is raw bytes: no header, no
 * framing, nothing to negotiate.  That is what makes it useful:
 *
 *      VCOPY FILE VIRTCON$        a file drop onto the host
 *      ECHO something > VIRTCON$  a log channel that needs no serial port
 *      TYPE VIRTCON$              a second console, host to guest
 *
 * Two things are specific to this front end.  A receive buffer has to be
 * posted *before* the host has anything to send, or TYPE would never see a
 * byte (the device only fills buffers the driver handed it); and the transmit
 * side has to reuse one bounce buffer, because the device reads from physical
 * memory and the caller's buffer may be anywhere.  Both are polled, like
 * everything else in this pack.
 *
 * Memory: two rings cost about 28K each, which does not fit in a DOS driver's
 * single 64K segment next to the code, so - exactly like VNET.SYS - the caller
 * takes an arena from DOS and hands it over (vq_set_arena).
 */
#include "v9x.h"
#include "virtio.h"

#define VS_TAG      "VSERIAL: "
#define VS_BUF      256

static vdev_t *vsdev;
static u8      vs_ready;
static u8      vs_rx_pending;
static u8      vs_rxbuf[VS_BUF];
static u8      vs_txbuf[VS_BUF];

int __cdecl vserial_init(vdev_t *v, u16 arena_seg, u32 arena_bytes)
{
    u32 maxports;

    if (!v)
        return -1;
    vq_set_arena(arena_seg, arena_bytes);

    if (vdev_setup(v, 0) < 0) {
        dbg_puts(VS_TAG "transport setup failed\n");
        return -1;
    }
    if (vq_setup(v, 0, &v->q[0]) < 0) {          /* host -> guest */
        dbg_puts(VS_TAG "rx queue setup failed\n");
        return -1;
    }
    if (vq_setup(v, 1, &v->q[1]) < 0) {          /* guest -> host */
        vq_free(&v->q[0]);
        dbg_puts(VS_TAG "tx queue setup failed\n");
        return -1;
    }
    v->num_queues = 2;
    vdev_ready(v);

    /* virtio_console_config: cols(2), rows(2), max_nr_ports(4), emerg_wr(4) -
     * max_nr_ports is at offset 4.  This read offset 8 until 2026-12-25, which
     * is emerg_wr (a write-only console-emergency register): QEMU answers 0,
     * the clamp below turned that into "one port", and the log was right for
     * the wrong reason.  A device that answered anything else there would have
     * reported nonsense. */
    maxports = io_ind((u16)(v->iobase + VQ_CONFIG + 4));
    if (maxports == 0 || maxports > 64)
        maxports = 1;

    vsdev = v;
    vs_ready = 1;
    vs_rx_pending = 0;
    {   /* leave a trail: the handshake and the two queues are where a console
         * driver can hang, and an empty log says nothing about which */
        u16 q0n = v->q[0].num, q1n = v->q[1].num;

        dbg_puts(VS_TAG "queues: rx num=");
        dbg_dec(q0n);
        dbg_puts(" tx num=");
        dbg_dec(q1n);
        dbg_nl();
    }

    if (dbg_level) {
        dbg_puts(VS_TAG "virtio-console ready, ");
        dbg_dec(maxports);
        dbg_puts(" port(s), queues 0/1\n");
    }
    return 0;
}

/* Post a receive buffer unless one is already outstanding. */
static int vs_post_rx(void)
{
    vbuf_t b;

    if (vs_rx_pending)
        return 0;
    b.addr = OWN_PHYS(vs_rxbuf);
    b.len = VS_BUF;
    b.writable = 1;
    if (vq_submit_nowait(vsdev, &vsdev->q[0], &b, 1) < 0)
        return -1;
    vs_rx_pending = 1;
    return 0;
}

/* Copy out whatever the host sent, if anything: polled, one look.  Returns the
 * number of bytes copied, 0 when there is nothing, -1 on an error. */
int __cdecl vserial_read(void *dst, u16 max)
{
    u32 len = 0;

    if (!vs_ready)
        return -1;
    if (!vs_rx_pending)
        vs_post_rx();
    if (vq_poll_used(vsdev, &vsdev->q[0], &len))
        return 0;
    if (len > max)
        len = max;
    copy_bytes(dst, vs_rxbuf, (u16)len);
    vs_rx_pending = 0;                  /* the buffer is ours to post again */
    return (int)len;
}

/* Send bytes to the host and wait for the device to take them. */
int __cdecl vserial_write(const void *src, u16 len)
{
    vbuf_t b;
    const u8 *p = (const u8 *)src;

    if (!vs_ready)
        return -1;
    while (len) {
        u16 n = len > VS_BUF ? VS_BUF : len;

        copy_bytes(vs_txbuf, p, n);
        b.addr = OWN_PHYS(vs_txbuf);
        b.len = n;
        b.writable = 0;
        if (vq_submit(vsdev, &vsdev->q[1], &b, 1, 0) < 0) {
            dbg_puts(VS_TAG "tx failed\n");
            return -1;
        }
        p += n;
        len = (u16)(len - n);
    }
    return 0;
}

vdev_t *__cdecl vserial_device(void)
{
    return vsdev;
}
