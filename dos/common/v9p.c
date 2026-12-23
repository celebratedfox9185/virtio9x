/*
 * v9p.c - virtio-9p front end for DOS: a 9P2000.L client over one virtqueue.
 *
 * virtio-9p gives DOS its first view of a *host directory*: QEMU's
 * `-virtfs local,path=DIR,mount_tag=host0` (or `-fsdev`/`-device
 * virtio-9p-pci`) is a PCI function 1af4:1009 with the 0.9.5 window in BAR0,
 * like every other device this pack drives, so the DOS core needs only one
 * more front end.
 *
 * The protocol is small and stateless per message: a request is a 7-byte
 * header - size[4] type[1] tag[2] - followed by the operation's fields, and
 * the reply comes back with type+1 in a *separate* buffer (one descriptor out,
 * one in, both on queue 0).  The operations here are the ones a read-only
 * "host folder as a drive" needs:
 *
 *      Tversion / Tattach        version (9P2000.L) and the mount tag
 *      Twalk / Tlopen / Tread    get to a file and read it
 *      Treaddir                  list a directory
 *      Tclunk                    drop a fid
 *
 * The mount tag comes from the device's configuration space (a u16 length
 * followed by the bytes) and is the `aname` of Tattach.
 *
 * What this is not (yet): the FAT synthesis layer of docs/ROADMAP.md, which
 * would present the directory as a block device so DOS's own FAT driver gives
 * it a drive letter, or a redirector.  This is the transport and the file
 * operations under it, which is what either of those needs.
 */
#include "v9x.h"
#include "virtio.h"

#define V9P_NAME    "V9P: "

#define V9P_BUF     4200            /* one message, 4096 + header slack */
#define V9P_MSIZE   4096

#define P9_TVERSION 100
#define P9_RVERSION 101
#define P9_TATTACH  104
#define P9_RATTACH  105
#define P9_TWALK    110
#define P9_RWALK    111
#define P9_TLOPEN   12
#define P9_RLOPEN   13
#define P9_TREAD    116
#define P9_RREAD    117
#define P9_TREADDIR 40
#define P9_RREADDIR 41
#define P9_TCLUNK   120
#define P9_RCLUNK   121

#define P9_NOFID    0xFFFFFFFFUL

static vdev_t *p9dev;
static u8      p9_ready;
static u16     p9_msize = V9P_MSIZE;
static u16     p9_tag = 1;
static u16     p9_replen;
static char    p9_mount[40];
static u8      reqbuf[V9P_BUF];
static u8      repbuf[V9P_BUF];

/* ------------------------------------------------------------------ *
 * little-endian field helpers (9P is little-endian on the wire)
 * ------------------------------------------------------------------ */
static u16 put16(u8 *p, u16 v)
{
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
    return 2;
}

static u16 put32(u8 *p, u32 v)
{
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
    p[2] = (u8)(v >> 16);
    p[3] = (u8)(v >> 24);
    return 4;
}

static u16 put64(u8 *p, u32 lo, u32 hi)
{
    put32(p, lo);
    put32(p + 4, hi);
    return 8;
}

static u16 putstr(u8 *p, const char *s)
{
    u16 n = 0;

    while (s[n] && n < 512)
        n++;
    put16(p, n);
    copy_bytes(p + 2, s, n);
    return (u16)(2 + n);
}

static u16 get16(const u8 *p)
{
    return (u16)(p[0] | ((u16)p[1] << 8));
}

static u32 get32(const u8 *p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) |
           ((u32)p[3] << 24);
}

/* ------------------------------------------------------------------ *
 * one round trip: request in reqbuf, reply in repbuf
 * ------------------------------------------------------------------ */
static int p9_rpc(u8 type, u16 blen)
{
    vbuf_t b[2];
    u16 total = (u16)(7 + blen);
    u16 tag = p9_tag++;
    u32 used = 0;

    put32(reqbuf + 0, total);
    reqbuf[4] = type;
    put16(reqbuf + 5, tag);

    b[0].addr = OWN_PHYS(reqbuf);
    b[0].len = total;
    b[0].writable = 0;
    b[1].addr = OWN_PHYS(repbuf);
    b[1].len = V9P_BUF;
    b[1].writable = 1;
    if (vq_submit(p9dev, &p9dev->q[0], b, 2, &used) < 0)
        return -1;
    if (used < 7 || used > V9P_BUF) {
        dbg_puts(V9P_NAME "reply length ");
        dbg_dec(used);
        dbg_nl();
        return -2;
    }
    p9_replen = (u16)used;
    if (repbuf[4] != (u8)(type + 1)) {
        dbg_puts(V9P_NAME "unexpected reply type ");
        dbg_dec(repbuf[4]);
        dbg_puts(" for request ");
        dbg_dec(type);
        dbg_nl();
        return -3;
    }
    if (get16(repbuf + 5) != tag) {
        dbg_puts(V9P_NAME "tag mismatch");
        dbg_nl();
        return -4;
    }
    return 0;
}

