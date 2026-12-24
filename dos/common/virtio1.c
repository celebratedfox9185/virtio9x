/*
 * virtio1.c - the modern (virtio 1.0) transport for DOS.
 *
 * The legacy 0.9.5 transport this pack started with is one I/O window in
 * BAR0: select a queue, write a page frame number, ring a doorbell.  A
 * modern virtio-pci function has none of that.  It has:
 *
 *   - no I/O BAR at all.  BAR4 (64-bit, prefetchable) holds four *memory*
 *     windows, and the PCI capability list says where each one is:
 *     common configuration (feature negotiation, queue setup, status),
 *     the notification doorbell, the ISR byte, and the device specific
 *     configuration.  QEMU places that BAR at 0xFE000000, which is far above
 *     what a real-mode 16-bit offset can reach - hence dos/common/flat16.asm,
 *     which opens the unreal-mode window every access here goes through;
 *   - VIRTIO_F_VERSION_1 (feature bit 32) as a mandatory feature, and a
 *     FEATURES_OK status step the device can refuse;
 *   - three separate ring addresses per queue (descriptor table, driver
 *     area, device area) instead of one page frame number;
 *   - a queue size the *driver* may shrink (the modern interface is a
 *     read/write register), which the legacy one cannot do - this is what
 *     lets a queue fit in a small arena here.
 *
 * virtio-input and virtio-fs are modern-only, so this file is what makes them
 * reachable from DOS at all; the front ends then look exactly like the legacy
 * ones (setup, queue, submit, poll), because the ring layout itself is the
 * same split virtqueue.
 *
 * The ring memory for a modern queue does *not* have to be page aligned (the
 * three addresses are exact, not page frames), and DOS conventional memory is
 * identity mapped, so the linear address of the arena is the physical address
 * the device needs - the same trick the legacy queues use.
 */
#include "v9x.h"
#include "virtio.h"

/* the unreal-mode window (dos/common/flat16.asm): all four Windows live above
 * 1 MB, so every access to them goes through these */
extern int  __cdecl flat_init(void);
extern u32  __cdecl flat_base_get(void);
extern u8   __cdecl mm_rd8(u32 phys);
extern u16  __cdecl mm_rd16(u32 phys);
extern u32  __cdecl mm_rd32(u32 phys);
extern void __cdecl mm_wr8(u32 phys, u16 val);
extern void __cdecl mm_wr16(u32 phys, u16 val);
extern void __cdecl mm_wr32(u32 phys, u32 val);

/* the queue size we are willing to drive.  The device offers more (QEMU's
 * virtio-input offers 256), the modern interface lets the driver write back a
 * smaller power of two, and 256 events of 8 bytes is far more buffering than
 * a mouse needs - while keeping a two-queue device inside a small arena. */
#define VQ1_MAX_NUM     256

/* the arena the rings come out of.  A .EXE tool uses this static one; a
 * driver may point vq1_set_arena() at memory it took from DOS instead of
 * spending its own 64K image on rings. */
#ifndef VQ1_ARENA_BYTES
#define VQ1_ARENA_BYTES 16384
#endif

#if VQ1_ARENA_BYTES > 0
static u8  vq1_arena[VQ1_ARENA_BYTES];
#endif
static u32 vq1_arena_base;
static u32 vq1_arena_end;
static u32 vq1_arena_next;
static u8  vq1_have_arena;

static u8  m_opened;                /* flat_init() succeeded */
static u8  m_failed;                /* and does not work here */

u16 vq1_max_num(void)
{
    return VQ1_MAX_NUM;
}

/* open the unreal-mode window once; -1 if this machine cannot (a V86 task) */
static int m_open(void)
{
    if (m_opened)
        return 0;
    if (m_failed)
        return -1;
    if (flat_init() != 0) {
        m_failed = 1;
        dbg_puts("virtio1: no way above 1 MB on this machine (EMM386/V86?)\n");
        return -1;
    }
    m_opened = 1;
    if (dbg_level) {
        dbg_puts("virtio1: unreal-mode window open, base=");
        dbg_hex32(flat_base_get());
        dbg_nl();
    }
    return 0;
}

