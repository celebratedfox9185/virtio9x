/*
 * vblk_drv.c - VBLK.SYS: virtio disks as real DOS block devices.
 *
 * Two layers, because DOS and the BIOS want different things:
 *
 *   disks   - one per virtio-blk device or SCSI target/LUN.  These are what
 *             the INT 13h hook serves (FDISK, SYS, disk editors and boot
 *             sectors all work on whole disks).
 *   volumes - one per partition, or the whole disk when it has no usable
 *             partition table (the "superfloppy" case, which is what a disk
 *             made with mkfs/mformat looks like).  These are what DOS gets
 *             as block devices, each with the BPB out of its own boot
 *             sector, so DOS mounts it with the right FAT geometry without
 *             knowing anything about virtio.
 *
 * Why a block device driver at all: DOS builds its drive list while booting,
 * so a driver loaded from CONFIG.SYS can no longer add a *BIOS* drive - but
 * it can register block devices of its own, and those are what DOS assigns
 * drive letters to, formats and mounts.
 */
#include "v9x.h"
#include "virtio.h"

/* ------------------------------------------------------------------ *
 * The same source builds both DOS block drivers: VBLK.SYS (virtio-blk)
 * and VSCSI.SYS (virtio-scsi).  Only the device scan differs, and the log
 * tag so two drivers on one floppy are told apart.
 * ------------------------------------------------------------------ */
#ifndef V9X_TAG
# ifdef VSCSI_ONLY
#  define V9X_TAG  "VSCSI: "
#  define V9X_WHAT "scsi"
# else
#  define V9X_TAG  "VBLK: "
#  define V9X_WHAT "block"
# endif
#endif

#ifdef VSCSI_ONLY
# define WANT_BLK(t)   0
#else
# define WANT_BLK(t)   ((t) == VTYPE_BLK)
#endif
#ifdef VBLK_ONLY
# define WANT_SCSI(t)  0
#else
# define WANT_SCSI(t)  ((t) == VTYPE_SCSI)
#endif

#include "dosdev.h"

/* from drvhdr.asm */
extern u16 req_off, req_seg;
extern u8  resident_end;
extern u8  drv_stack[], drv_stack_top;      /* our stack, from drvhdr.asm */
extern u16 i13_installed;
extern u32 i13_old;
extern void __cdecl i13_stub(void);

u16 my_ds;

/* forward declarations: without one, a 16-bit compiler assumes a function that
 * returns int and takes whatever it is given, which is how a u8 argument turns
 * into a silently different call (W131 is the only sign it gets) */
static void bios_probe(void);
static void i13_claim_drive(u8 diskidx, const u8 *boot);
static void i13_install(void);

#define BPB_AT          0x0B    /* where a boot sector keeps its BPB */
#define MAX_DISKS       8
#define MAX_VOLUMES     8
#define SECTOR          512     /* what virtio-blk always counts in */
#define MAX_BLK         4096    /* the largest logical block we drive */
#define DISK_XFER_MAX   0x8000UL /* bytes per virtio request (32K) */

/* The unit of everything below is the *device's own logical block length*.
 *
 * It used to be 512 everywhere, and that is right for a virtio-blk device
 * (whose capacity is always counted in 512 byte sectors) - but a virtio-scsi
 * device states its own length in READ CAPACITY, and 2048 (a CD-ROM's) or
 * 4096 (a 4Kn disk's) are just as real.  A driver that assumes 512 there
 * asks for n blocks and offers a buffer sized for n*512: the device returns
 * the first quarter (or eighth) of every block, reports a residual, and the
 * drive's contents are silently wrong.  So a disk carries its block length, a
 * volume carries the byte range it occupies in blocks, and a volume whose own
 * BPB claims a *different* sector size is refused with a log line rather than
 * exposed - DOS would ask for requests in a unit this driver could not
 * translate. */
typedef struct {
    u8  used;
    u8  kind;                   /* 0 = virtio-blk, 1 = virtio-scsi */
    u8  devidx;
    u8  target;
    u16 lun;
    u16 blklen;                 /* the device's logical block length */
    u32 nsectors;               /* capacity, in 512 byte sectors */
} disk_t;

typedef struct {
    u8  used;
    u8  disk;                   /* index into disks[] */
    u32 start_lba;              /* first 512 byte sector of the volume */
    u32 nsectors;               /* its length, in 512 byte sectors */
    u8  bpb[BPB_LEN];
    u8  media;
} vol_t;

static disk_t disks[MAX_DISKS];
static u16 n_disks;
static vol_t  vols[MAX_VOLUMES];
static u16 n_vols;
static dosptr  bpb_list[MAX_VOLUMES];
static u8      secbuf[MAX_BLK];
/* (two debug knobs used to sit here - "answer INT 13h AH=0 ourselves" and
 * "hook INT 13h even with no disks" - and nothing had read them for a long
 * time; the compiler's "defined but not referenced" warning was the only sign.
 * This image is at 99.9% of the 64K DOS segment, so dead bytes are not free:
 * they were removed when the block-size check below needed the room.) */

/* Which BIOS drive number serves which of our disks.
 *
 * This matters a lot on QEMU: its SeaBIOS already drives every virtio-blk
 * disk it finds, and DOS picks those up as BIOS disks (C:, D:, ...).  A
 * driver that resets such a device and puts its own queue in front of it
 * (which is what a virtio driver has to do) leaves the BIOS's own virtqueue
 * dead, and the next INT 13h call to that drive spins forever inside
 * SeaBIOS - taking DOS down with it.
 *
 * The way out is to take the drive number over completely: before touching
 * any device we ask the BIOS for each hard disk's geometry and read its
 * first sector, then match those fingerprints against the disks we bring up,
 * and from then on serve those drive numbers ourselves.  DOS's C: keeps
 * working (through our virtio disk), the BIOS is never called for it again,
 * and a real BIOS that knows nothing about virtio (86Box, for instance)
 * simply gets our disks added above its own drives.
 */
#define MAX_BIOS_DRIVES 8
#define FP_LEN          32

