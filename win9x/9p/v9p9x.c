/*
 * v9p9x.c - virtio-9p as a Windows 95/98/Me VxD: a host directory on 98.
 *
 * The 9x side of the host-directory work, and the reason there is only one
 * copy of it: dos/common/{v9p.c,vfs.c,vfat.c} - the 9P2000.L client, the
 * "what is in this directory / give me bytes from it" layer, and the FAT16
 * volume synthesised from them - are compiled a *second* time for this target,
 * with win9x/inc/v9p32compat.h force-included.  That header renames the DOS
 * core's transport calls onto the 9x ones (vdev_setup/vq_submit -> v32_setup/
 * v32_submit) and defines OWN_PHYS() as a real function over the driver's
 * page-locked block instead of as segment arithmetic.  Everything else - the
 * wire format, the 64-bit readdir cookie, the FAT geometry, the long names,
 * the aliases - is the same code, so a fix in one guest is a fix in both, and
 * the two guests' bring-up logs are the same lines.
 *
 * What this file does, and why in this order:
 *
 *   1. find the virtio-9p function and bring the transport up - the same
 *      0.9.5 I/O window or capability walk (the *shared* client asks for one
 *      through its own names, and the 9x core does both inside v32_setup());
 *   2. take a page-locked, page-contiguous block from VMM's page allocator and
 *      cut the two 9P message buffers out of it.  They are the memory the
 *      *device* reads requests from and writes replies into, so they cannot be
 *      this file's own data: a VxD's static data has no address the device can
 *      be given.  That is the one place where the DOS and the 9x client differ
 *      (V9P_BUF_FROM_CALLER in dos/common/v9p.c), and a Tversion round trip
 *      that comes back is what proves the addresses the device was given were
 *      right;
 *   3. mount the share (Tversion, Tattach), list it, read a file - the
 *      file-level proof;
 *   4. synthesise the FAT16 volume over the same share and read its *sectors*
 *      back: boot record, FAT, root directory with the VFAT long name, and a
 *      file's data - the block-level proof, the same claim
 *      dos/tools/vfattest.c makes on DOS (which walks the sectors
 *      exhaustively; this is the same claim set with the same V9PATRESULT
 *      line, so one test can read either guest's log).
 *
 * What is *not* here yet, and it is the whole difference between "9x can read
 * the host directory" and "98 shows it as a drive letter": registering the
 * synthesised volume with 9x's storage stack so 9x's own FAT driver mounts it.
 * On DOS that is a block driver (dos/9p/v9pfat_drv.c) and the drive letter
 * follows from DOS's own enumeration of INT 13h devices.  On 9x a volume
 * reaches Windows through IOS and a port driver bound to a *device instance*,
 * which is exactly the wall the storage miniport hits on this machine
 * (docs/win9x-plan.md, and STATUS.md's "IOS still does not load the port
 * driver"): this 98 install has enumerated no PCI function at all, so CONFIGMG
 * never starts a device for the miniport to bind to.  The ways past that are
 * written down in docs/dos-9p.md ÃÂÃÂÃÂÃÂÃÂÃÂÃÂÃÂ§8; the sector layer proved here is what each
 * of them needs underneath.
 */
#include "vxd9x.h"
#include "vxdmem.h"
#include "v9p32compat.h"        /* brings v9x32.h, the 9x core, and the API */

/* ------------------------------------------------------------------ *
 * the memory we try for, in pages (4096 bytes each, contiguous, locked)
 *
 * What has to fit: the two 9P message buffers (4200 + 4200), the control
 * queue's ring (a legacy ring cannot be shrunk - 16 bytes per descriptor, then
 * the avail and used rings), the 512-byte staging area the 9x core keeps at
 * the start of the block, and the alignment slack a legacy PFN needs.  So:
 * 32 pages, then down.  The FAT index and the synthesis buffers are *not*
 * here - they are this file's own data, which is fine, because only the
 * device's memory has to be guest physical.
 * ------------------------------------------------------------------ */