/* ------------------------------------------------------------------ *
 * the four windows, found through the PCI capability list
 * ------------------------------------------------------------------ */
static u32 bar_addr(vdev_t *v, u8 bar)
{
    u32 lo = pci_cfg_read32(v->bus, v->dev, v->fn, (u8)(0x10 + 4 * bar));

    if (lo & 1)
        return 0;                   /* an I/O BAR is not a window */
    return lo & 0xFFFFFFF0UL;
}

int vdev1_caps(vdev_t *v)
{
    u8  ptr = (u8)(pci_cfg_read8(v->bus, v->dev, v->fn, 0x34) & 0xFC);
    int guard = 0;

    v->m_common = v->m_notify = v->m_isr = v->m_device = 0;
    v->m_notify_mult = 0;

    while (ptr && guard++ < 48) {
        u8  id  = pci_cfg_read8(v->bus, v->dev, v->fn, ptr);
        u8  nxt = (u8)(pci_cfg_read8(v->bus, v->dev, v->fn, (u8)(ptr + 1)) & 0xFC);

        if (id == VPCI_CAP_ID_VENDOR) {
            u8  type = pci_cfg_read8(v->bus, v->dev, v->fn, (u8)(ptr + 3));
            u8  bar  = pci_cfg_read8(v->bus, v->dev, v->fn, (u8)(ptr + 4));
            u32 off  = pci_cfg_read32(v->bus, v->dev, v->fn, (u8)(ptr + 8));
            u32 base = (bar < 6) ? bar_addr(v, bar) : 0;

            if (base) {
                switch (type) {
                case VPCI_CAP_TYPE_COMMON:
                    v->m_common = base + off;
                    break;
                case VPCI_CAP_TYPE_NOTIFY:
                    v->m_notify = base + off;
                    /* the multiplier says how far apart two queues'
                     * doorbells are; 0 means they share one address */
                    v->m_notify_mult = (u16)pci_cfg_read32(v->bus, v->dev,
                                                           v->fn, (u8)(ptr + 16));
                    break;
                case VPCI_CAP_TYPE_ISR:
                    v->m_isr = base + off;
                    break;
                case VPCI_CAP_TYPE_DEVICE:
                    v->m_device = base + off;
                    break;
                default:
                    break;              /* PCI config access (5): unused */
                }
            }
        }
        ptr = nxt;
    }

    if (dbg_level) {
        dbg_puts("virtio1: caps common=");
        dbg_hex32(v->m_common);
        dbg_puts(" notify=");
        dbg_hex32(v->m_notify);
        dbg_puts("/");
        dbg_hex32(v->m_notify_mult);
        dbg_puts(" isr=");
        dbg_hex32(v->m_isr);
        dbg_puts(" device=");
        dbg_hex32(v->m_device);
        dbg_nl();
    }
    return (v->m_common && v->m_notify && v->m_isr && v->m_device) ? 0 : -1;
}

/* ------------------------------------------------------------------ *
 * feature negotiation and status
 * ------------------------------------------------------------------ */
void vdev1_reset(vdev_t *v)
{
    if (m_open())
        return;
    mm_wr8(v->m_common + VPCI_COMMON_DEVICE_STATUS, 0);
    io_delay();
}

