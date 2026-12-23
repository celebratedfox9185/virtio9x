/*
 * virtio32.c - the 32-bit virtio core shared by the Windows 9x drivers.
 *
 * Ported from the DOS core (dos/common): same legacy transport, same ring
 * layout, same request formats.  What is different is the world around it -
 * flat 32-bit addressing, page-locked memory instead of DOS paragraphs, and
 * no need for segment gymnastics.
 *
 * Memory: everything the device touches must be at a known *physical*
 * address.  The caller hands us one page-locked, physically contiguous block
 * (VxD `_PageAllocate` with PageContig|PageFixed gives exactly that, and for
 * such memory the linear address is the physical address), and the core
 * carves the virtqueues, the request staging area and the bounce buffer out
 * of it.
 */
#include "v9x32.h"

vctx32_t vx;

void *v9x_mem;                  /* provided by the driver (page locked) */
u32   v9x_mem_phys;
u32   v9x_mem_size;

/* ------------------------------------------------------------------ *
 * port I/O
 * ------------------------------------------------------------------ */
#pragma aux x_inb = "in al, dx" parm [dx] value [al] modify exact [al]
#pragma aux x_inw = "in ax, dx" parm [dx] value [ax] modify exact [ax]
#pragma aux x_inl = "in eax, dx" parm [dx] value [eax] modify exact [eax]
#pragma aux x_outb = "out dx, al" parm [dx] [al] modify exact []
#pragma aux x_outw = "out dx, ax" parm [dx] [ax] modify exact []
#pragma aux x_outl = "out dx, eax" parm [dx] [eax] modify exact []

/* ------------------------------------------------------------------ *
 * PCI configuration (mechanism #1)
 * ------------------------------------------------------------------ */
static u32 pci_addr(u8 bus, u8 dev, u8 fn, u8 reg)
{
    return 0x80000000UL | ((u32)bus << 16) | ((u32)(dev & 0x1F) << 11) |
           ((u32)(fn & 7) << 8) | (reg & 0xFC);
}

u32 pci_read32(u8 bus, u8 dev, u8 fn, u8 reg)
{
    u32 saved = x_inl(0xCF8);
    u32 v;

    x_outl(0xCF8, pci_addr(bus, dev, fn, reg));
    v = x_inl(0xCFC);
    x_outl(0xCF8, saved);
    return v;
}

void pci_write32(u8 bus, u8 dev, u8 fn, u8 reg, u32 val)
{
    u32 saved = x_inl(0xCF8);

    x_outl(0xCF8, pci_addr(bus, dev, fn, reg));
    x_outl(0xCFC, val);
    x_outl(0xCF8, saved);
}

u16 pci_read16(u8 bus, u8 dev, u8 fn, u8 reg)
{
    u32 v = pci_read32(bus, dev, fn, reg & 0xFC);

    return (u16)((reg & 2) ? (v >> 16) : v);
}

u8 pci_read8(u8 bus, u8 dev, u8 fn, u8 reg)
{
    u32 v = pci_read32(bus, dev, fn, reg & 0xFC);

    return (u8)(v >> ((reg & 3) * 8));
}

void pci_write16(u8 bus, u8 dev, u8 fn, u8 reg, u16 val)
{
    u32 v = pci_read32(bus, dev, fn, reg & 0xFC);

    if (reg & 2)
        v = (v & 0xFFFF) | ((u32)val << 16);
    else
        v = (v & 0xFFFF0000UL) | val;
    pci_write32(bus, dev, fn, reg & 0xFC, v);
}

void pci_write8(u8 bus, u8 dev, u8 fn, u8 reg, u8 val)
{
    u32 v = pci_read32(bus, dev, fn, reg & 0xFC);
    u32 sh = (u32)((reg & 3) * 8);

    v &= ~(0xFFUL << sh);
    v |= ((u32)val << sh);
    pci_write32(bus, dev, fn, reg & 0xFC, v);
}

/* ------------------------------------------------------------------ *
 * helpers
 * ------------------------------------------------------------------ */
void *memset32(void *d, int c, u32 n)
{
    u8 *p = (u8 *)d;

    while (n--)
        *p++ = (u8)c;
    return d;
}

void *memcpy32(void *d, const void *s, u32 n)
{
    u8 *p = (u8 *)d;
    const u8 *q = (const u8 *)s;

    while (n--)
        *p++ = *q++;
    return d;
}

u32 strlen32(const char *s)
{
    u32 n = 0;

    while (s[n])
        n++;
    return n;
}

