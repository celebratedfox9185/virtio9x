/*
 * vq.c - virtio split virtqueues over the legacy (0.9.5) PCI transport.
 *
 * The ring layout is the legacy one:
 *
 *      descriptor table     offset 0                    16*num bytes
 *      available ring       offset 16*num               4 + 2*num + 2
 *      used ring            offset align(18*num+6, 4096) 4 + 8*num
 *
 * (the used ring starts on the next 4K boundary after the available ring:
 * that is the layout the 0.9.5 spec defines, the one QEMU and the Linux
 * kernel compute with vring_init(), and the one our 86Box device expects).
 *
 * The whole region therefore has to be page aligned in *physical* memory,
 * because the legacy interface hands it to the device as a page frame
 * number.  DOS conventional memory stays identity mapped, so the linear
 * address we work out here is the physical address the device sees.
 *
 * Note that the legacy interface has no way to shrink a queue: writes to
 * the queue size register are ignored by QEMU and by 86Box, so whatever the
 * device reports is what we have to allocate for.
 */
#include "v9x.h"
#include "virtio.h"

#define DESC_SIZE       16
#define AVAIL_HDR       4       /* flags + idx              */
#define AVAIL_TAIL      2       /* used_event               */
#define USED_HDR        4       /* flags + idx              */
#define USED_ELEM       8       /* id + len                 */

static u32 align_up(u32 x, u32 a)
{
    return (x + a - 1UL) & ~(a - 1UL);
}

/* size of the ring region a queue of n descriptors needs */
static u32 vq_region_size(u16 n)
{
    u32 avail = (u32)DESC_SIZE * n;
    u32 used = align_up(avail + AVAIL_HDR + 2UL * n + AVAIL_TAIL, 4096UL);

    return used + USED_HDR + (u32)USED_ELEM * n;
}

int vq_setup(vdev_t *v, u16 sel, vq_t *q)
{
    u16 alloc_seg, alloc_paras, base_seg;
    u32 region;
    u16 num;

    zero_bytes(q, sizeof(vq_t));
    q->sel = sel;

    io_outw(v->iobase + VQ_QUEUE_SELECT, sel);
    num = io_inw(v->iobase + VQ_QUEUE_NUM);
    if (num < 2) {
        dbg_puts("virtio: queue ");
        dbg_dec(sel);
        dbg_puts(" not present\n");
        return -1;
    }
    if (num > MAX_QUEUE_SIZE) {
        dbg_puts("virtio: queue ");
        dbg_dec(sel);
        dbg_puts(" too large (");
        dbg_dec(num);
        dbg_puts(")\n");
        return -1;
    }
    q->max_num = num;
    q->num     = num;       /* the legacy interface cannot shrink it */
    q->avail_off = (u16)((u32)DESC_SIZE * num);
    q->used_off  = (u16)align_up((u32)q->avail_off + AVAIL_HDR + 2UL * num + AVAIL_TAIL, 4096UL);
    region = (u32)q->used_off + USED_HDR + (u32)USED_ELEM * num;

    base_seg = dos_mem_alloc((u16)((region + 15UL) / 16UL), &alloc_seg, &alloc_paras);
    if (!base_seg) {
        dbg_puts("virtio: no memory for queue ");
        dbg_dec(sel);
        dbg_nl();
        return -1;
    }
    q->alloc_seg  = alloc_seg;
    q->alloc_paras = alloc_paras;
    q->base_seg   = base_seg;
    q->base_lin   = phys_of(base_seg, 0);

    /* zero the flags/idx words and the rings */
    lin_fill(q->base_lin, 0, (unsigned)region);

    q->last_used = 0;
    q->next_idx  = 0;
    q->desc_next = 0;
    q->busy      = 0;

    io_outd(v->iobase + VQ_QUEUE_PFN, q->base_lin >> 12);

    if (dbg_level >= 2) {
        dbg_puts("virtio: queue ");
        dbg_dec(sel);
        dbg_puts(" num=");
        dbg_dec(q->num);
        dbg_puts(" phys=");
        dbg_hex32(q->base_lin);
        dbg_puts(" avail@");
        dbg_hex16(q->avail_off);
        dbg_puts(" used@");
        dbg_hex16(q->used_off);
        dbg_nl();
    }
    return 0;
}