int vdev1_setup(vdev_t *v, u32 want_features)
{
    u32 host_lo, host_hi, guest_lo, guest_hi;
    u8  st;

    if (m_open())
        return -1;

    pci_enable(v->bus, v->dev, v->fn);          /* I/O + memory decoding */
    pci_disable_irq(v->bus, v->dev, v->fn);     /* we poll, INTx stays out */

    vdev1_reset(v);
    mm_wr8(v->m_common + VPCI_COMMON_DEVICE_STATUS, VS_ACKNOWLEDGE);
    mm_wr8(v->m_common + VPCI_COMMON_DEVICE_STATUS,
           VS_ACKNOWLEDGE | VS_DRIVER);

    mm_wr32(v->m_common + VPCI_COMMON_DEVICE_FEATURE_SELECT, 0);
    host_lo = mm_rd32(v->m_common + VPCI_COMMON_DEVICE_FEATURE);
    mm_wr32(v->m_common + VPCI_COMMON_DEVICE_FEATURE_SELECT, 1);
    host_hi = mm_rd32(v->m_common + VPCI_COMMON_DEVICE_FEATURE);
    v->host_features = host_lo;

    /* VIRTIO_F_VERSION_1 is mandatory for a modern device: without it the
     * device is not a 1.0 device and the rest of this file means nothing */
    if (!(host_hi & 1)) {
        dbg_puts("virtio1: device does not offer VIRTIO_F_VERSION_1\n");
        return -1;
    }

    guest_lo = host_lo & want_features;
    guest_hi = 1;                                /* VIRTIO_F_VERSION_1 */
    mm_wr32(v->m_common + VPCI_COMMON_GUEST_FEATURE_SELECT, 0);
    mm_wr32(v->m_common + VPCI_COMMON_GUEST_FEATURE, guest_lo);
    mm_wr32(v->m_common + VPCI_COMMON_GUEST_FEATURE_SELECT, 1);
    mm_wr32(v->m_common + VPCI_COMMON_GUEST_FEATURE, guest_hi);
    v->features = guest_lo;

    st = VS_ACKNOWLEDGE | VS_DRIVER | VS_FEATURES_OK;
    mm_wr8(v->m_common + VPCI_COMMON_DEVICE_STATUS, st);
    if (!(mm_rd8(v->m_common + VPCI_COMMON_DEVICE_STATUS) & VS_FEATURES_OK)) {
        dbg_puts("virtio1: the device refused our features\n");
        return -1;
    }
    if (dbg_level) {
        dbg_puts("virtio1: features host=");
        dbg_hex32(host_lo);
        dbg_puts(" guest=");
        dbg_hex32(guest_lo);
        dbg_nl();
    }
    return 0;
}

void vdev1_ready(vdev_t *v)
{
    mm_wr8(v->m_common + VPCI_COMMON_DEVICE_STATUS,
           VS_ACKNOWLEDGE | VS_DRIVER | VS_FEATURES_OK | VS_DRIVER_OK);
    v->ready = 1;
}

/* the device specific configuration window.  The offsets are the device's
 * own (for 9p and virtio-fs it is the mount tag there), unlike the legacy
 * transport, where the same block starts at VQ_CONFIG. */
u8 vdev1_cfg_read8(vdev_t *v, u32 off)
{
    return mm_rd8(v->m_device + off);
}

u16 vdev1_cfg_read16(vdev_t *v, u32 off)
{
    return mm_rd16(v->m_device + off);
}

u32 vdev1_cfg_read32(vdev_t *v, u32 off)
{
    return mm_rd32(v->m_device + off);
}

void vdev1_cfg_write8(vdev_t *v, u32 off, u8 val)
{
    mm_wr8(v->m_device + off, val);
}

void vdev1_cfg_write32(vdev_t *v, u32 off, u32 val)
{
    mm_wr32(v->m_device + off, val);
}

void vq1_ack_isr(vdev_t *v)
{
    if (!m_opened)
        return;
    (void)mm_rd8(v->m_isr);
}

/* ------------------------------------------------------------------ *
 * the queue arena
 * ------------------------------------------------------------------ */
void vq1_set_arena(u16 seg, u32 bytes)
{
    vq1_arena_base = phys_of(seg, 0);
    vq1_arena_end  = vq1_arena_base + bytes;
    vq1_arena_next = vq1_arena_base;
    vq1_have_arena = 1;
}