static const u32 block_pages[] = { 32, 24, 16, 12 };
#define V9P9X_NBLOCKS   (sizeof(block_pages) / sizeof(block_pages[0]))

#define V9P9X_INIT_ORDER 0x000000E2UL   /* after VGPU9X (0xE1) */

static u8 started;
static u8 sec[512];                     /* one sector of the synthesis */

/* ------------------------------------------------------------------ *
 * the COM1 log (every 9x driver in this pack has one)
 * ------------------------------------------------------------------ */
void v9x_log(const char *s)
{
    while (*s) {
        u32 guard = 1000000UL;

        while (!(x_inb(0x3FD) & 0x20) && --guard)
            ;
        x_outb(0x3F8, (u8)*s++);
    }
}

static void logchar(char c)
{
    char b[2];

    b[0] = c;
    b[1] = 0;
    v9x_log(b);
}

static void logdec(s32 v)
{
    char b[12];
    int i = 11;
    u32 u = (v < 0) ? (u32)(-v) : (u32)v;

    b[i] = 0;
    do {
        b[--i] = (char)('0' + (u % 10));
        u /= 10;
    } while (u && i > 0);
    if (v < 0)
        b[--i] = '-';
    v9x_log(&b[i]);
}

static void loghex(u32 v, int digits)
{
    char b[10];
    int i;

    for (i = 0; i < digits; i++)
        b[i] = "0123456789ABCDEF"[(v >> ((digits - 1 - i) * 4)) & 0xF];
    b[digits] = 0;
    v9x_log(b);
}

/* ------------------------------------------------------------------ *
 * the sector checks: reading the *synthesised* volume back is what says the
 * block layer has nothing left to prove.  Each check below is one the DOS tool
 * makes as well (dos/tools/vfattest.c).
 * ------------------------------------------------------------------ */
static u16 rd16(const u8 *p)
{
    return (u16)p[0] | ((u16)p[1] << 8);
}