/* A VxD has no cheap wall clock, and the only thing the core needs is a
 * value that differs between requests (the SCSI tag), so a counter will do. */
u64 ticks32(void)
{
    static u32 t;
    return (u64)++t;
}

/* carve `bytes` out of the caller's page-locked block; returns the physical
 * address (and the linear one is the same for that kind of memory) */
static u32 arena_alloc(u32 bytes)
{
    u32 off;

    /* the first 512 bytes of the block are the request staging area, so the
     * rings start after it */
    if (!vx.arena_next)
        vx.arena_next = 512;
    off = (vx.arena_next + 15) & ~15UL;
    if (off + bytes > v9x_mem_size)
        return 0;
    vx.arena_next = off + bytes;
    return v9x_mem_phys + off;
}

#define DEV_AT(p)   ((volatile u8 *)(v9x_mem) + ((p) - v9x_mem_phys))
#define LIN(p)      ((u32)(v9x_mem) + ((p) - v9x_mem_phys))

/* the same, for the front ends that live in their own file */
u32 v32_arena(u32 bytes)
{
    return arena_alloc(bytes);
}

u32 v32_lin(u32 phys)
{
    return LIN(phys);
}

/* ------------------------------------------------------------------ *
 * device discovery
 * ------------------------------------------------------------------ */
static u8 type_from(u16 vendor, u16 device, u16 subsys)
{
    u16 t;

    if (vendor != 0x1AF4)
        return 0;
    t = subsys & 0x7F;
    if (t >= 1 && t <= 0x40)
        return (u8)t;                   /* subsystem ID carries the type */
    if ((device & 0xFF00) == 0x1000) {
        /* the legacy PCI numbering (which is *not* the virtio type): net 0,
         * block 1, console 3, scsi 4, rng 5, 9p 9, input 0x12.  The whole
         * low byte matters, not just its low nibble: 0x12 is input, and
         * masking it with 0x0F would read as the block device. */
        switch (device & 0xFF) {
        case 0x00: return VTYPE_NET;
        case 0x01: return VTYPE_BLK;
        case 0x03: return VTYPE_CONSOLE;
        case 0x04: return VTYPE_SCSI;
        case 0x05: return VTYPE_RNG;
        case 0x12: return VTYPE_INPUT;
        default: return 0;
        }
    }
    return 0;
}

void v32_scan(void)
{
    u8 bus, dev, fn;
    u8 hdr;

    vx.ndev = 0;
    memset32(vx.dev, 0, sizeof(vx.dev));
    for (bus = 0; bus < 2 && vx.ndev < MAX_VDEVS32; bus++) {
        for (dev = 0; dev < 32 && vx.ndev < MAX_VDEVS32; dev++) {
            hdr = pci_read8(bus, dev, 0, 0x0E);
            if (hdr == 0xFF)
                continue;
            for (fn = 0; fn < 8 && vx.ndev < MAX_VDEVS32; fn++) {
                u16 vendor, device, subsys;
                u32 bar0;
                vdev32_t *v;

                if (fn && !(hdr & 0x80))
                    break;
                vendor = pci_read16(bus, dev, fn, 0x00);
                if (vendor != 0x1AF4)
                    continue;
                device = pci_read16(bus, dev, fn, 0x02);
                subsys = pci_read16(bus, dev, fn, 0x2E);
                {
                    u8 t = type_from(vendor, device, subsys);

                    /* every type a driver in this tree drives.  A device of
                     * another type is skipped here; scanning it would only
                     * give it a BAR it may not need */
                    if (t != VTYPE_NET && t != VTYPE_BLK && t != VTYPE_SCSI &&
                        t != VTYPE_RNG && t != VTYPE_CONSOLE &&
                        t != VTYPE_INPUT)
                        continue;
                    if (device < 0x1000 || device > 0x103F)
                        continue;       /* modern only: no legacy window */
                    v = &vx.dev[vx.ndev];
                    v->used = 1;
                    v->type = t;
                    v->bus = bus;
                    v->dev = dev;
                    v->fn = fn;
                    v->irq = pci_read8(bus, dev, fn, 0x3C);
                    bar0 = pci_read32(bus, dev, fn, 0x10);
                    if (!(bar0 & 1) || !(bar0 & 0xFFFC))
                        continue;       /* no legacy I/O window in BAR0 */
                    v->iobase = (u16)(bar0 & 0xFFFC);
                    vx.ndev++;
                }
            }
        }
    }
}

vdev32_t *v32_find(u8 type, int nth)
{
    int i;

    for (i = 0; i < (int)vx.ndev; i++) {
        if (vx.dev[i].type == type) {
            if (!nth)
                return &vx.dev[i];
            nth--;
        }
    }
    return 0;
}

