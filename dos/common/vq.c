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

/* The queues live in a static arena inside the driver's own resident memory.
 *
 * Asking DOS for memory during CONFIG.SYS processing looked tempting, but on
 * a real FreeDOS boot the block DOS hands back at that point is not where the
 * driver expects it to be (the allocator's idea of the first free block and
 * the driver's own load address disagreed), and writing the rings there took
 * the machine down.  A static arena has none of that risk: the memory is the
 * driver's by definition, it survives CONFIG.SYS, and there is no MCB to
 * leak.  Each queue needs a page-aligned region (the legacy interface hands
 * the whole region to the device as a page frame number), so the arena is
 * sized for one queue plus the alignment slack and is aligned at run time.
 */
#ifndef VQ_ARENA_BYTES
#define VQ_ARENA_BYTES  (32768 + 4096)
#endif

#if VQ_ARENA_BYTES > 0
static u8  vq_arena[VQ_ARENA_BYTES];
#endif
static u32 vq_arena_next;

/* A caller (a .EXE tool, or a driver that would rather not spend its 64K
 * image on ring memory) can point the allocator at any page-aligned block
 * first; otherwise the static arena above is used, which is what keeps the
 * .SYS drivers self contained. */
static u32 vq_arena_base;
static u32 vq_arena_end;

#if VQ_ARENA_BYTES > 0
static void vq_arena_default(void)
{
    u32 base = phys_of(my_ds, (u16)(u32)vq_arena);

    /* the load segment is not page aligned, so round up into the slack the
     * arena size leaves for it */
    vq_arena_base = (base + 0xFFFUL) & ~0xFFFUL;
    vq_arena_end = base + VQ_ARENA_BYTES;
    vq_arena_next = vq_arena_base;
}
#endif

void vq_set_arena(u16 seg, u32 bytes)
{
    vq_arena_base = phys_of(seg, 0);
    vq_arena_end = vq_arena_base + bytes;
    vq_arena_next = vq_arena_base;
}

#define DESC_SIZE       16
#define AVAIL_HDR       4       /* flags + idx              */
#define AVAIL_TAIL      2       /* used_event               */
#define USED_HDR        4       /* flags + idx              */
#define USED_ELEM       8       /* id + len                 */

static u32 align_up(u32 x, u32 a)
{
    return (x + a - 1UL) & ~(a - 1UL);
}

/* hand out a page-aligned region of the arena; returns its physical address */
static u32 arena_get(u32 size)
{
    u32 start;

    if (!vq_arena_base) {
#if VQ_ARENA_BYTES > 0
        vq_arena_default();
#else
        dbg_puts("virtio: no queue arena (vq_set_arena was never called)\n");
        return 0;
#endif
    }
    if (!vq_arena_next)
        vq_arena_next = vq_arena_base;
    start = align_up(vq_arena_next, 4096UL);
    if (start + size > vq_arena_end) {
        dbg_puts("virtio: queue arena exhausted\n");
        return 0;
    }
    vq_arena_next = start + size;
    return start;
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

    if (dbg_level >= 2)
        dbg_puts("  vq: select\n");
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

    if (dbg_level >= 2) {
        dbg_puts("  vq: region ");
        dbg_dec(region);
        dbg_puts(" bytes\n");
    }
    q->base_lin = arena_get(region);
    if (!q->base_lin)
        return -1;
    q->base_seg = (u16)(q->base_lin >> 4);
    alloc_seg = 0;
    alloc_paras = 0;

    /* zero the flags/idx words and the rings */
    if (dbg_level >= 2) {
        dbg_puts("  vq: zeroing ");
        dbg_hex32(q->base_lin);
        dbg_puts(" len ");
        dbg_dec(region);
        dbg_nl();
    }
    lin_fill(q->base_lin, 0, (unsigned)region);
    if (dbg_level >= 2)
        dbg_puts("  vq: zeroed\n");

    q->last_used = 0;
    q->next_idx  = 0;
    q->desc_next = 0;
    q->busy      = 0;

    if (dbg_level >= 2)
        dbg_puts("  vq: writing pfn\n");
    io_outd(v->iobase + VQ_QUEUE_PFN, q->base_lin >> 12);
    if (dbg_level >= 2)
        dbg_puts("  vq: pfn written\n");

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
    /* the arena is handed out once and stays: nothing to give back */
    q->base_lin = 0;
    q->num = 0;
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
/* Build the chain and kick the device.  Used by both the blocking and the
 * non-blocking submit paths.  Returns the head descriptor index or (u16)-1. */
static u16 vq_add_chain(vdev_t *v, vq_t *q, vbuf_t *bufs, int nbufs)
{
    u32 desc_base = q->base_lin;
    u32 avail_lin = q->base_lin + q->avail_off;
    u16 head, i, slot;

    if (nbufs < 1 || nbufs > 8 || !bufs)
        return (u16)-1;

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
        lin_putl(d + 4, 0);
        lin_putl(d + 8, bufs[i].len);
        lin_putw(d + 12, flags);
        lin_putw(d + 14, next);
    }
    q->desc_next = (u16)((head + nbufs) & (q->num - 1));

    slot = (u16)(q->next_idx & (q->num - 1));
    lin_putw(avail_lin + AVAIL_HDR + (u32)slot * 2, head);
    q->next_idx++;
    lin_putw(avail_lin + 2, q->next_idx);

    io_outw(v->iobase + VQ_QUEUE_NOTIFY, q->sel);
    return head;
}

/* Has the last chain been used?  Consumes one used ring entry when it has. */
int vq_poll_used(vdev_t *v, vq_t *q, u32 *out_len)
{
    u32 used_lin = q->base_lin + q->used_off;
    u16 used_idx = lin_getw(used_lin + 2);

    (void)v;
    if (used_idx == q->last_used)
        return -1;
    {
        u16 elem = (u16)(q->last_used & (q->num - 1));
        u32 ulen = lin_getl(used_lin + USED_HDR + (u32)elem * USED_ELEM + 4);

        q->last_used++;
        if (out_len)
            *out_len = ulen;
    }
    return 0;
}

/* Post a chain and return at once (the caller polls later). */
int vq_submit_nowait(vdev_t *v, vq_t *q, vbuf_t *bufs, int nbufs)
{
    if (vq_add_chain(v, q, bufs, nbufs) == (u16)-1)
        return -1;
    return 0;
}

/* Submit a descriptor chain and wait (poll) for the device to use it. */
int vq_submit(vdev_t *v, vq_t *q, vbuf_t *bufs, int nbufs, u32 *out_len)
{
    u16 head;
    u32 used_lin = q->base_lin + q->used_off;
    u32 start;

    head = vq_add_chain(v, q, bufs, nbufs);
    if (head == (u16)-1)
        return -1;

    start = ticks();
    for (;;) {
        u16 used_idx = lin_getw(used_lin + 2);

        if (used_idx != q->last_used) {
            u16 elem = (u16)(q->last_used & (q->num - 1));
            u32 ulen = lin_getl(used_lin + USED_HDR + (u32)elem * USED_ELEM + 4);

            q->last_used++;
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
