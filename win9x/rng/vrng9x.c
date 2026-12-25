/*
 * vrng9x.c - virtio-rng as a Windows 95/98/Me VxD.
 *
 * This is the one 9x driver in the pack that needs no import library at all:
 * everything it uses is a VMM service (device id 1, service numbers fixed by
 * the SDK), so it is a plain LE VxD built with wlink - unlike the storage
 * miniport, whose SCSIPORT services are only reachable through the DDK's
 * import library (see docs/win9x-plan.md).
 *
 * What it does at load time, and why that is enough to test it:
 *
 *   * find the virtio-rng PCI function and print where it is,
 *   * take a physically contiguous, page locked block from VMM
 *     (_PageAllocate with PageContig|PageFixed) for the virtqueue, because
 *     the device needs *physical* addresses and a VxD's own data does not
 *     have them,
 *   * bring the legacy 0.9.5 transport up, post one 32 byte request and print
 *     the bytes it got back on COM1.
 *
 * So a machine that boots with
 *
 *       [386Enh]
 *       device=VRNG9X.VXD
 *
 * in SYSTEM.INI and a virtio-rng device attached answers on COM1 whether the
 * whole ring-0 path works - no ring 3 client needed.  The INT 2Fh multiplex
 * for clients (and the VRNG$ character device on top of it) is the next step;
 * this file is the base it will be built on.
 */
#include "vxd9x.h"
#include "vxdmem.h"
#include "v9x32.h"

/* The arena: the legacy interface cannot shrink a queue, so a 1024-descriptor
 * ring costs more than the old note here said.  For 1024 entries
 * v32_q_setup() computes avail at 16K, used at 20K (page rounded) and the
 * region as 28676 bytes, and the legacy arm asks for region + 4096 so it can
 * page-align the base: 32772 bytes, plus the 512 byte staging offset the arena
 * starts at = 33284.  Eight pages is 32768 - the queue setup could never
 * succeed, which is one reason this VxD has never been seen to come up.  Sixteen
 * pages is 65536 and leaves room for the pool. */
#define VRNG9X_PAGES        16
#define VRNG9X_MEM_SIZE     (VRNG9X_PAGES * 4096UL)
#define VRNG9X_POOL_OFF     64          /* inside the arena, below the rings */
#define VRNG9X_POOL         32

/* a late static init order: PCI, IOS and the page manager are all up by then */
#define VRNG9X_INIT_ORDER   0x000000E0UL

static u8 started;

/* ------------------------------------------------------------------ *
 * the log: COM1, so a headless rig can read what the VxD did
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

static void loghex32(u32 v)
{
    char b[9];
    int i;

    for (i = 0; i < 8; i++) {
        u32 d = (v >> ((7 - i) * 4)) & 0xF;

        b[i] = (char)(d < 10 ? '0' + d : 'A' + (d - 10));
    }
    b[8] = 0;
    v9x_log(b);
}

static void loghex8(u8 v)
{
    char b[3];
    u32 d = (v >> 4) & 0xF;

    b[0] = (char)(d < 10 ? '0' + d : 'A' + (d - 10));
    d = v & 0xF;
    b[1] = (char)(d < 10 ? '0' + d : 'A' + (d - 10));
    b[2] = 0;
    v9x_log(b);
}

static void logdec(u32 v)
{
    char b[12];
    int i = 11;

    b[i] = 0;
    do {
        b[--i] = (char)('0' + (v % 10));
        v /= 10;
    } while (v && i > 0);
    v9x_log(&b[i]);
}

/* ------------------------------------------------------------------ *
 * the device
 * ------------------------------------------------------------------ */