static u32 rd32(const u8 *p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

/* the 11-byte 8.3 field as NAME.EXT, without its padding */
static void put_short_name(const u8 *e)
{
    u16 i;
    int dot = 0;

    for (i = 0; i < 8; i++) {
        if (e[i] != ' ') {
            logchar((char)e[i]);
            dot = 1;
        }
    }
    if (e[8] != ' ') {
        if (dot)
            logchar('.');
        for (i = 8; i < 11; i++)
            if (e[i] != ' ')
                logchar((char)e[i]);
    }
}

/* sector 0: the boot record, and the BPB DOS reads before anything else */
static int check_boot(void)
{
    int ok = 0;
    u16 k;

    if (vfat_read(0, 1, sec) < 0) {
        v9x_log("V9P9X: cannot read sector 0\r\n");
        return 0;
    }
    v9x_log("V9P9X: boot bytes/sector ");
    logdec((s32)rd16(&sec[0x0B]));
    v9x_log(" sectors/cluster ");
    logdec((s32)sec[0x0D]);
    v9x_log(" reserved ");
    logdec((s32)rd16(&sec[0x0E]));
    v9x_log(" FATs ");
    logdec((s32)sec[0x10]);
    v9x_log(" root entries ");
    logdec((s32)rd16(&sec[0x11]));
    v9x_log(" total ");
    logdec((s32)(rd16(&sec[0x13]) ? (u32)rd16(&sec[0x13]) : rd32(&sec[0x20])));
    v9x_log(" sectors/FAT ");
    logdec((s32)rd16(&sec[0x16]));
    v9x_log(" media ");
    loghex(sec[0x15], 2);
    v9x_log(" sig ");
    loghex(sec[510], 2);
    loghex(sec[511], 2);
    v9x_log(" oem ");
    for (k = 3; k < 11; k++)
        logchar((char)sec[k]);
    v9x_log("\r\n");

    if (rd16(&sec[0x0B]) == 512 &&
        sec[0x0D] == (u8)vfat_sectors_per_cluster() &&
        (rd16(&sec[0x13]) ? (u32)rd16(&sec[0x13]) : rd32(&sec[0x20]))
            == vfat_total_sectors() &&
        rd16(&sec[0x11]) == 512 &&
        sec[510] == 0x55 && sec[511] == 0xAA)
        ok = 1;
    return ok;
}

/* the FAT: the first entry is the media descriptor, and every cluster the
 * synthesis handed out has to be in a chain - never 0, which is what "free"
 * means to DOS's own FAT driver */
static int check_fat(void)
{
    u32 clu;
    u32 used = vfat_used_clusters();

    if (vfat_read(1, 1, sec) < 0) {
        v9x_log("V9P9X: cannot read the FAT\r\n");
        return 0;
    }
    if (rd16(&sec[0]) != 0xFFF8) {
        v9x_log("V9P9X: the FAT's first entry is not the media descriptor\r\n");
        return 0;
    }
    for (clu = 2; clu < 2 + used && clu < 256; clu++) {
        u16 e = rd16(&sec[clu * 2]);

        if (clu < 8) {                  /* the first few, so the log shows it */
            v9x_log("V9P9X: fat ");
            logdec((s32)clu);
            v9x_log(" -> ");
            if (e == 0xFFFF)
                v9x_log("end");
            else
                logdec((s32)e);
            v9x_log("\r\n");
        }
        if (e < 2 && e != 0xFFFF) {
            v9x_log("V9P9X: cluster ");
            logdec((s32)clu);
            v9x_log(" is not in a chain\r\n");
            return 0;
        }
    }
    return 1;
}

/* the root directory: the VFAT long name next to the short entry DOS's FAT
 * driver would read, with the size and the first cluster on it */
static int check_root(int *plfn)
{
    u32 sector;
    int found = 0;
    char lfn[260];
    u16 lfn_len = 0;
    u8 lfn_pending = 0;

    *plfn = 0;
    for (sector = 0; sector < 32 && !found; sector++) {
        u8 *p;
        int i;

        if (vfat_read(vfat_root_lba() + sector, 1, sec) < 0)
            return 0;
        p = sec;
        for (i = 0; i < 16; i++, p += 32) {
            u16 seq, k;

            if (p[0] == 0)
                return found;                   /* the end of the directory */
            if (p[0] == 0xE5)
                continue;                       /* deleted */
            if (p[11] == 0x0F) {
                /* a VFAT long-name entry.  The chunks arrive in reverse order,
                 * so the one with the 0x40 flag is the last chunk - which is
                 * where a name starts, and where the buffer is cleared so that
                 * one entry's tail cannot bleed into the next one's head */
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
                    char c = (char)p[off];

                    if ((u8)c == 0xFF)
                        c = 0;
                    if ((u16)((seq - 1) * 13 + k) < 250)
                        lfn[(seq - 1) * 13 + k] = c;
                }
                if ((u16)(lfn_len + 13) < 250)
                    lfn[lfn_len + 13] = 0;
                lfn_pending = 1;
                continue;
            }
            if (p[11] == 0x08) {                /* the volume label */
                v9x_log("V9P9X: root: label ");
                put_short_name(p);
                v9x_log("\r\n");
                continue;
            }
            v9x_log("V9P9X: root: ");
            if (lfn_pending) {
                u16 k2 = 0;

                v9x_log("LFN \"");
                while (k2 < 250 && lfn[k2]) {
                    logchar(lfn[k2]);
                    k2++;
                }
                v9x_log("\" as ");
                lfn_pending = 0;
                /* the name the host gave, assembled from the chunks - the one
                 * thing a caller of DIR would recognise.  It is compared with
                 * what the share really holds, so a long-name bug cannot pass
                 * by agreeing with a bug somewhere else */
                if (k2 > 0 && ci_eq(lfn, "hello.txt", 10))
                    *plfn = 1;
            }
            put_short_name(p);
            v9x_log(" type ");
            loghex(p[11], 2);
            v9x_log(" size ");
            logdec((s32)rd32(&p[28]));
            v9x_log(" clu ");
            logdec((s32)rd16(&p[26]));
            v9x_log("\r\n");
            if ((p[11] & 0x10) == 0 && rd32(&p[28]) == 30 &&
                p[0] == 'H' && p[1] == 'E' && p[2] == 'L' && p[3] == 'L' &&
                p[4] == 'O')
                found = 1;
        }
    }
    return found;
}

