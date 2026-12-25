/*
 * vfat.c - a synthesised FAT16 volume over a host directory.
 *
 * This is the layer that makes a host folder a *drive letter* in DOS.  The
 * design rule of the whole pack is "a block device underneath beats a
 * filesystem driver": rather than teach DOS a new filesystem, this file
 * pretends to be a volume DOS already understands.  DOS's own FAT driver then
 * does the rest - DIR, TYPE, drive letters, even FORMAT - and one piece of
 * code serves FreeDOS, MS-DOS and (once the 9x miniport links) Windows 9x.
 *
 * What is generated, sector by sector:
 *
 *      sector 0                 a boot sector carrying the BPB
 *      the FAT (two copies)     one chain per file and per subdirectory
 *      the root directory       32 sectors, 512 entries
 *      the data area            subdirectory content, and file content
 *
 * and everything except file content is *generated on demand* from an index
 * built once at bring-up (vfat_build): a name, its 8.3 alias, its parent, its
 * size, its first cluster and how many clusters it owns.  Nothing is cached in
 * RAM that can be recomputed, which is what keeps the whole thing inside a DOS
 * driver's 64K segment.
 *
 * Choices that matter, and why:
 *
 *   - **FAT16, and enough clusters to *be* FAT16.**  DOS decides the FAT type
 *     from the cluster count, not from the BPB, and anything under 4085
 *     clusters is read as FAT12 - so the volume advertises at least 4085
 *     clusters (about 8 MB) even when the host directory holds one small file.
 *     The data area is synthesised, so the size costs nothing.
 *   - **4 sectors per cluster** (2 KB): the standard for a volume this size,
 *     and it keeps the cluster arithmetic simple.
 *   - **Stable cluster runs.**  Clusters are assigned in index order, and the
 *     index is built in host readdir order, so a directory that does not
 *     change gives the same layout on every boot - which matters because DOS
 *     caches cluster numbers (the concern in docs/ROADMAP.md).  A read-only
 *     presentation is what makes that honest: nothing is written back, so
 *     nothing can drift.
 *   - **Long names as LFN entries.**  A host name that is not a plain
 *     uppercase 8.3 name gets VFAT long-name entries, so `DIR` shows
 *     `hello.txt` (FreeDOS does LFN) and every DOS that does not simply sees
 *     the alias.  The alias is derived deterministically from the host name,
 *     which is what keeps the clusters stable without a metadata file.
 *
 * The volume is read-only (writes are refused with a "write protected"
 * status): the ROADMAP's read-write step needs the dirty-cluster and metadata
 * machinery, and pretending to accept writes would be worse than refusing.
 */
#include "v9x.h"
#include "virtio.h"
#include "vfs.h"
#include "dosdev.h"

#define VFAT_MAX_ENT     48
#define VFAT_NAME_MAX    40         /* what a name may be worth carrying */
#define SECTOR           512
#define SPC              4          /* sectors per cluster */
#define SECTOR_SIZE_CLU  (SECTOR * SPC)
#define RESERVED_SECS    1
#define NFATS            2
#define ROOT_ENTRIES     512
#define ROOT_SECS        ((ROOT_ENTRIES * 32) / SECTOR)
#define MIN_CLUSTERS     4085       /* below this DOS reads the FAT as FAT12 */
#define MAX_DEPTH        3       /* the FAT index and the per-level cursors
                                 * both have to fit a driver's 64K segment and
                                 * its stack; three levels is what fits */

typedef struct {
    char name[VFAT_NAME_MAX];       /* the host name, as the LFN will carry it */
    char alias[13];                 /* the 8.3 name, 11 characters + NUL */
    u8   parent;                    /* index of the parent, 0xFF = the root */
    u8   is_dir;
    u8   lfn;                       /* long-name entries needed (0 = none) */
    u16  start;                     /* first cluster (2 = the first data one) */
    u16  nclust;
    u32  size;
    u32  mtime;
} vfat_ent;

static vfat_ent ents[VFAT_MAX_ENT];
static u16      nents;
static u32      vol_mtime;          /* the newest timestamp = the volume's */
static u32      total_sectors;
static u32      fat_secs;
static u32      data_start;         /* the first sector of cluster 2 */
static u16      total_clusters;
static u8       sector0[SECTOR];
static u8       secbuf[SECTOR];
static char     volname[12];

/* the open file whose data a sector request is being served from */
static vfs_file cur_file;
static s16      cur_ent = -1;

