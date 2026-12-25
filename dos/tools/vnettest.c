/*
 * vnettest.c - virtio-net bring-up test.
 *
 * Brings the device up, prints its MAC address, posts a receive buffer, sends
 * an ARP request for the QEMU/slirp gateway (10.0.2.2) and waits for the
 * reply.  A reply proves the whole path both ways: the transmit chain reached
 * the host stack and the receive chain delivered the answer into guest
 * memory.  Everything is printed on COM1, so a headless run can read it.
 *
 *   VNETTEST [ip]     - target IP, default 10.0.2.2 (slirp's gateway)
 */
#include "v9x.h"
#include "virtio.h"

u16 my_ds;

#define FRAME_MAX   1518
static u8 txframe[64];
static u8 rxframe[FRAME_MAX];
static u8 rxcache[FRAME_MAX];

static u8 our_ip[4] = { 10, 0, 2, 15 };     /* slirp's default guest address */

static void put_mac(u8 *m)
{
    u16 i;

    for (i = 0; i < 6; i++) {
        dbg_hex8(m[i]);
        if (i < 5)
            dbg_putc(':');
    }
}

static void put_ip(u8 *ip)
{
    dbg_dec(ip[0]);
    dbg_putc('.');
    dbg_dec(ip[1]);
    dbg_putc('.');
    dbg_dec(ip[2]);
    dbg_putc('.');
    dbg_dec(ip[3]);
}

/* Build an ARP request for "who has tpa" and hand it to the device. */
static int send_arp(vdev_t *v, u8 *target)
{
    u16 len = 60;
    u16 i;
    rmaddr frame;

    zero_bytes(txframe, (u16)sizeof(txframe));
    for (i = 0; i < 6; i++)
        txframe[i] = 0xFF;                          /* broadcast */
    for (i = 0; i < 6; i++)
        txframe[6 + i] = v->mac[i];
    txframe[12] = 0x08;                             /* ethertype ARP */
    txframe[13] = 0x06;
    txframe[14] = 0x00; txframe[15] = 0x01;         /* htype ethernet */
    txframe[16] = 0x08; txframe[17] = 0x00;         /* ptype IPv4 */
    txframe[18] = 6;                                /* hlen */
    txframe[19] = 4;                                /* plen */
    txframe[20] = 0x00; txframe[21] = 0x01;         /* op = request */
    for (i = 0; i < 6; i++)
        txframe[22 + i] = v->mac[i];                /* sender hardware */
    for (i = 0; i < 4; i++)
        txframe[28 + i] = our_ip[i];                /* sender protocol */
    for (i = 0; i < 4; i++)
        txframe[38 + i] = target[i];                /* target protocol */

    frame.seg = my_ds;
    frame.off = (u16)(u32)txframe;
    return vnet_tx(v, frame, len);
}

int main(void)
{
    vdev_t *v;
    rmaddr rxb;
    u32 waited;
    int rc, got = 0;

    my_ds = seg_ds();
    dbg_setup(0x3F8);
    dbg_level = 1;
    dbg_puts("\n===== virtio9x virtio-net test =====\n");

    /* two queues of 1024 descriptors need ~57K, so take it from DOS rather
     * than from the program's own 64K data segment */
    {
        u16 alloc_seg = 0, alloc_paras = 0;
        u16 base = dos_mem_alloc(64 * 1024 / 16, &alloc_seg, &alloc_paras);

        if (!base) {
            dbg_puts("net: cannot allocate the queue arena\n");
            return 1;
        }
        vq_set_arena(base, 65536UL);   /* 64 * 1024 would overflow a 16-bit int */
        dbg_puts("net: queue arena at ");
        dbg_hex16(base);
        dbg_nl();
    }

    vdev_scan();
    v = vdev_find_type(VTYPE_NET, 0);
    if (!v) {
        dbg_puts("net: no virtio-net function found\n");
        return 1;
    }
    vdev_dump(v);
    if (vdev_setup(v, (1UL << VNET_F_MAC) | (1UL << VNET_F_STATUS))) {
        dbg_puts("net: setup failed\n");
        return 1;
    }
    if (vnet_attach(v)) {
        dbg_puts("net: attach failed\n");
        return 1;
    }
    vdev_ready(v);
    vq_dump(v, &v->q[0]);
    vq_dump(v, &v->q[1]);
    dbg_puts("net: mac ");
    put_mac(v->mac);
    dbg_puts(" link ");
    dbg_dec(v->link_up);
    dbg_nl();

    if (xfer_chunk(my_ds, (u16)(u32)rxframe, FRAME_MAX) < 512) {
        dbg_puts("net: rx buffer crosses a segment boundary, cannot use\n");
        return 1;
    }

    rxb.seg = my_ds;
    rxb.off = (u16)(u32)rxframe;
    rc = vnet_rx_post(v, rxb);
    dbg_puts("net: rx post rc=");
    dbg_dec((u16)rc);
    dbg_nl();
    if (rc) {
        dbg_puts("net: cannot post receive buffer\n");
        return 1;
    }

    dbg_puts("net: sending ARP request for ");
    put_ip(our_ip);
    dbg_puts(" -> 10.0.2.2\n");
    rc = send_arp(v, (u8 *)"\x0a\x00\x02\x02");
    dbg_puts("net: tx rc=");
    dbg_dec((u16)rc);
    dbg_nl();
    if (rc) {
        dbg_puts("net: transmit failed\n");
        return 1;
    }

    waited = ticks();
    while (!ms_expired(waited, 5000)) {
        int n = vnet_rx_poll(v);

        if (n > 0) {
            copy_bytes(rxcache, rxframe, (u16)(n > FRAME_MAX ? FRAME_MAX : n));
            dbg_puts("net: received ");
            dbg_dec(n);
            dbg_puts(" byte frame: dst ");
            put_mac(rxcache);
            dbg_puts(" src ");
            put_mac(rxcache + 6);
            dbg_puts(" type ");
            dbg_hex8(rxcache[12]);
            dbg_hex8(rxcache[13]);
            dbg_nl();
            if (rxcache[12] == 0x08 && rxcache[13] == 0x06) {
                dbg_puts("net: ARP op=");
                dbg_dec(((u16)rxcache[20] << 8) | rxcache[21]);
                dbg_puts(" sender ");
                put_ip(rxcache + 28);
                dbg_puts(" is at ");
                put_mac(rxcache + 22);
                dbg_nl();
                if (rxcache[21] == 2) {
                    got = 1;
                    break;
                }
            }
            /* keep listening: post another buffer (an empty loop used to sit
             * here - `for (i = 0; i < 0; i++);` - which is what the
             * compiler's "comparison result always 0" was about) */
            if (vnet_rx_post(v, rxb))
                break;
        }
    }

    dbg_puts("NETRESULT tx=1 rx=");
    dbg_dec(got);
    dbg_nl();
    return got ? 0 : 1;
}
