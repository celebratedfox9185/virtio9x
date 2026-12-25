/*
 * vcdrom_drv.c - VCDROM.SYS: a virtio-scsi CD-ROM as a DOS CD-ROM device.
 *
 * A CD-ROM is not a disk as far as DOS is concerned.  DOS has no FAT to mount
 * on one, so it reads a CD through MSCDEX.EXE, an installable file system that
 * speaks ISO-9660/High Sierra and drives a *character* device driver through a
 * set of commands of its own ("Microsoft MS-DOS CD-ROM Extensions, Hardware
 * Dependent Device Driver Specification"): the driver reads 2048 byte cooked
 * sectors by logical block number (READ LONG, command 128), answers a group of
 * IOCTL functions (device header address, device status, sector size, volume
 * size, media check) and the tray/audio/Lock commands, and it reports how many
 * drives it supports in its device header.  That is the whole contract, and it
 * is what this driver implements; the block-device driver (VBLK.SYS/VSCSI.SYS)
 * is the other half of DOS storage and is a different device class.
 *
 * Two things about a CD-ROM that a disk driver can quietly get wrong, and that
 * this one therefore states:
 *
 *   - The block length is 2048, not 512.  It comes from READ CAPACITY like a
 *     disk's, and a driver that sizes its buffer for 512 byte sectors gets the
 *     first quarter of every 2048 byte block.  The transfer length here is
 *     always count * 2048.
 *   - The address space is High Sierra (the SCSI LBA of a data sector), and
 *     Red Book mode is the M:S:F form with the 150 frame lead-in removed:
 *     sector = (min*60 + sec)*75 + frame - 150.  The MSCDEX spec gives that
 *     conversion and the driver does it, rather than accepting an address mode
 *     it does not implement.
 *
 * What it does *not* do, it says so instead of guessing: no raw (2352 byte)
 * reads, no audio (the device status word reports cooked-only and no audio
 * capability, and the audio IOCTLs return "unknown command" as the spec
 * allows).  The tray commands are wired to the real SCSI commands (START STOP
 * UNIT, PREVENT/ALLOW MEDIUM REMOVAL) so EJECT works where the device
 * supports it.
 *
 * The request queue's ring does not fit the driver's 64K segment next to the
 * code, so it is memory this driver reserves for itself during INIT and hands
 * to the virtqueue allocator (the same thing VIRTCON.SYS does) - which is why
 * the INIT reply's end address is further on than the image.
 */
#include "v9x.h"
#include "virtio.h"
#include "dosdev.h"

#define V9X_TAG "VCDROM: "

#define CD_BLK          2048            /* the only block length a CD has */
#define CD_MAX          8               /* drives (targets) we expose */
#define CD_XFER_MAX     16              /* sectors per request (32K) */

/* ---- MSCDEX character device commands (beyond dosdev.h's block ones) --- */
#define CMD_READLONG        0x80        /* READ LONG */
#define CMD_READLONGPRE     0x82        /* READ LONG PREFETCH */
#define CMD_SEEK            0x83        /* SEEK */
#define CMD_PLAYAUDIO       0x84
#define CMD_STOPAUDIO       0x85
#define CMD_WRITELONG       0x86
#define CMD_WRITELONGVFY    0x87
#define CMD_RESUMEAUDIO     0x88

/* READ LONG (command 0x80) request layout: the same 13 byte device request
 * header every command starts with, then the CD specific fields.  The block
 * driver's read/write header has the transfer address at 0x0E too, which is
 * why the offsets below can share RH_XFER/RH_COUNT. */
#define RL_MODE         0x0D            /* u8  0 HSG, 1 Red Book */
#define RL_XFER         0x0E            /* far transfer address */
#define RL_COUNT        0x12            /* u16 sectors to read */
#define RL_START        0x14            /* u32 starting sector (or M:S:F) */
#define RL_READMODE     0x18            /* u8  0 cooked, 1 raw */

/* IOCTL input (command 3) control block functions.  The control block lives
 * at the request's transfer address; its first byte is the function. */
