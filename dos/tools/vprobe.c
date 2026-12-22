/*
 * vprobe.c - the bring-up test tool.
 *
 * Runs under FreeDOS/MS-DOS straight from a floppy and exercises the whole
 * 16-bit virtio core against whatever virtio functions the machine has:
 * PCI discovery, the legacy transport handshake, the split virtqueues, and
 * one real request per device type (blk: read sector 0; scsi: INQUIRY +
 * READ CAPACITY + read sector 0; rng: 16 bytes of entropy).
 *
 * Results go to COM1 (115200 8N1) so a headless QEMU/86Box run can be read
 * off the serial log without a screen, and the exit code tells AUTOEXEC.BAT
 * whether to say PASS or FAIL.
 */
#include "v9x.h"
#include "virtio.h"

u16 my_ds;

static char hexbuf[3];

static const char *hexs(u8 v)
{
    hexbuf[0] = "0123456789ABCDEF"[(v >> 4) & 15];
    hexbuf[1] = "0123456789ABCDEF"[v & 15];
    hexbuf[2] = 0;
    return hexbuf;
}

static void hexdump(const u8 *p, u16 n)
{
    u16 i;

    for (i = 0; i < n; i++) {
        dbg_puts(hexs(p[i]));
        if ((i & 15) == 15) {
            dbg_puts("  ");
            {
                u16 j;
                for (j = (u16)(i - 15); j <= i; j++) {
                    char c = (char)p[j];
                    if (c < 32 || c > 126)
                        c = '.';
                    dbg_putc(c);
                }
            }
            dbg_nl();
        } else if ((i & 3) == 3) {
            dbg_putc(' ');
        }
    }
    if (n & 15)
        dbg_nl();
}

static void dump_id(u8 *inq)
{
    u16 i;

    dbg_puts("  vendor  : ");
    for (i = 8; i < 16; i++)
        dbg_putc((char)inq[i]);
    dbg_nl();
    dbg_puts("  product : ");
    for (i = 16; i < 32; i++)
        dbg_putc((char)inq[i]);
    dbg_nl();
    dbg_puts("  revision: ");
    for (i = 32; i < 36; i++)
        dbg_putc((char)inq[i]);
    dbg_nl();
}

static int test_blk(void)
{
    vdev_t *v = vdev_find_type(VTYPE_BLK, 0);
    static u8 sec[512];
    int rc;

    if (!v) {
        dbg_puts("blk: none found\n");
        return 0;
    }
    dbg_puts("blk: found\n");
    vdev_dump(v);
    if (vdev_setup(v, (1UL << VBLK_F_FLUSH) | (1UL << VBLK_F_BLK_SIZE)))
        return 0;
    if (blk_attach(v)) {
        dbg_puts("blk: attach failed\n");
        return 0;
    }
    vdev_ready(v);
    vq_dump(v, &v->q[0]);
    dbg_puts("  features 0x");
    dbg_hex32(v->features);
    dbg_puts(" capacity ");
    dbg_hex32(v->capacity_hi);
    dbg_putc(':');
    dbg_hex32(v->capacity_lo);
    dbg_puts(" blk_size ");
    dbg_dec(v->blk_size);
    dbg_nl();
    if (!v->capacity_lo && !v->capacity_hi) {
        dbg_puts("blk: zero capacity\n");
        return 0;
    }
    rc = blk_peek_sector(v, 0, 0, sec, sizeof(sec));
    if (rc) {
        dbg_puts("blk: read failed rc=");
        dbg_dec(rc);
        dbg_nl();
        return 0;
    }
    dbg_puts("  sector 0:\n");
    hexdump(sec, 48);
    return 1;
}

static int test_scsi(void)
{
    vdev_t *v = vdev_find_type(VTYPE_SCSI, 0);
    static u8 inq[36];
    static u8 sector[512];      /* a whole block: the device writes 512 bytes */
    u32 last_lba = 0, blklen = 0;
    int rc, found = 0;
    u8 target;

    if (!v) {
        dbg_puts("scsi: none found\n");
        return 0;
    }
    dbg_puts("scsi: found\n");
    vdev_dump(v);
    if (vdev_setup(v, 0))
        return 0;
    if (scsi_attach(v)) {
        dbg_puts("scsi: attach failed\n");
        return 0;
    }
    vdev_ready(v);
    vq_dump(v, &v->q[0]);

    for (target = 0; target < 8; target++) {
        rc = scsi_inquiry(v, target, 0, inq);
        dbg_puts("  target ");
        dbg_dec(target);
        dbg_puts(": inquiry rc=");
        dbg_dec(rc);
        if (rc) {
            dbg_puts(" sense_len=");
            dbg_dec(rs.resp[0]);
            dbg_puts(" status=");
            dbg_hex8(rs.resp[10]);
            dbg_puts(" response=");
            dbg_hex8(rs.resp[11]);
            dbg_puts(" inq[0..7]=");
            {
                u16 k;
                for (k = 0; k < 8; k++)
                    dbg_puts(hexs(inq[k]));
            }
        }
        if (rc == 0) {
            dbg_puts(" type=");
            dbg_hex8(inq[0] & 0x1F);
            dbg_nl();
            dump_id(inq);
            last_lba = 0;
            blklen = 0;
            rc = scsi_read_capacity(v, target, 0, &last_lba, &blklen);
            if (rc) {
                dbg_puts("  capacity rc=");
                dbg_dec(rc);
                dbg_puts(" status=");
                dbg_hex8(rs.resp[10]);
                dbg_puts(" response=");
                dbg_hex8(rs.resp[11]);
                dbg_puts(" sense_len=");
                dbg_dec(rs.resp[0]);
                dbg_puts(" sense=");
                {
                    u16 k;
                    for (k = 12; k < 12 + 18; k++)
                        dbg_puts(hexs(rs.resp[k]));
                }
                dbg_nl();
            }
            if (rc == 0) {
                dbg_puts("  capacity: last LBA ");
                dbg_dec(last_lba);
                dbg_puts(" block size ");
                dbg_dec(blklen);
                dbg_nl();
                if (last_lba && blklen == 512) {
                    scsi_result res;

                    rc = scsi_rw10(v, target, 0, 0, 0, 1,
                                   RMK(my_ds, (u16)(u32)sector), &res);
                    dbg_puts("  read sector 0 rc=");
                    dbg_dec(rc);
                    dbg_puts(" scsi_status=");
                    dbg_hex8(res.status);
                    dbg_nl();
                    if (rc == 0 && res.status == 0) {
                        hexdump(sector, 32);
                        found = 1;
                    }
                } else {
                    found = 1;      /* a working disk of some sort */
                }
            }
        } else {
            dbg_nl();
        }
    }
    return found || (last_lba != 0) ? 1 : 0;
}

