/*
 * vfattest.c (VFATTEST.EXE) - the synthesised FAT volume, sector by sector.
 *
 * This is the layer that turns a host directory into something DOS's own FAT
 * driver will mount, and the only way to check it is to look at the sectors it
 * produces: a boot sector with a BPB DOS accepts, a FAT with one chain per
 * file, directory entries with 8.3 aliases and VFAT long names, and file
 * content coming back through the ordinary read path.
 *
 * What it prints (the harness reads this off COM1):
 *
 *      VFATTEST: virtio-9p at 0:4.0 (legacy transport), tag "host0"
 *      VFATTEST: backend 9P2000.L
 *      VFATTEST: share has 4 entries, 12 clusters used of 4085, 16372 sectors
 *      VFATTEST: entry 0 hello.txt (HELLO.TXT) file 36 bytes clu 2+1
 *      VFATTEST: entry 1 two.txt (TWO.TXT) file 13 bytes clu 3+1
 *      VFATTEST: entry 2 sub (SUB) dir 2 clusters clu 4+2
 *      VFATTEST: boot sector: 512 B/sector, 4 s/cluster, 1 reserved, 2 FATs
 *      VFATTEST: root entries 512, total sectors 16372, sec/FAT 16, media F8
 *      VFATTEST: fat cluster 2 -> 3
 *      VFATTEST: root: LFN "hello.txt" type 20 size 36 clu 2
 *      VFATTEST: root: "TWO.TXT" type 20 size 13 clu 3
 *      VFATTEST: root: LFN "sub" type 10 size 0 clu 4
 *      VFATTEST: data: "hello from the host 9p share"
 *      VFATRESULT mount=1 build=1 bpb=1 fat=1 dir=1 data=1 lfn=1
 *      VFATTEST: done
 *
 * Reading the *synthesised* sectors is the point: the tool walks the same
 * read path the block driver will, so a green run here means the driver has
 * nothing left to prove except the drive letter DOS gives it.
 */
#include "v9x.h"
#include "virtio.h"
#include "dosdev.h"
#include "vfs.h"

u16 my_ds;

extern int  __cdecl v9p_is_modern(void);
static u8 sec[512];

static u16 rd16(const u8 *p)
{
    return (u16)p[0] | ((u16)p[1] << 8);
}

