/*
 * vnet9x.c - virtio-net as a Windows 95/98/Me NDIS 4.0 miniport.
 *
 * The 9x twin of dos/net/vnet_drv.c (the DOS Crynwr packet driver), and the
 * first network driver in the pack that the NDIS wrapper itself loads: the
 * file is a PE32 image (subsystem native, one exported DriverEntry, its
 * imports resolved by name from NDIS.SYS) which is exactly what every in-box
 * NIC driver on the Windows 98 SE CD is - see docs/net-9x.md, which is also
 * where the two 9x-specific interface facts (the wrapper's `NdisInitialize-
 * Wrapper` and the EthFilter-based way of indicating receive) are written up,
 * with the evidence: tools/peimport.py on the shipping drivers.
 *
 * Structure:
 *
 *   DriverEntry      NdisInitializeWrapper -> NdisMRegisterMiniport (NDIS 4.0)
 *   Initialize       find the virtio-net function, take 128K of page-locked
 *                    shared memory for the two virtqueues and the buffers,
 *                    register our context, start the poll timer
 *   Tick (timer)     poll the receive queue, hand every frame up with
 *                    EthFilterDprIndicateReceive, check the link, re-arm
 *   Send/SendPackets copy the packet's buffer chain into one contiguous frame
 *                    and put it on the transmit queue (polled: the request is
 *                    complete when the handler returns, which is why the
 *                    driver needs no interrupt and no ISR)
 *   TransferData     serve the rest of a frame a protocol asked to look at in
 *                    more detail than our lookahead
 *   Query/Set        the OIDs an Ethernet protocol stack actually asks for
 *
 * Why polled: it is the rule the whole pack follows.  NDIS 4.0 on 9x is happy
 * with a miniport that never registers an interrupt (nothing in the interface
 * requires NdisMRegisterInterrupt), and a machine whose PCI interrupt router
 * was left unprogrammed - 86Box, some real BIOSes, q35 with a lazy firmware -
 * then still works.  The timer is NDIS's own (NdisMInitializeTimer /
 * NdisSetTimer), which is what the era's drivers used for housekeeping; the
 * interval is one tick per 10 ms, and the receive path is a loop over the used
 * ring, so a burst of frames is not lost.
 */
#include "ndis4x.h"

#define VNET9X_MEM_SIZE     (128 * 1024)
#define VNET9X_TICK_MS      10
#define VNET9X_MAX_FRAME    VNET_FRAME_MAX
#define VNET9X_HDR_SIZE     14          /* the 802.3 header NDIS is told about */
#define VNET9X_MCAST_MAX    32          /* addresses we will accept */
#define VNET9X_RX_FRAMES    4           /* received frames kept for TransferData */

typedef struct _VNET9X_ADAPTER {
    NDIS_HANDLE         handle;         /* the wrapper's adapter handle */
    vnet32_t            net;
    void               *mem;            /* page locked shared memory */
    u32                 mem_phys;
    NDIS_MINIPORT_TIMER timer;
    u8                  timer_up;
    u8                  link;           /* last link state we told NDIS about */
    u8                  mac[6];
    u8                  txframe[VNET9X_MAX_FRAME + 16];
    /* Received frames, one per indication slot: a protocol that asked for less
     * lookahead than the frame is long calls MiniportTransferData afterwards,
     * and with one "current frame" the second indication overwrote the first
     * one's bytes - so TransferData served the wrong frame.  The slot index is
     * what the indication carries as its MacReceiveContext. */
    u8                  frames[VNET9X_RX_FRAMES][VNET9X_MAX_FRAME + 16];
    u32                 frame_len[VNET9X_RX_FRAMES];
    u32                 frame_next;
    u32                 filter;         /* OID_GEN_CURRENT_PACKET_FILTER */
    u32                 lookahead;      /* OID_GEN_CURRENT_LOOKAHEAD */
    u8                  mcast[VNET9X_MCAST_MAX * 6];
    u32                 mcast_n;
    u32                 tx_ok, tx_err, rx_ok, rx_err, rx_nobuf;
    u8                  up;
} VNET9X_ADAPTER;

/* one adapter, and 9x's NDIS hands a miniport one device node at a time: a
 * second virtio-net function would need the structure arrayed, which the log
 * line in Initialize makes visible */
static VNET9X_ADAPTER vnet9x;

/* ------------------------------------------------------------------ *
 * the COM1 log, so the headless rig can read what the driver did
 * (the same helpers vscsi9x.c uses: the port instructions are in the core)
 * ------------------------------------------------------------------ */
