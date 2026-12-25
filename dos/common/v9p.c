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

/* V9P_BUF (one message: 4096 + header slack) and V9P_MSIZE are in
 * dos/inc/v9p_api.h, because the 9x driver has to know the buffer size to give
 * the client its memory (see V9P_BUF_FROM_CALLER below) */

#define P9_TVERSION 100
#define P9_RVERSION 101
#define P9_TATTACH  104
#define P9_RATTACH  105
#define P9_TWALK    110
#define P9_RWALK    111
#define P9_TGETATTR 24
#define P9_RGETATTR 25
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
static u8      p9_modern;           /* the device has no legacy window */
static u16     p9_msize = V9P_MSIZE;
static u16     p9_tag = 1;
static u16     p9_replen;
static char    p9_mount[40];
#ifdef V9P_BUF_FROM_CALLER
/* The message buffers are memory the *device* reads and writes, so they have
 * to be somewhere it can be pointed at.  On DOS that is this file's own
 * arrays: a driver's single segment is physical memory and OWN_PHYS() knows
 * how to name its bytes.  On 9x it cannot be - a VxD's static data is not
 * guest physical memory at an address we could work out - so the driver takes
 * the two buffers out of its page-locked, page-contiguous block and hands them
 * in here before v9p_init().  Same client, same protocol, different memory.
 */
static u8     *reqbuf;
static u8     *repbuf;

void __cdecl v9p_set_buffers(void *req, void *rep)
{
    reqbuf = (u8 *)req;
    repbuf = (u8 *)rep;
}
#else
static u8      reqbuf[V9P_BUF];
static u8      repbuf[V9P_BUF];
#endif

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
#ifdef WITH_MODERN
    if (p9_modern) {
        if (vq1_submit(p9dev, &p9dev->q[0], b, 2, &used) < 0)
            return -1;
    } else
#endif
    if (vq_submit(p9dev, &p9dev->q[0], b, 2, &used) < 0) {
        return -1;
    }
    if (used < 7 || used > V9P_BUF) {
        dbg_puts(V9P_NAME "reply length ");
        dbg_dec(used);
        dbg_nl();
        return -2;
    }
    p9_replen = (u16)used;
    if (repbuf[4] == 7) {
        /* Rlerror: the interesting part is the errno, and it is worth
         * logging it rather than just saying "unexpected reply" */
        dbg_puts(V9P_NAME "Rlerror errno ");
        dbg_dec(get32(repbuf + 7));
        dbg_puts(" for request ");
        dbg_dec(type);
        dbg_nl();
        return -5;
    }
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
#ifdef WITH_MODERN
    if (v->modern) {
        /* a modern-only virtio-9p function (0x1049, no legacy I/O BAR): the
         * same protocol, reached through the 1.0 transport */
        if (vdev1_setup(v, 0) < 0) {
            dbg_puts(V9P_NAME "modern transport setup failed\n");
            return -1;
        }
        if (vq1_setup(v, 0, &v->q[0]) < 0) {
            dbg_puts(V9P_NAME "queue setup failed\n");
            return -1;
        }
        p9_modern = 1;
        vdev1_ready(v);
    } else
#endif
    {
        if (vdev_setup(v, 0) < 0) {
            dbg_puts(V9P_NAME "transport setup failed\n");
            return -1;
        }
        if (vq_setup(v, 0, &v->q[0]) < 0) {
            dbg_puts(V9P_NAME "queue setup failed\n");
            return -1;
        }
        vdev_ready(v);
    }
    v->num_queues = 1;

    /* virtio_9p_config: u16 tag_len, then the tag (a selection of what the
     * host was given as mount_tag).  The device-specific configuration block
     * is the same either way; only the way in differs.
     *
     * The two reads are separate statements on purpose.  This used to be one
     * assignment whose right-hand side started with `#ifdef WITH_MODERN` and
     * ended with `#endif`, and in the *legacy* build the 16-bit compiler
     * (OpenWatcom 2.0, -os) dropped the store into `len` altogether: it kept
     * the two io_inb() calls for their side effects and then compared the
     * *uninitialised* local against 38 (W302 "expression is only useful for
     * its side effects" was the only sign - the disassembly of v9p_init is
     * what showed the missing `mov word ptr -2[bp],ax`).  A garbage length
     * then wrote `p9_mount[len] = 0` past the end of a 40 byte buffer, i.e.
     * anywhere in the driver's data segment.  Same code, in statements the
     * compiler cannot take apart. */
    {
        u16 lo, hi;

#ifdef WITH_MODERN
        if (p9_modern) {
            len = vdev1_cfg_read16(v, 0);
        } else
#endif
        {
            lo = io_inb((u16)(v->iobase + VQ_CONFIG + 0));
            hi = io_inb((u16)(v->iobase + VQ_CONFIG + 1));
            len = (u16)(lo | ((u16)hi << 8));
        }
    }
    if (len > 38)
        len = 38;
    for (i = 0; i < len; i++)