/* ------------------------------------------------------------------ *
 * small helpers
 * ------------------------------------------------------------------ */
static u16 rd16(const u8 *p)
{
    return (u16)p[0] | ((u16)p[1] << 8);
}

static void wr16(u8 *p, u32 v)
{
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
}

static void wr32(u8 *p, u32 v)
{
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
    p[2] = (u8)(v >> 16);
    p[3] = (u8)(v >> 24);
}

static u16 name_len(const char *s)
{
    u16 n = 0;

    while (s[n])
        n++;
    return n;
}

/* unix seconds -> a DOS date and time word.  Worth doing properly: a wrong
 * date is exactly the kind of thing that makes `DIR` look broken, and the
 * conversion is a few lines. */
static void dos_time(u32 t, u16 *pdate, u16 *ptime)
{
    u32 days = t / 86400UL;
    u32 secs = t % 86400UL;
    u16 year = 1980;
    u16 month = 1;
    static const u16 mdays[12] = { 31, 28, 31, 30, 31, 30,
                                   31, 31, 30, 31, 30, 31 };

    for (;;) {
        u16 ylen = 365;
        u16 leap = 0;

        if (year >= 1980) {
            leap = ((year % 4 == 0 && year % 100 != 0) || year % 400 == 0);
            ylen = (u16)(365 + leap);
        }
        if (days < ylen)
            break;
        days -= ylen;
        year++;
    }
    while (month <= 12) {
        u16 len = mdays[month - 1];

        if (month == 2 && ((year % 4 == 0 && year % 100 != 0) ||
                           year % 400 == 0))
            len++;
        if (days < len)
            break;
        days -= len;
        month++;
    }
    *pdate = (u16)(((year - 1980) << 9) | (month << 5) | (days + 1));
    *ptime = (u16)(((secs / 3600) << 11) | (((secs / 60) % 60) << 5) |
                   ((secs % 60) / 2));
}

/* ------------------------------------------------------------------ *
 * the 8.3 alias: deterministic, uppercase, unique
 * ------------------------------------------------------------------ */
static void make_alias(u16 idx)
{
    char base[9];
    char ext[4];
    u16 nb = 0, ne = 0, i;
    const char *p = ents[idx].name;
    char *dot = 0;
    u16 suffix;

    for (i = 0; ents[idx].name[i]; i++)
        if (ents[idx].name[i] == '.')
            dot = &ents[idx].name[i];

    /* before the last dot: up to 8 characters; after it: up to 3 */
    for (i = 0; p[i] && &p[i] != dot && nb < 8; i++) {
        char c = p[i];

        if (c >= 'a' && c <= 'z')
            c = (char)(c - 32);
        if (c == ' ' || c == '.' || c == '+' || c == ',' || c == ';' ||
            c == '=' || c == '[' || c == ']' || c == '"' || c == '*' ||
            c == '?' || c == '/' || c == '\\' || c == '|' || c == '<' ||
            c == '>' || c == ':')
            c = '_';
        base[nb++] = c;
    }
    if (dot) {
        for (i = 1; dot[i] && ne < 3; i++) {
            char c = dot[i];

            if (c >= 'a' && c <= 'z')
                c = (char)(c - 32);
            if (c == ' ' || c == '.' || c == '+' || c == ',' || c == ';' ||
                c == '=' || c == '[' || c == ']' || c == '"' || c == '*')
                c = '_';
            ext[ne++] = c;
        }
    }
    if (nb == 0) {
        base[nb++] = '_';
    }
    base[nb] = 0;
    ext[ne] = 0;

    /* unique: DOS's own "~1, ~2, ..." scheme, which keeps the same name for
     * the same directory contents (so the clusters stay stable) */
    {
        u16 conflict = 0;
        u16 gen;

        for (gen = 1; gen < 100; gen++) {
            char cand[13];
            u16 k = 0, m = 0;

            /* An 8.3 name is 12 characters ("XXXXXXXX.XXX"); with a
             * generation suffix that is 3 more ("~NN"), so the base has to
             * give way at 5.  It used to break at 6, which made
             * "readme~01.txt" *13* characters: cand[13] (one past the array)
             * and then alias[13] - and alias is followed by the entry's
             * `parent` byte, so a name that needed a suffix was re-parented
             * into the wrong directory.  Two host names whose aliases collide
             * and that end in a 3 character extension are enough to hit it
             * (README.TXT next to readme.txt, which the case-insensitive
             * compare makes a collision). */
            zero_bytes(cand, (u16)sizeof(cand));
            for (k = 0; k < nb && k < 8; k++) {
                if (gen > 1 && k == 5)
                    break;
                cand[m++] = base[k];
            }
            if (gen > 1) {
                cand[m++] = '~';
                cand[m++] = (char)('0' + (gen / 10));
                cand[m++] = (char)('0' + (gen % 10));
            }
            if (ne) {
                cand[m++] = '.';
                for (k = 0; k < ne; k++)
                    cand[m++] = ext[k];
            }
            if (m > 12)                 /* cannot happen: the caps above are
                                         * the fix, this is the belt */
                m = 12;
            cand[m] = 0;
            conflict = 0;
            for (k = 0; k < idx; k++) {
                if (ents[k].alias[0] && ci_eq(ents[k].alias, cand, 13)) {
                    conflict = 1;
                    break;
                }
            }
            if (!conflict) {
                for (k = 0; k <= m; k++)
                    ents[idx].alias[k] = cand[k];
                break;
            }
        }
    }

    /* LFN entries are needed unless the host name *is* the 8.3 name, in the
     * form DOS stores it: BASE.EXT with the base padded to eight characters.
     * A name that merely looks like an 8.3 name (same case, no long part) can
     * skip the long entries entirely, which is what a directory full of
     * README.TXT-style names gets. */
    {
        char shape[13];
        u16 k = 0, j = 0;

        for (j = 0; ents[idx].alias[j] && ents[idx].alias[j] != '.'; j++)
            if (j < 8)
                shape[k++] = ents[idx].alias[j];
        if (ents[idx].alias[j] == '.') {
            shape[k++] = '.';
            for (j++; ents[idx].alias[j]; j++)
                if (j < 11)
                    shape[k++] = ents[idx].alias[j];
        }
        shape[k] = 0;
        /* *case sensitive*: a long-name entry exists precisely so a name like
         * "hello.txt" reaches the caller as it is spelled, so a name that
         * differs only in case still needs one */
        {
            u16 a = 0;
            int same = 1;

            for (a = 0; a < 13; a++) {
                if (ents[idx].name[a] != shape[a]) {
                    same = 0;
                    break;
                }
                if (!ents[idx].name[a])
                    break;
            }
            ents[idx].lfn = same ? 0 : 1;
        }
    }
}