void v9x_log(const char *s)
{
    while (*s) {
        int guard = 100000;

        while (!(x_inb(0x3FD) & 0x20) && guard--)
            ;
        x_outb(0x3F8, (u8)*s++);
    }
}

static void loghex(u32 v, int digits)
{
    char b[9];
    int i;

    for (i = 0; i < digits; i++) {
        u32 d = (v >> ((digits - 1 - i) * 4)) & 0xF;

        b[i] = (char)(d < 10 ? '0' + d : 'A' + (d - 10));
    }
    b[digits] = 0;
    v9x_log(b);
}

static void logmac(const u8 *m)
{
    int i;

    for (i = 0; i < 6; i++) {
        loghex(m[i], 2);
        if (i < 5)
            v9x_log(":");
    }
}

/* ------------------------------------------------------------------ *
 * registry: what the .INF's device node carries
 *
 * A 9x NIC's node has the resources in it (the INF writes IoBaseAddress and
 * InterruptNumber, and the wrapper hands them to the miniport as configuration
 * keywords), plus PlatformType, which is 1 on Chicago and is how a driver
 * built for both tells the two apart.  The I/O base is read and logged rather
 * than used: the transport finds the function itself (and can assign a BAR the
 * firmware left unset), which is what the DOS drivers do too.
 * ------------------------------------------------------------------ */
static void ndis_kw(PNDIS_STRING s, USHORT *buf, const char *name)
{
    int i = 0;

    while (name[i] && i < 32) {
        buf[i] = (USHORT)(unsigned char)name[i];
        i++;
    }
    s->Length = (USHORT)(i * sizeof(USHORT));
    s->MaximumLength = s->Length;
    s->Buffer = buf;
}

static u32 read_reg_u32(NDIS_HANDLE cfg, const char *name, u32 deflt)
{
    USHORT kw[40];
    NDIS_STRING key;
    NDIS_STATUS st = 0;
    PNDIS_CONFIGURATION_PARAMETER param = 0;

    ndis_kw(&key, kw, name);
    NdisReadConfiguration(&st, &param, cfg, &key, NdisParameterHexInteger);
    if (st == NDIS_STATUS_SUCCESS && param)
        return (u32)param->ParameterData.IntegerData;
    return deflt;
}

/* ------------------------------------------------------------------ *
 * receive: one frame at a time, through the Ethernet filter
 *
 * The frame is first copied into the adapter's own buffer, and *every* pointer
 * the indication carries is that copy.  Two reasons, and the second one is the
 * one that was wrong here until 2026-12-25:
 *
 *   * MiniportTransferData: the Dpr indication copies the lookahead into
 *     whichever protocols are bound, but a protocol that asked for less
 *     lookahead than the frame is long calls TransferData afterwards for the
 *     rest, and by then the receive buffer has already gone back on the
 *     queue;
 *   * the device's receive buffer itself: poll_receive() releases the slot the
 *     moment this function returns, which hands the descriptor back to the
 *     device - so a pointer into it is memory the device is free to overwrite
 *     (and does, on the next frame of the same poll loop).  The indication was
 *     passed `frame` rather than the copy it had just made, so the address and
 *     header pointers the filter and the protocols get pointed at memory that
 *     belonged to the device again.  Nothing about the copy was used.
 * ------------------------------------------------------------------ */
static void indicate_frame(VNET9X_ADAPTER *a, u8 *frame, u32 len)
{
    PVOID filter = NDIS9X_ETH_FILTER(a->handle);
    u32 slot = a->frame_next;
    PCHAR buf;

    if (len > VNET9X_MAX_FRAME)
        len = VNET9X_MAX_FRAME;
    buf = (PCHAR)a->frames[slot];
    memcpy32(buf, frame, len);
    a->frame_len[slot] = len;
    a->frame_next = (slot + 1) % VNET9X_RX_FRAMES;
    a->rx_ok++;

    /* Address, HeaderBuffer and LookaheadBuffer are all inside the copy, and
     * HeaderBufferSize is the 802.3 header the protocols are told about.  The
     * receive context is this frame's slot (1-based, so it is never a NULL
     * handle): it is what MiniportTransferData is handed back when a protocol
     * wants the rest of *this* frame. */
    EthFilterDprIndicateReceive(filter, (NDIS_HANDLE)(u32)(slot + 1),
                                buf, buf, VNET9X_HDR_SIZE, buf, len, len);
}