/* the error string of an Rlerror (type 7), if that is what came back */
static void p9_show_error(u8 expect_rtype)
{
    if (repbuf[4] == 7) {
        dbg_puts(V9P_NAME "Rlerror errno ");
        dbg_dec(get32(repbuf + 7));
        dbg_nl();
    } else if (repbuf[4] != expect_rtype) {
        dbg_puts(V9P_NAME "reply type ");
        dbg_dec(repbuf[4]);
        dbg_puts(" (wanted ");
        dbg_dec(expect_rtype);
        dbg_puts(")");
        dbg_nl();
    }
}

/* ------------------------------------------------------------------ *
 * bring-up: queue, mount tag, Tversion, Tattach
 * ------------------------------------------------------------------ */
int __cdecl v9p_init(vdev_t *v)
{
    u16 i, len;

    if (!v)
        return -1;
    if (vdev_setup(v, 0) < 0) {
        dbg_puts(V9P_NAME "transport setup failed\n");
        return -1;
    }
    if (vq_setup(v, 0, &v->q[0]) < 0) {
        dbg_puts(V9P_NAME "queue setup failed\n");
        return -1;
    }
    v->num_queues = 1;
    vdev_ready(v);

    /* virtio_9p_config: u16 tag_len, then the tag (a selection of what the
     * host was given as mount_tag) */
    len = (u16)(io_inb((u16)(v->iobase + VQ_CONFIG + 0)) |
                (io_inb((u16)(v->iobase + VQ_CONFIG + 1)) << 8));
    if (len > 38)
        len = 38;
    for (i = 0; i < len; i++)
        p9_mount[i] = (char)io_inb((u16)(v->iobase + VQ_CONFIG + 2 + i));
    p9_mount[len] = 0;

    p9dev = v;
    p9_ready = 1;
    return 0;
}

const char *__cdecl v9p_mount_tag(void)
{
    return p9_mount;
}

/* Tversion(msize, "9P2000.L") */
int __cdecl v9p_version(void)
{
    u16 n = 0;
    u16 m;
    const char *ver = "9P2000.L";

    if (!p9_ready)
        return -1;
    n += put32(reqbuf + 7, p9_msize);
    n += putstr(reqbuf + 7 + n, ver);
    if (p9_rpc(P9_TVERSION, n) < 0)
        return -2;
    if (repbuf[4] != P9_RVERSION) {
        p9_show_error(P9_RVERSION);
        return -3;
    }
    m = get16(repbuf + 7);              /* msize is 32 bits; the low half */
    p9_msize = (u16)(get32(repbuf + 7) < p9_msize ? get32(repbuf + 7)
                                                  : p9_msize);
    dbg_puts(V9P_NAME "Rversion msize ");
    dbg_dec(get32(repbuf + 7));
    dbg_puts(" version ");
    {
        u16 vl = get16(repbuf + 11);

        for (m = 0; m < vl; m++)
            dbg_putc((char)repbuf[13 + m]);
    }
    dbg_nl();
    return 0;
}

/* Tattach(fid, NOFID, "", aname = the mount tag, n_uname = 0) */
int __cdecl v9p_attach(u32 fid, const char *aname)
{
    u16 n = 0;

    n += put32(reqbuf + 7 + n, fid);
    n += put32(reqbuf + 7 + n, P9_NOFID);
    n += putstr(reqbuf + 7 + n, "");           /* uname */
    n += putstr(reqbuf + 7 + n, aname);        /* aname = the mount tag */
    n += put32(reqbuf + 7 + n, 0);             /* n_uname */
    if (p9_rpc(P9_TATTACH, n) < 0)
        return -1;
    if (repbuf[4] != P9_RATTACH) {
        p9_show_error(P9_RATTACH);
        return -2;
    }
    dbg_puts(V9P_NAME "Rattach qid type ");
    dbg_hex8(repbuf[7]);
    dbg_puts(" path ");
    dbg_hex32(get32(repbuf[7 + 5]));
    dbg_nl();
    return 0;
}

