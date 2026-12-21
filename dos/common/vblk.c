/*
 * vblk.c - virtio-blk front end.
 *
 * Legacy request layout (no VIRTIO_F_ANY_LAYOUT negotiated, so the 0.9.5
 * order applies): device-readable header first, then the data buffer, then
 * the device-writable status byte.
 *
 * The data buffer is the caller's own memory: its physical address goes
 * straight into the descriptor, so a disk read or write never needs a
 * bounce buffer in the common case.  Requests are split so that one virtio
 * request never spans a 64K segment wrap or the 1M line (see chunk_len()),
 * because in real mode either of those would turn a "contiguous" buffer into
 * two unrelated pieces of memory; callers whose buffer sits in the upper
 * memory area (segment >= 0xA000, i.e. UMBs and the like, where EMM386 may
 * have remapped pages) are bounced through blk_bounce() the same way the
 * FreeDOS kernel does it for its own buffers.
 */
#include "v9x.h"
#include "virtio.h"

reqstage_t rs;                 /* shared staging area (defined here) */

#define BOUNCE_SIZE     2048
static u8 bounce_area[BOUNCE_SIZE];

static void put32(u8 *p, u32 v)
{
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
    p[2] = (u8)(v >> 16);
    p[3] = (u8)(v >> 24);
}

int blk_attach(vdev_t *v)
{
    if (dbg_level >= 2)
        dbg_puts("  blk: queue setup\n");
    if (vq_setup(v, 0, &v->q[0]) < 0)
        return -1;
    if (dbg_level >= 2)
        dbg_puts("  blk: reading config\n");
    v->num_queues = 1;

    /* capacity is the first 64 bits of the device specific config and is
     * always valid; everything after it only exists if the matching feature
     * was negotiated, so it is only read in that case. */
    v->capacity_lo = io_ind(v->iobase + VQ_CONFIG + 0);
    v->capacity_hi = io_ind(v->iobase + VQ_CONFIG + 4);
    v->blk_size = 0;
    if (v->features & (1UL << VBLK_F_BLK_SIZE))
        v->blk_size = (u16)(io_ind(v->iobase + VQ_CONFIG + 20) & 0xFFFF);
    if (v->features & (1UL << VBLK_F_SEG_MAX))
        v->seg_max = io_ind(v->iobase + VQ_CONFIG + 12);
    if (v->features & (1UL << VBLK_F_SIZE_MAX))
        v->size_max = io_ind(v->iobase + VQ_CONFIG + 8);

    if (dbg_level >= 2) {
        dbg_puts("  virtio-blk capacity ");
        dbg_hex32(v->capacity_hi);
        dbg_putc(':');
        dbg_hex32(v->capacity_lo);
        dbg_puts(" blk_size ");
        dbg_dec(v->blk_size);
        dbg_nl();
    }
    return 0;
}

/* largest transfer we can hand the device in one request from this buffer */
static u32 chunk_len(u16 seg, u16 off, u32 want)
{
    u32 room = 0x10000UL - off;              /* no 64K segment wrap */
    u32 phys = phys_of(seg, off);

    if (phys < 0x100000UL) {
        u32 to1m = 0x100000UL - phys;
        if (room > to1m)
            room = to1m;
    } else {
        return 0;                            /* above 1M: bounce it */
    }
    if (want > room)
        want = room;
    if (want > XFER_CHUNK_MAX)
        want = XFER_CHUNK_MAX;
    return want & ~511UL;
}

static int blk_do(vdev_t *v, u8 type, u32 sec_lo, u32 sec_hi, u32 phys, u32 len)
{
    vbuf_t bufs[3];
    u32 ulen = 0;
    int rc;

    put32(&rs.req[0], type);
    put32(&rs.req[4], 0);
    put32(&rs.req[8], sec_lo);
    put32(&rs.req[12], sec_hi);
    rs.status = 0xEE;                /* the device must set this to 0xFF */

    bufs[0].addr = OWN_PHYS(&rs.req[0]);
    bufs[0].len = 16;
    bufs[0].writable = 0;
    bufs[1].addr = phys;
    bufs[1].len = len;
    bufs[1].writable = (type == VBLK_T_IN);
    bufs[2].addr = OWN_PHYS(&rs.status);
    bufs[2].len = 1;
    bufs[2].writable = 1;

    rc = vq_submit(v, &v->q[0], bufs, 3, &ulen);
    if (rc)
        return rc;
    if (rs.status != 0x00) {
        dbg_puts("virtio-blk: status ");
        dbg_hex8(rs.status);
        dbg_nl();
        return 0x100 | (rs.status & 0xFF);
    }
    return 0;
}