static u32 arena_get(u32 bytes)
{
    u32 start;

    if (!vq1_have_arena) {
#if VQ1_ARENA_BYTES > 0
        vq1_arena_base = phys_of(my_ds, (u16)(u32)vq1_arena);
        vq1_arena_end  = vq1_arena_base + VQ1_ARENA_BYTES;
        vq1_have_arena = 1;
#else
        dbg_puts("virtio1: no queue arena (vq1_set_arena was never called)\n");
        return 0;
#endif
    }
    if (!vq1_arena_next)
        vq1_arena_next = vq1_arena_base;
    start = (vq1_arena_next + 63) & ~63UL;      /* 64: cache-line friendly */
    if (start + bytes > vq1_arena_end) {
        dbg_puts("virtio1: queue arena exhausted (");
        dbg_dec(bytes);
        dbg_puts(" bytes wanted)\n");
        return 0;
    }
    vq1_arena_next = start + bytes;
    return start;
}

/* ------------------------------------------------------------------ *
 * queue setup: three addresses, a size we may shrink, then enable
 * ------------------------------------------------------------------ */
int vq1_setup(vdev_t *v, u16 sel, vq_t *q)
{
    u16 num;
    u32 avail_off, used_off, region;

    if (m_open())
        return -1;

    zero_bytes(q, (u16)sizeof(vq_t));
    q->sel = sel;

    mm_wr16(v->m_common + VPCI_COMMON_QUEUE_SELECT, sel);
    num = mm_rd16(v->m_common + VPCI_COMMON_QUEUE_SIZE);
    if (num < 2) {
        dbg_puts("virtio1: queue ");
        dbg_dec(sel);
        dbg_puts(" not present\n");
        return -1;
    }
    if (num > VQ1_MAX_NUM)
        num = VQ1_MAX_NUM;
    q->max_num = num;
    q->num = num;

    avail_off = (u32)16 * num;
    used_off  = (avail_off + 4 + 2UL * num + 2 + 63UL) & ~63UL;
    region    = used_off + 4 + 8UL * num;
    q->avail_off = (u16)avail_off;
    q->used_off  = (u16)used_off;

    q->base_lin = arena_get(region);
    if (!q->base_lin)
        return -1;
    q->base_seg = (u16)(q->base_lin >> 4);
    lin_fill(q->base_lin, 0, (unsigned)region);

    /* the size we agreed on, then the three ring addresses (64-bit
     * registers, so the high halves go in too - a legacy PFN never had to) */
    mm_wr16(v->m_common + VPCI_COMMON_QUEUE_SIZE, num);
    mm_wr32(v->m_common + VPCI_COMMON_QUEUE_DESC, q->base_lin);
    mm_wr32(v->m_common + VPCI_COMMON_QUEUE_DESC + 4, 0);
    mm_wr32(v->m_common + VPCI_COMMON_QUEUE_DRIVER,
            q->base_lin + q->avail_off);
    mm_wr32(v->m_common + VPCI_COMMON_QUEUE_DRIVER + 4, 0);
    mm_wr32(v->m_common + VPCI_COMMON_QUEUE_DEVICE,
            q->base_lin + q->used_off);
    mm_wr32(v->m_common + VPCI_COMMON_QUEUE_DEVICE + 4, 0);
    q->notify_off = mm_rd16(v->m_common + VPCI_COMMON_QUEUE_NOTIFY_OFF);
    mm_wr16(v->m_common + VPCI_COMMON_QUEUE_ENABLE, 1);

    if (dbg_level) {
        dbg_puts("virtio1: queue ");
        dbg_dec(sel);
        dbg_puts(" num=");
        dbg_dec(num);
        dbg_puts(" phys=");
        dbg_hex32(q->base_lin);
        dbg_puts(" avail@");
        dbg_hex16(q->avail_off);
        dbg_puts(" used@");
        dbg_hex16(q->used_off);
        dbg_puts(" notify@");
        dbg_hex16(q->notify_off);
        dbg_nl();
    }
    return 0;
}

/* the doorbell: notify_off * multiplier into the notify window, and the
 * queue index as the value (which is what a device with a shared doorbell
 * needs and what a device with its own ignores) */
void vq1_notify(vdev_t *v, vq_t *q)
{
    if (!m_opened)
        return;
    mm_wr16(v->m_notify + (u32)q->notify_off * (u32)v->m_notify_mult, q->sel);
}

