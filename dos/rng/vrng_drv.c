/*
 * vrng_drv.c - VRNG.SYS: virtio-rng as a DOS character device ("VRNG$").
 *
 * Reading from the device fills the caller's buffer with bytes from the
 * virtio entropy queue, so plain DOS tools can use it:
 *
 *      TYPE VRNG$ > NUL          (any read works)
 *      COPY VRNG$ NULL           (a stream of entropy)
 *
 * and a program can open it and read exactly as many bytes as it wants,
 * which is what dos/tools/rngtest.c does.
 *
 * Each read request becomes one buffer on the device's queue and completes
 * before the interrupt routine returns - the device is asked for at most
 * 256 bytes at a time so a caller never waits long for one request.
 */
#include "v9x.h"
#include "virtio.h"
#include "dosdev.h"

#define V9X_TAG "VRNG: "

u16 my_ds;

extern u16 rng_req_off;
extern u16 rng_req_seg;
extern u8  resident_end;

static vdev_t *rngv;
static u8 ready;

/* DOS asks for the next byte with a "non destructive read" before it reads,
 * and that byte has to come out of the following read as well: one byte of
 * lookahead is the whole of the buffering this device needs. */
#define POOL_SIZE 32

static u8 pool[POOL_SIZE];
static u16 pool_len;                    /* bytes still in the pool */
static u16 pool_pos;

/* ---- request header accessors (the header lives in DOS's segment) ------ */
static u8 rh8(rmaddr h, u16 off)                { return rm_getb(h, off); }
static u16 rh16(rmaddr h, u16 off)              { return rm_get16(h, off); }
static void rh_set8(rmaddr h, u16 off, u8 v)    { rm_put8(h, off, v); }
static void rh_set16(rmaddr h, u16 off, u16 v)  { rm_put16(h, off, v); }
static void rh_setptr(rmaddr h, u16 off, u16 seg, u16 o)
{
    rm_put16(h, off, o);
    rm_put16(h, (u16)(off + 2), seg);
}
static void rh_done(rmaddr h, u16 status)       { rh_set16(h, RH_STATUS, status); }
static void rh_fail(rmaddr h, u8 err)           { rh_done(h, (u16)(ST_ERROR | ST_DONE | err)); }

/* ------------------------------------------------------------------ *
 * init
 * ------------------------------------------------------------------ */
static void drv_init(rmaddr h)
{
    rmaddr cfg = RMK(rh16(h, RH_BPBLIST + 2), rh16(h, RH_BPBLIST));
    u16 ver = dos_version();
    u8 k;

    my_ds = seg_cs();
    dbg_port = 0;
    dbg_level = 0;
    if (rm_getb(cfg, 0)) {                      /* CONFIG.SYS options */
        u16 i;
        u8 dbg2 = 0;

        dbg_setup(0x3F8);
        dbg_level = 1;
        /* "DEBUG2" anywhere on the CONFIG.SYS line raises the level */
        for (i = 0; i + 6 <= 64; i++) {
            if (rm_getb(cfg, i) == 'D' &&
                rm_getb(cfg, (u16)(i + 5)) == '2')
                dbg2 = 1;
        }
        if (dbg2)
            dbg_level = 2;
    }

    dbg_puts("\n" V9X_TAG "virtio-rng device driver for DOS\n");
    dbg_puts(V9X_TAG "dos ");
    dbg_dec((ver >> 8) & 0xFF);
    dbg_putc('.');
    dbg_dec(ver & 0xFF);
    dbg_puts(" resident end ");
    dbg_hex16((u16)(u32)&resident_end);
    dbg_nl();

    vdev_scan();
    for (k = 0; ; k++) {
        vdev_t *v = vdev_find_type(VTYPE_RNG, k);

        if (!v)
            break;
        dbg_puts(V9X_TAG "virtio-rng at ");
        dbg_dec(v->bus); dbg_putc(':'); dbg_dec(v->dev); dbg_putc('.');
        dbg_dec(v->fn);
        dbg_puts(" io=");
        dbg_hex16(v->iobase);
        dbg_nl();
        if (vdev_setup(v, 0))
            continue;
        if (rng_attach(v))
            continue;
        vdev_ready(v);
        if (dbg_level >= 2)
            vq_dump(v, &v->q[0]);
        rngv = v;
        ready = 1;
        break;
    }

    if (!ready) {
        dbg_puts(V9X_TAG "no entropy device, driver dropped\n");
        rh_set8(h, RH_NUNITS, 0);
        rh_setptr(h, RH_ENDADDR, my_ds, 0);     /* keep nothing */
        rh_done(h, ST_DONE);
        return;
    }

    rh_set8(h, RH_NUNITS, 0);
    rh_setptr(h, RH_ENDADDR, my_ds, (u16)(u32)&resident_end);
    rh_done(h, ST_DONE);
    dbg_puts(V9X_TAG "resident, device VRNG$\n");
}