void v32_reset(vdev32_t *v)
{
    x_outb(v->iobase + VQ_STATUS, 0);
}

int v32_setup(vdev32_t *v, u32 want)
{
    u32 host, guest;

    /* enable I/O decoding and keep INTx out of Windows' way: we poll */
    {
        u16 cmd = pci_read16(v->bus, v->dev, v->fn, 0x04);

        cmd |= 0x0003;                  /* I/O + memory space */
        cmd |= 0x0400;                  /* interrupt disable */
        pci_write16(v->bus, v->dev, v->fn, 0x04, cmd);
    }

    v32_reset(v);
    x_outb(v->iobase + VQ_STATUS, VS_ACKNOWLEDGE);
    x_outb(v->iobase + VQ_STATUS, VS_ACKNOWLEDGE | VS_DRIVER);
    host = x_inl(v->iobase + VQ_HOST_FEATURES);
    v->host_features = host;
    guest = host & want;
    x_outl(v->iobase + VQ_GUEST_FEATURES, guest);
    v->features = guest;
    return 0;
}

void v32_ready(vdev32_t *v)
{
    x_outb(v->iobase + VQ_STATUS, VS_ACKNOWLEDGE | VS_DRIVER | VS_DRIVER_OK);
}

/* ------------------------------------------------------------------ *
 * virtqueues
 * ------------------------------------------------------------------ */
int v32_q_setup(vdev32_t *v, u16 sel, vq32_t *q)
{
    u16 num;
    u32 avail_off, used_off, region;

    memset32(q, 0, sizeof(*q));
    q->sel = sel;
    x_outw(v->iobase + VQ_QUEUE_SELECT, sel);
    num = x_inw(v->iobase + VQ_QUEUE_NUM);
    if (num < 2 || num > VQ_MAX_NUM)
        return -1;
    q->num = num;
    avail_off = 16UL * num;
    used_off = (avail_off + 4 + 2UL * num + 2 + 4095UL) & ~4095UL;
    region = used_off + 4 + 8UL * num;
    q->base = arena_alloc(region);
    if (!q->base)
        return -1;
    q->avail_off = (u16)avail_off;
    q->used_off = (u16)used_off;
    memset32((void *)LIN(q->base), 0, region);
    /* the ring region has to be page aligned for the legacy PFN register */
    if (q->base & 0xFFF)
        return -1;
    x_outl(v->iobase + VQ_QUEUE_PFN, q->base >> 12);
    return 0;
}

/* Lay `n` descriptors out as a chain starting at `head` and put it in the
 * avail ring, then tell the device.  The caller owns the descriptor slots
 * (v32_submit takes them from the queue's bump pointer, v32_submit_at is given
 * them), which is what makes it possible to know later which buffer the device
 * filled. */
static int post_chain(vdev32_t *v, vq32_t *q, u16 head, vbuf32_t *bufs,
                      int n)
{
    u16 i, slot;
    u32 desc = LIN(q->base);
    u32 avail = LIN(q->base) + q->avail_off;

    if (n < 1 || n > 8)
        return -1;
    for (i = 0; i < (u16)n; i++) {
        u16 idx = (u16)((head + i) & (q->num - 1));
        volatile u32 *d = (volatile u32 *)(desc + (u32)idx * 16);
        u32 flags = 0;
        u16 next = (u16)((head + i + 1) & (q->num - 1));

        if (i + 1 < (u16)n)
            flags |= VDESC_F_NEXT;
        if (bufs[i].writable)
            flags |= VDESC_F_WRITE;
        d[0] = bufs[i].addr;
        d[1] = 0;
        d[2] = bufs[i].len;
        *(volatile u16 *)(desc + (u32)idx * 16 + 12) = (u16)flags;
        *(volatile u16 *)(desc + (u32)idx * 16 + 14) = next;
    }
    slot = (u16)(q->next_idx & (q->num - 1));
    *(volatile u16 *)(avail + 4 + (u32)slot * 2) = head;
    q->next_idx++;
    *(volatile u16 *)(avail + 2) = q->next_idx;

    x_outw(v->iobase + VQ_QUEUE_NOTIFY, q->sel);
    return 0;
}

int v32_submit_at(vdev32_t *v, vq32_t *q, u16 head, vbuf32_t *bufs, int n)
{
    if (post_chain(v, q, head, bufs, n))
        return -1;
    /* the descriptors are the caller's, so the bump pointer only has to stay
     * ahead of them if the same queue is also used for one-shot chains */
    q->desc_next = (u16)((head + n) & (q->num - 1));
    return 0;
}