static int test_rng(void)
{
    vdev_t *v = vdev_find_type(VTYPE_RNG, 0);
    u8 buf[16];
    int i, nonzero = 0;
    int rc;

    if (!v) {
        dbg_puts("rng: none found\n");
        return 0;
    }
    dbg_puts("rng: found\n");
    vdev_dump(v);
    if (vdev_setup(v, 0))
        return 0;
    if (rng_attach(v)) {
        dbg_puts("rng: attach failed\n");
        return 0;
    }
    vdev_ready(v);
    rc = rng_read_near(v, buf, sizeof(buf));
    dbg_puts("rng: read rc=");
    dbg_dec(rc);
    dbg_puts(" bytes=");
    for (i = 0; i < 16; i++) {
        dbg_puts(hexs(buf[i]));
        if (buf[i])
            nonzero = 1;
    }
    dbg_nl();
    return (rc == 0 && nonzero) ? 1 : 0;
}

int main(void)
{
    u16 cx = 0, dx = 0, rc;
    u16 ver;
    int i;
    int ok_blk, ok_scsi, ok_rng;

    my_ds = seg_ds();
    dbg_setup(0x3F8);
    dbg_level = 2;

    /* The probe drives up to three devices, and every virtio queue needs its
     * own page-aligned region (28,676 bytes for the 1024 descriptors that the
     * legacy interface forces on us).  Three of those do not fit in a .EXE's
     * 64K data segment, so the ring memory comes from DOS instead. */
    {
        u16 alloc_seg = 0, alloc_paras = 0;
        u16 base = dos_mem_alloc((u16)((3UL * 28676UL + 4UL * 4096UL + 15UL) / 16UL),
                                 &alloc_seg, &alloc_paras);

        if (!base) {
            dbg_puts("probe: cannot allocate the queue arena\n");
            return 2;
        }
        vq_set_arena(base, (u32)alloc_paras * 16UL);
        dbg_puts("probe: queue arena at ");
        dbg_hex16(base);
        dbg_nl();
    }

    dbg_puts("\n===== virtio9x DOS probe =====\n");
    ver = dos_version();
    dbg_puts("dos version ");
    dbg_dec(ver & 0xFF);            /* AL = major */
    dbg_putc('.');
    dbg_dec((ver >> 8) & 0xFF);     /* AH = minor */
    dbg_puts("  ds=");
    dbg_hex16(my_ds);
    dbg_puts("  phys(ds:0)=");
    dbg_hex32(phys_of(my_ds, 0));
    dbg_puts("  ticks=");
    dbg_hex32(ticks());
    dbg_nl();

    /* ABI sanity: the 32-bit port helper and the linear memory helper */
    dbg_puts("pci: host bridge at 0:0.0 = ");
    dbg_hex16(pci_cfg_read16(0, 0, 0, 0x00));
    dbg_putc(':');
    dbg_hex16(pci_cfg_read16(0, 0, 0, 0x02));
    dbg_nl();

    /* how many BIOS hard disks are there (for the INT 13h hook later) */
    for (i = 0; i < 16; i++) {
        rc = i13_params((unsigned)(0x80 + i), &cx, &dx);
        if (!I13_OK(rc))
            break;
    }
    dbg_puts("bios hard disks: ");
    dbg_dec(i);
    dbg_nl();

    vdev_scan();
    dbg_puts("virtio functions found: ");
    dbg_dec(vdev_count());
    dbg_nl();
    for (i = 0; i < vdev_count(); i++)
        vdev_dump(vdev_get(i));

    ok_blk = test_blk();
    ok_scsi = test_scsi();
    ok_rng = test_rng();

    dbg_puts("RESULT blk=");
    dbg_dec(ok_blk);
    dbg_puts(" scsi=");
    dbg_dec(ok_scsi);
    dbg_puts(" rng=");
    dbg_dec(ok_rng);
    dbg_puts("\n");

    /* scsi is optional here: its emulation is checked by its own test */
    return (ok_blk && ok_rng) ? 0 : 1;
}