static void Vnet9xTick(PVOID sys1, PVOID context, PVOID sys2, PVOID sys3);

/* ------------------------------------------------------------------ *
 * the adapter's receive poll and the link state
 * ------------------------------------------------------------------ */
static void poll_receive(VNET9X_ADAPTER *a)
{
    void *frame = 0;
    u32 len = 0;
    int slot;
    u32 n = 0;

    for (;;) {
        slot = v32_net_rx_poll(&a->net, &frame, &len);
        if (slot < 0) {
            /* -3 is a completion that carried only the virtio_net_hdr (the
             * front end has already re-posted that slot); the old loop's
             * `>= 0` condition could never see it, so the counter stayed 0 */
            if (slot == -3)
                a->rx_err++;
            break;
        }
        indicate_frame(a, (u8 *)frame, len);
        v32_net_rx_release(&a->net, slot);
        if (++n > 32)
            break;                      /* leave the rest for the next tick */
    }
    if (n)
        EthFilterDprIndicateReceiveComplete(NDIS9X_ETH_FILTER(a->handle));
}

static void Vnet9xTick(PVOID sys1, PVOID context, PVOID sys2, PVOID sys3)
{
    VNET9X_ADAPTER *a = (VNET9X_ADAPTER *)context;

    (VOID)sys1;
    (VOID)sys2;
    (VOID)sys3;
    if (!a || !a->up)
        return;

    poll_receive(a);

    /* the device config space has the link bit (VIRTIO_NET_F_STATUS) */
    {
        u8 link = a->net.dev.link_up;

        v32_read_mac(&a->net.dev);      /* refreshes link_up as well */
        if (a->net.dev.link_up != link) {
            v9x_log(a->net.dev.link_up ? "VNET9X: link up\r\n"
                                       : "VNET9X: link down\r\n");
            NdisMIndicateStatus(a->handle,
                                a->net.dev.link_up ? NDIS_STATUS_MEDIA_CONNECT
                                                   : NDIS_STATUS_MEDIA_DISCONNECT,
                                0, 0);
            NdisMIndicateStatusComplete(a->handle);
        }
        a->link = a->net.dev.link_up;
    }

    /* re-arm: the miniport timer is one-shot, which is the only form NDIS 4.0
     * on 9x has (NdisMSetPeriodicTimer arrived with NDIS 5) */
    NdisSetTimer(&a->timer, VNET9X_TICK_MS);
}

/* ------------------------------------------------------------------ *
 * transmit
 * ------------------------------------------------------------------ */
/* Copy a packet's buffer chain into one contiguous frame.  The chain is walked
 * through NDIS_BUFFER's Next pointer and NdisQueryBuffer - the two things the
 * in-box 9x drivers use as well (they import NdisQueryBuffer). */
static u32 packet_to_frame(PNDIS_PACKET packet, u8 *dst, u32 max)
{
    PNDIS_BUFFER buf = 0;
    u32 total = 0;

    NdisQueryPacket(packet, 0, 0, &buf, 0);
    while (buf) {
        PVOID va = 0;
        UINT len = 0;

        NdisQueryBuffer(buf, &va, &len);
        if (va && len) {
            if (total + len > max)
                return 0;               /* too large: report, never truncate */
            memcpy32(dst + total, va, len);
            total += len;
        }
        buf = buf->Next;
    }
    return total;
}

static NDIS_STATUS send_one(VNET9X_ADAPTER *a, PNDIS_PACKET packet)
{
    u32 len = packet_to_frame(packet, a->txframe, VNET9X_MAX_FRAME);

    if (!len) {
        a->tx_err++;
        return NDIS_STATUS_FAILURE;
    }
    if (v32_net_tx(&a->net, a->txframe, len)) {
        a->tx_err++;
        return NDIS_STATUS_FAILURE;
    }
    a->tx_ok++;
    return NDIS_STATUS_SUCCESS;
}

/* The single-packet send.
 *
 * The polled design is why this returns a *final* status and does not call
 * NdisMSendComplete: on 9x, MiniportSend returning something other than
 * NDIS_STATUS_PENDING means the packet is already done, and the protocol is
 * the one that runs its own completion - which is exactly what Microsoft's own
 * NDIS 3.1+ protocol sample does, and it is in this DDK:
 *
 *     NdisSend( &Status, Open->AdapterHandle, pPacket );
 *     if ( Status != NDIS_STATUS_PENDING )
 *         //  The send didn't pend so call the completion handler now
 *         PacketSendComplete( Open, pPacket, Status );
 *     -- SRC/NET/NDIS3/PACKET/VXD/WRITE.C (the 98 DDK's NET_DDK.CAB)
 *
 * so a NdisMSendComplete *here* would complete the same packet twice.  It is
 * the packet-array path below that has to complete every packet itself: a
 * SendPackets handler returns no status at all.  (This was reviewed rather
 * than assumed on 2026-12-25; the receive side of this file had a real bug of
 * its own, see indicate_frame().) */