/* Take the next used entry off the ring, if there is one.  Returns 0 and
 * fills in the entry's length and the descriptor index it used, or -1 when
 * nothing has completed.  This is the polling half of the receive path. */
int v32_poll_used(vdev32_t *v, vq32_t *q, u32 *out_len, u16 *out_id)
{
    u32 used = LIN(q->base) + q->used_off;
    u16 used_idx = *(volatile u16 *)(used + 2);

    if (used_idx == q->last_used)
        return -1;
    {
        u16 elem = (u16)(q->last_used & (q->num - 1));
        u32 ulen = *(volatile u32 *)(used + 4 + (u32)elem * 8 + 4);
        u16 uid = *(volatile u16 *)(used + 4 + (u32)elem * 8 + 0);
        u16 rid = *(volatile u16 *)(used + 4 + (u32)elem * 8 + 2);

        q->last_used++;
        if (out_len)
            *out_len = ulen;
        if (out_id)
            *out_id = uid;
        (void)rid;
    }
    x_inb(v->iobase + VQ_ISR);          /* acknowledge: we poll */
    return 0;
}

int v32_submit(vdev32_t *v, vq32_t *q, vbuf32_t *bufs, int n, u32 *out_len)
{
    u16 head, id;
    u32 used = LIN(q->base) + q->used_off;
    u32 spins;

    head = q->desc_next;
    if (post_chain(v, q, head, bufs, n))
        return -1;
    q->desc_next = (u16)((head + n) & (q->num - 1));

    for (spins = 0; spins < 200000000UL; spins++) {
        u16 used_idx = *(volatile u16 *)(used + 2);

        if (used_idx != q->last_used) {
            if (v32_poll_used(v, q, out_len, &id) == 0)
                return 0;
        }
    }
    return -2;                          /* timed out */
}

/* ------------------------------------------------------------------ *
 * virtio-net device configuration
 * ------------------------------------------------------------------ */
void v32_read_mac(vdev32_t *v)
{
    u32 lo = x_inl(v->iobase + VQ_CONFIG + 0);
    u32 hi = x_inl(v->iobase + VQ_CONFIG + 4);

    v->mac[0] = (u8)(lo);
    v->mac[1] = (u8)(lo >> 8);
    v->mac[2] = (u8)(lo >> 16);
    v->mac[3] = (u8)(lo >> 24);
    v->mac[4] = (u8)(hi);
    v->mac[5] = (u8)(hi >> 8);
    v->link_up = 1;
    if (v->features & (1UL << VNET_F_STATUS))
        v->link_up = (u8)(x_inw(v->iobase + VQ_CONFIG + 6) & 1);
}

/* ------------------------------------------------------------------ *
 * virtio-blk
 * ------------------------------------------------------------------ */
int v32_blk_attach(vdev32_t *v)
{
    if (v32_q_setup(v, 0, &v->q[0]) < 0)
        return -1;
    v->capacity_lo = x_inl(v->iobase + VQ_CONFIG + 0);
    v->capacity_hi = x_inl(v->iobase + VQ_CONFIG + 4);
    return 0;
}

static int blk_do(vdev32_t *v, u8 type, u32 sec_lo, u32 sec_hi,
                  u32 buf_phys, u32 len)
{
    vbuf32_t bufs[3];
    u8 *req = (u8 *)v9x_mem + 32;       /* staging inside the handed block */
    u32 req_phys = v9x_mem_phys + 32;
    u8 *st = (u8 *)v9x_mem + 24;
    u32 st_phys = v9x_mem_phys + 24;

    *(u32 *)(req + 0) = type;
    *(u32 *)(req + 4) = 0;
    *(u32 *)(req + 8) = sec_lo;
    *(u32 *)(req + 12) = sec_hi;
    *st = 0xEE;

    bufs[0].addr = req_phys;
    bufs[0].len = 16;
    bufs[0].writable = 0;
    bufs[1].addr = buf_phys;
    bufs[1].len = len;
    bufs[1].writable = (type == VBLK_T_IN);
    bufs[2].addr = st_phys;
    bufs[2].len = 1;
    bufs[2].writable = 1;
    if (len == 0) {
        /* flush: header + status only */
        bufs[1] = bufs[2];
        return v32_submit(v, &v->q[0], bufs, 2, 0) || *st ? -1 : 0;
    }
    if (v32_submit(v, &v->q[0], bufs, 3, 0))
        return -1;
    return *st ? -1 : 0;
}