/* Twalk(fid, newfid, nwname, wname...) - one component here */
int __cdecl v9p_walk(u32 fid, u32 newfid, const char *name)
{
    u16 n = 0;
    u16 nw = 0;

    n += put32(reqbuf + 7 + n, fid);
    n += put32(reqbuf + 7 + n, newfid);
    if (name && *name) {
        nw = 1;
        n += put16(reqbuf + 7 + n, nw);
        n += putstr(reqbuf + 7 + n, name);
    } else {
        n += put16(reqbuf + 7 + n, 0);         /* clone */
    }
    if (p9_rpc(P9_TWALK, n) < 0)
        return -1;
    if (repbuf[4] != P9_RWALK) {
        p9_show_error(P9_RWALK);
        return -2;
    }
    if (get16(repbuf + 7) != nw) {
        dbg_puts(V9P_NAME "Rwalk returned ");
        dbg_dec(get16(repbuf + 7));
        dbg_puts(" qids (wanted ");
        dbg_dec(nw);
        dbg_puts(")\n");
        return -3;
    }
    return 0;
}

/* Tlopen(fid, flags) - O_RDONLY = 0 here */
int __cdecl v9p_open(u32 fid, u32 flags)
{
    u16 n = 0;

    n += put32(reqbuf + 7 + n, fid);
    n += put32(reqbuf + 7 + n, flags);
    if (p9_rpc(P9_TLOPEN, n) < 0)
        return -1;
    if (repbuf[4] != P9_RLOPEN) {
        p9_show_error(P9_RLOPEN);
        return -2;
    }
    return 0;
}

/* Tread(fid, offset, count): the data follows the count[4] in the reply.
 * Returns the number of bytes read, or -1. */
int __cdecl v9p_read(u32 fid, u32 off, void *dst, u32 count, u16 max)
{
    u16 n = 0;
    u32 got;

    if (count > max)
        count = max;
    n += put32(reqbuf + 7 + n, fid);
    n += put64(reqbuf + 7 + n, off, 0);
    n += put32(reqbuf + 7 + n, count);
    if (p9_rpc(P9_TREAD, n) < 0)
        return -1;
    if (repbuf[4] != P9_RREAD) {
        p9_show_error(P9_RREAD);
        return -2;
    }
    got = get32(repbuf + 7);
    if (got > count)
        got = count;
    copy_bytes(dst, repbuf + 11, (u16)got);
    return (int)got;
}

/* Treaddir(fid, offset, count): the dirents are
 * qid[13] offset[8] type[1] name[s] back to back after the count[4].
 * Returns the number of bytes in `dst` (the raw dirent block), or -1. */
int __cdecl v9p_readdir(u32 fid, u32 off, void *dst, u32 count, u16 max)
{
    u16 n = 0;
    u32 got;

    if (count > max)
        count = max;
    n += put32(reqbuf + 7 + n, fid);
    n += put64(reqbuf + 7 + n, off, 0);
    n += put32(reqbuf + 7 + n, count);
    if (p9_rpc(P9_TREADDIR, n) < 0)
        return -1;
    if (repbuf[4] != P9_RREADDIR) {
        p9_show_error(P9_RREADDIR);
        return -2;
    }
    got = get32(repbuf + 7);
    if (got > count)
        got = count;
    copy_bytes(dst, repbuf + 11, (u16)got);
    return (int)got;
}

int __cdecl v9p_clunk(u32 fid)
{
    u16 n = 0;

    n += put32(reqbuf + 7 + n, fid);
    if (p9_rpc(P9_TCLUNK, n) < 0)
        return -1;
    if (repbuf[4] != P9_RCLUNK) {
        p9_show_error(P9_RCLUNK);
        return -2;
    }
    return 0;
}

/* the reply header helpers the tool needs to walk a dirent block:
 * returns the length of one dirent (13 + 8 + 1 + 2 + name) and points
 * *name at its name bytes (not NUL terminated) */
u16 __cdecl v9p_dirent(const u8 *p, const u8 **name, u16 *name_len)
{
    u16 nl = get16(p + 22);

    *name = p + 24;
    *name_len = nl;
    return (u16)(24 + nl);
}

u32 __cdecl v9p_dirent_offset(const u8 *p)
{
    return get32(p + 13);               /* low half of the 8-byte offset */
}