/* refill the pool with one device request; returns 0 on success */
static int pool_fill(void)
{
    if (pool_len)
        return 0;
    if (rng_read(rngv, RMK(my_ds, (u16)(u32)pool), POOL_SIZE)) {
        if (dbg_level >= 2)
            dbg_puts(V9X_TAG "pool fill FAILED\n");
        return -1;
    }
    pool_len = POOL_SIZE;
    pool_pos = 0;
    return 0;
}

/* ------------------------------------------------------------------ *
 * requests
 * ------------------------------------------------------------------ */
static void do_read(rmaddr h)
{
    u16 count = rh16(h, RH_COUNT);
    rmaddr buf;
    u16 done = 0;

    buf.seg = rh16(h, (u16)(RH_XFER + 2));
    buf.off = rh16(h, RH_XFER);

    if (!ready) {
        rh_fail(h, E_NOTRDY);
        return;
    }
    if (count > 256)                            /* keep one wait short */
        count = 256;
    if (dbg_level >= 2) {
        dbg_puts(V9X_TAG "read req count=");
        dbg_dec(count);
        dbg_puts(" pool=");
        dbg_dec(pool_len);
        dbg_nl();
    }

    while (done < count) {
        if (!pool_len && pool_fill()) {
            if (dbg_level)
                dbg_puts(V9X_TAG "read failed\n");
            break;
        }
        rm_put8(buf, done, pool[pool_pos++]);
        pool_len--;
        done++;
    }

    rh_set16(h, RH_COUNT, done);
    if (dbg_level >= 2) {
        dbg_puts(V9X_TAG "read gave ");
        dbg_dec(done);
        dbg_nl();
    }
    if (done)
        rh_done(h, ST_DONE);
    else {
        if (dbg_level >= 2)
            dbg_puts(V9X_TAG "read FAIL, status error\n");
        rh_fail(h, E_READ);
    }
}

void __cdecl rng_dos_request(void)
{
    rmaddr h = RMK(rng_req_seg, rng_req_off);
    u8 cmd = rh8(h, RH_CMD);

    if (dbg_level >= 2) {
        dbg_puts(V9X_TAG "req cmd ");
        dbg_dec(cmd);
        dbg_nl();
    }

    switch (cmd) {
    case CMD_INIT:
        drv_init(h);
        break;

    case CMD_INPUT:
        do_read(h);
        break;

    case CMD_NDREAD:
        /* peek the next byte without consuming it */
        if (!ready) {
            rh_fail(h, E_NOTRDY);
            break;
        }
        if (!pool_len && pool_fill()) {
            rh_fail(h, E_READ);
            break;
        }
        rh_set8(h, RH_MEDDESC, pool[pool_pos]); /* the returned character */
        rh_done(h, ST_DONE);
        break;

    case CMD_OPEN:
    case CMD_CLOSE:
    case CMD_ISTAT:
    case CMD_IFLUSH:
    case CMD_IOCTLIN:
    case CMD_IOCTLOUT:
        rh_done(h, ST_DONE);
        break;

    default:
        /* output to an entropy source makes no sense: say so and stay quiet */
        rh_fail(h, E_CMD);
        break;
    }
}