static NDIS_STATUS Vnet9xSend(NDIS_HANDLE context, PNDIS_PACKET packet,
                              UINT flags)
{
    VNET9X_ADAPTER *a = (VNET9X_ADAPTER *)context;

    (VOID)flags;
    if (!a->up)
        return NDIS_STATUS_FAILURE;
    return send_one(a, packet);
}

static void Vnet9xSendPackets(NDIS_HANDLE context, PPNDIS_PACKET packets,
                              UINT count)
{
    VNET9X_ADAPTER *a = (VNET9X_ADAPTER *)context;
    UINT i;

    for (i = 0; i < count; i++) {
        NDIS_STATUS st = a->up ? send_one(a, packets[i])
                               : NDIS_STATUS_FAILURE;

        /* a SendPackets handler has no return value, so each packet is
         * completed here (the wrapper expects exactly one completion) */
        NdisMSendComplete(a->handle, packets[i], st);
    }
}

static NDIS_STATUS Vnet9xTransferData(PNDIS_PACKET packet,
                                      PUINT bytes_transferred,
                                      NDIS_HANDLE context,
                                      NDIS_HANDLE receive_context,
                                      UINT byte_offset,
                                      UINT bytes_to_transfer)
{
    VNET9X_ADAPTER *a = (VNET9X_ADAPTER *)context;
    PNDIS_BUFFER buf = 0;
    u32 left = bytes_to_transfer;
    u32 done = 0;
    u32 slot = (u32)receive_context;

    *bytes_transferred = 0;
    /* the slot the indication for *this* packet carried (see indicate_frame),
     * not a single global "current frame" */
    if (!slot || slot > VNET9X_RX_FRAMES)
        return NDIS_STATUS_FAILURE;
    slot--;
    if (!a->frame_len[slot] || byte_offset >= a->frame_len[slot])
        return NDIS_STATUS_FAILURE;

    NdisQueryPacket(packet, 0, 0, &buf, 0);
    while (buf && left) {
        PVOID va = 0;
        UINT len = 0;

        NdisQueryBuffer(buf, &va, &len);
        if (va && len) {
            u32 n = len;

            if (n > left)
                n = left;
            if (byte_offset + done + n > a->frame_len[slot])
                n = a->frame_len[slot] - (byte_offset + done);
            memcpy32(va, a->frames[slot] + byte_offset + done, n);
            done += n;
            left -= n;
        }
        buf = buf->Next;
    }
    *bytes_transferred = done;
    return done ? NDIS_STATUS_SUCCESS : NDIS_STATUS_FAILURE;
}

/* ------------------------------------------------------------------ *
 * OIDs
 * ------------------------------------------------------------------ */
static ULONG supported_list[] = {
    OID_GEN_SUPPORTED_LIST, OID_GEN_HARDWARE_STATUS, OID_GEN_MEDIA_SUPPORTED,
    OID_GEN_MEDIA_IN_USE, OID_GEN_MAXIMUM_LOOKAHEAD, OID_GEN_MAXIMUM_FRAME_SIZE,
    OID_GEN_LINK_SPEED, OID_GEN_TRANSMIT_BUFFER_SPACE,
    OID_GEN_RECEIVE_BUFFER_SPACE, OID_GEN_TRANSMIT_BLOCK_SIZE,
    OID_GEN_RECEIVE_BLOCK_SIZE, OID_GEN_VENDOR_ID, OID_GEN_VENDOR_DESCRIPTION,
    OID_GEN_CURRENT_PACKET_FILTER, OID_GEN_CURRENT_LOOKAHEAD,
    OID_GEN_DRIVER_VERSION, OID_GEN_MAXIMUM_TOTAL_SIZE, OID_GEN_MAC_OPTIONS,
    OID_GEN_MEDIA_CONNECT_STATUS, OID_GEN_MAXIMUM_SEND_PACKETS,
    OID_GEN_VENDOR_DRIVER_VERSION, OID_GEN_XMIT_OK, OID_GEN_RCV_OK,
    OID_GEN_XMIT_ERROR, OID_GEN_RCV_ERROR, OID_GEN_RCV_NO_BUFFER,
    OID_802_3_PERMANENT_ADDRESS, OID_802_3_CURRENT_ADDRESS,
    OID_802_3_MULTICAST_LIST, OID_802_3_MAXIMUM_LIST_SIZE,
    0
};

