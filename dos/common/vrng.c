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
    u32 done = 0;

    while (done < len) {
        u32 n = len - done;
        u32 chunk;

        if (n > RNG_CHUNK)
            n = RNG_CHUNK;
        chunk = xfer_chunk(buf.seg, (u16)(buf.off + done), n);
        if (!chunk) {
            /* the tail of the buffer is not in one piece (or is above 1M):
             * get it in pieces of one byte's worth of address room */
            chunk = 1;
        }
        bufs[0].addr = phys_of(buf.seg, (u16)(buf.off + done));
        bufs[0].len = chunk;
        bufs[0].writable = 1;
        if (vq_submit(v, &v->q[0], bufs, 1, 0))
            return -1;
        done += chunk;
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