#define IO_IN_HEADER        0           /* out: 4 byte address of device header */
#define IO_IN_HEADLOC       1           /* out: where the head is (we say no) */
#define IO_IN_AUDIOINFO     4           /* audio - not supported */
#define IO_IN_STATUS        6           /* out: 4 byte device status word */
#define IO_IN_SECSIZE       7           /* in: read mode, out: word size */
#define IO_IN_VOLSIZE       8           /* out: 4 byte sector count */
#define IO_IN_MEDIACH       9           /* out: 1 byte media check */

/* IOCTL output (command 12) control block functions. */
#define IO_OUT_EJECT        0
#define IO_OUT_LOCKDOOR     1
#define IO_OUT_RESET        2
#define IO_OUT_AUDIOCTL     3
#define IO_OUT_DEVSTR       4
#define IO_OUT_CLOSETRAY    5

/* The device status word (IOCTL 6), bit by bit as the spec defines it.  This
 * driver answers 0: door closed, door locked, cooked reads only, read only,
 * data only (no audio), no interleaving, no prefetching, no audio channel
 * control, High Sierra addressing only.  Every bit we do not implement is
 * reported as absent, which is what lets a caller know what to expect. */
#define CD_STATUS           0x00000000UL

u16 my_ds;

/* from vcdrom_hdr.asm */
extern u16 cd_req_off, cd_req_seg;
extern u8  resident_end;
extern u8  cd_name[8];              /* the device name field (from /D:) */
extern u8  cd_letter, cd_units;     /* the header's drive letter / unit count */
extern u8  cd_header;               /* the device header itself (offset 0) */

typedef struct {
    u8  used;
    u8  devidx;                     /* index into the vdev table */
    u8  target;
    u16 lun;
    u32 sectors;                    /* 2048 byte sectors (READ CAPACITY) */
} cd_t;

static cd_t cds[CD_MAX];
static u8   n_cd;

/* ---- request header accessors (the header is in DOS's segment) ---------- */
static u8 rh8(rmaddr h, u16 off)                { return rm_getb(h, off); }
static u16 rh16(rmaddr h, u16 off)              { return rm_get16(h, off); }
static void rh_set8(rmaddr h, u16 off, u8 v)    { rm_put8(h, off, v); }
static void rh_set16(rmaddr h, u16 off, u16 v)  { rm_put16(h, off, v); }
static void rh_setptr(rmaddr h, u16 off, u16 seg, u16 o)
{
    rm_put16(h, off, o);
    rm_put16(h, (u16)(off + 2), seg);
}
static void rh_done(rmaddr h, u16 status)       { rm_put16(h, RH_STATUS, status); }
static void rh_fail(rmaddr h, u8 err)           { rh_done(h, (u16)(ST_ERROR | ST_DONE | err)); }

static rmaddr req_xfer(rmaddr h)
{
    rmaddr a;

    a.off = rh16(h, RH_XFER);
    a.seg = rh16(h, (u16)(RH_XFER + 2));
    return a;
}

/* the request's 1 byte "number of bytes to transfer" (character devices) */
static u16 req_count(rmaddr h)
{
    return rh16(h, RH_COUNT);
}

static u32 rd32(rmaddr a, u16 off)
{
    return (u32)rm_get16(a, off) | ((u32)rm_get16(a, (u16)(off + 2)) << 16);
}

static void wr32(rmaddr a, u16 off, u32 v)
{
    rm_put16(a, off, (u16)v);
    rm_put16(a, (u16)(off + 2), (u16)(v >> 16));
}

/* ------------------------------------------------------------------ *
 * reading sectors off the disc
 * ------------------------------------------------------------------ */
static int cd_read(cd_t *c, u32 lba, u16 nsec, rmaddr buf)
{
    vdev_t *v = vdev_get(c->devidx);
    u32 done = 0;

    if (!v)
        return -1;
    while (done < nsec) {
        u32 want = (u32)nsec - done;
        u32 room;
        scsi_result res;
        int rc;

        if (want > CD_XFER_MAX)
            want = CD_XFER_MAX;
        room = xfer_room(buf.seg, buf.off, want * CD_BLK);
        room /= CD_BLK;
        if (!room)
            return -2;              /* the caller's buffer runs out of room */
        if (room < want)
            want = room;
        rc = scsi_rw_blocks(v, c->target, c->lun, 0, lba + done,
                            (u16)want, CD_BLK, buf, &res);
        if (rc)
            return rc;
        if (res.status && dbg_level) {
            dbg_puts(V9X_TAG "read lba ");
            dbg_dec(lba + done);
            dbg_puts(" status ");
            dbg_hex8(res.status);
            dbg_puts(" sense ");
            dbg_hex8(res.sense[2] & 0x0F);
            dbg_putc('/');
            dbg_hex8(res.sense[12]);
            dbg_nl();
        }
        if (res.status)
            return 0x400 | res.status;
        rm_add(&buf, want * CD_BLK);    /* normalised: offset stays < 16 */
        done += want;
    }
    return 0;
}