int blk_flush(vdev_t *v)
{
    if (!(v->features & (1UL << VBLK_F_FLUSH)))
        return 0x200;           /* not supported: caller ignores */
    return blk_do(v, VBLK_T_FLUSH, 0, 0, 0, 0);
}

/* Read or write nsec sectors starting at the given 64-bit sector number. */
int blk_rw(vdev_t *v, int write, u32 sec_lo, u32 sec_hi, rmaddr buf, u16 nsec)
{
    u32 want = (u32)nsec * 512UL;
    u16 seg = buf.seg;
    u16 off = buf.off;

    if (!nsec)
        return 0;
    if (sec_hi || (sec_lo + nsec) < sec_lo)
        return 0x101;                   /* beyond 2TB: not our problem */
    if (v->capacity_hi == 0 && (u32)sec_lo + (u32)nsec > v->capacity_lo)
        return 0x102;                   /* out of range */

    /* Buffers in the upper memory area (UMBs, and anything a caller put
     * behind 640K) are bounced: EMM386 and friends may have remapped those
     * pages, so the linear address is not trustworthy there. */
    if (seg >= 0xA000) {
        while (want) {
            u32 n = want;
            if (n > BOUNCE_SIZE) n = BOUNCE_SIZE;
            n &= ~511UL;
            if (!n) break;
            if (write) {
                lin_copy(phys_of(my_ds, (u16)(u32)bounce_area), phys_of(seg, off), (unsigned)n);
                if (blk_do(v, VBLK_T_OUT, sec_lo, sec_hi, phys_of(my_ds, (u16)(u32)bounce_area), n))
                    return 0x103;
            } else {
                if (blk_do(v, VBLK_T_IN, sec_lo, sec_hi, phys_of(my_ds, (u16)(u32)bounce_area), n))
                    return 0x104;
                lin_copy(phys_of(seg, off), phys_of(my_ds, (u16)(u32)bounce_area), (unsigned)n);
            }
            sec_lo += n / 512;
            off = (u16)(off + n);
            want -= n;
        }
        return 0;
    }

    while (want) {
        u32 n = chunk_len(seg, off, want);

        if (!n) {                       /* straddles the 1M line: bounce */
            u32 b = want > BOUNCE_SIZE ? BOUNCE_SIZE : want;
            b &= ~511UL;
            if (!b)
                break;
            if (write) {
                lin_copy(phys_of(my_ds, (u16)(u32)bounce_area), phys_of(seg, off), (unsigned)b);
                if (blk_do(v, VBLK_T_OUT, sec_lo, sec_hi, phys_of(my_ds, (u16)(u32)bounce_area), b))
                    return 0x105;
            } else {
                if (blk_do(v, VBLK_T_IN, sec_lo, sec_hi, phys_of(my_ds, (u16)(u32)bounce_area), b))
                    return 0x106;
                lin_copy(phys_of(seg, off), phys_of(my_ds, (u16)(u32)bounce_area), (unsigned)b);
            }
            n = b;
        } else {
            u8 t = write ? VBLK_T_OUT : VBLK_T_IN;
            int rc = blk_do(v, t, sec_lo, sec_hi, phys_of(seg, off), n);
            if (rc)
                return rc;
        }
        sec_lo += n / 512;
        off = (u16)(off + n);
        want -= n;
    }
    return 0;
}

int blk_read(vdev_t *v, u32 lo, u32 hi, rmaddr buf, u16 nsec)
{
    return blk_rw(v, 0, lo, hi, buf, nsec);
}

int blk_write(vdev_t *v, u32 lo, u32 hi, rmaddr buf, u16 nsec)
{
    return blk_rw(v, 1, lo, hi, buf, nsec);
}

/* Read one sector into our own bounce area and return it: used by the
 * partition scan and by anything that needs a peek at the disk. */
int blk_peek_sector(vdev_t *v, u32 sector_lo, u32 sector_hi, u8 *dst, u16 bytes)
{
    int rc = blk_read(v, sector_lo, sector_hi,
                      RMK(my_ds, (u16)(u32)bounce_area), 1);
    if (rc)
        return rc;
    if (bytes) {
        u16 n = bytes > BOUNCE_SIZE ? BOUNCE_SIZE : bytes;
        copy_bytes(dst, bounce_area, n);
    }
    return 0;
}