static u32 rd32(const u8 *p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

/* the 11-character 8.3 name of an entry, as "NAME.EXT" without padding */
static void put_short_name(const u8 *e)
{
    u16 i;
    int dot = 0;

    for (i = 0; i < 8; i++) {
        if (e[i] != ' ') {
            dbg_putc((char)e[i]);
            dot = 1;
        }
    }
    if (e[8] != ' ') {
        if (dot)
            dbg_putc('.');
        for (i = 8; i < 11; i++) {
            if (e[i] != ' ')
                dbg_putc((char)e[i]);
        }
    }
    if (!e[0])
        dbg_puts("(empty)");
}

int main(void)
{
    vdev_t *v;
    int i, n;
    int bpb_ok = 0, fat_ok = 0, dir_ok = 0, data_ok = 0, lfn_ok = 0;
    u32 total, spc, spf;
    char lfn[260];
    u16 lfn_len;
    int lfn_pending;

    my_ds = seg_ds();
    dbg_setup(0x3F8);

    dbg_puts("\nVFATTEST: a host directory as a synthesised FAT16 volume\n");

    /* the virtqueue ring comes from DOS rather than from this program's
     * data segment: a legacy ring is 36K and the index and the 9P buffers
     * already take most of what a .EXE can hold */
    {
        u16 arena = dos_alloc(0x1000);

        if (!arena) {
            dbg_puts("VFATTEST: no memory for the queue arena\n");
            dbg_puts("VFATRESULT mount=0 build=0 bpb=0 fat=0 dir=0 data=0 lfn=0\n");
            dos_exit(1);
            return 1;
        }
        /* 32 KB for the legacy ring, and the next 16 KB for the modern
         * transport's (a modern-only 9p function would need it) */
        vq_set_arena(arena, 0x8000UL);
        vq1_set_arena((u16)(arena + 0x800), 0x8000UL);
    }

    vdev_scan();
    v = vdev_find_type(VTYPE_9P, 0);
    if (!v) {
        dbg_puts("VFATTEST: no virtio-9p device\n");
        dbg_puts("VFATRESULT mount=0 build=0 bpb=0 fat=0 dir=0 data=0 lfn=0\n");
        dos_exit(1);
        return 1;
    }
    dbg_puts("VFATTEST: virtio-9p at ");
    dbg_dec(v->bus);
    dbg_putc(':');
    dbg_dec(v->dev);
    dbg_putc('.');
    dbg_dec(v->fn);
    dbg_puts(v->modern ? " (modern transport)" : " (legacy transport)");
    dbg_nl();

    if (vfs_mount() < 0) {
        dbg_puts("VFATTEST: cannot mount the host directory\n");
        dbg_puts("VFATRESULT mount=0 build=0 bpb=0 fat=0 dir=0 data=0 lfn=0\n");
        dos_exit(1);
        return 1;
    }
    dbg_puts("VFATTEST: backend ");
    dbg_puts(vfs_backend());
    dbg_puts(", tag \"");
    dbg_puts(v9p_mount_tag());
    dbg_puts("\"\n");

    if (vfat_build("") < 0) {
        dbg_puts("VFATTEST: the synthesis failed\n");
        dbg_puts("VFATRESULT mount=1 build=0 bpb=0 fat=0 dir=0 data=0 lfn=0\n");
        dos_exit(1);
        return 1;
    }

    /* the index: what the volume is made of */
    n = (int)vfat_entries();
    for (i = 0; i < n; i++) {
        dbg_puts("VFATTEST: entry ");
        dbg_dec((u32)i);
        dbg_putc(' ');
        dbg_puts(vfat_entry_name((u16)i));
        dbg_puts(" (");
        dbg_puts(vfat_entry_alias((u16)i));
        dbg_puts(") ");
        dbg_puts(vfat_entry_isdir((u16)i) ? "dir " : "file ");
        dbg_dec(vfat_entry_size((u16)i));
        dbg_puts(" bytes, clu ");
        dbg_dec((u32)vfat_entry_start((u16)i));
        dbg_putc('+');
        dbg_dec((u32)vfat_entry_nclust((u16)i));
        dbg_nl();
    }
    dbg_puts("VFATTEST: ");
    dbg_dec((u32)n);
    dbg_puts(" entries, ");
    dbg_dec(vfat_used_clusters());
    dbg_puts(" clusters used, volume ");
    dbg_dec(vfat_total_sectors());
    dbg_puts(" sectors, label ");
    dbg_puts(vfat_volname());
    dbg_nl();

    /* sector 0: the boot record and the BPB DOS reads */
    if (vfat_read(0, 1, sec) < 0) {
        dbg_puts("VFATTEST: cannot read sector 0\n");
    } else {
        dbg_puts("VFATTEST: boot bytes/sector ");
        dbg_dec((u32)rd16(&sec[0x0B]));
        dbg_puts(" sectors/cluster ");
        dbg_dec((u32)sec[0x0D]);
        dbg_puts(" reserved ");
        dbg_dec((u32)rd16(&sec[0x0E]));
        dbg_puts(" FATs ");
        dbg_dec((u32)sec[0x10]);
        dbg_puts(" root entries ");
        dbg_dec((u32)rd16(&sec[0x11]));
        dbg_nl();
        dbg_puts("VFATTEST: total sectors ");
        dbg_dec(rd16(&sec[0x13]) ? (u32)rd16(&sec[0x13]) : rd32(&sec[0x20]));
        dbg_puts(" sectors/FAT ");
        dbg_dec((u32)rd16(&sec[0x16]));
        dbg_puts(" media ");
        dbg_hex8(sec[0x15]);
        dbg_puts(" sig ");
        dbg_hex8(sec[510]);
        dbg_hex8(sec[511]);
        dbg_puts(" oem ");
        {
            u16 k;

            for (k = 3; k < 11; k++)
                dbg_putc((char)sec[k]);
        }
        dbg_nl();
        total = rd16(&sec[0x13]) ? (u32)rd16(&sec[0x13]) : rd32(&sec[0x20]);
        spc = sec[0x0D];
        spf = rd16(&sec[0x16]);
        if (rd16(&sec[0x0B]) == 512 && spc == vfat_sectors_per_cluster() &&
            total == vfat_total_sectors() && sec[510] == 0x55 &&
            sec[511] == 0xAA && rd16(&sec[0x11]) == 512)
            bpb_ok = 1;
    }

    /* the FAT: read the first sector and print the chain of every cluster we
     * assigned.  This is what DOS walks for AH=36h and for every read. */
    if (vfat_read(1, 1, sec) < 0) {
        dbg_puts("VFATTEST: cannot read the FAT\n");
    } else {
        u32 clu;

        fat_ok = 1;
        for (clu = 2; clu < 2 + vfat_used_clusters(); clu++) {
            /* the FAT is indexed by cluster number: entries 0 and 1 are the
             * media descriptor and the end marker, so cluster 2 is at byte 4 */
            u16 e = rd16(&sec[(u32)clu * 2]);

            if (clu < 256) {                    /* one sector holds 256 */
                dbg_puts("VFATTEST: fat ");
                dbg_dec(clu);
                dbg_puts(" -> ");
                if (e == 0xFFFF)
                    dbg_puts("end");
                else
                    dbg_dec((u32)e);
                dbg_nl();
                if (e == 0)
                    fat_ok = 0;
            }
        }
        if (rd16(&sec[0]) != 0xFFF8)
            fat_ok = 0;
    }

    /* the root directory: what DIR will show, long names included */
    {
        u32 entries = 0;
        u32 sector;
        u8 *p;

        dbg_puts("VFATTEST: root directory\n");
        for (sector = 0; sector < 32; sector++) {
            if (vfat_read(vfat_root_lba() + sector, 1, sec) < 0)
                break;
            p = sec;
            for (i = 0; i < 16; i++, p += 32) {
                u16 seq;
                u16 k;

                if (p[0] == 0)
                    break;                      /* the end of the directory */
                if (p[0] == 0xE5)
                    continue;                   /* deleted */
                if (p[11] == 0x0F) {
                    /* a long-name entry: its chunk index says where its 13
                     * characters go.  They arrive in reverse order, so the
                     * last chunk (flagged 0x40) is the one seen first. */
                    /* the chunks arrive in reverse order, so the one with the
                     * 0x40 flag is the *last* chunk and therefore the first
                     * seen: that is where a new name starts, and clearing the
                     * buffer there is what keeps one entry's tail from
                     * bleeding into the next one's head */
                    if (p[0] & 0x40) {
                        for (k = 0; k < 250; k++)
                            lfn[k] = 0;
                    }
                    seq = (u16)(p[0] & 0x3F);
                    if (seq == 0 || seq > 20)
                        continue;
                    lfn_len = (u16)((seq - 1) * 13);
                    for (k = 0; k < 13; k++) {
                        u16 off = (u16)((k < 5) ? (1 + k * 2)
                                     : (k < 11) ? (14 + (k - 5) * 2)
                                     : (28 + (k - 11) * 2));
                        char c = p[off];

                        /* UTF-16, ASCII range: the padding is 0xFFFF and the
                         * terminator a 0, and both end the name */
                        if (c == (char)0xFF)
                            c = 0;
                        if ((u16)((seq - 1) * 13 + k) < 250)
                            lfn[(seq - 1) * 13 + k] = c;
                    }
                    {
                        u16 end = (u16)(lfn_len + 13);

                        if (end < 250)
                            lfn[end] = 0;
                    }
                    lfn_pending = 1;
                    continue;
                }
                if (p[11] == 0x08) {
                    dbg_puts("VFATTEST: root: label ");
                    put_short_name(p);
                    dbg_nl();
                    continue;
                }
                dbg_puts("VFATTEST: root: ");
                if (lfn_pending) {
                    dbg_puts("LFN \"");
                    {
                        u16 k2 = 0;

                        while (k2 < 250 && lfn[k2]) {
                            dbg_putc(lfn[k2]);
                            k2++;
                        }
                    }
                    dbg_puts("\" as ");
                    lfn_ok = 1;
                    lfn_pending = 0;
                }
                put_short_name(p);
                dbg_puts(" type ");
                dbg_hex8(p[11]);
                dbg_puts(" size ");
                dbg_dec(rd32(&p[28]));
                dbg_puts(" clu ");
                dbg_dec((u32)rd16(&p[26]));
                dbg_nl();
                entries++;
                dir_ok = 1;
            }
            if (entries)
                break;                          /* the first non-empty sector */
        }
        if (!entries)
            dir_ok = 0;
    }

    /* the data area: read the first file's first sector through the same
     * synthesised path, and print what came back */
    for (i = 0; i < (int)vfat_entries(); i++) {
        if (!vfat_entry_isdir((u16)i) && vfat_entry_nclust((u16)i)) {
            u32 lba = vfat_data_lba(vfat_entry_start((u16)i));
            int got = vfat_read(lba, 1, sec);

            dbg_puts("VFATTEST: data of ");
            dbg_puts(vfat_entry_name((u16)i));
            dbg_puts(" at lba ");
            dbg_dec(lba);
            dbg_puts(": ");
            if (got == 0) {
                u16 k;

                for (k = 0; k < 40 && k < (u16)vfat_entry_size((u16)i); k++) {
                    char c = (char)sec[k];

                    if (c == '\r' || c == '\n')
                        break;
                    dbg_putc(c);
                }
                data_ok = 1;
            }
            dbg_nl();
            break;
        }
    }

    dbg_puts("VFATRESULT mount=1 build=1 bpb=");
    dbg_dec((u32)bpb_ok);
    dbg_puts(" fat=");
    dbg_dec((u32)fat_ok);
    dbg_puts(" dir=");
    dbg_dec((u32)dir_ok);
    dbg_puts(" data=");
    dbg_dec((u32)data_ok);
    dbg_puts(" lfn=");
    dbg_dec((u32)lfn_ok);
    dbg_nl();
    dbg_puts("VFATTEST: done\n");
    dos_exit(0);
    return 0;
}