/* ------------------------------------------------------------------ *
 * transmit
 * ------------------------------------------------------------------ */

static char vendor_desc[] = "virtio9x virtio-net NDIS 4.0 miniport";

static NDIS_STATUS Vnet9xQueryInformation(NDIS_HANDLE context, ULONG oid,
                                          PVOID buf, ULONG buflen,
                                          PULONG written, PULONG needed)
{
    VNET9X_ADAPTER *a = (VNET9X_ADAPTER *)context;
    ULONG v = 0;
    u32 n = 4;

    *written = 0;
    *needed = 0;
    if (!buf)
        return NDIS_STATUS_INVALID_DATA;

    switch (oid) {
    case OID_GEN_SUPPORTED_LIST:
        *needed = sizeof(supported_list);
        if (buflen < sizeof(supported_list))
            return NDIS_STATUS_BUFFER_TOO_SHORT;
        memcpy32(buf, supported_list, sizeof(supported_list));
        *written = sizeof(supported_list);
        return NDIS_STATUS_SUCCESS;
    case OID_GEN_HARDWARE_STATUS:       v = NDIS_HARDWARE_STATUS_READY; break;
    case OID_GEN_MEDIA_SUPPORTED:
    case OID_GEN_MEDIA_IN_USE:          v = NdisMedium802_3; break;
    case OID_GEN_MAXIMUM_LOOKAHEAD:
    case OID_GEN_MAXIMUM_TOTAL_SIZE:
    case OID_GEN_MAXIMUM_FRAME_SIZE:    v = VNET9X_MAX_FRAME; break;
    case OID_GEN_LINK_SPEED:            v = 10000000UL / 100;  break; /* 100 kbps units: 10 Mbit/s */
    case OID_GEN_TRANSMIT_BUFFER_SPACE:
    case OID_GEN_RECEIVE_BUFFER_SPACE:  v = 64 * 1024; break;
    case OID_GEN_TRANSMIT_BLOCK_SIZE:
    case OID_GEN_RECEIVE_BLOCK_SIZE:    v = VNET9X_MAX_FRAME; break;
    case OID_GEN_VENDOR_ID:             v = 0x00001AF4; break;
    case OID_GEN_VENDOR_DRIVER_VERSION: v = 0x00010000; break;
    case OID_GEN_DRIVER_VERSION:        v = 0x0400; break;
    case OID_GEN_CURRENT_PACKET_FILTER: v = a->filter; break;
    case OID_GEN_CURRENT_LOOKAHEAD:     v = a->lookahead; break;
    case OID_GEN_MAC_OPTIONS:
        v = NDIS_MAC_OPTION_COPY_LOOKAHEAD_DATA |
            NDIS_MAC_OPTION_TRANSFERS_NOT_PEND |
            NDIS_MAC_OPTION_NO_LOOPBACK;
        break;
    case OID_GEN_MEDIA_CONNECT_STATUS:
        v = a->net.dev.link_up ? 0 /* NdisMediaStateConnected */
                               : 1 /* NdisMediaStateDisconnected */;
        break;
    case OID_GEN_MAXIMUM_SEND_PACKETS:  v = 8; break;
    case OID_GEN_XMIT_OK:               v = a->tx_ok; break;
    case OID_GEN_RCV_OK:                v = a->rx_ok; break;
    case OID_GEN_XMIT_ERROR:            v = a->tx_err; break;
    case OID_GEN_RCV_ERROR:             v = a->rx_err; break;
    case OID_GEN_RCV_NO_BUFFER:         v = a->rx_nobuf; break;
    case OID_802_3_MAXIMUM_LIST_SIZE:   v = VNET9X_MCAST_MAX; break;
    case OID_802_3_PERMANENT_ADDRESS:
    case OID_802_3_CURRENT_ADDRESS:
        n = 6;
        if (buflen < 6)
            return NDIS_STATUS_BUFFER_TOO_SHORT;
        memcpy32(buf, a->mac, 6);
        *written = 6;
        return NDIS_STATUS_SUCCESS;
    case OID_GEN_VENDOR_DESCRIPTION:
        n = strlen32(vendor_desc) + 1;
        if (buflen < n)
            return NDIS_STATUS_BUFFER_TOO_SHORT;
        memcpy32(buf, vendor_desc, n);
        *written = n;
        return NDIS_STATUS_SUCCESS;
    case OID_GEN_PROTOCOL_OPTIONS:
    case OID_802_3_RCV_ERROR_ALIGNMENT:
    case OID_802_3_XMIT_ONE_COLLISION:
    case OID_802_3_XMIT_MORE_COLLISIONS:
    case OID_802_3_XMIT_DEFERRED:
    case OID_802_3_XMIT_MAX_COLLISIONS:
    case OID_802_3_RCV_OVERRUN:
    case OID_802_3_XMIT_UNDERRUN:
    case OID_802_3_XMIT_HEARTBEAT_FAILURE:
    case OID_802_3_XMIT_TIMES_CRS_LOST:
    case OID_802_3_XMIT_LATE_COLLISIONS:
        v = 0; break;
    case OID_802_3_MULTICAST_LIST:
        *needed = (ULONG)(a->mcast_n * 6);
        if (buflen < *needed)
            return NDIS_STATUS_BUFFER_TOO_SHORT;
        memcpy32(buf, a->mcast, *needed);
        *written = *needed;
        return NDIS_STATUS_SUCCESS;
    default:
        return NDIS_STATUS_NOT_SUPPORTED;
    }

    if (buflen < n)
        return NDIS_STATUS_BUFFER_TOO_SHORT;
    *(ULONG *)buf = v;
    *written = n;
    return NDIS_STATUS_SUCCESS;
}

