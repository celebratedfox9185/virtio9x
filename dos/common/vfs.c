/*
 * vfs.c - a host directory, addressed like a filesystem.
 *
 * The virtio-9p client (dos/common/v9p.c) speaks the protocol; this file turns
 * it into the three things a caller actually wants - "what is in this
 * directory", "how big is this file", "give me bytes from it" - and hides
 * which protocol is underneath.  It is deliberately a very small interface
 * with a back end table, because there are two ways to a host directory and
 * both have to end up looking the same to the layer above:
 *
 *      vfs_be[0]  virtio-9p   (9P2000.L over the device's one queue)
 *      vfs_be[1]  virtio-fs   (FUSE over the two vhost-user queues - a modern
 *                              only device, so the same 1.0 transport again;
 *                              docs/dos-9p.md has the state of that one)
 *
 * The caller is dos/common/vfat.c, whose job is to lay a synthesised FAT16
 * volume over whatever this returns, so that DOS's own FAT driver gives the
 * host directory a drive letter.
 *
 * Two limits are worth stating, because they shape the interface:
 *
 *   - one directory is iterated at a time per cursor, but cursors nest: the
 *     FAT builder walks a directory tree depth first, and each level needs its
 *     fid and its own readdir position.  A cursor is therefore a small struct
 *     the caller owns (not a global), holding the back end's handle, the
 *     offset to continue from, and one batch of raw dirents as it came back.
 *   - a file is read by offset, which is exactly what a block device needs:
 *     DOS asks for sectors, and a sector maps back to a byte offset inside one
 *     file.  The open file is kept between reads (a virtqueue round trip per
 *     sector would be slow), and reopened when another file is asked for.
 */
#include "v9x.h"
#include "virtio.h"
#include "vfs.h"            /* the entry/cursor types and the vfat layer's API */

/* ---- the back ends --------------------------------------------------- */
typedef struct {
    const char *name;
    int  (*mount)(vdev_t *v);
    int  (*dir_open)(const char *path, vfs_dir *d);
    int  (*dir_next)(vfs_dir *d, vfs_entry *e);
    void (*dir_close)(vfs_dir *d);
    int  (*file_open)(const char *path, vfs_file *f);
    int  (*file_read)(vfs_file *f, u32 off, void *buf, u16 len);
    void (*file_close)(vfs_file *f);
} vfs_be;



/* Fids are the 9P protocol's file handles, and each one has to be *unique*
 * while it is open: the same fid cannot be attached twice, and a client that
 * reuses one gets Rlerror back.  Since a cursor nests (the FAT builder walks
 * directory after directory, with the parent's cursor still open), fids are
 * handed out from a small pool instead of being fixed numbers - which is what
 * the first version did, and it failed the moment it walked into a
 * subdirectory. */
#define VFS_FID_ROOT    1           /* the mount's own fid, kept for good */
#define VFS_FID_FIRST   2
#define VFS_FID_LAST    31

static u32 vfs_fid_used;

static u32 fid_alloc(void)
{
    u32 i;

    for (i = VFS_FID_FIRST; i <= VFS_FID_LAST; i++) {
        u32 bit = 1UL << (i - VFS_FID_FIRST);

        if (!(vfs_fid_used & bit)) {
            vfs_fid_used |= bit;
            return i;
        }
    }
    dbg_puts("vfs: out of fids\n");
    return 0;
}

static void fid_free(u32 fid)
{
    if (fid >= VFS_FID_FIRST && fid <= VFS_FID_LAST)
        vfs_fid_used &= ~(1UL << (fid - VFS_FID_FIRST));
}

/* ------------------------------------------------------------------ *
 * the virtio-9p back end (9P2000.L)
 * ------------------------------------------------------------------ */
static int be9p_mount(vdev_t *v)
{
    if (v9p_init(v) < 0)
        return -1;
    if (v9p_version() < 0)
        return -2;
    if (v9p_attach(VFS_FID_ROOT, v9p_mount_tag()) < 0)
        return -3;
    return 0;
}