/* one CDB with no data, for the tray and lock commands */
static int cd_scsi_nodata(cd_t *c, u8 *cdb, u8 cdblen)
{
    vdev_t *v = vdev_get(c->devidx);
    scsi_result res;

    if (!v)
        return -1;
    if (scsi_passthru(v, c->target, c->lun, cdb, cdblen, RMK(0, 0), 0,
                      SCSI_DIR_NONE, &res))
        return -1;
    if (res.status)
        return 0x400 | res.status;
    return 0;
}

/* ------------------------------------------------------------------ *
 * init
 * ------------------------------------------------------------------ */
static int config_has(rmaddr cfg, const char *word)
{
    u16 p, w;

    for (p = 0; p < 120; p++) {
        if (!rm_getb(cfg, p))
            return 0;
        for (w = 0; word[w]; w++) {
            if (cmpi((char)rm_getb(cfg, (u16)(p + w))) != cmpi(word[w]))
                break;
            if (!word[w + 1])
                return 1;
        }
    }
    return 0;
}

/* the /D:<name> argument: MSCDEX matches this against its own /D:, so the
 * name in the device header IS the argument (8 characters, space padded). */
static void set_drive_name(rmaddr cfg)
{
    u16 p, i;

    for (p = 0; p < 100; p++) {
        u8 c = rm_getb(cfg, p);

        if (!c)
            break;
        if ((c == '/' || c == '-') &&
            cmpi((char)rm_getb(cfg, (u16)(p + 1))) == 'D' &&
            rm_getb(cfg, (u16)(p + 2)) == ':') {
            for (i = 0; i < 8; i++) {
                u8 n = rm_getb(cfg, (u16)(p + 3 + i));

                if (n == ' ' || n == 0)
                    break;
                cd_name[i] = n;
            }
            for (; i < 8; i++)
                cd_name[i] = ' ';
            return;
        }
    }
}

