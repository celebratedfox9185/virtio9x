/*
 * v9ptest.c - prove virtio-9p from DOS: attach the host share, list it, read a
 * file.
 *
 *   V9PTEST [filename]          (default: hello.txt)
 *
 * The host side is QEMU's `-virtfs local,path=DIR,mount_tag=host0` (the
 * harness's `--role 9p=DIR`).  What the tool does, and what it prints:
 *
 *   V9P: device at 0:4.0 io C040
 *   V9P: mount tag "host0"
 *   V9P: Rversion msize 4096 version 9P2000.L
 *   V9P: Rattach qid type 80 path ...
 *   V9P: hello.txt (type 8, off ...)      8 = DT_REG, 4 = DT_DIR
 *   V9P: two.txt (type 8, off ...)
 *   V9PDATA hello from the host 9p share
 *   V9PRESULT attach=1 list=2 read=1
 *
 * which is the whole chain - PCI, the legacy transport, the virtqueue, the
 * 9P2000.L client, the host directory - and the first thing in this tree that
 * shows a host folder inside a DOS guest.
 */
#include "v9x.h"
#include "dosdev.h"
#include "virtio.h"

u16 my_ds;

static void put_str(const char *s)
{
    dbg_puts(s);
}

static u8  dirbuf[2048];
static char databuf[1200];
static char namebuf[64];

int main(void)
{
    vdev_t *v;
    const char *tag;
    int i, got, nfiles = 0, read_ok = 0;
    u32 off;
    const char *fname = "hello.txt";

    my_ds = seg_ds();
    dbg_setup(0x3F8);

    put_str("\nV9PTEST: virtio-9p (9P2000.L) from DOS\n");

    /* the command tail: an optional file name (PSP:0x81) */
    {
        u16 psp = dos_getpsp();
        u16 k = 0;
        u8 c;

        /* PSP:0x81 is the command tail: leading blanks, then the argument */
        for (;;) {
            c = rm_getb(RMK(psp, 0x81), k);
            if (c == ' ' || c == '\t')
                k++;
            else
                break;
        }
        {
            u16 n = 0;

            while (k < 250 && n < (u16)sizeof(namebuf) - 1) {
                c = rm_getb(RMK(psp, 0x81), k++);
                if (!c || c == '\r' || c == '\n' || c == ' ')
                    break;
                namebuf[n++] = (char)c;
            }
            namebuf[n] = 0;
            if (n)
                fname = namebuf;
        }
    }

    vdev_scan();
    v = vdev_find_type(VTYPE_9P, 0);
    if (!v) {
        put_str("V9PTEST: no virtio-9p device on the PCI bus\n");
        put_str("V9PRESULT attach=0 list=0 read=0\n");
        dos_exit(1);
        return 1;
    }
    put_str("V9P: device at ");
    dbg_dec(v->bus);
    dbg_putc(':');
    dbg_dec(v->dev);
    dbg_putc('.');
    dbg_dec(v->fn);
    put_str(" io ");
    dbg_hex16(v->iobase);
    dbg_nl();

    if (v9p_init(v) < 0) {
        put_str("V9PTEST: v9p_init failed\n");
        put_str("V9PRESULT attach=0 list=0 read=0\n");
        dos_exit(1);
        return 1;
    }
    tag = v9p_mount_tag();
    put_str("V9P: mount tag \"");
    put_str(tag);
    put_str("\"\n");

    if (v9p_version() < 0) {
        put_str("V9PTEST: Tversion failed\n");
        put_str("V9PRESULT attach=0 list=0 read=0\n");
        dos_exit(1);
        return 1;
    }

    /* fid 1 = the share root */
    if (v9p_attach(1, tag) < 0) {
        put_str("V9PTEST: Tattach failed\n");
        put_str("V9PRESULT attach=0 list=0 read=0\n");
        dos_exit(1);
        return 1;
    }
    put_str("V9P: attach=1\n");

    /* list the root: open it, then Treaddir from offset 0 */
    if (v9p_open(1, 0) < 0) {
        put_str("V9PTEST: Tlopen of the root failed\n");
    } else {
        off = 0;
        for (i = 0; i < 8; i++) {
            const u8 *p, *nm;
            u16 nl, dlen;
            int cnt;

            cnt = v9p_readdir(1, off, 0, dirbuf, (u32)sizeof(dirbuf),
                              (u16)sizeof(dirbuf));
            if (cnt <= 0)
                break;
            p = dirbuf;
            while ((int)(p - dirbuf) < cnt) {
                dlen = v9p_dirent(p, &nm, &nl);
                if ((int)(p - dirbuf) + (int)dlen > cnt)
                    break;
                put_str("V9P: ");
                {
                    u16 k;

                    for (k = 0; k < nl && k < 60; k++)
                        dbg_putc((char)nm[k]);
                }
                put_str(" (type ");
                dbg_dec(p[21]);
                put_str(", off ");
                dbg_hex32(v9p_dirent_offset(p));
                put_str(")\n");
                nfiles++;
                off = v9p_dirent_offset(p) + 0; /* the dirent's offset */
                {
                    /* the 8-byte offset is at +13; use the low dword + 1 is
                     * wrong - 9P readdir wants the *next* offset, which the
                     * host put in the entry's own offset field */
                    u32 lo = (u32)p[13] | ((u32)p[14] << 8) |
                             ((u32)p[15] << 16) | ((u32)p[16] << 24);

                    off = lo;
                }
                p += dlen;
            }
            if (cnt < (int)sizeof(dirbuf))
                break;
        }
    }
    v9p_clunk(1);

    /* read the file: walk from the root (fid 3), open it, Tread in a loop */
    if (v9p_attach(3, tag) == 0 && v9p_walk(3, 4, fname) == 0) {
        if (v9p_open(4, 0) == 0) {
            u32 pos = 0;
            int total = 0;

            for (i = 0; i < 4; i++) {
                int n = v9p_read(4, pos, databuf + total,
                                 (u32)(sizeof(databuf) - 1 - total),
                                 (u16)(sizeof(databuf) - 1 - total));

                if (n <= 0)
                    break;
                total += n;
                pos += (u32)n;
                if (n < 512)
                    break;
            }
            databuf[total] = 0;
            if (total > 0) {
                put_str("V9PDATA ");
                for (i = 0; i < total; i++) {
                    char c = databuf[i];

                    if (c == '\r' || c == '\n')
                        break;
                    dbg_putc(c);
                }
                dbg_nl();
                read_ok = 1;
            }
            v9p_clunk(4);
        }
        v9p_clunk(3);
    }

    put_str("V9PRESULT attach=1 list=");
    dbg_dec((u32)nfiles);
    put_str(" read=");
    dbg_dec((u32)read_ok);
    dbg_nl();
    put_str("V9PTEST: done\n");
    dos_exit(0);
    return 0;
}