static int be9p_dir_open(const char *path, vfs_dir *d)
{
    zero_bytes(d, (u16)sizeof(*d));
    d->fid = fid_alloc();
    if (!d->fid)
        return -4;
    if (v9p_attach(d->fid, v9p_mount_tag()) < 0) {
        fid_free(d->fid);
        return -1;
    }
    if (path && *path) {
        /* the walk has a fid of its own: walking in place, or from an open
         * fid, is refused by QEMU's virtfs (EINVAL), so the root fid is
         * clunked once the walked one exists */
        u32 t = fid_alloc();

        if (!t)
            return -4;
        if (v9p_walkpath(d->fid, t, path) != 0) {
            fid_free(t);
            return -2;
        }
        v9p_clunk(d->fid);
        fid_free(d->fid);
        d->fid = t;
    }
    if (v9p_open(d->fid, 0) < 0)            /* O_RDONLY */
        return -3;
    {
        u16 i = 0;

        while (path && path[i] && i < (u16)sizeof(d->path) - 1) {
            d->path[i] = path[i];
            i++;
        }
        d->path[i] = 0;
    }
    d->used = 1;
    return 0;
}

/* one dirent of the raw block: qid[13] offset[8] type[1] name[s] */
static int be9p_dir_next(vfs_dir *d, vfs_entry *e)
{
    for (;;) {
        if (d->batch_pos >= d->batch_len) {
            int n;

            if (d->eof)
                return 1;                   /* done: no more entries */
            n = v9p_readdir(d->fid, d->off, d->off_hi, d->batch,
                            (u32)sizeof(d->batch), (u16)sizeof(d->batch));
            if (n < 0)
                return -1;
            if (n == 0) {
                d->eof = 1;
                return 1;
            }
            d->batch_len = (u16)n;
            d->batch_pos = 0;
        }
        {
            const u8 *p = d->batch + d->batch_pos;
            const u8 *nm;
            u16 nl, dlen;

            dlen = v9p_dirent(p, &nm, &nl);
            if ((u16)(d->batch_pos + dlen) > d->batch_len)
                return -1;                  /* truncated: stop, do not guess */
            d->batch_pos = (u16)(d->batch_pos + dlen);
            d->off = v9p_dirent_offset(p);
            d->off_hi = v9p_dirent_offset_hi(p);
            if (nl == 0 || nl >= VFS_NAME_MAX)
                continue;
            if (nl == 1 && nm[0] == '.')
                continue;                   /* "." */
            if (nl == 2 && nm[0] == '.' && nm[1] == '.')
                continue;                   /* ".." */
            copy_bytes(e->name, nm, nl);
            e->name[nl] = 0;
            e->is_dir = (p[21] == 4) ? 1 : 0;   /* DT_DIR = 4 */
            e->size = 0;
            e->mtime = 0;
            /* the dirent does not carry a size: ask the file itself.  Doing
             * it here means every caller gets the same answer */
            {
                u32 f = fid_alloc();
                u32 t = f ? fid_alloc() : 0;
                char full[128];
                u16 k = 0, j = 0;

                while (d->path[k] && k < (u16)sizeof(full) - 2) {
                    full[k] = d->path[k];
                    k++;
                }
                if (k && full[k - 1] != '/')
                    full[k++] = '/';
                while (e->name[j] && k < (u16)sizeof(full) - 1)
                    full[k++] = e->name[j++];
                full[k] = 0;

                if (f && t && v9p_attach(f, v9p_mount_tag()) == 0) {
                    if (v9p_walkpath(f, t, full) == 0) {
                        u32 mode = 0;

                        if (v9p_getattr(t, &mode, &e->size, &e->mtime) == 0) {
                            if ((mode & 0xF000UL) == 0x4000UL)
                                e->is_dir = 1;
                        }
                    }
                    v9p_clunk(f);
                } else {
                    dbg_puts("vfs: no fid pair for ");
                    dbg_puts(e->name);
                    dbg_puts("\n");
                }
                if (t) {
                    v9p_clunk(t);
                    fid_free(t);
                }
                if (f)
                    fid_free(f);
            }
            return 0;
        }
    }
}