static void drv_init(rmaddr h)
{
    rmaddr cfg = RMK(rh16(h, RH_BPBLIST + 2), rh16(h, RH_BPBLIST));
    u16 ver = dos_version();
    u16 img_paras, arena_paras, arena_seg;
    u32 arena_bytes, used_off, region;
    int i, t;

    my_ds = seg_cs();
    dbg_port = 0;
    dbg_level = 0;
    if (config_has(cfg, "DEBUG")) {
        dbg_setup(0x3F8);
        dbg_level = 1;
        if (config_has(cfg, "DEBUG2"))
            dbg_level = 2;
    }

    dbg_puts("\n" V9X_TAG "virtio-scsi CD-ROM driver for DOS\n");
    dbg_puts(V9X_TAG "dos ");
    dbg_dec((ver >> 8) & 0xFF);
    dbg_putc('.');
    dbg_dec(ver & 0xFF);
    dbg_nl();

    set_drive_name(cfg);
    dbg_puts(V9X_TAG "device name \"");
    for (i = 0; i < 8; i++)
        dbg_putc((char)cd_name[i]);
    dbg_puts("\"\n");

    /* The queue arena has to be in place *before* the first vq_setup(), and
     * it has to be memory this driver keeps: the INIT reply's end address is
     * what tells DOS how much of the block to leave alone. */
    {
        u32 num = 1024UL;

        used_off = (18UL * num + 6UL + 4095UL) & ~4095UL;
        region = used_off + 4UL + 8UL * num;
        arena_bytes = region + 0x3000UL;        /* + page align slack */
    }
    img_paras = (u16)(((u16)(u32)&resident_end + 15) / 16);
    arena_paras = (u16)((arena_bytes + 15UL) / 16UL);
    arena_seg = (u16)(my_ds + img_paras);
    vq_set_arena(arena_seg, arena_bytes);

    vdev_scan();
    dbg_puts(V9X_TAG "");
    dbg_dec(vdev_count());
    dbg_puts(" virtio function(s)\n");

    for (i = 0; i < vdev_count() && n_cd < CD_MAX; i++) {
        vdev_t *v = vdev_get(i);

        if (v->type != VTYPE_SCSI)
            continue;
        dbg_puts(V9X_TAG "virtio-scsi ");
        dbg_dec(v->bus); dbg_putc(':'); dbg_dec(v->dev); dbg_putc('.');
        dbg_dec(v->fn);
        dbg_puts(" io=");
        dbg_hex16(v->iobase);
        dbg_nl();
        if (vdev_setup(v, 0) != 0)
            continue;
        if (scsi_attach(v))
            continue;
        vdev_ready(v);
        for (t = 0; t < 8 && n_cd < CD_MAX; t++) {
            u8 inq[36];
            scsi_result res;
            u32 last = 0, blklen = 0;

            if (scsi_test_unit_ready(v, (u8)t, 0, &res))
                continue;
            if (res.status != 0)
                continue;
            if (scsi_inquiry(v, (u8)t, 0, inq))
                continue;
            if ((inq[0] & 0x1F) != 0x05) {      /* 5 = CD/DVD */
                dbg_puts("  target ");
                dbg_dec(t);
                dbg_puts(": type ");
                dbg_dec(inq[0] & 0x1F);
                dbg_puts(" is not a CD-ROM, skipped\n");
                continue;
            }
            if (scsi_read_capacity(v, (u8)t, 0, &last, &blklen) || !last)
                continue;
            if (blklen != CD_BLK) {
                /* A CD's logical block length is 2048.  A device that says
                 * something else is not one this driver can present as a CD:
                 * READ LONG hands DOS count * 2048 bytes and MSCDEX addresses
                 * 2048 byte sectors, so anything else would be a disc whose
                 * contents are silently wrong.  Refuse it and say why. */
                dbg_puts(V9X_TAG "target ");
                dbg_dec(t);
                dbg_puts(":0 blocks are ");
                dbg_dec(blklen);
                dbg_puts(" bytes, not 2048: skipped\n");
                continue;
            }
            cds[n_cd].used = 1;
            cds[n_cd].devidx = (u8)i;
            cds[n_cd].target = (u8)t;
            cds[n_cd].lun = 0;
            cds[n_cd].sectors = last + 1;
            n_cd++;
            dbg_puts("  cd ");
            dbg_dec(t);
            dbg_puts(":0 ");
            dbg_dec(last + 1);
            dbg_puts(" sectors of 2048\n");
        }
    }

    cd_units = n_cd;
    /* the spec: the number of units field in the request header must be 0
     * because MS-DOS makes this call and does not expect a value */
    rh_set8(h, RH_NUNITS, 0);
    rh_done(h, ST_DONE);

    if (!n_cd) {
        dbg_puts(V9X_TAG "no CD-ROM found, driver dropped\n");
        rh_setptr(h, RH_ENDADDR, my_ds, 0);
        return;
    }
    dbg_puts(V9X_TAG "");
    dbg_dec(n_cd);
    dbg_puts(" CD-ROM drive(s)\n");

    /* keep the arena: DOS releases everything past this offset, and it is
     * handed back the end of the image plus the ring memory after it */
    dbg_puts(V9X_TAG "arena at ");
    dbg_hex16(arena_seg);
    dbg_puts(" of ");
    dbg_dec((u16)(arena_bytes >> 10));
    dbg_puts("K\n");
    rh_setptr(h, RH_ENDADDR, (u16)(my_ds + img_paras + arena_paras), 0);
}

/* ------------------------------------------------------------------ *
 * requests
 * ------------------------------------------------------------------ */