int v32_blk_rw(vdev32_t *v, int write, u32 sec_lo, u32 sec_hi,
               u32 buf_phys, u32 len)
{
    u32 done = 0;

    while (done < len) {
        u32 n = len - done;

        if (n > 65536UL)
            n = 65536UL;
        n &= ~511UL;
        if (!n)
            n = len - done;
        if (blk_do(v, (u8)(write ? VBLK_T_OUT : VBLK_T_IN),
                   sec_lo + done / 512, sec_hi, buf_phys + done, n))
            return -1;
        done += n;
    }
    return 0;
}

int v32_blk_flush(vdev32_t *v)
{
    if (!(v->features & (1UL << VBLK_F_FLUSH)))
        return 0;
    return blk_do(v, VBLK_T_FLUSH, 0, 0, 0, 0);
}

/* ------------------------------------------------------------------ *
 * virtio-rng
 * ------------------------------------------------------------------ */
int v32_rng_attach(vdev32_t *v)
{
    return v32_q_setup(v, 0, &v->q[0]);
}

int v32_rng_read(vdev32_t *v, void *buf, u32 len)
{
    vbuf32_t b;

    b.addr = v9x_mem_phys + ((u32)(u8 *)buf - (u32)(u8 *)v9x_mem);
    b.len = len;
    b.writable = 1;
    return v32_submit(v, &v->q[0], &b, 1, 0);
}

/* ------------------------------------------------------------------ *
 * virtio-scsi
 * ------------------------------------------------------------------ */
int v32_scsi_attach(vdev32_t *v)
{
    if (v32_q_setup(v, VSCSI_Q_REQ, &v->q[0]) < 0)
        return -1;
    v->sense_len = (u16)x_inl(v->iobase + VQ_CONFIG + 20);
    v->cdb_len = (u16)x_inl(v->iobase + VQ_CONFIG + 24);
    if (!v->sense_len || v->sense_len > VSCSI_SENSE_LEN)
        v->sense_len = VSCSI_SENSE_LEN;
    if (!v->cdb_len || v->cdb_len > VSCSI_CDB_LEN)
        v->cdb_len = VSCSI_CDB_LEN;
    /* tell the device how much sense data and how large a CDB we will use */
    x_outl(v->iobase + VQ_CONFIG + 20, v->sense_len);
    x_outl(v->iobase + VQ_CONFIG + 24, v->cdb_len);
    return 0;
}

int v32_scsi_cmd(vdev32_t *v, u8 target, u16 lun, const u8 *cdb, u8 cdblen,
                 u32 data_phys, u32 datalen, int dir, scsi_res32_t *res)
{
    vbuf32_t bufs[3];
    u32 req_phys = v9x_mem_phys + 128;  /* request staging */
    u32 resp_phys = v9x_mem_phys + 256; /* response staging */
    u8 *req = (u8 *)v9x_mem + 128;
    u8 *resp = (u8 *)v9x_mem + 256;
    u32 tag = (u32)ticks32();                   /* any unique value will do */
    u16 i;
    int nb = 0;

    memset32(req, 0, 51);
    req[0] = 1;                         /* SAM-5 single level LUN */
    req[1] = target;
    req[2] = (u8)(lun >> 8);
    req[3] = (u8)lun;
    *(u32 *)(req + 8) = tag;
    *(u32 *)(req + 12) = 0;
    for (i = 0; i < cdblen && i < VSCSI_CDB_LEN; i++)
        req[19 + i] = cdb[i];

    memset32(resp, 0, 12 + VSCSI_SENSE_LEN);
    resp[10] = 0xFF;
    resp[11] = 0xFF;

    bufs[nb].addr = req_phys;  bufs[nb].len = 51;    bufs[nb].writable = 0; nb++;
    if (datalen && dir != SCSI32_NONE) {
        bufs[nb].addr = data_phys;
        bufs[nb].len = datalen;
        bufs[nb].writable = (dir == SCSI32_IN);
        nb++;
    }
    bufs[nb].addr = resp_phys; bufs[nb].len = 12 + VSCSI_SENSE_LEN; bufs[nb].writable = 1; nb++;

    if (v32_submit(v, &v->q[0], bufs, nb, 0))
        return -1;
    if (res) {
        u32 sl = *(u32 *)(resp + 0);

        if (sl > VSCSI_SENSE_LEN)
            sl = VSCSI_SENSE_LEN;
        res->sense_len = (u8)sl;
        res->status = resp[10];
        res->response = resp[11];
        memcpy32(res->sense, resp + 12, sl);
        if (resp[11])
            return -1;
    }
    return 0;
}