/* how many 32-byte long-name entries a name needs */
static u16 lfn_count(u16 idx)
{
    u16 n;

    if (!ents[idx].lfn)
        return 0;
    n = name_len(ents[idx].name);
    return (u16)((n + 12) / 13);
}

/* ------------------------------------------------------------------ *
 * building the index
 * ------------------------------------------------------------------ */
static u16 next_cluster = 2;

static void assign_clusters(u16 idx)
{
    if (!ents[idx].is_dir) {
        ents[idx].nclust = (u16)((ents[idx].size + SECTOR_SIZE_CLU - 1) /
                                 SECTOR_SIZE_CLU);
        if (ents[idx].size && !ents[idx].nclust)
            ents[idx].nclust = 1;
        if (!ents[idx].size)
            ents[idx].nclust = 0;               /* an empty file: no chain */
    }
    ents[idx].start = ents[idx].nclust ? next_cluster : 0;
    next_cluster = (u16)(next_cluster + ents[idx].nclust);
}

/* how many bytes a directory's content takes: "." and ".." for a
 * subdirectory, then one entry (plus its LFN entries) per child */
static u32 dir_bytes(u16 idx)
{
    u32 bytes = ents[idx].parent == 0xFF ? 0 : (3 * 32);
    u16 i;

    for (i = 0; i < nents; i++) {
        if (ents[i].parent == (u8)idx)
            bytes += (u32)(1 + lfn_count(i)) * 32;
    }
    return bytes;
}

/* walk the share into the index.  Returns 0, or -1 when the tree does not
 * fit (the caller reports that rather than presenting half a volume). */