static NDIS_STATUS Vnet9xSetInformation(NDIS_HANDLE context, ULONG oid,
                                        PVOID buf, ULONG buflen,
                                        PULONG read, PULONG needed)
{
    VNET9X_ADAPTER *a = (VNET9X_ADAPTER *)context;

    *read = 0;
    *needed = 0;
    switch (oid) {
    case OID_GEN_CURRENT_PACKET_FILTER:
        if (!buf || buflen < 4)
            return NDIS_STATUS_INVALID_LENGTH;
        a->filter = *(ULONG *)buf;
        *read = 4;
        return NDIS_STATUS_SUCCESS;
    case OID_GEN_CURRENT_LOOKAHEAD:
        if (!buf || buflen < 4)
            return NDIS_STATUS_INVALID_LENGTH;
        a->lookahead = *(ULONG *)buf;
        *read = 4;
        return NDIS_STATUS_SUCCESS;
    case OID_802_3_MULTICAST_LIST:
        /* the filter library does the address matching; the list is kept so a
         * protocol that sets then queries it sees what it set */
        if (buflen % 6)
            return NDIS_STATUS_INVALID_LENGTH;
        if (buflen / 6 > VNET9X_MCAST_MAX)
            return NDIS_STATUS_FAILURE;
        if (buf && buflen)
            memcpy32(a->mcast, buf, buflen);
        a->mcast_n = buflen / 6;
        *read = buflen;
        return NDIS_STATUS_SUCCESS;
    case OID_802_3_RCV_ERROR_ALIGNMENT:
    case OID_802_3_XMIT_ONE_COLLISION:
    case OID_802_3_XMIT_MORE_COLLISIONS:
        *read = 4;
        return NDIS_STATUS_SUCCESS;
    default:
        return NDIS_STATUS_NOT_SUPPORTED;
    }
}

static BOOLEAN Vnet9xCheckForHang(NDIS_HANDLE context)
{
    (VOID)context;
    /* never: every request completes inside its handler */
    return 0;
}

/* ------------------------------------------------------------------ *
 * bring-up and teardown
 * ------------------------------------------------------------------ */
static void net_reset(VNET9X_ADAPTER *a)
{
    vdev32_t *v = v32_find(VTYPE_NET, 0);

    if (!v)
        return;
    vx.arena_next = 0;
    v9x_mem = a->mem;
    v9x_mem_phys = a->mem_phys;
    v9x_mem_size = VNET9X_MEM_SIZE;
    v32_setup(v, (1UL << VNET_F_MAC) | (1UL << VNET_F_STATUS));
    if (v32_net_attach(&a->net, v) == 0) {
        v32_ready(v);
        v32_net_rx_post_all(&a->net);
    }
}

