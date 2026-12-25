/*
 * v9pfat_drv.c - V9PFAT.SYS: a host directory as a DOS drive letter.
 *
 * This is the last layer of docs/dos-9p.md: dos/common/v9p.c speaks 9P2000.L,
 * dos/common/vfs.c turns it into "what is in this directory / give me bytes",
 * dos/common/vfat.c synthesises a FAT16 volume over it - and this file is the
 * DOS block device driver that hands that volume to DOS.  DOS's own FAT driver
 * does the rest, so the host directory appears as a drive letter with DIR,
 * TYPE and free-space reporting, and nothing in DOS knows what 9P is.
 *
 * The shape is the one VBLK.SYS uses (`dos/blk/vblk_drv.c`):
 *
 *   - one unit, one BPB, registered from CONFIG.SYS (DOS builds its drive list
 *     while booting, so a driver loaded from CONFIG.SYS can still add block
 *     devices of its own - which is exactly what a drive letter is);
 *   - `CMD_BLDBPB` answers with the BPB out of the synthesised boot sector, so
 *     DOS mounts the volume with the geometry vfat.c computed;
 *   - reads go through `vfat_read()` into the transfer address DOS named, 512
 *     bytes at a time (a chunk is generated, the next one asked for);
 *   - writes are refused with "write protected", which is what the volume is.
 *
 * Two things are deliberately not here:
 *
 *   - **no INT 13h hook.**  A synthesised volume has no BIOS drive: it did not
 *     exist when the firmware enumerated, so there is no drive number to take
 *     over.  DOS's own block-device interface is the whole story (drvhdr.asm
 *     links the hook in with the header, so `i13_hook()` exists and says "not
 *     ours", which chains to whatever was there before).
 *   - **the legacy transport for the device.**  The 9P queue of a transitional
 *     function cannot be shrunk (writes to the queue size register are ignored
 *     by QEMU), so its 1024-descriptor ring is 29 KB - and this driver also
 *     carries the 9P buffers, the FAT index and the synthesis.  Together that
 *     does not fit one 64K segment, so the driver drives a **modern-only**
 *     virtio-9p function (`virtio-9p-pci-non-transitional`), where the driver
 *     writes the queue size it wants - and a modern function is what the
 *     virtio 1.0 transport in this pack was built for.  A legacy build needs
 *     the ring to come from somewhere else (DOS's own memory at INIT, or a
 *     second driver); it is written down in docs/dos-9p.md rather than guessed
 *     at here.
 */
#include "v9x.h"
#include "virtio.h"
#include "vfs.h"
#include "dosdev.h"

/* from drvhdr.asm */
extern u16 req_off, req_seg;
extern u8  resident_end;
extern u8  drv_stack[], drv_stack_top;
extern u8  i13_result;

u16 my_ds;

#define SECTOR      512

static u8  bpb[BPB_LEN];
static dosptr bpb_list[1];
static u8  secbuf[SECTOR];
static u8  vol_ok;

/* the INT 13h hook stub lives in the same header (drvhdr.asm) as the rest of
 * the driver, so the symbol has to exist even though this driver never
 * installs it: 0 means "not ours", and the stub chains to the previous handler
 */
void __cdecl i13_hook(void)
{
    i13_result = 0;
}

/* ------------------------------------------------------------------ *
 * the request header (DOS owns it; everything goes through the linear
 * accessors, like the other block driver)
 * ------------------------------------------------------------------ */
static u8  rh8(rmaddr h, u16 off)               { return rm_getb(h, off); }
static u16 rh16(rmaddr h, u16 off)              { return rm_get16(h, off); }
static void rh_set8(rmaddr h, u16 off, u8 v)    { rm_put8(h, off, v); }
static void rh_set16(rmaddr h, u16 off, u16 v)  { rm_put16(h, off, v); }
static void rh_setptr(rmaddr h, u16 off, u16 seg, u16 o)
{
    rm_put16(h, off, o);
    rm_put16(h, (u16)(off + 2), seg);
}
static void rh_done(rmaddr h, u16 status)       { rm_put16(h, RH_STATUS, status); }
static void rh_fail(rmaddr h, u8 err)
{
    rh_done(h, (u16)(ST_ERROR | ST_DONE | err));
}