#ifdef WITH_MODERN
        p9_mount[i] = (char)(p9_modern
                             ? vdev1_cfg_read8(v, (u32)(2 + i))
                             : io_inb((u16)(v->iobase + VQ_CONFIG + 2 + i)));
#else
        p9_mount[i] = (char)io_inb((u16)(v->iobase + VQ_CONFIG + 2 + i));
#endif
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
    /* get32() takes a *pointer*: `repbuf[12]` (the value) was passed here
     * until 2026-12-25, which dereferenced DS:0x00..0xFF - the compiler's
     * "Parameter 1: Type mismatch" was the only sign, and the number printed
     * was nonsense.  The qid's path is 8 bytes at offset 7+5; this shows the
     * low half of it. */
    dbg_hex32(get32(repbuf + 7 + 5));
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
/* The readdir offset is an *opaque 64-bit cookie*, not a byte count: QEMU's
 * virtfs hands back a value whose high half is very much in use (the values in
 * a 6-entry directory are like 0x0FFCE669E20F097A), and the cookie it gave for
 * an entry has to come back verbatim for the next readdir to continue there.
 * Passing only the low 32 bits - which is what this did first - made the last
 * entry of every directory repeat forever. */
int __cdecl v9p_readdir(u32 fid, u32 off_lo, u32 off_hi, void *dst, u32 count,
                        u16 max)
{
    u16 n = 0;
    u32 got;

    if (count > max)
        count = max;
    n += put32(reqbuf + 7 + n, fid);
    n += put64(reqbuf + 7 + n, off_lo, off_hi);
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

/* did the device report a modern transport?  (the tools' logs and the
 * backend name in vfs.c use this) */
int __cdecl v9p_is_modern(void)
{
    return p9_modern;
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

/* Tgetattr(fid, request_mask): what a read-only "host folder as a drive"
 * needs about each entry - the mode (is it a directory?), the size and the
 * modification time.  The 9P2000.L stat structure is fixed-layout, so the
 * fields are read at their documented offsets rather than through a struct
 * (no packing rule can then move them).  Returns 0 and fills what was asked
 * for, or -1. */
int __cdecl v9p_getattr(u32 fid, u32 *mode, u32 *size, u32 *mtime)
{
    u16 n = 0;
    u32 mask = 0x000007FFUL;            /* P9_STATS_BASIC */

    n += put32(reqbuf + 7 + n, fid);
    n += put64(reqbuf + 7 + n, mask, 0);
    if (p9_rpc(P9_TGETATTR, n) < 0)
        return -1;
    if (repbuf[4] != P9_RGETATTR) {
        p9_show_error(P9_RGETATTR);
        return -2;
    }
    /* the 7 bytes of header (size, type, tag) sit in front of the payload, so
     * every offset below is relative to +7 - getting that wrong is what made
     * every file come out zero bytes long */
    if (mode)
        *mode = get32(repbuf + 7 + 21);     /* st_mode */
    if (size)
        *size = get32(repbuf + 7 + 49);     /* st_size, the low half */
    if (mtime)
        *mtime = get32(repbuf + 7 + 89);    /* st_mtime_sec */
    return 0;
}

/* Twalk a whole path in one message.
 *
 * 9P2000 allows up to 16 name elements in a single Twalk, which is both
 * fewer round trips and the only way that works against QEMU's virtfs: a
 * walk in place (newfid == fid) and a walk from an *open* fid are both
 * refused with EINVAL there, so the way to address "a/b/c" is a fresh fid
 * walked from an unopened root fid in one go.  The components are the slashes
 * of `path`; the empty components and "." are dropped. */
int __cdecl v9p_walkpath(u32 fid, u32 newfid, const char *path)
{
    const char *p = path;
    u16 n = 0, nw = 0;
    u16 comp_start[16];
    u16 comp_len[16];

    while (*p && nw < 16) {
        const char *s = p;

        while (*p && *p != '/')
            p++;
        if (p > s) {
            comp_start[nw] = (u16)(s - path);
            comp_len[nw] = (u16)(p - s);
            if (!(comp_len[nw] == 1 && s[0] == '.'))
                nw++;
        }
        if (*p)
            p++;
    }

    n += put32(reqbuf + 7 + n, fid);
    n += put32(reqbuf + 7 + n, newfid);
    n += put16(reqbuf + 7 + n, nw);
    {
        u16 i;

        for (i = 0; i < nw; i++) {
            u16 j;

            n += put16(reqbuf + 7 + n, comp_len[i]);
            for (j = 0; j < comp_len[i]; j++)
                reqbuf[7 + n + j] = (u8)path[comp_start[i] + j];
            n = (u16)(n + comp_len[i]);
        }
    }
    if (nw == 0) {
        /* a clone: no names, so the fid has to be copied by the device */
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

u32 __cdecl v9p_dirent_offset_hi(const u8 *p)
{
    return get32(p + 17);               /* and the high half, which matters */
}
