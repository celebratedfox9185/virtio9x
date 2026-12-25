/*
 * vnet.c - virtio-net front end (legacy transport, no offloads).
 *
 * virtio-net has three queues, in this order for both the legacy and the 1.0
 * transport: 0 = receive, 1 = transmit, 2 = control.  We use the first two
 * and never negotiate the control queue.
 *
 * Every packet, in both directions, is preceded by a 10 byte header:
 *
 *      struct virtio_net_hdr { u8 flags; u8 gso_type; u16 hdr_len;
 *                               u16 gso_size; u16 csum_start; u16 csum_offset; }
 *
 * (12 bytes if MRG_RXBUF is negotiated - we do not negotiate it, so it is 10
 * both ways.)  With no offload features negotiated the driver fills the
 * transmit header with zeroes, which means "no checksum or segmentation help
 * needed", and the device hands us receive headers with flags = 0.
 *
 * The MAC address comes from the device configuration space (offset 0) when
 * VIRTIO_NET_F_MAC was negotiated; otherwise the caller supplies a default.
 */
#include "v9x.h"
#include "virtio.h"

#define VNET_HDR_LEN        10
#define VNET_MTU            1500
#define VNET_FRAME_MAX      (VNET_MTU + 14)

int vnet_attach(vdev_t *v)
{
    if (vq_setup(v, VNET_Q_RX, &v->q[0]) < 0)
        return -1;
    if (vq_setup(v, VNET_Q_TX, &v->q[1]) < 0) {
        vq_free(&v->q[0]);
        return -1;
    }
    v->num_queues = 2;

    /* configuration space: mac[6], then status[2] if VIRTIO_NET_F_STATUS */
    if (v->features & (1UL << VNET_F_MAC)) {
        u16 i;
        for (i = 0; i < 6; i++)
            v->mac[i] = io_inb((u16)(v->iobase + VQ_CONFIG + i));
    } else {
        static const u8 def[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
        copy_bytes(v->mac, def, 6);
    }
    v->link_up = 1;
    if (v->features & (1UL << VNET_F_STATUS))
        v->link_up = (io_inw((u16)(v->iobase + VQ_CONFIG + 6)) & 1) ? 1 : 0;

    if (dbg_level >= 2) {
        dbg_puts("  virtio-net mac ");
        {
            u16 i;
            for (i = 0; i < 6; i++) {
                dbg_hex8(v->mac[i]);
                if (i < 5)
                    dbg_putc(':');
            }
        }
        dbg_puts(" link ");
        dbg_dec(v->link_up);
        dbg_nl();
    }
    return 0;
}

/* ------------------------------------------------------------------ *
 * transmit
 *
 *   [ 10 byte header | frame ]   one device-readable chain, then the used
 *   ring tells us the device is done with it.
 * ------------------------------------------------------------------ */
int vnet_tx(vdev_t *v, rmaddr frame, u16 len)
{
    vbuf_t bufs[2];
    u8 hdr[VNET_HDR_LEN];

    if (len > VNET_FRAME_MAX)
        return -1;
    zero_bytes(hdr, VNET_HDR_LEN);
    /* the header lives in our own data segment, so its physical address is
     * stable and page aligned enough for the device */
    {
        static u8 txhdr[VNET_HDR_LEN];
        copy_bytes(txhdr, hdr, VNET_HDR_LEN);
        bufs[0].addr = OWN_PHYS(&txhdr[0]);
        bufs[0].len = VNET_HDR_LEN;
        bufs[0].writable = 0;
    }
    bufs[1].addr = phys_of(frame.seg, frame.off);
    bufs[1].len = len;
    bufs[1].writable = 0;
    return vq_submit(v, &v->q[1], bufs, 2, 0);
}

/* ------------------------------------------------------------------ *
 * receive
 *
 * The driver posts a buffer and then checks whether the device filled it.
 * "Posted" buffers live in the caller's memory; the simple two-step form
 * below (post then poll) is what the packet driver TSD uses, one buffer at a
 * time, which is enough for a 10 Mbit class device on a DOS machine.
 * ------------------------------------------------------------------ */
int vnet_rx_post(vdev_t *v, rmaddr buf)
{
    static u8 rxhdr[VNET_HDR_LEN];
    vbuf_t bufs[2];

    zero_bytes(rxhdr, VNET_HDR_LEN);
    bufs[0].addr = OWN_PHYS(&rxhdr[0]);
    bufs[0].len = VNET_HDR_LEN;
    bufs[0].writable = 1;
    bufs[1].addr = phys_of(buf.seg, buf.off);
    bufs[1].len = VNET_FRAME_MAX;
    bufs[1].writable = 1;
    /* one descriptor pair, no completion expected: the device writes into it
     * when a frame arrives, and the used ring entry tells us how much */
    return vq_submit_nowait(v, &v->q[0], bufs, 2);
}

/* Returns the number of bytes of the frame (header stripped) if a frame
 * arrived, 0 if none did, and -1 if a completion arrived that carried no frame
 * at all (only the virtio_net_hdr, which a device is allowed to report).
 *
 * The distinction matters because vq_poll_used() *consumes* the used entry:
 * after an empty completion the buffer is no longer the device's, so the caller
 * has to post it again.  A caller that cannot tell "empty" from "nothing
 * happened" never posts again and never receives another frame - which is what
 * happened here until 2026-12-25. */
int vnet_rx_poll(vdev_t *v)
{
    u32 len = 0;
    int rc = vq_poll_used(v, &v->q[0], &len);

    if (rc)
        return 0;
    if (len <= VNET_HDR_LEN)
        return -1;
    return (int)(len - VNET_HDR_LEN);
}