static NDIS_STATUS Vnet9xInitialize(PNDIS_STATUS open_error_status,
                                    PUINT selected_medium_index,
                                    PNDIS_MEDIUM medium_array,
                                    UINT medium_array_size,
                                    NDIS_HANDLE handle,
                                    NDIS_HANDLE config_context)
{
    VNET9X_ADAPTER *a = &vnet9x;
    NDIS_PHYSICAL_ADDRESS phys;
    NDIS_STATUS st = 0;
    PVOID va = 0;
    UINT i;

    (VOID)open_error_status;
    *selected_medium_index = 0;
    for (i = 0; i < medium_array_size; i++) {
        if (medium_array[i] == NdisMedium802_3) {
            *selected_medium_index = i;
            break;
        }
    }
    if (i == medium_array_size) {
        v9x_log("VNET9X: no 802.3 medium offered\r\n");
        return NDIS_STATUS_FAILURE;
    }

    v9x_log("\r\nVNET9X: virtio-net NDIS 4.0 miniport for Windows 9x\r\n");
    memset32(a, 0, sizeof(*a));
    a->handle = handle;
    a->lookahead = VNET9X_HDR_SIZE;
    a->filter = 0;
    a->link = 0;

    /* the device node's resources, and the one value that says which 9x this
     * is (PlatformType 1 = Chicago; the same drivers are built for NT, where
     * it is absent) - logged because it is the first thing to check when a
     * driver built for both misbehaves on one of them */
    {
        u32 iobase = read_reg_u32(config_context, "IoBaseAddress", 0);
        u32 platform = read_reg_u32(config_context, "PlatformType", 0);

        v9x_log("VNET9X: registry IoBaseAddress ");
        loghex(iobase, 4);
        v9x_log(" PlatformType ");
        loghex(platform, 8);
        v9x_log("\r\n");
    }

    NdisMSetAttributesEx(handle, a, 0, 0, NdisInterfacePci);

    /* everything the device touches has to be physically contiguous and
     * locked, which is what NdisMAllocateSharedMemory (uncached) gives a 9x
     * miniport: the two virtqueues, the request staging area, the transmit
     * bounce buffer and eight receive buffers live in this one block */
    NdisMAllocateSharedMemory(handle, VNET9X_MEM_SIZE, 0, &va, &phys);
    if (!va) {
        v9x_log("VNET9X: no shared memory\r\n");
        return NDIS_STATUS_RESOURCES;
    }
    a->mem = va;
    a->mem_phys = phys.LowPart;
    v9x_log("VNET9X: shared memory ");
    loghex(a->mem_phys, 8);
    v9x_log(" virtual ");
    loghex((u32)va, 8);
    v9x_log(a->mem_phys == (u32)va ? " (identity mapped)\r\n" : "\r\n");

    v9x_mem = a->mem;
    v9x_mem_phys = a->mem_phys;
    v9x_mem_size = VNET9X_MEM_SIZE;
    vx.arena_next = 0;

    v32_scan();
    {
        vdev32_t *v = v32_find(VTYPE_NET, 0);

        if (!v) {
            v9x_log("VNET9X: no virtio-net function on the bus\r\n");
            NdisMFreeSharedMemory(handle, VNET9X_MEM_SIZE, 0, va, phys);
            a->mem = 0;
            return NDIS_STATUS_FAILURE;
        }
        v9x_log("VNET9X: virtio-net at ");
        loghex(v->bus, 2); v9x_log(":"); loghex(v->dev, 2);
        v9x_log("."); loghex(v->fn, 2);
        v9x_log(" io ");
        loghex(v->iobase, 4);
        v9x_log("\r\n");

        v32_setup(v, (1UL << VNET_F_MAC) | (1UL << VNET_F_STATUS));
        if (v32_net_attach(&a->net, v) != 0) {
            v9x_log("VNET9X: attach failed\r\n");
            NdisMFreeSharedMemory(handle, VNET9X_MEM_SIZE, 0, va, phys);
            a->mem = 0;
            return NDIS_STATUS_FAILURE;
        }
        v32_ready(v);
    }

    memcpy32(a->mac, a->net.dev.mac, 6);
    /* the INF's NetworkAddress keyword (if a user set one) wins, the way every
     * 9x NIC driver lets it */
    {
        PVOID addr = 0;
        UINT alen = 0;
        NDIS_HANDLE cfg = 0;

        NdisOpenConfiguration(&st, &cfg, config_context);
        if (st == NDIS_STATUS_SUCCESS && cfg) {
            NdisReadNetworkAddress(&st, &addr, &alen, cfg);
            if (st == NDIS_STATUS_SUCCESS && addr && alen == 6) {
                memcpy32(a->mac, addr, 6);
                v9x_log("VNET9X: MAC overridden by the registry\r\n");
            }
            NdisCloseConfiguration(cfg);
        }
    }
    v9x_log("VNET9X: mac ");
    logmac(a->mac);
    v9x_log(a->net.dev.link_up ? " link up" : " link down");
    v9x_log("\r\n");

    v32_net_rx_post_all(&a->net);

    /* the poll: an NDIS 4.0 timer, re-armed from its own callback */
    NdisMInitializeTimer(&a->timer, handle, Vnet9xTick, a);
    a->timer_up = 1;
    a->up = 1;
    NdisSetTimer(&a->timer, VNET9X_TICK_MS);
    v9x_log("VNET9X: polling every ");
    loghex(VNET9X_TICK_MS, 8);
    v9x_log(" ms\r\n");
    return NDIS_STATUS_SUCCESS;
}