static int vrng9x_start(void)
{
    vdev32_t *v;
    u32 phys = 0;
    u8 *mem;
    u8 *pool;
    u32 i;
    int rc;

    if (started)
        return 0;
    started = 1;

    v9x_log("\r\nVRNG9X: virtio-rng VxD\r\n");

    v32_scan();
    v = v32_find(VTYPE_RNG, 0);
    if (!v) {
        v9x_log("VRNG9X: no virtio-rng device on the PCI bus\r\n");
        return -1;
    }
    v9x_log("VRNG9X: virtio-rng at ");
    loghex32(v->bus);
    v9x_log(":");
    loghex32(v->dev);
    v9x_log(".");
    loghex32(v->fn);
    v9x_log(" io ");
    loghex32(v->iobase);
    v9x_log("\r\n");

    mem = (u8 *)vxd_block_alloc(VRNG9X_PAGES, &phys);
    if (!mem) {
        v9x_log("VRNG9X: no device-reachable block on this machine\r\n");
        return -1;
    }
    v9x_log("VRNG9X: arena lin ");
    loghex32((u32)mem);
    v9x_log(" phys ");
    loghex32(phys);
    v9x_log("\r\n");

    v9x_mem = mem;
    v9x_mem_phys = phys;
    v9x_mem_size = VRNG9X_MEM_SIZE;
    vx.arena_next = 0;

    if (v32_setup(v, 0)) {
        v9x_log("VRNG9X: transport setup failed\r\n");
        return -1;
    }
    if (v32_rng_attach(v) < 0) {
        v9x_log("VRNG9X: queue setup failed\r\n");
        return -1;
    }
    v32_ready(v);
    v9x_log("VRNG9X: queue ready, asking for ");
    logdec(VRNG9X_POOL);
    v9x_log(" bytes\r\n");

    /* the buffer has to live inside the arena: the core turns a pointer into
     * a physical address by its offset from v9x_mem */
    pool = mem + VRNG9X_POOL_OFF;
    rc = v32_rng_read(v, pool, VRNG9X_POOL);
    if (rc) {
        v9x_log("VRNG9X: read failed rc=");
        logdec((u32)(-rc));
        v9x_log("\r\n");
        return -1;
    }

    v9x_log("VRNG9X: data");
    for (i = 0; i < VRNG9X_POOL; i++) {
        v9x_log(" ");
        loghex8(pool[i]);
    }
    v9x_log("\r\nVRNG9X: result ok=1\r\n");
    return 0;
}

/* ------------------------------------------------------------------ *
 * entry points
 *
 * For a *static* VxD the LE entry point is the DDB itself, and VMM is what
 * calls into the driver: it links the DDB into its chain and sends
 * SYS_DEVICE_INIT to DDB_Control_Proc.  So the control proc has to be in the
 * initializer below - setting it from DriverEntry does nothing, because with
 * the entry point pointing at the DDB, DriverEntry is never called (that cost
 * one boot: the VxD loaded, no control proc was installed, and COM1 stayed
 * silent).
 * ------------------------------------------------------------------ */
/* The handler the trampoline in win9x/common/vxdctl.asm calls.  The name
 * template keeps the symbol undecorated ("_Vxd_Control_Handler": the trampoline
 * calls it by that name) while the build's __stdcall convention is still what
 * makes it pop its arguments. */
#pragma aux Vxd_Control_Handler "_*"

#pragma data_seg("_LDATA", "LOCKDATA")
DDB Vrng9x_DDB = {
    0,                              /* DDB_Next (VMM fills in)          */
    DDB_SDK_VERSION,                /* DDB_SDK_Version                  */
    0,                              /* DDB_Req_Device_Number            */
    1, 0,                           /* DDB_Dev_Major/Minor_Version      */
    0,                              /* DDB_Flags                        */
    /* DDB_Name: exactly eight characters, no terminator */
    { 'V','R','N','G','9','X',' ',' ' },
    VRNG9X_INIT_ORDER,              /* DDB_Init_Order                   */
    (u32)Vxd_Control_Entry,         /* DDB_Control_Proc (the VxD procedure
                                       trampoline, not a C function - see
                                       win9x/inc/vxd9x.h) */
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
        v9x_log("VRNG9X: SYS_DEVICE_INIT\r\n");
        vrng9x_start();
        break;
    case SYS_DEVICE_EXIT:
        v9x_log("VRNG9X: SYS_DEVICE_EXIT\r\n");
        break;
    default:
        break;
    }
    return 0;
}

/* VXDLDR calls this when the VxD is loaded; returning 1 in the high word is
 * the documented "loaded successfully" answer.
 *
 * The name template is the same trick the miniport uses: the 9x build compiles
 * with the DDK's __stdcall convention (-ecd), so the symbol would be
 * _DriverEntry@16 - and wlink's start/export directives cannot name a symbol
 * containing '@' at all.  "_*" keeps the calling convention and drops the
 * decoration. */
#pragma aux DriverEntry "_*"

u32 DriverEntry(u32 hVM, u32 hReg, u32 refdata, u32 cmd)
{
    (void)hVM;
    (void)hReg;
    (void)refdata;
    (void)cmd;

    /* VXDLDR only calls this when the LE entry point is a function; for a
     * static VxD the entry point is the DDB and the work happens in
     * SYS_DEVICE_INIT.  Kept as a second way in (and as the symbol the map
     * file shows), with the started flag making it idempotent. */
    v9x_log("VRNG9X: DriverEntry\r\n");
    vrng9x_start();
    return 0x00010000UL;
}