void vq_free(vq_t *q)
{
    if (q->alloc_seg) {
        dos_mem_free(q->alloc_seg);
        q->alloc_seg = 0;
        q->base_lin = 0;
    }
}

void vq_dump(vdev_t *v, vq_t *q)
{
    dbg_puts("  q");
    dbg_dec(q->sel);
    dbg_puts(": num=");
    dbg_dec(q->num);
    dbg_puts(" max=");
    dbg_dec(q->max_num);
    dbg_puts(" phys=");
    dbg_hex32(q->base_lin);
    dbg_puts(" used_idx=");
    dbg_dec(lin_getw(q->base_lin + q->used_off + 2));
    dbg_puts(" avail_idx=");
    dbg_dec(lin_getw(q->base_lin + q->avail_off + 2));
    dbg_nl();
}

/* ------------------------------------------------------------------ *
 * Submit a descriptor chain and wait (poll) for the device to use it.
 *
 * bufs[0..nbufs-1] are physical addresses with a length and a direction.
 * For a legacy device the layout rules require all device-readable (OUT)
 * buffers first, then all device-writable (IN) ones - the callers below
 * build their chains that way.  We do not negotiate ANY_LAYOUT, so we
 * follow the legacy order rather than the modern one.
 *
 * Returns 0 on completion (with *out_len set to the number of bytes the
 * device wrote into the IN buffers), -1 for a bad chain and -2 on timeout.
 * ------------------------------------------------------------------ */
int vq_submit(vdev_t *v, vq_t *q, vbuf_t *bufs, int nbufs, u32 *out_len)
{
    u32 desc_base = q->base_lin;
    u32 avail_lin = q->base_lin + q->avail_off;
    u32 used_lin  = q->base_lin + q->used_off;
    u16 head, i, slot;
    u32 start;

    if (nbufs < 1 || nbufs > 8 || !bufs)
        return -1;

    head = q->desc_next;
    for (i = 0; i < (u16)nbufs; i++) {
        u16 idx = (u16)((head + i) & (q->num - 1));
        u32 d = desc_base + (u32)idx * DESC_SIZE;
        u16 flags = 0;
        u16 next = (u16)((head + i + 1) & (q->num - 1));

        if (i + 1 < (u16)nbufs)
            flags |= VDESC_F_NEXT;
        if (bufs[i].writable)
            flags |= VDESC_F_WRITE;
        lin_putl(d + 0, bufs[i].addr);
        lin_putl(d + 4, 0);                 /* guests stay below 4G */
        lin_putl(d + 8, bufs[i].len);
        lin_putw(d + 12, flags);
        lin_putw(d + 14, next);
    }
    q->desc_next = (u16)((head + nbufs) & (q->num - 1));

    /* publish the head in a free slot of the available ring, then bump idx */
    slot = (u16)(q->next_idx & (q->num - 1));
    lin_putw(avail_lin + AVAIL_HDR + (u32)slot * 2, head);
    q->next_idx++;
    lin_putw(avail_lin + 2, q->next_idx);

    io_outw(v->iobase + VQ_QUEUE_NOTIFY, q->sel);

    start = ticks();
    for (;;) {
        u16 used_idx = lin_getw(used_lin + 2);

        if (used_idx != q->last_used) {
            u16 elem = (u16)(q->last_used & (q->num - 1));
            u32 ulen = lin_getl(used_lin + USED_HDR + (u32)elem * USED_ELEM + 4);

            q->last_used++;
            /* make sure the device really did consume our chain */
            if (lin_getl(used_lin + USED_HDR + (u32)elem * USED_ELEM) != (u32)head) {
                dbg_puts("virtio: used id mismatch\n");
                return -3;
            }
            if (out_len)
                *out_len = ulen;
            return 0;
        }
        if (ms_expired(start, IO_TIMEOUT_MS)) {
            dbg_puts("virtio: request timeout on queue ");
            dbg_dec(q->sel);
            dbg_nl();
            return -2;
        }
    }
}
