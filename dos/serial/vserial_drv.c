/*
 * vserial_drv.c - VIRTCON.SYS: virtio-console as a DOS character device.
 *
 * VIRTCON$ is a byte pipe to the host with nothing in between - no network, no
 * serial port, no framing - which is what makes it useful for three things:
 *
 *      ECHO hello > VIRTCON$        a log channel the host can read
 *      COPY FILE.BIN VIRTCON$       a file drop
 *      TYPE VIRTCON$ > REPLY.TXT    the host's answers, back into DOS
 *
 * DOS drives it with the usual character-device requests: CMD_OUTPUT (write),
 * CMD_INPUT (read), the non-destructive read and the status probes.  All of it
 * is polled: a write is handed to the device and waited for, a read looks once
 * - when the host has nothing, DOS gets end-of-input rather than a hang, which
 * is what a pipe should do.
 *
 * The two virtqueues need ~56K of ring, which cannot live in a driver's single
 * 64K segment, so the arena comes from DOS (dos_alloc) and is handed to the
 * front end - the same thing VNET.SYS does for its two queues.
 */
#include "v9x.h"
#include "virtio.h"
#include "dosdev.h"

#define V9X_TAG "VIRTCON: "

#define VS_ARENA_PARAS  0x1000          /* 64K of DOS memory for two rings */
#define VS_CHUNK        128             /* bytes moved per request, at most */

/* character device request header: the count is one byte at 0x0D and the
 * transfer address a far pointer at 0x0E (DOSDevices 4: read/write) */
#define RH_CNT8         0x0D

u16 my_ds;

extern u16 vs_req_off;
extern u16 vs_req_seg;
extern u8  resident_end;

static vdev_t *vser;
static u8 ready;
static u16 arena_seg;
static u32 arena_bytes;
static u8 xbuf[VS_CHUNK];

/* ---- request header accessors (the header lives in DOS's segment) ------ */
static u8 rh8(rmaddr h, u16 off)                { return rm_getb(h, off); }
static u16 rh16(rmaddr h, u16 off)              { return rm_get16(h, off); }
static void rh_set8(rmaddr h, u16 off, u8 v)    { rm_put8(h, off, v); }
static void rh_set16(rmaddr h, u16 off, u16 v)  { rm_put16(h, off, v); }
static void rh_done(rmaddr h, u16 status)       { rh_set16(h, RH_STATUS, status); }
static void rh_fail(rmaddr h, u8 err)           { rh_done(h, (u16)(ST_ERROR | ST_DONE | err)); }

static u16 req_count(rmaddr h)
{
    u16 n = rh8(h, RH_CNT8);

    if (!n)
        n = rh16(h, RH_COUNT);          /* some callers fill the word instead */
    return n;
}

static rmaddr req_buf(rmaddr h)
{
    rmaddr a;

    a.off = rh16(h, RH_XFER);
    a.seg = rh16(h, (u16)(RH_XFER + 2));
    return a;
}

/* ------------------------------------------------------------------ *
 * init
 * ------------------------------------------------------------------ */