/* the CONFIG.SYS line, for the same DEBUG switch the other drivers have */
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
    vdev_t *v;
    u16 cfgseg = rh16(h, RH_BPBLIST + 2);
    u16 cfgoff = rh16(h, RH_BPBLIST);

    my_ds = seg_cs();
    dbg_port = 0;
    dbg_level = 0;
    if (config_has(cfgseg, cfgoff, "DEBUG")) {
        dbg_setup(0x3F8);
        dbg_level = 1;
    }

    dbg_puts("\nV9PFAT: a host directory as a DOS drive\n");
    dbg_puts("V9PFAT: image ends at ");
    dbg_hex16((u16)(u32)&resident_end);
    dbg_puts(", header at ");
    dbg_hex16(my_ds);
    dbg_nl();

    vdev_scan();
    dbg_puts("V9PFAT: ");
    dbg_dec((u32)vdev_count());
    dbg_puts(" virtio function(s)\n");

    v = vdev_find_type(VTYPE_9P, 0);
    if (!v) {
        dbg_puts("V9PFAT: no virtio-9p device; not staying resident\n");
        rh_setptr(h, RH_ENDADDR, my_ds, 0);
        rh_set8(h, RH_NUNITS, 0);
        rh_done(h, ST_DONE);
        return;
    }
    dbg_puts("V9PFAT: 9p at ");
    dbg_dec(v->bus);
    dbg_putc(':');
    dbg_dec(v->dev);
    dbg_putc('.');
    dbg_dec(v->fn);
    dbg_puts(v->modern ? " (modern transport)" : " (legacy transport)");
    dbg_nl();

    if (vfs_mount() < 0) {
        dbg_puts("V9PFAT: cannot mount the host directory\n");
        rh_setptr(h, RH_ENDADDR, my_ds, 0);
        rh_set8(h, RH_NUNITS, 0);
        rh_done(h, ST_DONE);
        return;
    }
    dbg_puts("V9PFAT: backend ");
    dbg_puts(vfs_backend());
    dbg_puts(", tag \"");
    dbg_puts(v9p_mount_tag());
    dbg_puts("\"\n");

    if (vfat_build("") < 0) {
        dbg_puts("V9PFAT: the FAT synthesis failed\n");
        rh_setptr(h, RH_ENDADDR, my_ds, 0);
        rh_set8(h, RH_NUNITS, 0);
        rh_done(h, ST_DONE);
        return;
    }
    if (vfat_total_sectors() > 0xFFFFUL * 512UL) {
        dbg_puts("V9PFAT: the volume is too large for DOS\n");
        rh_setptr(h, RH_ENDADDR, my_ds, 0);
        rh_set8(h, RH_NUNITS, 0);
        rh_done(h, ST_DONE);
        return;
    }

    vfat_bpb(bpb);
    bpb_list[0].seg = my_ds;
    bpb_list[0].off = (u16)(u32)&bpb;
    vol_ok = 1;

    /* keep the whole image resident: the 9P buffers, the ring, the index and
     * the synthesis all live in this segment */
    rh_set8(h, RH_NUNITS, 1);
    rh_setptr(h, RH_ENDADDR, my_ds, (u16)(u32)&resident_end);
    rh_setptr(h, RH_BPBLIST, my_ds, (u16)(u32)&bpb_list[0]);
    rh_done(h, ST_DONE);

    dbg_puts("V9PFAT: one volume, ");
    dbg_dec(vfat_total_sectors());
    dbg_puts(" sectors, ");
    dbg_dec((u32)vfat_entries());
    dbg_puts(" entries, label ");
    dbg_puts(vfat_volname());
    dbg_nl();
    dbg_puts("V9PFAT: first drive letter ");
    dbg_putc((char)('A' + rh8(h, RH_FIRSTUNIT)));
    dbg_nl();
}