/* ------------------------------------------------------------------ *
 * submitting chains: the split virtqueue layout, exactly as the legacy
 * transport uses it - only the doorbell differs
 * ------------------------------------------------------------------ */
static int post_chain(vdev_t *v, vq_t *q, u16 head, vbuf_t *bufs, int nbufs)
{
    u32 desc_base = q->base_lin;
    u32 avail_lin = q->base_lin + q->avail_off;
    u16 i, slot;

    if (nbufs < 1 || nbufs > 8 || !bufs)
        return -1;

    for (i = 0; i < (u16)nbufs; i++) {
        u16 idx = (u16)((head + i) & (q->num - 1));
        u32 d = desc_base + (u32)idx * 16;
        u16 flags = 0;
        u16 next = (u16)((head + i + 1) & (q->num - 1));

        if (i + 1 < (u16)nbufs)
            flags |= VDESC_F_NEXT;
        if (bufs[i].writable)
            flags |= VDESC_F_WRITE;
        lin_putl(d + 0, bufs[i].addr);
        lin_putl(d + 4, 0);
        lin_putl(d + 8, bufs[i].len);
        lin_putw(d + 12, flags);
        lin_putw(d + 14, next);
    }

    slot = (u16)(q->next_idx & (q->num - 1));
    lin_putw(avail_lin + 4 + (u32)slot * 2, head);
    q->next_idx++;
    lin_putw(avail_lin + 2, q->next_idx);

    vq1_notify(v, q);
    return 0;
}

int vq1_submit(vdev_t *v, vq_t *q, vbuf_t *bufs, int nbufs, u32 *out_len)
{
    u16 head = q->desc_next;
    u32 used_lin = q->base_lin + q->used_off;
    u32 start;

    if (post_chain(v, q, head, bufs, nbufs))
        return -1;
    q->desc_next = (u16)((head + nbufs) & (q->num - 1));

    start = ticks();
    for (;;) {
        u16 used_idx = lin_getw(used_lin + 2);

        if (used_idx != q->last_used) {
            u16 elem = (u16)(q->last_used & (q->num - 1));
            u32 ulen = lin_getl(used_lin + 4 + (u32)elem * 8 + 4);

            if (lin_getw(used_lin + 4 + (u32)elem * 8) != head) {
                q->last_used++;
                dbg_puts("virtio1: used id mismatch\n");
                return -3;
            }
            q->last_used++;
            if (out_len)
                *out_len = ulen;
            return 0;
        }
        if (ms_expired(start, IO_TIMEOUT_MS)) {
            dbg_puts("virtio1: request timeout on queue ");
            dbg_dec(q->sel);
            dbg_nl();
            return -2;
        }
    }
}

/* the same, but the caller owns the descriptor slots: virtio-input posts one
 * buffer at descriptor 0 over and over, and has to know which chain a used
 * entry belongs to */
int vq1_submit_at(vdev_t *v, vq_t *q, u16 head, vbuf_t *bufs, int nbufs)
{
    if (post_chain(v, q, head, bufs, nbufs))
        return -1;
    q->desc_next = (u16)((head + nbufs) & (q->num - 1));
    return 0;
}

/* take one used entry, if there is one: 0 and the entry's length plus the
 * descriptor index it used, or -1 when nothing has completed */
int vq1_poll_used(vdev_t *v, vq_t *q, u32 *out_len, u16 *out_id)
{
    u32 used_lin = q->base_lin + q->used_off;
    u16 used_idx = lin_getw(used_lin + 2);

    if (used_idx == q->last_used)
        return -1;
    {
        u16 elem = (u16)(q->last_used & (q->num - 1));

        if (out_len)
            *out_len = lin_getl(used_lin + 4 + (u32)elem * 8 + 4);
        if (out_id)
            *out_id = lin_getw(used_lin + 4 + (u32)elem * 8);
        q->last_used++;
    }
    vq1_ack_isr(v);
    return 0;
}