static void do_ioctl_in(rmaddr h)
{
    rmaddr cb = req_xfer(h);
    u16 count = req_count(h);
    u8 unit = rh8(h, RH_UNIT);
    u8 fn = rm_getb(cb, 0);

    if (unit >= n_cd) {
        rh_fail(h, E_UNIT);
        return;
    }
    if (dbg_level >= 2) {
        dbg_puts("  ioctl in fn ");
        dbg_dec(fn);
        dbg_puts(" count ");
        dbg_dec(count);
        dbg_nl();
    }

    switch (fn) {
    case IO_IN_HEADER:
        /* the device header address - how MSCDEX finds our strategy and
         * interrupt entry points */
        if (count < 5) {
            rh_fail(h, E_LENGTH);
            return;
        }
        rm_put16(cb, 1, (u16)(u32)&cd_header);
        rm_put16(cb, 3, my_ds);
        break;

    case IO_IN_STATUS:
        if (count < 5) {
            rh_fail(h, E_LENGTH);
            return;
        }
        wr32(cb, 1, CD_STATUS);
        break;

    case IO_IN_SECSIZE:
        /* in: read mode (0 cooked, 1 raw - the spec says 2048 and 2352);
         * the device status above already says cooked only */
        if (count < 4) {
            rh_fail(h, E_LENGTH);
            return;
        }
        rm_put16(cb, 2, (u16)(rm_getb(cb, 1) ? 2352 : CD_BLK));
        break;

    case IO_IN_VOLSIZE:
        if (count < 5) {
            rh_fail(h, E_LENGTH);
            return;
        }
        /* the number of 2048 byte sectors on the disc, from READ CAPACITY */
        wr32(cb, 1, cds[unit].sectors);
        break;

    case IO_IN_MEDIACH:
        /* 1 = not changed, 0 = don't know, -1 = changed.  This device's media
         * is the host's (QEMU can eject and insert one), and the driver does
         * not watch for that, so the honest answer is "don't know": MSCDEX
         * then re-reads the volume descriptors rather than trusting a stale
         * answer.  It costs a little and can never be wrong. */
        if (count < 2) {
            rh_fail(h, E_LENGTH);
            return;
        }
        rm_put8(cb, 1, 0);
        break;

    default:
        /* the audio and head-location functions are optional, and the device
         * status word above already reports that this drive has no audio */
        rh_fail(h, E_CMD);
        return;
    }
    rh_done(h, ST_DONE);
}

static void do_ioctl_out(rmaddr h)
{
    rmaddr cb = req_xfer(h);
    u8 unit = rh8(h, RH_UNIT);
    u8 fn = rm_getb(cb, 0);
    cd_t *c;
    u8 cdb[10];
    int rc;

    if (unit >= n_cd) {
        rh_fail(h, E_UNIT);
        return;
    }
    c = &cds[unit];
    zero_bytes(cdb, sizeof(cdb));

    switch (fn) {
    case IO_OUT_EJECT:
        /* allow removal, then open the tray: START STOP UNIT with LoEj=1,
         * Start=0 */
        zero_bytes(cdb, sizeof(cdb));
        cdb[0] = 0x1E;                  /* PREVENT/ALLOW MEDIUM REMOVAL */
        cdb[4] = 0;                     /* allow */
        (void)cd_scsi_nodata(c, cdb, 6);
        zero_bytes(cdb, sizeof(cdb));
        cdb[0] = 0x1B;                  /* START STOP UNIT */
        cdb[4] = 0x02;                  /* LoEj=1, Start=0 */
        rc = cd_scsi_nodata(c, cdb, 6);
        break;

    case IO_OUT_CLOSETRAY:
        zero_bytes(cdb, sizeof(cdb));
        cdb[0] = 0x1B;
        cdb[4] = 0x03;                  /* LoEj=1, Start=1 */
        rc = cd_scsi_nodata(c, cdb, 6);
        break;

    case IO_OUT_LOCKDOOR:
        /* control block byte 1: 0 unlock, 1 lock */
        zero_bytes(cdb, sizeof(cdb));
        cdb[0] = 0x1E;
        cdb[4] = (u8)(rm_getb(cb, 1) ? 1 : 0);
        rc = cd_scsi_nodata(c, cdb, 6);
        break;

    case IO_OUT_RESET:
        /* the driver has no state to reset that the device does not already
         * have (every request is polled and complete before it returns) */
        rc = 0;
        break;

    default:
        rh_fail(h, E_CMD);
        return;
    }
    if (rc) {
        if (dbg_level) {
            dbg_puts("  ioctl out fn ");
            dbg_dec(fn);
            dbg_puts(" failed (");
            dbg_dec((u16)rc);
            dbg_puts(")\n");
        }
        rh_fail(h, E_FAILURE);
        return;
    }
    rh_done(h, ST_DONE);
}