/* the data area: one file read twice through two different routes - the
 * *sectors* the FAT layer hands out (what a block driver would serve), and the
 * file's bytes by name (what the vfs layer hands out).  They have to be the
 * same bytes, and the content the host directory holds. */
static int check_data(void)
{
    int i;
    int n = (int)vfat_entries();

    for (i = 0; i < n; i++) {
        /* hello.txt, because that is the file the two sides are compared on:
         * the host's copy of it is what the share was built with */
        if (!ci_eq(vfat_entry_name((u16)i), "hello.txt", 10))
            continue;
        if (!vfat_entry_isdir((u16)i) && vfat_entry_nclust((u16)i)) {
            u32 lba = vfat_data_lba(vfat_entry_start((u16)i));
            u16 k;
            vfs_file f;
            char buf[64];
            int got;
            int okl = 0, okf = 0;

            if (vfat_read(lba, 1, sec) < 0)
                return 0;
            if (vfat_entry_size((u16)i) != 30)
                return 0;
            v9x_log("V9P9X: data of ");
            v9x_log(vfat_entry_name((u16)i));
            v9x_log(" at lba ");
            logdec((s32)lba);
            v9x_log(": ");
            for (k = 0; k < 40 && k < (u16)vfat_entry_size((u16)i); k++) {
                char c = (char)sec[k];

                if (c == '\r' || c == '\n')
                    break;
                logchar(c);
            }
            v9x_log("\r\n");
            okl = (k == 28 && sec[0] == 'h' && sec[1] == 'e' && sec[2] == 'l' &&
                   sec[3] == 'l' && sec[4] == 'o');

            if (vfs_file_open("hello.txt", &f) < 0)
                return 0;
            got = vfs_file_read(&f, 0, buf, (u16)sizeof(buf) - 1);
            vfs_file_close(&f);
            if (got < 0)
                return 0;
            buf[(got < (int)sizeof(buf) - 1) ? got : (int)sizeof(buf) - 1] = 0;
            v9x_log("V9P9X: file hello.txt (");
            logdec(got);
            v9x_log(" bytes): ");
            for (k = 0; k < got; k++) {
                char c = buf[k];

                if (c == '\r' || c == '\n')
                    break;
                logchar(c);
            }
            v9x_log("\r\n");
            /* the file is 30 bytes: the 28 characters above and the CRLF the
             * host's copy ends with.  ci_eq() compares up to the length it is
             * given, so the line ending is checked on its own - comparing 30
             * bytes against the 28-character literal would compare the CR
             * against the literal's terminator and fail a correct read (which
             * is exactly what the first run of this did: data=0 with both
             * routes printing the right text). */
            okf = (got == 30 && ci_eq(buf, "hello from the host 9p share", 28) &&
                   buf[28] == '\r' && buf[29] == '\n');
            return (okl && okf) ? 1 : 0;
        }
    }
    return 0;
}

/* the share as the vfs layer sees it: name, size, and whether it is a
 * directory (the same list the DOS tool prints) */
static void list_share(void)
{
    vfs_dir d;
    vfs_entry e;
    int n = 0;

    if (vfs_dir_open("", &d) < 0) {
        v9x_log("V9P9X: cannot open the share's root\r\n");
        return;
    }
    for (;;) {
        int rc = vfs_dir_next(&d, &e);

        if (rc != 0)
            break;
        v9x_log("V9P9X: entry ");
        logdec(n);
        v9x_log(" ");
        v9x_log(e.name);
        v9x_log(e.is_dir ? " dir " : " file ");
        logdec((s32)e.size);
        v9x_log(" bytes\r\n");
        n++;
    }
    vfs_dir_close(&d);
    v9x_log("V9P9X: the share has ");
    logdec(n);
    v9x_log(" entries\r\n");
}