static u8  fp[MAX_BIOS_DRIVES][FP_LEN + 2];
static u8  fp_valid[MAX_BIOS_DRIVES];
static u16 geom_cx[MAX_BIOS_DRIVES], geom_dx[MAX_BIOS_DRIVES];
static u8  bios_ndrives;
static u8  i13_extra;               /* disks with no BIOS equivalent */
static u8  i13_drive_disk[16];      /* drive 0x80+n -> disk index, 0xFF none */

static u8      readbuf[MAX_BLK];    /* block scratch for the disk scan */
static u8      bootbuf[MAX_BLK];
static u8      ebrbuf[MAX_BLK];

/* ------------------------------------------------------------------ *
 * small helpers
 * ------------------------------------------------------------------ */
static u16 rd16(const u8 *p)
{
    return (u16)p[0] | ((u16)p[1] << 8);
}

static u32 rd32(const u8 *p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static void wr32(u8 *p, u32 v)
{
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
    p[2] = (u8)(v >> 16);
    p[3] = (u8)(v >> 24);
}

/* the request header lives in DOS's segment: use the linear accessors */
static u8 rh8(rmaddr h, u16 off)               { return rm_getb(h, off); }
static u16 rh16(rmaddr h, u16 off)             { return rm_get16(h, off); }
static u32 rh32(rmaddr h, u16 off)
{
    return (u32)rm_get16(h, off) | ((u32)rm_get16(h, (u16)(off + 2)) << 16);
}
static void rh_set8(rmaddr h, u16 off, u8 v)   { rm_put8(h, off, v); }
static void rh_set16(rmaddr h, u16 off, u16 v) { rm_put16(h, off, v); }
static void rh_setptr(rmaddr h, u16 off, u16 seg, u16 o)
{
    rm_put16(h, off, o);
    rm_put16(h, (u16)(off + 2), seg);
}
static void rh_done(rmaddr h, u16 status)      { rm_put16(h, RH_STATUS, status); }
static void rh_fail(rmaddr h, u8 err)          { rh_done(h, (u16)(ST_ERROR | ST_DONE | err)); }

static void dbg_scsi_err(u8 target, u16 lun, int rc, scsi_result *res,
                         u32 lba, u16 n)
{
    dbg_puts(V9X_TAG "scsi error t");
    dbg_dec(target);
    dbg_putc(':');
    dbg_dec(lun);
    dbg_puts(" rc=");
    dbg_dec((u16)rc);
    dbg_puts(" st=");
    dbg_hex8(res->status);
    dbg_puts(" vst=");
    dbg_hex8(res->response);
    dbg_puts(" sense=");
    dbg_hex8(res->sense_len);
    dbg_putc(':');
    dbg_hex8(res->sense[2] & 0x0F);      /* sense key */
    dbg_putc('/');
    dbg_hex8(res->sense[12]);            /* ASC */
    dbg_puts(" lba=");
    dbg_dec(lba);
    dbg_puts(" n=");
    dbg_dec(n);
    dbg_nl();
}

/* ------------------------------------------------------------------ *
 * disk I/O
 * ------------------------------------------------------------------ */
/* One request to the device, in the device's own blocks. */
static int disk_request(disk_t *d, int write, u32 blk, rmaddr buf, u16 nblk)
{
    vdev_t *v = vdev_get(d->devidx);

    if (!v)
        return -1;
    if (d->kind == 0) {
        /* virtio-blk's capacity and its requests are counted in 512 byte
         * sectors whatever the device's "optimal I/O" size is, and its
         * logical block length is 512 by definition */
        return blk_rw(v, write, blk, 0, buf, nblk);
    } else {
        scsi_result res;
        int rc = scsi_rw_blocks(v, d->target, d->lun, write, blk, nblk,
                                d->blklen, buf, &res);

        if (rc == 0 && res.status != 0)
            rc = 0x400 | res.status;
        if (rc && dbg_level)
            dbg_scsi_err(d->target, d->lun, rc, &res, blk, nblk);
        return rc;
    }
}

/* The block a 512 byte sector lives in, cached.
 *
 * DOS counts in 512 byte sectors and the BIOS counts in 512 byte sectors; a
 * 4Kn device does not, so a sector is a *slice of a block* and one cached
 * block turns eight consecutive sectors into one device request.  The block
 * length of a device this driver drives is at most 4096 (it says so at scan
 * time), which is what makes one staging buffer enough. */
static u8  blk_stage[MAX_BLK];
static u32 blk_stage_blk = 0xFFFFFFFFUL;

static int stage_block(disk_t *d, u32 blk)
{
    if (blk_stage_blk == blk)
        return 0;
    if (disk_request(d, 0, blk, RMK(my_ds, (u16)(u32)blk_stage), 1))
        return -1;
    blk_stage_blk = blk;
    return 0;
}

/* One disk request in *512 byte sectors*, which is what DOS and the INT 13h
 * hook have.
 *
 * The caller's buffer may be anywhere in the caller's segment, so it is moved
 * with rm_add() rather than by adding to the offset: the linear address is
 * what the device is given, and a buffer that reaches the end of its segment
 * is a normal thing (the old `buf.off += bytes` refused that case with a -2,
 * and a 64K buffer at offset 0xFFF0 does not actually wrap anything). */
static int disk_io(disk_t *d, int write, u32 lba, rmaddr buf, u16 count)
{
    u16 per = (u16)(d->blklen ? d->blklen / SECTOR : 1);

    if (!vdev_get(d->devidx))
        return -1;

    if (per <= 1) {
        u32 done = 0;

        while (done < count) {
            u16 n = (u16)(count - done);
            int rc;

            if ((u32)n * SECTOR > DISK_XFER_MAX)
                n = (u16)(DISK_XFER_MAX / SECTOR);   /* one request, modest */
            rc = disk_request(d, write, lba + done, buf, n);
            if (rc)
                return rc;
            done += n;
            rm_add(&buf, (u32)n * SECTOR);
        }
        return 0;
    }

    /* the device's blocks are larger than a sector: translate, and write
     * through a read-modify-write because a sector is part of a block */
    {
        u16 i;

        for (i = 0; i < count; i++) {
            u32 blk = lba / per;
            u16 off = (u16)((lba % per) * SECTOR);

            if (stage_block(d, blk))
                return -1;
            if (write) {
                rmcpy(RMK(my_ds, (u16)(u32)blk_stage + off), buf, SECTOR);
                if (disk_request(d, 1, blk, RMK(my_ds, (u16)(u32)blk_stage), 1))
                    return -1;
                blk_stage_blk = 0xFFFFFFFFUL;   /* the cache is now stale */
            } else {
                rmcpy(buf, RMK(my_ds, (u16)(u32)blk_stage + off), SECTOR);
            }
            rm_add(&buf, SECTOR);
            lba++;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ *
 * volumes
 * ------------------------------------------------------------------ */
static u8 partition_is_fat(u8 type)
{
    switch (type) {
    case 0x01:                  /* FAT12 */
    case 0x04:                  /* FAT16 < 32M */
    case 0x06:                  /* FAT16 */
    case 0x0B:                  /* FAT32 CHS */
    case 0x0C:                  /* FAT32 LBA */
    case 0x0E:                  /* FAT16 LBA */
        return 1;
    default:
        return 0;
    }
}

static void default_bpb(u8 *bpb, u32 start, u32 nsec)
{
    zero_bytes(bpb, BPB_LEN);
    bpb[BPB_BYTES_PER_SECTOR] = 0x00;           /* 512 bytes per sector */
    bpb[BPB_BYTES_PER_SECTOR + 1] = 0x02;
    bpb[BPB_SECTORS_PER_CLUSTER] = 4;
    bpb[BPB_RESERVED_SECTORS] = 1;
    bpb[BPB_NUM_FATS] = 2;
    bpb[BPB_ROOT_ENTRIES] = 0x00;               /* 512 root entries */
    bpb[BPB_ROOT_ENTRIES + 1] = 0x02;
    bpb[BPB_TOTAL_SECTORS16] = (u8)(nsec > 0xFFFFUL ? 0 : nsec);
    bpb[BPB_TOTAL_SECTORS16 + 1] = (u8)(nsec > 0xFFFFUL ? 0 : (nsec >> 8));
    bpb[BPB_MEDIA_DESC] = 0xF8;
    wr32(&bpb[BPB_HIDDEN_SECTORS], start);
    wr32(&bpb[BPB_TOTAL_SECTORS32], nsec);
}

static void add_volume(u8 diskidx, u32 start, u32 nsec)
{
    vol_t *u;
    disk_t *d = &disks[diskidx];
    u8 *boot = bootbuf;
    u16 bps;

    dbg_puts("    add_volume lba ");
    dbg_dec(start);
    dbg_puts(" len ");
    dbg_dec(nsec);
    dbg_nl();
    if (n_vols >= MAX_VOLUMES)
        return;
    u = &vols[n_vols];
    zero_bytes(u, (u16)sizeof(vol_t));
    u->used = 1;
    u->disk = diskidx;
    u->start_lba = start;
    u->nsectors = nsec;
    u->media = 0xF8;

    bps = 0;
    if (disk_io(d, 0, start, RMK(my_ds, (u16)(u32)boot), 1) == 0 &&
        boot[510] == 0x55 && boot[511] == 0xAA)
        bps = rd16(&boot[BPB_AT + BPB_BYTES_PER_SECTOR]);

    if (bps > SECTOR && bps <= MAX_BLK) {
        /* The volume's own BPB says its sectors are larger than the 512 byte
         * sectors DOS counts in.  A FAT volume like that is *legal*, and a
         * real 4Kn disk ships one - but this DOS cannot mount it: measured,
         * a 4096 byte sector FAT12 volume hangs the FreeDOS kernel at device
         * init (STATUS.md), so a driver that exposed one would take the
         * machine down rather than give it a drive.  It is refused with a log
         * line, and the volume at 512 byte sectors above is what DOS can
         * really use. */
        dbg_puts("    volume at lba ");
        dbg_dec(start);
        dbg_puts(": sectors of ");
        dbg_dec(bps);
        dbg_puts(" bytes; this DOS mounts only 512 (see STATUS.md): skipped\n");
        return;
    }

    if (bps == SECTOR) {
        copy_bytes(u->bpb, &boot[BPB_AT], BPB_LEN);
        u->media = boot[BPB_AT + BPB_MEDIA_DESC];
        if (u->media < 0xF0)
            u->media = 0xF8;
        /* DOS has to be told where the volume really starts: the boot
         * sector's own hidden-sector count is only right when the volume
         * was formatted knowing about its position */
        wr32(&u->bpb[BPB_HIDDEN_SECTORS], start);
        if (dbg_level) {
            dbg_puts("    volume ");
            dbg_dec(n_vols);
            dbg_puts(": lba ");
            dbg_dec(start);
            dbg_puts(" len ");
            dbg_dec(nsec);
            dbg_puts(" bpb ");
            dbg_dec(rd16(&u->bpb[BPB_BYTES_PER_SECTOR]));
            dbg_puts("B/sect cluster ");
            dbg_dec(u->bpb[BPB_SECTORS_PER_CLUSTER]);
            dbg_puts(" fats ");
            dbg_dec(u->bpb[BPB_NUM_FATS]);
            dbg_puts(" spf ");
            dbg_dec(rd16(&u->bpb[BPB_SECTORS_PER_FAT]));
            dbg_puts(" media ");
            dbg_hex8(u->media);
            dbg_nl();
        }
    } else {
        if (dbg_level) {
            dbg_puts("    volume ");
            dbg_dec(n_vols);
            dbg_puts(": lba ");
            dbg_dec(start);
            dbg_puts(" len ");
            dbg_dec(nsec);
            dbg_puts(" (no boot sector, default BPB)\n");
        }
        default_bpb(u->bpb, start, nsec);
    }
    n_vols++;
}

/* one disk: partition table (with extended partitions followed) or the
 * whole thing */
/* does this sector start with a plausible BPB (a formatted volume) in the
 * unit DOS will ask in?  MBR partition LBAs are 512 byte units however the
 * device counts, and this driver translates to the device's blocks itself, so
 * a volume whose own BPB says "512 bytes per sector" is one DOS can mount. */
static int has_bpb(const u8 *sec)
{
    u16 bps = rd16(&sec[BPB_AT + BPB_BYTES_PER_SECTOR]);
    u8  spc = sec[BPB_AT + BPB_SECTORS_PER_CLUSTER];
    u8  nfat = sec[BPB_AT + BPB_NUM_FATS];

    if (bps != SECTOR)
        return 0;
    if (!spc || (spc & (spc - 1)) || spc > 128)
        return 0;
    if (nfat < 1 || nfat > 4)
        return 0;
    return 1;
}

/* one disk: a formatted volume, or a partition table (with extended
 * partitions followed), or nothing we can expose */
static void scan_disk(u8 diskidx)
{
    disk_t *d = &disks[diskidx];
    u8 *mbr = readbuf;
    u16 i;
    int is_table = 0;

    dbg_puts("  scanning disk ");
    dbg_dec(diskidx);
    dbg_puts(" (");
    dbg_dec(d->nsectors);
    dbg_puts(" sectors of 512, device blocks of ");
    dbg_dec(d->blklen);
    dbg_puts(")\n");
    if (disk_io(d, 0, 0, RMK(my_ds, (u16)(u32)mbr), 1)) {
        dbg_puts("  disk read failed\n");
        return;
    }
    dbg_puts("  sector 0: ");
    {
        u16 k;
        for (k = 0; k < 8; k++) {
            dbg_hex8(mbr[k]);
            dbg_putc(' ');
        }
        dbg_puts(" sig ");
        dbg_hex8(mbr[510]);
        dbg_hex8(mbr[511]);
        dbg_puts(" bpb=");
        dbg_dec(has_bpb(mbr));
        dbg_nl();
    }

    /* A volume formatted without a partition table (the "superfloppy" case,
     * which is what a disk made with mkfs/mformat looks like) is recognised
     * by its own BPB.  The MBR signature alone is not enough: a FAT boot
     * sector carries the same signature, and its boot code area can easily
     * look like a partition entry. */
    if (!has_bpb(mbr) && mbr[510] == 0x55 && mbr[511] == 0xAA) {
        for (i = 0; i < 4; i++) {
            u8 *e = &mbr[0x1BE + i * 16];

            if (e[4] && (rd32(&e[8]) || rd32(&e[12]))) {
                is_table = 1;
                break;
            }
        }
    }

    i13_claim_drive(diskidx, mbr);

    if (!is_table) {
        add_volume(diskidx, 0, d->nsectors);
        return;
    }

    for (i = 0; i < 4; i++) {
        u8 *e = &mbr[0x1BE + i * 16];
        u8 type = e[4];
        u32 start = rd32(&e[8]);           /* 512 byte sectors, always */
        u32 count = rd32(&e[12]);

        if (!count || !start)
            continue;
        if (type == 0x05 || type == 0x0F) {
            u32 base = start;
            u16 n;

            for (n = 0; n < 4 && base; n++) {
                u8 *ebr = ebrbuf;

                if (disk_io(d, 0, base, RMK(my_ds, (u16)(u32)ebr), 1))
                    break;
                if (ebr[510] != 0x55 || ebr[511] != 0xAA)
                    break;
                if (partition_is_fat(ebr[0x1BE + 4])) {
                    u32 s = rd32(&ebr[0x1BE + 8]);
                    u32 c = rd32(&ebr[0x1BE + 12]);

                    if (c && s)
                        add_volume(diskidx, base + s, c);
                }
                {
                    u32 next = rd32(&ebr[0x1BE + 16 + 8]);
                    u32 nextc = rd32(&ebr[0x1BE + 16 + 12]);

                    base = (next && nextc) ? (start + next) : 0;
                }
            }
            continue;
        }
        if (type == 0xEE || type == 0xEF)
            continue;                   /* GPT protective / ESP: not DOS */
        if (partition_is_fat(type)) {
            add_volume(diskidx, start, count);
            continue;
        }
        /* an unknown type: expose it if it carries a BPB of its own */
        {
            u8 *probe = ebrbuf;

            if (disk_io(d, 0, start, RMK(my_ds, (u16)(u32)probe), 1) == 0 &&
                has_bpb(probe) && probe[510] == 0x55 && probe[511] == 0xAA)
                add_volume(diskidx, start, count);
            else if (dbg_level) {
                dbg_puts("  partition ");
                dbg_dec(i);
                dbg_puts(": type ");
                dbg_hex8(type);
                dbg_puts(" has no BPB, skipped\n");
            }
        }
    }
}

/* ------------------------------------------------------------------ *
 * stack high-water measurement (how close is the driver to overflowing the
 * stack DOS gives it?  we run on our own, so this is our own business)
 * ------------------------------------------------------------------ */
static u16 stack_used(void)
{
    u16 n = (u16)((u16)(u32)&drv_stack_top - (u16)(u32)drv_stack);
    u16 i;

    for (i = 0; i < n; i++) {
        if (rm_getb(RMK(my_ds, (u16)(u32)drv_stack), i) != 0xAA)
            return (u16)(n - i);
    }
    return 0;
}

/* ------------------------------------------------------------------ *
 * CONFIG.SYS options ("DEBUG" turns the serial log on)
 * ------------------------------------------------------------------ */
static int config_has(u16 seg, u16 off, const char *word)
{
    rmaddr cl = RMK(seg, off);
    u16 p, w;

    if (!off)
        return 0;
    for (p = 0; p < 100; p++) {
        if (!rm_getb(cl, p))
            return 0;
        for (w = 0; word[w]; w++) {
            u8 c = rm_getb(cl, (u16)(p + w));

            if (cmpi((char)c) != cmpi(word[w]))
                break;
            if (!word[w + 1])
                return 1;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ *
 * init
 * ------------------------------------------------------------------ */
static void drv_init(rmaddr h)
{
    int i;
    u16 ver;
    u16 cfgseg = rh16(h, RH_BPBLIST + 2);
    u16 cfgoff = rh16(h, RH_BPBLIST);
    u16 img_paras, arena_paras, arena_seg;
    u32 arena_bytes;

    my_ds = seg_cs();
    dbg_port = 0;
    dbg_level = 0;
    if (config_has(cfgseg, cfgoff, "DEBUG")) {
        dbg_setup(0x3F8);
        dbg_level = 1;
        if (config_has(cfgseg, cfgoff, "DEBUG2"))
            dbg_level = 2;
    }

    /* The queue ring does not live in the image: this driver reserves the
     * memory after its own end at INIT (the INIT reply's end address is what
     * keeps it) and hands it to the virtqueue allocator.  The ring used to be
     * a static array in DGROUP and the image had 49 bytes of the 64K segment
     * left - no room for a request path that knows the device's block length,
     * which is what this driver now needs.  The resident footprint is the
     * same; the code is what gained the room. */
    {
        u32 num = 1024UL;
        u32 used_off = (18UL * num + 6UL + 4095UL) & ~4095UL;
        u32 region = used_off + 4UL + 8UL * num;

        arena_bytes = region + 0x3000UL;        /* + page align slack */
    }
    img_paras = (u16)(((u16)(u32)&resident_end + 15) / 16);
    arena_paras = (u16)((arena_bytes + 15UL) / 16UL);
    arena_seg = (u16)(my_ds + img_paras);
    vq_set_arena(arena_seg, arena_bytes);
    dbg_puts(V9X_TAG "arena ");
    dbg_hex16(arena_seg);
    dbg_puts(" ");
    dbg_dec((u16)(arena_bytes >> 10));
    dbg_puts("K, image ");
    dbg_dec((u16)((u16)(u32)&resident_end));
    dbg_puts(" bytes\n");

    ver = dos_version();
    dbg_puts("\n" V9X_TAG "virtio " V9X_WHAT " driver for DOS\n" V9X_TAG "dos ");
    dbg_dec((ver >> 8) & 0xFF);
    dbg_putc('.');
    dbg_dec(ver & 0xFF);
    dbg_puts(" resident end offset ");
    dbg_hex16((u16)(u32)&resident_end);
    dbg_puts(" header at ");
    dbg_hex16(my_ds);
    dbg_puts(":0000");
    dbg_nl();

    {
        u8 k;
        for (k = 0; k < 16; k++)
            i13_drive_disk[k] = 0xFF;   /* no drive is ours until claimed */
    }
    bios_probe();
    dbg_puts(V9X_TAG "scanning PCI...\n");
    vdev_scan();
    dbg_puts(V9X_TAG "");
    dbg_dec(vdev_count());
    dbg_puts(" virtio function(s)\n");
    for (i = 0; i < vdev_count() && n_disks < MAX_DISKS; i++) {
        vdev_t *v = vdev_get(i);

        dbg_puts(V9X_TAG "device ");
        dbg_dec(i);
        dbg_puts(" type ");
        dbg_dec(v->type);
        dbg_puts(" io=");
        dbg_hex16(v->iobase);
        dbg_nl();
        if (WANT_BLK(v->type)) {
            disk_t *d;

            if (vdev_setup(v, (1UL << VBLK_F_FLUSH)) != 0)
                continue;
            if (blk_attach(v))
                continue;
            vdev_ready(v);
            d = &disks[n_disks];
            zero_bytes(d, (u16)sizeof(disk_t));
            d->used = 1;
            d->kind = 0;
            d->devidx = (u8)i;
            d->blklen = SECTOR;      /* virtio-blk counts in 512s, always */
            d->nsectors = v->capacity_lo;
            n_disks++;
            dbg_puts(V9X_TAG "virtio-blk ");
            dbg_dec(v->bus); dbg_putc(':'); dbg_dec(v->dev); dbg_putc('.');
            dbg_dec(v->fn);
            dbg_puts(" io=");
            dbg_hex16(v->iobase);
            dbg_puts(" ");
            dbg_dec(v->capacity_lo);
            dbg_puts(" sectors of 512\n");
            scan_disk((u8)(n_disks - 1));
        } else if (WANT_SCSI(v->type)) {
            u8 target;

            if (vdev_setup(v, 0) != 0)
                continue;
            if (scsi_attach(v))
                continue;
            vdev_ready(v);
            dbg_puts(V9X_TAG "virtio-scsi ");
            dbg_dec(v->bus); dbg_putc(':'); dbg_dec(v->dev); dbg_putc('.');
            dbg_dec(v->fn);
            dbg_puts(" io=");
            dbg_hex16(v->iobase);
            dbg_nl();
            for (target = 0; target < 8 && n_disks < MAX_DISKS; target++) {
                scsi_result res;
                u32 last = 0, blklen = 0;
                disk_t *d;

                if (scsi_test_unit_ready(v, target, 0, &res))
                    continue;
                if (res.status != 0)
                    continue;
                if (scsi_read_capacity(v, target, 0, &last, &blklen) || !last)
                    continue;
                /* The device's own logical block length is part of the
                 * answer.  512 is the classic disk, 2048 is a CD-ROM and
                 * 4096 is a 4Kn disk; all three can be driven, because the
                 * whole request path below counts in the device's own blocks
                 * and the BPB the volume's boot sector carries has to agree
                 * with that (add_volume refuses one that does not).  A device
                 * whose length is none of those is skipped rather than
                 * driven with a length this driver has no buffer for. */
                if (blklen != SECTOR && blklen != 2048 && blklen != MAX_BLK) {
                    dbg_puts(V9X_TAG "scsi ");
                    dbg_dec(target);
                    dbg_puts(":0: block length ");
                    dbg_dec(blklen);
                    dbg_puts(" is not 512, 2048 or 4096: skipped\n");
                    continue;
                }
                d = &disks[n_disks];
                zero_bytes(d, (u16)sizeof(disk_t));
                d->used = 1;
                d->kind = 1;
                d->devidx = (u8)i;
                d->target = target;
                d->lun = 0;
                d->blklen = (u16)blklen;
                /* the device counts in its own blocks; DOS counts in 512 byte
                 * sectors, and one device request is one block */
                if (last + 1 > 0x7FFFFFFFUL / (u32)(blklen / SECTOR)) {
                    dbg_puts(V9X_TAG "scsi ");
                    dbg_dec(target);
                    dbg_puts(":0 is larger than the 32 bit sector count this driver has: skipped\n");
                    continue;
                }
                d->nsectors = (last + 1) * (u32)(blklen / SECTOR);
                n_disks++;
                dbg_puts("  scsi ");
                dbg_dec(target);
                dbg_puts(":0 ");
                dbg_dec(last + 1);
                dbg_puts(" blocks of ");
                dbg_dec(blklen);
                dbg_nl();
                scan_disk((u8)(n_disks - 1));
            }
        }
    }

    dbg_puts(V9X_TAG "scan done; stack high-water ");
    dbg_dec(stack_used());
    dbg_puts(" of ");
    dbg_dec((u16)((u16)(u32)&drv_stack_top - (u16)(u32)drv_stack));
    dbg_puts(" bytes\n");
    if (!n_vols) {
        dbg_puts(V9X_TAG "no volumes found, driver dropped\n");
        rh_setptr(h, RH_ENDADDR, my_ds, 0);     /* keep nothing resident */
        rh_set8(h, RH_NUNITS, 0);
        rh_done(h, ST_DONE);
        return;
    }

    for (i = 0; i < (int)n_vols; i++) {
        bpb_list[i].seg = my_ds;
        bpb_list[i].off = (u16)(u32)&vols[i].bpb;
    }

    rh_set8(h, RH_NUNITS, (u8)n_vols);
    rh_setptr(h, RH_ENDADDR, (u16)(my_ds + img_paras + arena_paras), 0);
    rh_setptr(h, RH_BPBLIST, my_ds, (u16)(u32)&bpb_list[0]);
    rh_done(h, ST_DONE);

    dbg_puts(V9X_TAG "");
    dbg_dec(n_vols);
    dbg_puts(" volume(s), ");
    dbg_dec(n_disks);
    dbg_puts(" disk(s); first drive letter ");
    dbg_putc((char)('A' + rh8(h, RH_FIRSTUNIT)));
    dbg_nl();

    if (!config_has(cfgseg, cfgoff, "NOI13"))
        if (config_has(cfgseg, cfgoff, "/I13"))
        i13_install();
}

/* ------------------------------------------------------------------ *
 * requests
 * ------------------------------------------------------------------ */
static void do_readwrite(rmaddr h, int write)
{
    u8 unit = rh8(h, RH_UNIT);
    u16 count = rh16(h, RH_COUNT);
    u32 start = rh16(h, RH_START);
    rmaddr trans;
    vol_t *u;
    int rc;

    if (start == RH_HUGECOUNT)
        start = rh32(h, RH_HUGE);

    if (unit >= n_vols || !vols[unit].used) {
        rh_fail(h, E_UNIT);
        return;
    }
    u = &vols[unit];
    if (start + count > u->nsectors) {
        rh_fail(h, E_SEEK);
        return;
    }
    trans.seg = rh16(h, RH_XFER + 2);
    trans.off = rh16(h, RH_XFER);

    rc = disk_io(&disks[u->disk], write, u->start_lba + start, trans, count);
    if (rc) {
        if (dbg_level) {
            dbg_puts(V9X_TAG "");
            dbg_puts(write ? "write" : "read");
            dbg_puts(" failed: volume ");
            dbg_dec(unit);
            dbg_puts(" lba ");
            dbg_dec(start);
            dbg_puts(" count ");
            dbg_dec(count);
            dbg_nl();
        }
        rh_set16(h, RH_COUNT, 0);
        rh_fail(h, write ? E_WRITE : E_READ);
        return;
    }
    rh_set16(h, RH_COUNT, count);
    rh_done(h, ST_DONE);
}

void __cdecl dev_request(void)
{
    rmaddr h = RMK(req_seg, req_off);
    u8 cmd = rh8(h, RH_CMD);
    u8 unit = rh8(h, RH_UNIT);

    if (dbg_level >= 2) {
        dbg_puts("  req cmd ");
        dbg_dec(cmd);
        dbg_puts(" unit ");
        dbg_dec(unit);
        dbg_nl();
    }

    switch (cmd) {
    case CMD_INIT:
        drv_init(h);
        break;

    case CMD_MEDIACHK:
        rh_set8(h, RH_MEDRET, (u8)M_NOT_CHANGED);
        rh_done(h, ST_DONE);
        break;

    case CMD_BLDBPB:
        if (unit >= n_vols) {
            rh_fail(h, E_UNIT);
            break;
        }
        rh_setptr(h, RH_BPPTR, my_ds, (u16)(u32)&vols[unit].bpb);
        rh_done(h, ST_DONE);
        break;

    case CMD_INPUT:
        do_readwrite(h, 0);
        break;

    case CMD_OUTPUT:
    case CMD_OUTVFY:
        do_readwrite(h, 1);
        break;

    case CMD_OPEN:
    case CMD_CLOSE:
    case CMD_ISTAT:
    case CMD_IFLUSH:
    case CMD_OSTAT:
    case CMD_OFLUSH:
    case CMD_OUB:
    case CMD_IOCTLIN:
    case CMD_IOCTLOUT:
    case CMD_GETLDEV:
    case CMD_SETLDEV:
        rh_done(h, ST_DONE);
        break;

    case CMD_REMMEDIA:
        rh_done(h, ST_BUSY | ST_DONE);      /* fixed disk */
        break;

    case CMD_NDREAD:
        rh_done(h, ST_BUSY | ST_DONE);
        break;

    case CMD_GENIOCTL:
        /* category 0x08 (logical drives) and friends: report success and
         * let DOS deal with it, nothing here answers with data */
        rh_done(h, ST_DONE);
        break;

    case CMD_IOCTLQRY:
    default:
        rh_fail(h, E_CMD);
        break;
    }
}

/* ------------------------------------------------------------------ *
 * INT 13h hook
 *
 * The stub in drvhdr.asm copies the caller's registers into the block below
 * (never pushing anything onto the caller's stack, which may be ours) and
 * calls i13_hook().  We either fill in the status and let the stub iret to
 * the caller, or leave i13_result at 0 so the stub hands the call on to the
 * handler that was installed before us.
 * ------------------------------------------------------------------ */
extern u16 i13_saved_ss, i13_saved_sp;
extern u16 i13_r_ax, i13_r_bx, i13_r_cx, i13_r_dx;
extern u16 i13_r_si, i13_r_di, i13_r_bp, i13_r_es, i13_r_ds, i13_r_flags;
extern u8  i13_result;

#define I13_CHAIN       0
#define I13_HANDLED     1
#define I13_ERROR       2

void __cdecl i13_hook(void);

/* status byte -> result code (the BIOS status lives in AH) */
static void i13_status(u8 ah, u8 al)
{
    i13_r_ax = (u16)((u16)ah << 8) | al;
    i13_result = ah ? I13_ERROR : I13_HANDLED;
}

static u8 i13_ah(void)      { return (u8)(i13_r_ax >> 8); }
static u8 i13_al(void)      { return (u8)i13_r_ax; }
static u8 i13_dl(void)      { return (u8)i13_r_dx; }
static u8 i13_dh(void)      { return (u8)(i13_r_dx >> 8); }
static u8 i13_cl(void)      { return (u8)i13_r_cx; }
static u8 i13_ch(void)      { return (u8)(i13_r_cx >> 8); }

static void i13_set_dx(u16 v) { i13_r_dx = v; }
static void i13_set_cx(u16 v) { i13_r_cx = v; }

void __cdecl i13_hook(void)
{
    u8 ah, drive, unit, b;
    disk_t *d;

    i13_result = I13_CHAIN;
    ah = i13_ah();
    drive = i13_dl();

    if (dbg_level >= 2) {
        dbg_puts("  i13 ah=");
        dbg_hex8(ah);
        dbg_puts(" dl=");
        dbg_hex8(drive);
        dbg_nl();
    }

    if (drive < 0x80 || drive > 0x8F)
        return;                         /* floppies and the like: chain */
    unit = i13_drive_disk[drive - 0x80];
    if (unit == 0xFF)
        return;                         /* a BIOS drive we do not own */
    d = &disks[unit];
    b = (u8)(drive - 0x80);

    switch (ah) {
    case 0x00:                          /* reset */
        i13_status(0, 0);
        return;

    case 0x08:                          /* drive parameters */
    {
        u32 cyl = u32_div(d->nsectors + 1007UL, 1008UL, 0);
        u16 c;

        if (b < MAX_BIOS_DRIVES && geom_cx[b]) {
            /* this drive number came from the BIOS: hand back exactly what
             * the BIOS reported, so a DPB DOS already built stays right */
            i13_set_cx(geom_cx[b]);
            i13_set_dx((u16)((geom_dx[b] & 0xFF00) |
                             (0x80 + bios_ndrives + i13_extra)));
            i13_status(0, 0);
            return;
        }
        if (cyl > 1024)
            cyl = 1024;
        c = (u16)(((cyl & 0xFF) << 8) | (((cyl >> 8) & 3) << 6) | 63);
        i13_set_cx(c);
        i13_set_dx((u16)((15 << 8) | (0x80 + bios_ndrives + i13_extra)));
        i13_status(0, 0);
        return;
    }

    case 0x41:                          /* extensions present */
        i13_r_bx = 0xAA55;
        i13_set_cx(0x0001);             /* LBA access */
        i13_status(0, 0);
        return;

    case 0x02:                          /* CHS read */
    case 0x03:                          /* CHS write */
    case 0x04:                          /* verify */
    {
        u16 count = i13_al();
        u16 cl = i13_cl();
        u16 ch = i13_ch();
        /* CHS: CH holds the low 8 bits of the cylinder, CL bits 6-7 the top
         * two, CL bits 0-5 the sector, DH the head */
        u32 cylinder = (u32)ch | ((u32)(cl >> 6) << 8);
        u16 head = i13_dh();
        u16 sector = (u16)(cl & 0x3F);
        u32 lba;
        u32 track;
        rmaddr buf;
        int rc;

        if (!count || sector < 1 || sector > 63) {
            i13_status(0x09, 0);
            return;
        }
        track = (cylinder << 4) + head;
        lba = (track << 6) - track + (sector - 1);      /* track * 63 */
        if (lba + count > d->nsectors) {
            i13_status(0x09, 0);
            return;
        }
        buf.seg = i13_r_es;
        buf.off = i13_r_bx;
        rc = disk_io(d, ah == 0x03, lba, buf, count);
        if (dbg_level >= 2) {
            dbg_puts("    i13 chs read lba=");
            dbg_dec(lba);
            dbg_puts(" n=");
            dbg_dec(count);
            dbg_puts(" -> rc=");
            dbg_dec((u16)(rc ? 1 : 0));
            dbg_nl();
        }
        i13_status((u8)(rc ? (ah == 0x03 ? 0x0A : 0x04) : 0), (u8)count);
        return;
    }

    case 0x42:                          /* LBA read (disk address packet) */
    case 0x43:                          /* LBA write */
    {
        rmaddr dap = RMK(i13_r_ds, i13_r_si);
        u16 count = rm_get16(dap, 2);
        u16 boff = rm_get16(dap, 4);
        u16 bseg = rm_get16(dap, 6);
        u32 lba = (u32)rm_get16(dap, 8) | ((u32)rm_get16(dap, 10) << 16);
        rmaddr buf;
        int rc;

        if (rm_get16(dap, 0) < 0x10 || !count || lba + count > d->nsectors) {
            i13_status(0x09, 0);
            return;
        }
        buf.seg = bseg;
        buf.off = boff;
        if (dbg_level) {
            dbg_puts("    i13 ext ah=");
            dbg_hex8(ah);
            dbg_puts(" lba=");
            dbg_dec(lba);
            dbg_puts(" n=");
            dbg_dec(count);
            dbg_puts(" buf=");
            dbg_hex16(bseg);
            dbg_putc(':');
            dbg_hex16(boff);
            dbg_nl();
        }
        rc = disk_io(d, ah == 0x43, lba, buf, count);
        if (dbg_level) {
            dbg_puts("    i13 ext done rc=");
            dbg_dec((u16)(rc ? 1 : 0));
            dbg_nl();
        }
        i13_status((u8)(rc ? (ah == 0x43 ? 0x0A : 0x04) : 0), (u8)count);
        return;
    }

    default:
        return;                         /* chain: the previous handler's job */
    }
}


/* ------------------------------------------------------------------ *
 * Which BIOS drive number serves which of our disks.
 *
 * This matters on QEMU: its SeaBIOS already drives every virtio-blk disk it
 * finds and DOS picks those up as BIOS disks (C:, D:, ...).  A driver that
 * resets such a device and programs its own queue (which a virtio driver has
 * to do) leaves the BIOS's own virtqueue dead, and the next INT 13h call for
 * that drive spins inside SeaBIOS, taking DOS down with it.
 *
 * So before touching any device we ask the BIOS for each hard disk's
 * geometry and read its first sector; later we match those fingerprints
 * against the disks we bring up and serve those drive numbers ourselves.
 * A real BIOS that knows nothing about virtio (86Box, for instance) simply
 * gets our disks added above its own drives.
 * ------------------------------------------------------------------ */
static u8 dap[SECTOR];              /* disk address packet for BIOS reads */

static int bios_read_sector(u8 drive, u32 lba, u8 *dst)
{
    u16 rc;

    zero_bytes(dap, 0x20);
    dap[0] = 0x10;
    dap[1] = 0;
    dap[2] = 1;
    dap[3] = 0;
    dap[4] = (u8)(u16)(u32)secbuf;
    dap[5] = (u8)((u16)(u32)secbuf >> 8);
    dap[6] = (u8)(u16)my_ds;
    dap[7] = (u8)((u16)my_ds >> 8);
    wr32(&dap[8], lba);
    wr32(&dap[12], 0);

    rc = i13_ext(0x42, drive, (u16)(u32)dap);
    if (!I13_OK(rc) || I13_STATUS(rc))
        return -1;
    copy_bytes(dst, secbuf, SECTOR);
    return 0;
}

static void bios_probe(void)
{
    u8 n;

    for (n = 0; n < MAX_BIOS_DRIVES; n++) {
        u16 cx = 0, dx = 0;
        u16 rc = i13_params((u16)(0x80 + n), &cx, &dx);

        if (!I13_OK(rc) || I13_STATUS(rc))
            break;
        geom_cx[n] = cx;
        geom_dx[n] = dx;
        if (bios_read_sector((u8)(0x80 + n), 0, secbuf) == 0) {
            copy_bytes(fp[n], secbuf, FP_LEN);
            fp[n][FP_LEN] = secbuf[510];
            fp[n][FP_LEN + 1] = secbuf[511];
            fp_valid[n] = 1;
        }
    }
    bios_ndrives = n;
    for (n = 0; n < bios_ndrives; n++) {
        if (dbg_level >= 2) {
            dbg_puts("  bios drive 0x");
            dbg_hex8((u8)(0x80 + n));
            dbg_puts(" geom cx=");
            dbg_hex16(geom_cx[n]);
            dbg_puts(" dx=");
            dbg_hex16(geom_dx[n]);
            dbg_nl();
        }
    }
    dbg_puts(V9X_TAG "bios reports ");
    dbg_dec(bios_ndrives);
    dbg_puts(" hard disk(s)\n");
}

static int bios_match(const u8 *boot)
{
    u8 n;

    for (n = 0; n < bios_ndrives; n++) {
        if (i13_drive_disk[n] != 0xFF || !fp_valid[n])
            continue;
        if (boot[510] == fp[n][FP_LEN] && boot[511] == fp[n][FP_LEN + 1] &&
            rmeq(RMK(my_ds, (u16)(u32)boot),
                 RMK(my_ds, (u16)(u32)fp[n]), FP_LEN))
            return (int)n;
    }
    return -1;
}

static void i13_claim_drive(u8 diskidx, const u8 *boot)
{
    int m = bios_match(boot);
    u8 n;

    if (m >= 0) {
        i13_drive_disk[m] = diskidx;
        if (dbg_level) {
            dbg_puts("  disk ");
            dbg_dec(diskidx);
            dbg_puts(": taking over bios drive 0x");
            dbg_hex8((u8)(0x80 + m));
            dbg_nl();
        }
        return;
    }
    for (n = bios_ndrives; n < 16; n++) {
        if (i13_drive_disk[n] == 0xFF) {
            i13_drive_disk[n] = diskidx;
            i13_extra++;
            if (dbg_level) {
                dbg_puts("  disk ");
                dbg_dec(diskidx);
                dbg_puts(": new bios drive 0x");
                dbg_hex8((u8)(0x80 + n));
                dbg_nl();
            }
            return;
        }
    }
}

static void i13_install(void)
{
    u16 seg = 0, off = 0;
    u8 i;

    if (!n_disks || i13_installed)
        return;

    dos_getvect(0x13, &seg, &off);
    i13_old = ((u32)seg << 16) | off;
    dos_setvect(0x13, seg_cs(), (u16)(u32)&i13_stub);
    i13_installed = 1;

    dbg_puts(V9X_TAG "INT 13h hooked, drives:");
    for (i = 0; i < 16; i++) {
        if (i13_drive_disk[i] != 0xFF) {
            dbg_puts(" 0x");
            dbg_hex8((u8)(0x80 + i));
            dbg_puts("=disk");
            dbg_dec(i13_drive_disk[i]);
        }
    }
    dbg_nl();
}
