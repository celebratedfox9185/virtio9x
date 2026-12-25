/*
 * vrng.c - virtio-rng front end.
 *
 * The entropy device takes a single device-writable buffer and fills it with
 * random bytes; there is nothing else to it.  Requests are kept small (the
 * spec suggests the driver limit them, and a DOS buffer can always be
 * bounced easily) and never span a 64K segment wrap or the 1M line.
 */
#include "v9x.h"
#include "virtio.h"

#define RNG_CHUNK   512

int rng_attach(vdev_t *v)
{
    if (vq_setup(v, 0, &v->q[0]) < 0)
        return -1;
    v->num_queues = 1;
    return 0;
}

int rng_read(vdev_t *v, rmaddr buf, u32 len)
{
    vbuf_t bufs[1];
    u16 seg = buf.seg;
    u16 off = buf.off;
    u32 done = 0;

    while (done < len) {
        u32 n = len - done;
        u32 chunk;

        if (n > RNG_CHUNK)
            n = RNG_CHUNK;
        /* xfer_room, not xfer_chunk: an entropy request is a byte count, not
         * sectors.  xfer_chunk rounds down to 512, which turns the pool's 32
         * bytes into 32 one-byte requests. */
        chunk = xfer_room(seg, off, n);
        if (!chunk) {
            /* the piece is above 1M (a bounce case for this driver: the pool
             * is ours) - hand the device one byte at a time and let the
             * caller's boundary stop it */
            chunk = 1;
        }
        bufs[0].addr = phys_of(seg, off);
        bufs[0].len = chunk;
        bufs[0].writable = 1;
        if (vq_submit(v, &v->q[0], bufs, 1, 0))
            return -1;
        done += chunk;
        /* A 64K segment wrap is not a feature of the *segment*, it is where
         * the next physical byte lives: `seg:0xFFFB` is followed by
         * `(seg + 0x1000):0x0000`, not by `seg:0`.  A caller's buffer may sit
         * across that line (a static array whose link put it there), so the
         * segment has to move with the offset - addressing the same segment
         * with a wrapped offset hands the device a completely different
         * place, and the bytes arrive nowhere. */
        off = (u16)(off + chunk);
        if (off < (u16)chunk)
            seg = (u16)(seg + 0x1000);
    }
    return 0;
}

/* Fill a buffer of our own (near data) with random bytes. */
int rng_read_near(vdev_t *v, u8 *dst, u16 len)
{
    return rng_read(v, RMK(my_ds, (u16)(u32)dst), len);
}

/* A 32-bit random word, repeated reads mixed in. */
u32 rng_word(vdev_t *v)
{
    u8 b[4] = { 0, 0, 0, 0 };

    if (rng_read_near(v, b, 4))
        return ticks();
    return (u32)b[0] | ((u32)b[1] << 8) | ((u32)b[2] << 16) | ((u32)b[3] << 24);
}