static void be9p_dir_close(vfs_dir *d)
{
    if (d->used) {
        v9p_clunk(d->fid);
        fid_free(d->fid);
    }
    d->used = 0;
}

static int be9p_file_open(const char *path, vfs_file *f)
{
    u32 fid;

    zero_bytes(f, (u16)sizeof(*f));
    fid = fid_alloc();
    if (!fid)
        return -4;
    if (v9p_attach(fid, v9p_mount_tag()) < 0) {
        fid_free(fid);
        return -1;
    }
    {
        u32 t = fid_alloc();

        if (!t)
            return -4;
        if (v9p_walkpath(fid, t, path) != 0) {
            fid_free(t);
            return -2;
        }
        v9p_clunk(fid);
        fid_free(fid);
        fid = t;
    }
    if (v9p_open(fid, 0) < 0)
        return -3;
    f->fid = fid;
    f->used = 1;
    {
        u16 i = 0;

        while (path[i] && i < (u16)sizeof(f->path) - 1) {
            f->path[i] = path[i];
            i++;
        }
        f->path[i] = 0;
    }
    return 0;
}

static int be9p_file_read(vfs_file *f, u32 off, void *buf, u16 len)
{
    return v9p_read(f->fid, off, buf, (u32)len, len);
}

static void be9p_file_close(vfs_file *f)
{
    if (f->used) {
        v9p_clunk(f->fid);
        fid_free(f->fid);
    }
    f->used = 0;
}

static const vfs_be vfs_bes[] = {
    { "9P2000.L", be9p_mount, be9p_dir_open, be9p_dir_next, be9p_dir_close,
      be9p_file_open, be9p_file_read, be9p_file_close }
};

#define VFS_NBE     ((u16)(sizeof(vfs_bes) / sizeof(vfs_bes[0])))

static const vfs_be *vfs_cur;
static vdev_t       *vfs_dev;

/* ------------------------------------------------------------------ *
 * the front door
 * ------------------------------------------------------------------ */

/* Find a host-directory device and bring it up.  Order: a virtio-9p
 * function first (QEMU's -virtfs needs nothing but QEMU itself), then
 * anything else that can serve a directory. */
int __cdecl vfs_mount(void)
{
    int i;
    u16 b;

    for (b = 0; b < VFS_NBE; b++) {
        vfs_cur = &vfs_bes[b];
        for (i = 0; i < vdev_count(); i++) {
            vdev_t *v = vdev_get(i);

            if (!v)
                continue;
            if (b == 0 && v->type != VTYPE_9P)
                continue;
            if (vfs_cur->mount(v) == 0) {
                vfs_dev = v;
                return 0;
            }
        }
    }
    vfs_cur = 0;
    return -1;
}

const char *__cdecl vfs_backend(void)
{
    return vfs_cur ? vfs_cur->name : "(none)";
}

vdev_t *__cdecl vfs_device(void)
{
    return vfs_dev;
}

int __cdecl vfs_dir_open(const char *path, vfs_dir *d)
{
    if (!vfs_cur)
        return -1;
    return vfs_cur->dir_open(path, d);
}

int __cdecl vfs_dir_next(vfs_dir *d, vfs_entry *e)
{
    if (!vfs_cur)
        return -1;
    return vfs_cur->dir_next(d, e);
}

void __cdecl vfs_dir_close(vfs_dir *d)
{
    if (vfs_cur)
        vfs_cur->dir_close(d);
}

int __cdecl vfs_file_open(const char *path, vfs_file *f)
{
    if (!vfs_cur)
        return -1;
    return vfs_cur->file_open(path, f);
}

int __cdecl vfs_file_read(vfs_file *f, u32 off, void *buf, u16 len)
{
    if (!vfs_cur)
        return -1;
    return vfs_cur->file_read(f, off, buf, len);
}

void __cdecl vfs_file_close(vfs_file *f)
{
    if (vfs_cur)
        vfs_cur->file_close(f);
}