/* ------------------------------------------------------------------ *
 * requests
 * ------------------------------------------------------------------ */
static void do_read(rmaddr h)
{
    u8  unit = rh8(h, RH_UNIT);
    u16 count = rh16(h, RH_COUNT);
    u32 start = rh16(h, RH_START);
    rmaddr trans;
    u16 i;

    if (start == RH_HUGECOUNT)
        start = (u32)rm_get16(h, RH_HUGE) |
                ((u32)rm_get16(h, (u16)(RH_HUGE + 2)) << 16);

    if (!vol_ok || unit != 0) {
        rh_fail(h, E_UNIT);
        return;
    }
    if (!count || start + count > vfat_total_sectors()) {
        rh_fail(h, E_SEEK);
        return;
    }
    trans.seg = rh16(h, RH_XFER + 2);
    trans.off = rh16(h, RH_XFER);

    /* A DOS block device request may ask for more than fits before its
     * segment would have to change, so the transfer address is carried as a
     * *linear* one here and split into segment:offset again per sector.  Adding
     * to the offset alone (which is what this did) made the second sector of a
     * request that starts near the end of a segment land at the start of the
     * same segment: the caller's data went somewhere else and the bytes it
     * asked for were never written.  A sector is 512 bytes, so it can never
     * straddle a 64K boundary by itself. */
    {
        u32 lin = ((u32)trans.seg << 4) + trans.off;

        if (lin + (u32)count * SECTOR > 0x10FFF0UL) {
            rh_set16(h, RH_COUNT, 0);
            rh_fail(h, E_READ);         /* past what a segment can name */
            return;
        }
        for (i = 0; i < count; i++) {
            u32 at = lin + (u32)i * SECTOR;

            if (vfat_read(start + i, 1, secbuf) < 0) {
                dbg_puts("V9PFAT: read of sector ");
                dbg_dec(start + i);
                dbg_puts(" failed\n");
                rh_set16(h, RH_COUNT, 0);
                rh_fail(h, E_READ);
                return;
            }
            rmcpy(RMK((u16)(at >> 4), (u16)(at & 0xF)),
                  RMK(my_ds, (u16)(u32)secbuf), SECTOR);
        }
    }
    rh_set16(h, RH_COUNT, count);
    rh_done(h, ST_DONE);
}

void __cdecl dev_request(void)
{
    rmaddr h = RMK(req_seg, req_off);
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
        break;

    case CMD_MEDIACHK:
        rh_set8(h, RH_MEDRET, (u8)M_NOT_CHANGED);
        rh_done(h, ST_DONE);
        break;

    case CMD_BLDBPB:
        if (!vol_ok) {
            rh_fail(h, E_UNIT);
            break;
        }
        rh_setptr(h, RH_BPPTR, my_ds, (u16)(u32)&bpb);
        rh_done(h, ST_DONE);
        break;

    case CMD_INPUT:
        do_read(h);
        break;

    case CMD_OUTPUT:
    case CMD_OUTVFY:
        /* the volume is read-only: the sectors are synthesised from a host
         * directory, and there is nowhere to write them back to */
        rh_fail(h, E_WRPRT);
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

    case CMD_NDREAD:
        /* "non-destructive read": DOS asks whether the volume changed.  It is
         * the host's business, and this driver does not watch it, so say so */
        rh_done(h, ST_BUSY | ST_DONE);
        break;

    case CMD_GENIOCTL:
        /* the media descriptor query is the one that matters: the volume is a
         * fixed disk the host serves */
        rh_done(h, ST_DONE);
        break;

    case CMD_IOCTLQRY:
    default:
        rh_fail(h, E_CMD);
        break;
    }
}