/* ------------------------------------------------------------------ *
 * bring-up
 * ------------------------------------------------------------------ */
static u32 v9p_map_phys(u32 phys, u32 bytes)
{
    return (u32)vxd_map_phys(phys, bytes, 0);
}

static int v9p9x_start(void)
{
    vdev32_t *v;
    u8 *mem = 0;
    u32 phys = 0, pages = 0, req, resp;
    int i;
    int bpb_ok = 0, fat_ok = 0, dir_ok = 0, data_ok = 0, lfn_ok = 0;

    if (started)
        return 0;
    started = 1;

    v9x_log("\r\nV9P9X: virtio-9p VxD for Windows 9x (a host directory on 98)\r\n");

    /* a modern virtio-9p function puts its four windows in a memory BAR, and
     * a VxD reaches those through _MapPhysToLinear - the same hook the input
     * and GPU drivers install */
    v32_map_phys = v9p_map_phys;
    v32_pte_of = vxd_pte_of;        /* the probe below needs both hooks */
    v32_scan();
    v = v32_find(VTYPE_9P, 0);
    if (!v) {
        v9x_log("V9P9X: no virtio-9p device on the PCI bus (devices seen: ");
        logdec((s32)vx.ndev);
        v9x_log(")\r\n");
        return -1;
    }
    v9x_log("V9P9X: virtio-9p at ");
    loghex(v->bus, 2);
    v9x_log(":");
    loghex(v->dev, 2);
    v9x_log(".");
    loghex(v->fn, 2);
    v9x_log(v->modern ? " (modern transport)\r\n" : " (legacy transport)\r\n");

    /* the memory the device reads and writes: contiguous and locked, because
     * the two message buffers have to be at addresses it can be given */
    for (i = 0; i < (int)V9P9X_NBLOCKS; i++) {
        phys = 0;
        mem = (u8 *)vxd_block_alloc(block_pages[i], &phys);
        if (mem) {
            pages = block_pages[i];
            break;
        }
        v9x_log("V9P9X: ");
        logdec((s32)block_pages[i]);
        v9x_log(" pages: not available\r\n");
    }
    if (!mem) {
        v9x_log("V9P9X: no device-reachable block on this machine\r\n");
        return -1;
    }
    v9x_log("V9P9X: memory ");
    logdec((s32)pages);
    v9x_log(" pages, linear ");
    loghex((u32)mem, 8);
    v9x_log("\r\n");

    /* The block and the *physical* address of its first page: the two 9P
     * messages are handed to the device that way, and the linear address is not
     * a physical one (a Tversion that never comes back is what that looks
     * like).  vxd_block_alloc() is the one place that gets this right and
     * checks it - see win9x/common/vxdmem.c. */
    v9x_mem = mem;
    v9x_mem_phys = phys;
    v9x_mem_size = pages * 4096UL;
    vx.arena_next = 0;

    req = v32_arena(V9P_BUF);
    resp = v32_arena(V9P_BUF);
    if (!req || !resp) {
        v9x_log("V9P9X: the block is too small for the two message buffers\r\n");
        return -1;
    }
    v9x_log("V9P9X: block at ");
    loghex(phys, 8);
    v9x_log(", request ");
    loghex(req, 8);
    v9x_log(" response ");
    loghex(resp, 8);
    v9x_log(" (page aligned ");
    logdec((req & 0xFFF) ? 0 : 1);
    v9x_log(")\r\n");

    /* the client's two buffers, as the linear addresses of those blocks: the
     * device gets their *physical* addresses from the descriptor the core
     * builds, which is what OWN_PHYS() computes */
    v9p_set_buffers((void *)v32_lin(req), (void *)v32_lin(resp));

    /* mount: Tversion then Tattach.  The lines that follow are
     * dos/common/v9p.c's own, printed through this driver's logger - which is
     * the point of compiling the same file for this target. */
    if (vfs_mount() < 0) {
        v9x_log("V9P9X: cannot mount the host directory\r\n");
        return -1;
    }
    v9x_log("V9P9X: backend ");
    v9x_log(vfs_backend());
    v9x_log(", tag \"");
    v9x_log(v9p_mount_tag());
    v9x_log("\"\r\n");

    list_share();

    if (vfat_build("") < 0) {
        v9x_log("V9P9X: the FAT synthesis failed\r\n");
        return -1;
    }
    v9x_log("V9P9X: volume ");
    logdec((s32)vfat_total_sectors());
    v9x_log(" sectors, ");
    logdec((s32)vfat_entries());
    v9x_log(" entries, ");
    logdec((s32)vfat_used_clusters());
    v9x_log(" clusters used of 4085, label ");
    v9x_log(vfat_volname());
    v9x_log("\r\n");

    bpb_ok = check_boot();
    fat_ok = check_fat();
    dir_ok = check_root(&lfn_ok);
    data_ok = check_data();

    v9x_log("V9PATRESULT mount=1 build=1 bpb=");
    logdec(bpb_ok);
    v9x_log(" fat=");
    logdec(fat_ok);
    v9x_log(" dir=");
    logdec(dir_ok);
    v9x_log(" data=");
    logdec(data_ok);
    v9x_log(" lfn=");
    logdec(lfn_ok);
    v9x_log("\r\nV9P9X: result ok=");
    logdec((bpb_ok && fat_ok && dir_ok && data_ok && lfn_ok) ? 1 : 0);
    v9x_log("\r\n");
    return (bpb_ok && fat_ok && dir_ok && data_ok && lfn_ok) ? 0 : -1;
}