static int scan_dir(const char *path, u8 parent, u8 depth)
{
    vfs_dir d;
    vfs_entry e;
    int rc;
    u16 first_child = nents;

    if (depth > MAX_DEPTH)
        return -1;
    rc = vfs_dir_open(path, &d);
    if (rc < 0) {
        dbg_puts("vfat: cannot open \\");
        dbg_puts(path);
        dbg_puts("\\ (rc ");
        dbg_dec((u16)(-rc));
        dbg_puts(")\n");
        return -1;
    }

    for (;;) {
        char child[VFAT_NAME_MAX * 2];
        u16 idx;

        rc = vfs_dir_next(&d, &e);
        if (rc != 0)
            break;
        if (nents >= VFAT_MAX_ENT) {
            vfs_dir_close(&d);
            dbg_puts("vfat: more than ");
            dbg_dec(VFAT_MAX_ENT);
            dbg_puts(" entries in the share\n");
            return -1;
        }
        idx = nents++;
        zero_bytes(&ents[idx], (u16)sizeof(vfat_ent));
        {
            u16 i = 0;

            while (e.name[i] && i < VFAT_NAME_MAX - 1) {
                ents[idx].name[i] = e.name[i];
                i++;
            }
            ents[idx].name[i] = 0;
        }
        ents[idx].parent = parent;
        ents[idx].is_dir = e.is_dir;
        ents[idx].size = e.size;
        ents[idx].mtime = e.mtime;
        ents[idx].nclust = 0;
        ents[idx].start = 0;
        make_alias(idx);
        if (e.mtime > vol_mtime)
            vol_mtime = e.mtime;

        if (e.is_dir) {
            /* the path of the child: the share root is "", and a nested
             * directory is "a/b" (9P walks components, so slashes are right) */
            u16 k = 0;

            if (path && *path) {
                while (path[k] && k < (u16)sizeof(child) - 2) {
                    child[k] = path[k];
                    k++;
                }
                if (k && child[k - 1] != '/')
                    child[k++] = '/';
            }
            {
                u16 j = 0;

                while (ents[idx].name[j] && k < (u16)sizeof(child) - 1)
                    child[k++] = ents[idx].name[j++];
            }
            child[k] = 0;
            dbg_puts("vfat: dir \\");
            dbg_puts(child);
            dbg_puts("\\\n");
            if (scan_dir(child, (u8)idx, (u8)(depth + 1)) < 0)
                return -1;
        }
    }
    vfs_dir_close(&d);

    /* the subdirectory clusters, once its children (and so its size) are
     * known.  The root lives in the fixed root area and gets none. */
    if (parent != 0xFF) {
        u32 bytes = dir_bytes((u16)(first_child ? first_child - 1 : 0));
        u16 idx = (u16)(first_child - 1);

        bytes = dir_bytes(idx);
        ents[idx].nclust = (u16)((bytes + SECTOR_SIZE_CLU - 1) / SECTOR_SIZE_CLU);
        if (!ents[idx].nclust)
            ents[idx].nclust = 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ *
 * geometry
 * ------------------------------------------------------------------ */
static void bpb_of(u8 *b, u32 start, u32 nsec, u32 spf, u32 rootents)
{
    zero_bytes(b, BPB_LEN);
    b[0] = (u8)SECTOR;
    b[1] = (u8)(SECTOR >> 8);
    b[2] = SPC;
    b[3] = (u8)RESERVED_SECS;
    b[4] = 0;
    b[5] = NFATS;
    b[6] = (u8)rootents;
    b[7] = (u8)(rootents >> 8);
    b[8] = (u8)(nsec > 0xFFFFUL ? 0 : nsec);
    b[9] = (u8)(nsec > 0xFFFFUL ? 0 : (nsec >> 8));
    b[10] = 0xF8;                               /* media: fixed disk */
    b[11] = (u8)spf;
    b[12] = (u8)(spf >> 8);
    b[13] = 63;                                 /* sectors per track */
    b[14] = 0;
    b[15] = 16;                                 /* heads */
    b[16] = 0;
    wr32(&b[17], start);                        /* hidden sectors */
    wr32(&b[21], nsec);                         /* total sectors (32-bit) */
}

static void build_geometry(void)
{

    /* the FAT has to be big enough for every cluster the volume claims, and
     * the volume has to claim at least MIN_CLUSTERS so that DOS reads it as
     * FAT16 rather than FAT12 */
    total_clusters = (u16)(next_cluster + 16);  /* the clusters we use + slack */
    if (total_clusters < MIN_CLUSTERS)
        total_clusters = MIN_CLUSTERS;
    fat_secs = ((u32)(total_clusters + 2) * 2 + SECTOR - 1) / SECTOR;
    data_start = RESERVED_SECS + NFATS * fat_secs + ROOT_SECS;
    total_sectors = data_start + (u32)total_clusters * SPC;

    bpb_of(&sector0[0x0B], 0, total_sectors, fat_secs, ROOT_ENTRIES);

    /* a boot sector DOS is happy with: a jump, an OEM name, the BPB, and the
     * signature.  DOS does not run it (there is nothing to boot), but it
     * checks the shape before it mounts a volume. */
    sector0[0] = 0xEB;
    sector0[1] = 0x3C;
    sector0[2] = 0x90;
    copy_bytes(&sector0[3], "VIRTIO9X", 8);
    sector0[510] = 0x55;
    sector0[511] = 0xAA;
}

int __cdecl vfat_build(const char *root)
{
    u16 i;

    zero_bytes(ents, (u16)sizeof(ents));
    nents = 0;
    next_cluster = 2;
    vol_mtime = 0;
    copy_bytes(volname, "VIRTIO9X", 8);
    volname[8] = 0;

    if (scan_dir(root ? root : "", 0xFF, 0) < 0)
        return -1;

    /* assign the cluster runs: directories first (their content is generated
     * too, so they have a size), then files - a stable order that does not
     * depend on the order the recursion happened to finish in */
    for (i = 0; i < nents; i++)
        if (ents[i].is_dir)
            assign_clusters(i);
    for (i = 0; i < nents; i++)
        if (!ents[i].is_dir)
            assign_clusters(i);

    build_geometry();

    dbg_puts("vfat: ");
    dbg_dec(nents);
    dbg_puts(" entries, ");
    dbg_dec((u32)next_cluster - 2);
    dbg_puts(" clusters used of ");
    dbg_dec(total_clusters);
    dbg_puts(", volume ");
    dbg_dec(total_sectors);
    dbg_puts(" sectors (");
    dbg_dec(fat_secs);
    dbg_puts(" per FAT)\n");
    return 0;
}

u32 __cdecl vfat_total_sectors(void)
{
    return total_sectors;
}

/* where the two generated areas start, so a tool (and the log) can be
 * explicit about which sector it is looking at */
u32 __cdecl vfat_root_lba(void)
{
    return data_start - ROOT_SECS;
}

u32 __cdecl vfat_data_lba(u16 cluster)
{
    return data_start + (u32)(cluster - 2) * SPC;
}

u32 __cdecl vfat_fat_lba(void)
{
    return RESERVED_SECS;
}

u16 __cdecl vfat_sectors_per_cluster(void)
{
    return SPC;
}

u16 __cdecl vfat_entries(void)
{
    return nents;
}

u32 __cdecl vfat_used_clusters(void)
{
    return (u32)next_cluster - 2;
}

const char *__cdecl vfat_volname(void)
{
    return volname;
}

void __cdecl vfat_bpb(u8 *dst25)
{
    copy_bytes(dst25, &sector0[0x0B], BPB_LEN);
}

/* where a file's or a directory's clusters start, for the tools */
u16 __cdecl vfat_entry_start(u16 idx)
{
    return idx < nents ? ents[idx].start : 0;
}

u16 __cdecl vfat_entry_nclust(u16 idx)
{
    return idx < nents ? ents[idx].nclust : 0;
}

u32 __cdecl vfat_entry_size(u16 idx)
{
    return idx < nents ? ents[idx].size : 0;
}

u8 __cdecl vfat_entry_isdir(u16 idx)
{
    return idx < nents ? ents[idx].is_dir : 0;
}

const char *__cdecl vfat_entry_name(u16 idx)
{
    return idx < nents ? ents[idx].name : "";
}

const char *__cdecl vfat_entry_alias(u16 idx)
{
    return idx < nents ? ents[idx].alias : "";
}

/* ------------------------------------------------------------------ *
 * directory content
 * ------------------------------------------------------------------ */

/* the checksum a long-name entry carries of the 8.3 name it belongs to */
static u8 lfn_checksum(const char *alias)
{
    u8 sum = 0;
    u16 i;
    char name11[11];
    u16 nb = 0, ne = 0;
    const char *p = alias;

    /* the checksum is over the *stored* 11 bytes: the base padded with spaces
     * to eight, then the extension padded to three - not over "BASE.EXT" */
    while (*p && *p != '.' && nb < 8)
        p++;
    {
        const char *q = alias;

        while (*q && *q != '.' && nb < 8)
            name11[nb++] = *q++;
        while (nb < 8)
            name11[nb++] = ' ';
        if (*q == '.')
            q++;
        while (*q && ne < 3)
            name11[8 + ne++] = *q++;
        while (ne < 3)
            name11[8 + ne++] = ' ';
    }
    for (i = 0; i < 11; i++)
        sum = (u8)(((sum & 1) << 7) + (sum >> 1) + (u8)name11[i]);
    return sum;
}

/* one 8.3 entry into `e` (32 bytes): both the short and the long parts are
 * built through here so the two can never disagree */
static void short_entry(u8 *e, u16 idx, u16 start, u32 size)
{
    u16 date, time;
    u16 i;

    zero_bytes(e, 32);
    /* the alias is "BASE.EXT" as one string; split it at the dot ... */
    {
        char base[9], ext[4];
        u16 nb = 0, ne = 0;
        const char *p = ents[idx].alias;

        while (*p && *p != '.' && nb < 8)
            base[nb++] = *p++;
        if (*p == '.') {
            p++;
            while (*p && ne < 3)
                ext[ne++] = *p++;
        }
        for (i = 0; i < 8; i++)
            e[i] = (u8)(i < nb ? base[i] : ' ');
        for (i = 0; i < 3; i++)
            e[8 + i] = (u8)(i < ne ? ext[i] : ' ');
    }
    e[11] = ents[idx].is_dir ? 0x10 : 0x20;
    e[12] = 0;                                  /* NT reserved */
    dos_time(ents[idx].mtime, &date, &time);
    wr16(&e[14], time);                         /* create time */
    wr16(&e[16], date);
    wr16(&e[18], date);                         /* access date */
    wr16(&e[20], 0);                            /* first cluster, high */
    wr16(&e[22], time);                         /* write time */
    wr16(&e[24], date);                         /* write date */
    wr16(&e[26], start);                        /* first cluster, low */
    wr32(&e[28], size);
}

/* the long-name entries for `idx`, which come *before* the short one and in
 * reverse chunk order (the last chunk carries the 0x40 flag) */
static void lfn_entries(u8 *dst, u16 idx)
{
    u16 n = lfn_count(idx);
    u8  sum = lfn_checksum(ents[idx].alias);
    u16 chars = name_len(ents[idx].name);
    u16 i;

    for (i = 0; i < n; i++) {
        u8 *e = dst + (u32)i * 32;
        u16 seq = (u16)(n - i);
        u16 base = (u16)((n - 1 - i) * 13);
        u16 k;

        zero_bytes(e, 32);
        e[0] = (u8)(seq | (i == 0 ? 0x40 : 0x00));
        e[11] = 0x0F;                           /* the LFN attribute */
        e[13] = sum;
        for (k = 0; k < 13; k++) {
            u16 off = (u16)(base + k);
            /* the three name fields of a long-name entry: five UTF-16
             * characters at 1, six at 14, two at 28 (so 13 per entry, which
             * is what the +12 in lfn_count() comes from) */
            u16 pos = (k < 5) ? (1 + k * 2)
                     : (k < 11) ? (14 + (k - 5) * 2)
                     : (28 + (k - 11) * 2);
            u16 ch = 0;

            if (off < chars)
                ch = (u8)ents[idx].name[off];
            else if (off == chars)
                ch = 0;                         /* the NUL terminator */
            if (off > chars)
                ch = 0xFFFF;                    /* padding */
            e[pos] = (u8)ch;
            e[pos + 1] = 0;                      /* UTF-16, ASCII range */
        }
    }
}

/* the volume label entry, so DIR has something to show the drive as */
static void vol_entry(u8 *e)
{
    zero_bytes(e, 32);
    copy_bytes(e, "VIRTIO9X    ", 11);
    e[11] = 0x08;                               /* volume label */
}

/* generate `len` bytes of a directory's content starting at `off` */
static int dir_emit(u16 idx, u32 off, u8 *dst, u16 len)
{
    u32 pos = 0;                                /* where the entry starts */
    u16 i;

    zero_bytes(dst, len);
    if (idx == 0xFFFF) {
        /* the root: the volume label first, then the children in index
         * order.  Only the part that was asked for is generated, which keeps
         * a 16 KB root on the cheap. */
        if (pos + 32 > off && pos < off + len) {
            u8 e[32];

            vol_entry(e);
            copy_bytes(dst + (pos - off), e, 32);
        }
        pos += 32;
        for (i = 0; i < nents; i++) {
            u32 bytes;
            u16 lfn;

            if (ents[i].parent != 0xFF)
                continue;
            lfn = lfn_count(i);
            bytes = (u32)(1 + lfn) * 32;
            if (pos + bytes <= off) {
                pos += bytes;
                continue;
            }
            if (pos >= off + len)
                break;
            /* emit the entries that overlap, copying only what is wanted */
            {
                u8 tmp[32 * 14];
                u16 k;

                if (lfn)
                    lfn_entries(tmp, i);
                short_entry(tmp + (u32)lfn * 32, i, ents[i].start,
                            ents[i].size);
                for (k = 0; k < (u16)(1 + lfn); k++) {
                    u32 epos = pos + (u32)k * 32;

                    if (epos + 32 > off && epos < off + len) {
                        u16 from = (u16)(epos < off ? off - epos : 0);
                        u16 n = (u16)(32 - from);
                        u32 to = epos + from - off;

                        if (to + n > len)
                            n = (u16)(len - to);
                        copy_bytes(dst + to, tmp + k * 32 + from, n);
                    }
                }
            }
            pos += bytes;
        }
        return 0;
    }

    /* a subdirectory: "." then ".." then the children */
    if (ents[idx].parent == 0xFF)
        return -1;
    {
        u8 e[32];

        if (pos + 32 > off && pos < off + len) {
            u16 k;

            /* "." is this directory, with no LFN of its own: build it by
             * hand, because short_entry() writes a real name */
            zero_bytes(e, 32);
            copy_bytes(e, ".          ", 11);
            e[11] = 0x10;
            wr16(&e[26], ents[idx].start);
            for (k = 0; k < 32; k++) {
                u32 epos = pos + k;

                if (epos >= off && epos < off + len)
                    dst[epos - off] = e[k];
            }
        }
        pos += 32;
        if (pos + 32 > off && pos < off + len) {
            u16 parent = ents[idx].parent;
            u16 k;

            zero_bytes(e, 32);
            copy_bytes(e, "..         ", 11);
            e[11] = 0x10;
            wr16(&e[26], parent == 0xFF ? 0 : ents[parent].start);
            for (k = 0; k < 32; k++) {
                u32 epos = pos + k;

                if (epos >= off && epos < off + len)
                    dst[epos - off] = e[k];
            }
        }
        pos += 32;
    }
    for (i = 0; i < nents; i++) {
        u32 bytes;
        u16 lfn;

        if (ents[i].parent != (u8)idx)
            continue;
        lfn = lfn_count(i);
        bytes = (u32)(1 + lfn) * 32;
        if (pos + bytes <= off) {
            pos += bytes;
            continue;
        }
        if (pos >= off + len)
            break;
        {
            u8 tmp[32 * 14];
            u16 k;

            if (lfn)
                lfn_entries(tmp, i);
            short_entry(tmp + (u32)lfn * 32, i, ents[i].start, ents[i].size);
            for (k = 0; k < (u16)(1 + lfn); k++) {
                u32 epos = pos + (u32)k * 32;

                if (epos + 32 > off && epos < off + len) {
                    u16 from = (u16)(epos < off ? off - epos : 0);
                    u16 n = (u16)(32 - from);
                    u32 to = epos + from - off;

                    if (to + n > len)
                        n = (u16)(len - to);
                    copy_bytes(dst + to, tmp + k * 32 + from, n);
                }
            }
        }
        pos += bytes;
    }
    return 0;
}

/* ------------------------------------------------------------------ *
 * the FAT
 * ------------------------------------------------------------------ */
static void fat_sector(u32 fat_sector, u8 *dst)
{
    u16 i;
    u32 first = fat_sector * (SECTOR / 2);      /* the first cluster entry */
    u32 last = (u32)(first + SECTOR / 2 - 1);

    zero_bytes(dst, SECTOR);
    /* the two reserved entries: the media descriptor and the end marker */
    if (fat_sector == 0) {
        wr16(&dst[0], 0xFFF8);
        wr16(&dst[2], 0xFFFF);
    }
    for (i = 0; i < nents; i++) {
        u16 c;

        if (!ents[i].nclust)
            continue;
        for (c = 0; c < ents[i].nclust; c++) {
            u32 clu = (u32)ents[i].start + c;
            u16 value;

            if (clu < first || clu > last)
                continue;
            value = (c + 1 < ents[i].nclust)
                    ? (u16)(clu + 1)
                    : 0xFFFF;                   /* the end of the chain */
            wr16(&dst[(u32)(clu - first) * 2], value);
        }
    }
}

/* ------------------------------------------------------------------ *
 * serving sectors
 * ------------------------------------------------------------------ */
/* The host path of an entry: its own name under its parent's, built by walking
 * `parent` up to the root (the share root is "" and a nested path is "a/b" -
 * the same shape scan_dir() builds).  Opening by the bare basename, which is
 * what this did, walks from the 9P *root*: a file in a subdirectory either
 * failed to open, or - if the root happened to have a file of the same name -
 * silently served that file's bytes as this file's content. */
static char entpath[VFAT_NAME_MAX * (MAX_DEPTH + 1) + MAX_DEPTH + 2];

static const char *ent_path(u16 idx)
{
    u16 chain[MAX_DEPTH + 2];
    u16 n = 0, used = 0, i;

    while (idx < nents && n < (u16)(MAX_DEPTH + 2)) {
        chain[n++] = idx;
        if (ents[idx].parent == 0xFF)
            break;
        idx = ents[idx].parent;
    }
    while (n) {
        const char *nm = ents[chain[--n]].name;
        u16 l = name_len(nm);

        if (used && used < (u16)sizeof(entpath) - 1)
            entpath[used++] = '/';
        for (i = 0; i < l && used < (u16)sizeof(entpath) - 1; i++)
            entpath[used++] = nm[i];
    }
    entpath[used] = 0;
    return entpath;
}

static int file_sector(u16 idx, u32 cluster, u8 *dst)
{
    u32 off = ((cluster - ents[idx].start) * SECTOR_SIZE_CLU);
    u16 n;

    if (cur_ent != (s16)idx) {
        if (cur_ent >= 0)
            vfs_file_close(&cur_file);
        if (vfs_file_open(ent_path(idx), &cur_file) < 0) {
            dbg_puts("vfat: cannot open ");
            dbg_puts(ent_path(idx));
            dbg_puts("\n");
            cur_ent = -1;
            return -1;
        }
        cur_ent = (s16)idx;
    }
    zero_bytes(dst, SECTOR);
    if (off >= ents[idx].size)
        return 0;                               /* past the end: zeros */
    n = (u16)SECTOR;
    if (off + n > ents[idx].size)
        n = (u16)(ents[idx].size - off);
    {
        int got = vfs_file_read(&cur_file, off, dst, n);

        if (got < 0)
            return -1;
    }
    return 0;
}

/* which entry owns this cluster, and what the offset inside its content is */
static int cluster_owner(u32 cluster, u16 *p_idx, u32 *p_off)
{
    u16 i;

    for (i = 0; i < nents; i++) {
        u16 n = ents[i].nclust;

        if (!n || cluster < ents[i].start)
            continue;
        if (cluster < (u32)ents[i].start + n) {
            *p_idx = i;
            *p_off = (cluster - ents[i].start) * SECTOR_SIZE_CLU;
            return 0;
        }
    }
    return -1;
}

/* one sector of the synthesised volume */
static int read_sector(u32 lba, u8 *dst)
{
    if (lba == 0) {
        copy_bytes(dst, sector0, SECTOR);
        return 0;
    }
    if (lba >= RESERVED_SECS && lba < RESERVED_SECS + fat_secs) {
        fat_sector(lba - RESERVED_SECS, dst);
        return 0;
    }
    if (lba >= RESERVED_SECS + fat_secs && lba < RESERVED_SECS + 2 * fat_secs) {
        fat_sector(lba - RESERVED_SECS - fat_secs, dst);
        return 0;
    }
    if (lba >= data_start - ROOT_SECS && lba < data_start) {
        u32 off = (lba - (data_start - ROOT_SECS)) * SECTOR;

        dir_emit(0xFFFF, off, dst, SECTOR);
        return 0;
    }
    if (lba >= data_start) {
        u32 cluster = 2 + (lba - data_start) / SPC;
        u16 idx;
        u32 off;

        if (cluster_owner(cluster, &idx, &off)) {
            zero_bytes(dst, SECTOR);            /* beyond the last file */
            return 0;
        }
        off += (lba - data_start) % SPC * SECTOR;
        if (ents[idx].is_dir) {
            dir_emit(idx, off, dst, SECTOR);
            return 0;
        }
        return file_sector(idx, cluster, dst);
    }
    zero_bytes(dst, SECTOR);
    return 0;
}

int __cdecl vfat_read(u32 lba, u16 count, u8 *dst)
{
    u16 i;

    for (i = 0; i < count; i++) {
        if (read_sector(lba + i, secbuf) < 0)
            return -1;
        copy_bytes(dst + (u32)i * SECTOR, secbuf, SECTOR);
    }
    return 0;
}

/* where a path lives in the index (the tools use it to check a layout) */
int __cdecl vfat_root_of(const char *path)
{
    u16 i;

    for (i = 0; i < nents; i++) {
        if (ci_eq(ents[i].name, path, VFAT_NAME_MAX))
            return (int)i;
    }
    return -1;
}