static void do_read_long(rmaddr h, u16 cmd)
{
    u8 unit = rh8(h, RH_UNIT);
    u8 mode = rh8(h, RL_MODE);
    u8 readmode = rh8(h, RL_READMODE);
    u32 start = rd32(h, RL_START);
    u16 count = rh16(h, RL_COUNT);
    rmaddr buf = req_xfer(h);
    cd_t *c;
    int rc;

    if (unit >= n_cd) {
        rh_fail(h, E_UNIT);
        return;
    }
    c = &cds[unit];

    if (cmd == CMD_SEEK || cmd == CMD_READLONGPRE) {
        /* SEEK and prefetch are advisory here: every read is a fresh READ(10)
         * to the device, so there is no head state to move.  Returning
         * success is the honest answer (the spec calls prefetch a hint). */
        rh_done(h, ST_DONE);
        return;
    }
    if (readmode != 0) {
        rh_fail(h, E_CMD);              /* no raw (2352 byte) reads */
        return;
    }
    if (mode == 1) {
        /* Red Book: minute:second:frame with the 150 frame lead-in removed */
        u32 min = (start >> 16) & 0xFF;
        u32 sec = (start >> 8) & 0xFF;
        u32 frame = start & 0xFF;

        if (frame >= 75 || sec >= 60) {
            rh_fail(h, E_SEEK);
            return;
        }
        start = (min * 60UL + sec) * 75UL + frame;
        if (start < 150UL) {
            rh_fail(h, E_SEEK);
            return;
        }
        start -= 150UL;
    } else if (mode != 0) {
        rh_fail(h, E_CMD);
        return;
    }

    if (!count) {
        rh_done(h, ST_DONE);
        return;
    }
    if (start + count > c->sectors) {
        rh_fail(h, E_SEEK);
        return;
    }

    rc = cd_read(c, start, count, buf);
    if (rc) {
        if (dbg_level) {
            dbg_puts(V9X_TAG "read long failed lba ");
            dbg_dec(start);
            dbg_puts(" count ");
            dbg_dec(count);
            dbg_puts(" rc=");
            dbg_dec((u16)rc);
            dbg_nl();
        }
        rh_fail(h, E_READ);
        return;
    }
    rh_set16(h, RH_COUNT, count);
    rh_done(h, ST_DONE);
}

static void drv_request(rmaddr h)
{
    u8 cmd = rh8(h, RH_CMD);

    if (dbg_level >= 2) {
        dbg_puts("  req cmd ");
        dbg_dec(cmd);
        dbg_puts(" unit ");
        dbg_dec(rh8(h, RH_UNIT));
        dbg_nl();
    }

    switch (cmd) {
    case CMD_INIT:
        drv_init(h);
        return;

    case CMD_IOCTLIN:
        do_ioctl_in(h);
        return;

    case CMD_IOCTLOUT:
        do_ioctl_out(h);
        return;

    case CMD_READLONG:
    case CMD_READLONGPRE:
    case CMD_SEEK:
        do_read_long(h, cmd);
        return;

    case CMD_OPEN:
    case CMD_CLOSE:
    case CMD_IFLUSH:
    case CMD_OFLUSH:
        rh_done(h, ST_DONE);
        return;

    default:
        /* the spec: unsupported or illegal commands set the error bit and
         * return unknown command - and the list it gives (media check, build
         * BPB, plain reads and writes, audio without a device that plays it)
         * is exactly what a CD-ROM device driver must not answer any other
         * way. */
        rh_fail(h, E_CMD);
        return;
    }
}

void __cdecl cd_dos_request(void);
void __cdecl cd_dos_request(void)
{
    my_ds = seg_cs();
    drv_request(RMK(cd_req_seg, cd_req_off));
}