static void Vnet9xHalt(NDIS_HANDLE context)
{
    VNET9X_ADAPTER *a = (VNET9X_ADAPTER *)context;
    NDIS_PHYSICAL_ADDRESS phys;
    BOOLEAN cancelled = 0;

    v9x_log("VNET9X: halt\r\n");
    a->up = 0;
    if (a->timer_up) {
        NdisMCancelTimer(&a->timer, &cancelled);
        a->timer_up = 0;
    }
    if (a->mem) {
        phys.LowPart = a->mem_phys;
        phys.HighPart = 0;
        NdisMFreeSharedMemory(a->handle, VNET9X_MEM_SIZE, 0, a->mem, phys);
        a->mem = 0;
    }
    v9x_log("VNET9X: halted, tx ");
    loghex(a->tx_ok, 8);
    v9x_log(" rx ");
    loghex(a->rx_ok, 8);
    v9x_log(" errors tx ");
    loghex(a->tx_err, 8);
    v9x_log(" rx ");
    loghex(a->rx_err, 8);
    v9x_log("\r\n");
}

static NDIS_STATUS Vnet9xReset(PBOOLEAN addressing_reset, NDIS_HANDLE context)
{
    VNET9X_ADAPTER *a = (VNET9X_ADAPTER *)context;

    *addressing_reset = 0;
    v9x_log("VNET9X: reset\r\n");
    if (a->up) {
        net_reset(a);
        v9x_log("VNET9X: reset done\r\n");
    }
    return NDIS_STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ *
 * entry point
 * ------------------------------------------------------------------ */
/* The loader reads the PE's AddressOfEntryPoint and calls it; the name has to
 * survive for the tools that check the image, so the __stdcall decoration is
 * dropped with a name template (wlink cannot put '@' in an export directive -
 * it starts a response file).  Same recipe as vscsi9x.c. */
#pragma aux DriverEntry "_*"

ULONG DriverEntry(PVOID driver_object, PVOID registry_path)
{
    NDIS_HANDLE wrapper = 0;
    NDIS_MINIPORT_CHARACTERISTICS ch;
    NDIS_STATUS st;

    v9x_log("\r\nVNET9X: DriverEntry\r\n");
    NdisInitializeWrapper(&wrapper, driver_object, registry_path, 0);
    if (!wrapper) {
        v9x_log("VNET9X: NdisInitializeWrapper failed\r\n");
        return NDIS_STATUS_FAILURE;
    }

    memset32(&ch, 0, sizeof(ch));
    /* NDIS 4.0: the version bytes are what makes the wrapper accept the 4.0
     * additions (SendPackets below), and the size is the by-now-fixed length
     * of the structure */
    ch.MajorNdisVersion = 4;
    ch.MinorNdisVersion = 0;
    ch.InitializeHandler = Vnet9xInitialize;
    ch.HaltHandler = Vnet9xHalt;
    ch.ResetHandler = Vnet9xReset;
    ch.QueryInformationHandler = Vnet9xQueryInformation;
    ch.SetInformationHandler = Vnet9xSetInformation;
    ch.SendHandler = Vnet9xSend;
    ch.SendPacketsHandler = Vnet9xSendPackets;
    ch.TransferDataHandler = Vnet9xTransferData;
    ch.CheckForHangHandler = Vnet9xCheckForHang;

    st = NdisMRegisterMiniport(wrapper, &ch, sizeof(ch));
    v9x_log("VNET9X: NdisMRegisterMiniport -> ");
    loghex((u32)st, 8);
    v9x_log("\r\n");
    if (st != NDIS_STATUS_SUCCESS)
        NdisTerminateWrapper(wrapper, 0);
    return (ULONG)st;
}