static void drv_init(rmaddr h)
{
    rmaddr cfg = RMK(rh16(h, RH_BPBLIST + 2), rh16(h, RH_BPBLIST));
    u16 ver = dos_version();
    vdev_t *v;

    dbg_port = 0;
    dbg_level = 0;
    {
        u16 i;
        for (i = 0; i < 80; i++) {
            if (rm_getb(cfg, i) == 'D' && rm_getb(cfg, (u16)(i + 1)) == 'E' &&
                rm_getb(cfg, (u16)(i + 2)) == 'B' &&
                rm_getb(cfg, (u16)(i + 3)) == 'U' &&
                rm_getb(cfg, (u16)(i + 4)) == 'G') {
                dbg_setup(0x3F8);
                dbg_level = 1;
                if (rm_getb(cfg, (u16)(i + 5)) == '2')
                    dbg_level = 2;
                break;
            }
        }
    }

    dbg_puts("\n" V9X_TAG "virtio-console device driver for DOS\n");
    dbg_puts(V9X_TAG "dos ");
    dbg_dec((ver >> 8) & 0xFF);
    dbg_putc('.');
    dbg_dec(ver & 0xFF);
    dbg_nl();

    vdev_scan();
    v = vdev_find_type(VTYPE_CONSOLE, 0);
    if (!v) {
        dbg_puts(V9X_TAG "no virtio-console device, driver dropped\n");
        rh_done(h, ST_DONE);
        return;
    }
    dbg_puts(V9X_TAG "virtio-console at ");
    dbg_dec(v->bus);
    dbg_putc(':');
    dbg_dec(v->dev);
    dbg_putc('.');
    dbg_dec(v->fn);
    dbg_puts(" io=");
    dbg_hex16(v->iobase);
    dbg_nl();

    /* The two queue regions live in extra resident memory this driver
     * reserved for itself at INIT time - exactly like VNET.SYS: asking DOS for
     * a block with INT 21h AH=48h from a driver's INIT hands back memory
     * *inside the driver's own block* (the first attempt here got the driver's
     * own segment back, wrote two ring regions over itself and hung the
     * machine).  The way to keep memory past the image is to say so in the
     * INIT reply, which is what RH_ENDADDR below does. */
    {
        u32 num = 1024UL;
        u32 used_off = (18UL * num + 6UL + 4095UL) & ~4095UL;
        u32 region = used_off + 4UL + 8UL * num;
        u16 img_paras = (u16)(((u16)(u32)&resident_end + 15) / 16);
        u16 arena_paras;

        arena_bytes = 2UL * region + 0x3000UL;      /* + page align slack */
        arena_paras = (u16)((arena_bytes + 15UL) / 16UL);
        arena_seg = (u16)(my_ds + img_paras);

        dbg_puts(V9X_TAG "arena ");
        dbg_hex16(arena_seg);
        dbg_puts(" ");
        dbg_dec((u16)(arena_bytes >> 10));
        dbg_puts("K (image ");
        dbg_dec(img_paras);
        dbg_puts(" para)\n");

        if (vserial_init(v, arena_seg, arena_bytes) < 0) {
            dbg_puts(V9X_TAG "queue setup failed, driver dropped\n");
            rh_done(h, ST_DONE);
            return;
        }
        vser = v;
        ready = 1;

        dbg_puts(V9X_TAG "resident, device VIRTCON$\n");

        /* say hello: the host side of the test rig waits for this */
        vserial_write(V9X_TAG "driver ready\r\n", 22);
        dbg_puts(V9X_TAG "hello sent\n");

        /* keep the arena: DOS releases everything past this offset */
        rm_put16(h, RH_ENDADDR, (u16)(my_ds + img_paras + arena_paras));
        rm_put16(h, (u16)(RH_ENDADDR + 2), 0);
    }
    rh_done(h, ST_DONE);
}

/* ------------------------------------------------------------------ *
 * requests
 * ------------------------------------------------------------------ */
static void drv_input(rmaddr h)
{
    u16 count = req_count(h);
    rmaddr buf = req_buf(h);
    u16 i;

    if (!ready) {
        rh_fail(h, E_NOTRDY);
        return;
    }
    if (count > VS_CHUNK)
        count = VS_CHUNK;
    if (count) {
        int got = vserial_read(xbuf, (u16)count);

        if (got <= 0) {
            /* nothing from the host: end of input, not a hang */
            rh_set16(h, RH_COUNT, 0);
            rh_done(h, ST_DONE);
            return;
        }
        for (i = 0; i < (u16)got; i++)
            rm_put8(buf, i, xbuf[i]);
        count = (u16)got;
    }
    rh_set16(h, RH_COUNT, count);
    rh_done(h, ST_DONE);
}

static void drv_output(rmaddr h)
{
    u16 count = req_count(h);
    rmaddr buf = req_buf(h);
    u16 i;

    if (!ready) {
        rh_fail(h, E_NOTRDY);
        return;
    }
    if (count > VS_CHUNK)
        count = VS_CHUNK;
    for (i = 0; i < count; i++)
        xbuf[i] = rm_getb(buf, i);
    if (count && vserial_write(xbuf, count)) {
        rh_fail(h, E_WRITE);
        return;
    }
    rh_set16(h, RH_COUNT, count);
    rh_done(h, ST_DONE);
}

static void drv_request(rmaddr h)
{
    u8 cmd = rh8(h, RH_CMD);

    if (dbg_level >= 2) {
        dbg_puts(V9X_TAG "req cmd ");
        dbg_dec(cmd);
        dbg_nl();
    }

    switch (cmd) {
    case CMD_INIT:
        drv_init(h);
        return;

    case CMD_INPUT:
        drv_input(h);
        return;

    case CMD_OUTPUT:
    case CMD_OUTVFY:
        drv_output(h);
        return;

    case CMD_NDREAD:
        /* peek: report "no character waiting" without consuming anything */
        if (!ready) {
            rh_fail(h, E_NOTRDY);
            return;
        }
        rh_set8(h, RH_CNT8, 0);
        rh_done(h, ST_DONE);
        return;

    case CMD_ISTAT:
    case CMD_OSTAT:
        /* ready: a read that finds nothing returns end-of-input */
        rh_set8(h, RH_STATUS, 0x00);
        rh_done(h, ST_DONE);
        return;

    case CMD_IFLUSH:
    case CMD_OFLUSH:
    case CMD_IOCTLIN:
    case CMD_IOCTLOUT:
    case CMD_OPEN:
    case CMD_CLOSE:
        rh_done(h, ST_DONE);
        return;

    default:
        rh_fail(h, E_CMD);
        return;
    }
}

void __cdecl vs_dos_request(void);
void __cdecl vs_dos_request(void)
{
    my_ds = seg_cs();
    drv_request(RMK(vs_req_seg, vs_req_off));
}