/* ------------------------------------------------------------------ *
 * the DDB and the control procedure (the same shape as every VxD here)
 * ------------------------------------------------------------------ */
#pragma aux Vxd_Control_Handler "_*"

#pragma data_seg("_LDATA", "LOCKDATA")
DDB V9p9x_DDB = {
    0,                              /* DDB_Next (VMM fills in)          */
    DDB_SDK_VERSION,                /* DDB_SDK_Version                  */
    0,                              /* DDB_Req_Device_Number            */
    1, 0,                           /* DDB_Dev_Major/Minor_Version      */
    0,                              /* DDB_Flags                        */
    { 'V','9','P','9','X',0,0,0 },
    V9P9X_INIT_ORDER,               /* DDB_Init_Order                   */
    (u32)Vxd_Control_Entry,         /* DDB_Control_Proc (VxD procedure) */
    0, 0, 0, 0, 0,                  /* V86/PM API procs, CSIPs, refdata */
    0, 0, 0,                        /* service tables                   */
    0,                              /* DDB_Prev                         */
    0,                              /* DDB_Size                         */
    0, 0, 0                         /* reserved                         */
};
#pragma data_seg()

u32 Vxd_Control_Handler(u32 hVM, u32 msg, u32 refdata, u32 param)
{
    (void)hVM;
    (void)refdata;
    (void)param;

    switch (msg) {
    case SYS_DEVICE_INIT:
        v9x_log("V9P9X: SYS_DEVICE_INIT\r\n");
        v9p9x_start();
        break;
    case SYS_DEVICE_EXIT:
        v9x_log("V9P9X: SYS_DEVICE_EXIT\r\n");
        started = 0;
        break;
    default:
        break;
    }
    return 0;
}

#pragma aux DriverEntry "_*"

u32 DriverEntry(u32 hVM, u32 hReg, u32 refdata, u32 cmd)
{
    (void)hVM;
    (void)hReg;
    (void)refdata;
    (void)cmd;

    v9x_log("V9P9X: DriverEntry\r\n");
    v9p9x_start();
    return 0x00010000UL;
}
