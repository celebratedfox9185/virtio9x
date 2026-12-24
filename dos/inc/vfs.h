/*
 * vfs.h - the "host directory" interface, and the FAT synthesis on top of it.
 *
 * dos/common/vfs.c implements this over virtio-9p (and, as a second back end,
 * over virtio-fs); dos/common/vfat.c lays a synthesised FAT16 volume over it,
 * so that DOS's own FAT driver can give the host directory a drive letter.
 */
#ifndef VFS_H
#define VFS_H

#include "v9x.h"
#include "virtio.h"

#define VFS_NAME_MAX    64
#define VFS_BATCH       256     /* a cursor lives on the caller's stack: the
                                 * FAT builder recurses, so this is per level */

/* one directory entry, in the caller's terms */
typedef struct {
    char name[VFS_NAME_MAX];
    u8   is_dir;
    u32  size;
    u32  mtime;
} vfs_entry;

/* an open directory cursor (small enough for the caller to own, because the
 * FAT builder walks a tree depth first and every level holds one) */
typedef struct {
    u32  fid;
    u32  off;                       /* where to continue the readdir from */
    u32  off_hi;                    /* ... the offset is a 64-bit cookie */
    u8   eof;
    u8   batch[VFS_BATCH];
    u16  batch_len;
    u16  batch_pos;
    u8   used;
    /* the path of the directory itself, so that an entry inside it can be
     * addressed by its full path: a 9P server only takes a fid's *own*
     * location or a path from an unopened fid, so "deeper/inner.txt" is the
     * only form that works from the root */
    char path[128];
} vfs_dir;

/* an open file */
typedef struct {
    u32  fid;
    u8   used;
    char path[VFS_NAME_MAX * 2];
} vfs_file;

int  __cdecl vfs_mount(void);
const char *__cdecl vfs_backend(void);
vdev_t *__cdecl vfs_device(void);
int  __cdecl vfs_dir_open(const char *path, vfs_dir *d);
int  __cdecl vfs_dir_next(vfs_dir *d, vfs_entry *e);
void __cdecl vfs_dir_close(vfs_dir *d);
int  __cdecl vfs_file_open(const char *path, vfs_file *f);
int  __cdecl vfs_file_read(vfs_file *f, u32 off, void *buf, u16 len);
void __cdecl vfs_file_close(vfs_file *f);

/* ------------------------------------------------------------------ *
 * the FAT synthesis (dos/common/vfat.c)
 *
 * vfat_build() walks the share, works out every file's cluster run, and
 * produces a boot sector / FAT / directory structure that DOS's own FAT
 * driver accepts.  vfat_read() then serves sectors: the geometry sectors are
 * generated, the file sectors are read from the host through vfs_file_read().
 * ------------------------------------------------------------------ */
int  __cdecl vfat_build(const char *root);
u32  __cdecl vfat_total_sectors(void);
u16  __cdecl vfat_sectors_per_cluster(void);
u16  __cdecl vfat_entries(void);
int  __cdecl vfat_read(u32 lba, u16 count, u8 *dst);
void __cdecl vfat_bpb(u8 *dst25);
const char *__cdecl vfat_volname(void);
u32  __cdecl vfat_used_clusters(void);
int  __cdecl vfat_root_of(const char *path);
u32  __cdecl vfat_root_lba(void);
u32  __cdecl vfat_data_lba(u16 cluster);
u32  __cdecl vfat_fat_lba(void);
u16  __cdecl vfat_entry_start(u16 idx);
u16  __cdecl vfat_entry_nclust(u16 idx);
u32  __cdecl vfat_entry_size(u16 idx);
u8   __cdecl vfat_entry_isdir(u16 idx);
const char *__cdecl vfat_entry_name(u16 idx);
const char *__cdecl vfat_entry_alias(u16 idx);

#endif /* VFS_H */
