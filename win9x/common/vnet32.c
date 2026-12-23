/*
 * vnet32.c - virtio-net front end for the 32-bit (Windows 9x) drivers.
 *
 * The twin of dos/common/vnet.c: the same two queues (0 = receive, 1 =
 * transmit), the same 10 byte virtio_net_hdr in front of every frame in both
 * directions, and nothing negotiated that would put anything else in the way
 * (no checksum offload, no mergeable receive buffers, so the header is 10
 * bytes and not 12).
 *
 * What differs is how receive works.  The DOS packet driver posts one buffer
 * and looks at the used ring from the timer tick, because it has one client
 * and loses little.  An NDIS miniport cannot afford that: the wrapper hands
 * each frame to whichever protocols are bound, and a frame that arrives while
 * no buffer is posted is gone.  So VNET32_RX_SLOTS buffers stay posted at
 * once, each with its *own* descriptor slots, and the used entry's descriptor
 * index says which one the device filled (that is what v32_submit_at and
 * v32_poll_used exist for).
 *
 * Memory comes out of the caller's page-locked block through v32_arena: the
 * two 1024 descriptor rings these devices report are ~34K each, so with the
 * receive buffers that is why the NDIS miniport asks for 128K of shared
 * memory.
 */
#include "v9x32.h"

/* ------------------------------------------------------------------ *
 * attach: both queues, the buffers, and the MAC from configuration space
 * ------------------------------------------------------------------ */
int v32_net_attach(vnet32_t *n, vdev32_t *v)
{
    int i;

    memset32(n, 0, sizeof(*n));
    n->dev = *v;
    if (v32_q_setup(&n->dev, VNET_Q_RX, &n->dev.q[0]) < 0)
        return -1;
    if (v32_q_setup(&n->dev, VNET_Q_TX, &n->dev.q[1]) < 0)
        return -2;

    /* the transmit staging area: the 10 byte header, then the frame itself */
    n->txhdr_phys = v32_arena(16);
    n->txbuf_phys = v32_arena(VNET_FRAME_MAX + 16);
    if (!n->txhdr_phys || !n->txbuf_phys)
        return -3;

    for (i = 0; i < VNET32_RX_SLOTS; i++) {
        n->rxhdr_phys[i] = v32_arena(16);
        n->rxbuf_phys[i] = v32_arena(VNET_FRAME_MAX + 16);
        if (!n->rxhdr_phys[i] || !n->rxbuf_phys[i])
            return -4;
        n->posted[i] = 0;
    }

    v32_read_mac(&n->dev);
    return 0;
}

/* ------------------------------------------------------------------ *
 * transmit
 *
 * One device-readable chain - [ header | frame ] - copied through the staging
 * area, because an NDIS packet's buffers can be anywhere and virtio wants a
 * physical address.  The size the device can be handed is one Ethernet frame;
 * anything larger is a bug in the protocol above us and is reported rather
 * than truncated.
 * ------------------------------------------------------------------ */
int v32_net_tx(vnet32_t *n, const void *frame, u32 len)
{
    vbuf32_t bufs[2];
    u8 *hdr = (u8 *)v32_lin(n->txhdr_phys);
    u8 *buf = (u8 *)v32_lin(n->txbuf_phys);

    if (!frame || len == 0 || len > VNET_FRAME_MAX)
        return -1;
    memset32(hdr, 0, VNET_HDR_LEN);
    memcpy32(buf, frame, len);

    bufs[0].addr = n->txhdr_phys;
    bufs[0].len = VNET_HDR_LEN;
    bufs[0].writable = 0;
    bufs[1].addr = n->txbuf_phys;
    bufs[1].len = len;
    bufs[1].writable = 0;
    /* polled: the submit returns once the device has used the chain */
    return v32_submit(&n->dev, &n->dev.q[VNET_Q_TX], bufs, 2, 0);
}

/* ------------------------------------------------------------------ *
 * receive
 *
 * Slot i owns descriptors 2i and 2i+1 (header first, then the frame buffer),
 * which is why the used entry's id can be turned back into a slot number with
 * a shift.  Nothing else in this driver puts descriptors on queue 0.
 * ------------------------------------------------------------------ */
static int post_slot(vnet32_t *n, int i)
{
    vbuf32_t bufs[2];
    u8 *hdr = (u8 *)v32_lin(n->rxhdr_phys[i]);
    u16 head = (u16)(i * 2);

    memset32(hdr, 0, VNET_HDR_LEN);
    bufs[0].addr = n->rxhdr_phys[i];
    bufs[0].len = VNET_HDR_LEN;
    bufs[0].writable = 1;
    bufs[1].addr = n->rxbuf_phys[i];
    bufs[1].len = VNET_FRAME_MAX;
    bufs[1].writable = 1;
    if (v32_submit_at(&n->dev, &n->dev.q[VNET_Q_RX], head, bufs, 2))
        return -1;
    n->posted[i] = 1;
    return 0;
}

int v32_net_rx_post_all(vnet32_t *n)
{
    int i, rc = 0;

    for (i = 0; i < VNET32_RX_SLOTS; i++) {
        if (!n->posted[i] && post_slot(n, i))
            rc = -1;
    }
    return rc;
}

/* Returns the slot number (>= 0) with *frame pointing into our own receive
 * buffer and *len at the frame length, or a negative value when nothing has
 * arrived (or the entry was not one of ours).  The caller has to hand the slot
 * back with v32_net_rx_release once it is done with the data. */
int v32_net_rx_poll(vnet32_t *n, void **frame, u32 *len)
{
    u32 used_len = 0;
    u16 id = 0;
    int slot;

    if (v32_poll_used(&n->dev, &n->dev.q[VNET_Q_RX], &used_len, &id))
        return -1;
    slot = id / 2;
    if (slot < 0 || slot >= VNET32_RX_SLOTS || !n->posted[slot])
        return -2;                      /* a chain we did not post */
    n->posted[slot] = 0;
    if (used_len <= VNET_HDR_LEN) {
        /* header only (or empty): nothing to indicate, but the buffer has to
         * go back on the queue or the slot is lost */
        post_slot(n, slot);
        return -3;
    }
    n->rxbytes += used_len - VNET_HDR_LEN;
    if (frame)
        *frame = (void *)v32_lin(n->rxbuf_phys[slot]);
    if (len)
        *len = used_len - VNET_HDR_LEN;
    return slot;
}

int v32_net_rx_release(vnet32_t *n, int slot)
{
    if (slot < 0 || slot >= VNET32_RX_SLOTS)
        return -1;
    return post_slot(n, slot);
}
