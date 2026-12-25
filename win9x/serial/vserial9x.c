/*
 * vserial9x.c - virtio-console / virtio-serial as a Windows 95/98/Me VxD.
 *
 * The 9x side of dos/serial/vserial_drv.c (the `VIRTCON$` character device on
 * DOS) and the twin of win9x/rng/vrng9x.c: a plain LE VxD whose only
 * dependency is VMM (device id 1), so it needs no import library at all.
 *
 * What it does at load time, and what that is enough to prove:
 *
 *   * find the virtio-console PCI function and print it on COM1;
 *   * take 128K of physically contiguous, page locked memory from VMM
 *     (_PageAllocate) for the two virtqueues and the buffers - the two 1024
 *     descriptor rings these devices report are ~34K each;
 *   * bring the legacy transport up, attach both queues, post one receive
 *     buffer and write a greeting to the host;
 *   * arm a VMM time-out (Set_Global_Time_Out) that re-arms itself from its own
 *     callback, and poll the receive queue there: a line the host writes is
 *     printed on COM1, and the word PING makes it answer PONG on the wire.
 *
 * That is a complete, headless test of *both* directions with no client
 * program at all: the greeting arrives in whatever the host side of the
 * console is (a file or a socket on the QEMU command line), and PING/PONG
 * exercises host -> guest as well.  tests/win9x_console.sh drives exactly
 * that.
 *
 * Not done yet (and this is the honest boundary of the file): the *client* API
 * - the INT 2Fh multiplex a DOS box would call, and the W32_DEVICEIOCONTROL
 * path a 32-bit program would use - is the next step; the queues, the poll and
 * the buffer handling it needs are all here.  The poll lives in
 * win9x/serial/vscon9x_tick.asm, because a VMM callback is a VxD procedure and
 * not a C function (see win9x/inc/vxd9x.h for the same problem on the control
 * procedure).
 */
#include "vxd9x.h"
#include "v9x32.h"

#define VSCON9X_PAGES       32
#define VSCON9X_MEM_SIZE    (VSCON9X_PAGES * 4096UL)
#define VSCON9X_RX_MAX      512
#define VSCON9X_POLL_CMS    5           /* VMM time-outs are in centiseconds */
#define VSCON9X_INIT_ORDER  0x000000E0UL

static u8 started;
static vdev32_t *cons;
static u32 rxbuf_phys;
static u32 tick_handle;
static u32 polls;
static u32 rx_bytes;

/* the receive buffer the poll reads into: static, because a VMM callback runs
 * on VMM's own stack and half a kilobyte there is not something to count on */
static u8 rx_log[VSCON9X_RX_MAX];

/* ------------------------------------------------------------------ *
 * the COM1 log (the same one the other 9x drivers use)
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

static void loghex(u32 v, int digits)
{
    char b[9];
    int i;

    for (i = 0; i < digits; i++) {
        u32 d = (v >> ((digits - 1 - i) * 4)) & 0xF;

        b[i] = (char)(d < 10 ? '0' + d : 'A' + (d - 10));
    }
    b[digits] = 0;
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

/* print a chunk of text with everything unprintable shown as '.', so a line
 * the host sent cannot garble the COM1 log */
static void logtext(const u8 *p, u32 n)
{
    char b[2];

    b[1] = 0;
    while (n--) {
        u8 c = *p++;

        b[0] = (char)((c >= 32 && c < 127) ? c : '.');
        v9x_log(b);
    }
}

static int contains(const u8 *hay, u32 n, const char *needle)
{
    u32 i, j;

    for (i = 0; i + 4 <= n; i++) {
        for (j = 0; needle[j]; j++) {
            if (i + j >= n || hay[i + j] != (u8)needle[j])
                break;
        }
        if (!needle[j])
            return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ *
 * the poll: VMM calls this from the time-out (win9x/serial/vscon9x_tick.asm)
 * ------------------------------------------------------------------ */
extern u8 Vscon9x_Tick[];

/* called from win9x/serial/vscon9x_tick.asm, which spells the symbol without
 * the stdcall decoration (the name template), because a .asm file has no way
 * to know about @0 */
#pragma aux VscOn9x_Poll "_*"

void VscOn9x_Poll(void)
{
    int n;

    polls++;
    if (!started || !cons)
        return;

    n = v32_console_read(cons, rxbuf_phys, rx_log, VSCON9X_RX_MAX);
    if (n > 0) {
        u32 i = (u32)n;

        rx_bytes += i;
        v9x_log("VSCON9X: host -> guest: ");
        logtext(rx_log, i);
        v9x_log("\r\n");
        /* the round trip the test rig asks for */
        if (contains(rx_log, i, "PING"))
            v32_console_write(cons, "VSCON9X: PONG\r\n", 15);
    }

    /* re-arm: the time-out is one-shot */
    tick_handle = vxd_set_time_out((u32)Vscon9x_Tick, VSCON9X_POLL_CMS, 0);
}

/* ------------------------------------------------------------------ *
 * bring-up
 * ------------------------------------------------------------------ */

/* A modern device's windows are physical addresses and a VxD reaches them
 * through VMM's _MapPhysToLinear; the same hook is what the physical-address
 * probe uses to map an answer back and check it */
static u32 vscon_map_phys(u32 phys, u32 bytes)
{
    return (u32)vxd_map_phys(phys, bytes, 0);
}

static int vscon_start(void)
{
    vdev32_t *v;
    u8 *mem;
    u32 phys = 0;

    if (started)
        return 0;
    started = 1;

    v9x_log("\r\nVSCON9X: virtio-console VxD for Windows 9x\r\n");

    v32_map_phys = vscon_map_phys;
    v32_pte_of = vxd_pte_of;        /* the probe below needs both hooks */
    v32_scan();
    v = v32_find(VTYPE_CONSOLE, 0);
    if (!v) {
        v9x_log("VSCON9X: no virtio-console/serial device on the PCI bus\r\n");
        return -1;
    }
    v9x_log("VSCON9X: virtio-console at ");
    loghex(v->bus, 2);
    v9x_log(":");
    loghex(v->dev, 2);
    v9x_log(".");
    loghex(v->fn, 2);
    v9x_log(" io ");
    loghex(v->iobase, 4);
    v9x_log("\r\n");
    cons = v;

    mem = (u8 *)vxd_page_alloc(VSCON9X_PAGES, VXD_ALLOC_FLAGS,
                               VXD_ALLOC_ALIGN, VXD_ALLOC_ANY, &phys);
    if (!mem) {
        v9x_log("VSCON9X: no contiguous page locked memory\r\n");
        return -1;
    }
    v9x_log("VSCON9X: arena lin ");
    loghex((u32)mem, 8);
    v9x_log(" phys ");
    loghex(phys, 8);
    v9x_log("\r\n");

    /* The receive buffer is handed to the device as a *physical* address, and
     * _PageAllocate's PhysAddr output comes back 0 on this machine - which this
     * driver used to read as "no memory" and stop on.  It was a wrong
     * conclusion twice over: the memory is there, and its physical address is
     * simply not the linear one.  VXD_ALLOC_FLAGS makes VMM report it, and
     * v32_phys_claim() checks it against the page table before it is used
     * (win9x/common/virtio32.c). */
    v9x_mem = mem;
    v9x_mem_phys = phys;
    v9x_mem_size = VSCON9X_MEM_SIZE;
    if (v32_phys_claim((u32)mem, v9x_mem_size, &v9x_mem_phys) < 0) {
        v9x_log("VSCON9X: no physical address for the receive buffer: stopping\r\n");
        return -1;
    }
    vx.arena_next = 0;

    if (v32_setup(v, 0)) {
        v9x_log("VSCON9X: transport setup failed\r\n");
        return -1;
    }
    if (v32_console_attach(v) < 0) {
        v9x_log("VSCON9X: queue setup failed\r\n");
        return -1;
    }
    v32_ready(v);

    /* the receive buffer has to be inside the same block: the device needs its
     * physical address, and v32_arena() hands out a slot in the page locked
     * block the transport was given */
    rxbuf_phys = v32_arena(VSCON9X_RX_MAX + 16);
    if (!rxbuf_phys) {
        v9x_log("VSCON9X: no room for the receive buffer\r\n");
        return -1;
    }
    if (v32_console_post(v, rxbuf_phys, VSCON9X_RX_MAX)) {
        v9x_log("VSCON9X: could not post the receive buffer\r\n");
        return -1;
    }
    v9x_log("VSCON9X: queues ready, rx buffer at ");
    loghex(rxbuf_phys, 8);
    v9x_log("\r\n");

    /* guest -> host: whoever is on the other end of the console sees this */
    if (v32_console_write(v, "VSCON9X: driver ready\r\n", 23))
        v9x_log("VSCON9X: the greeting did not go out\r\n");
    else
        v9x_log("VSCON9X: greeting sent\r\n");

    /* the poll: a VMM time-out that re-arms itself (the 9x way; NDIS 4.0 has
     * its own timer, which is what the network miniport uses) */
    tick_handle = vxd_set_time_out((u32)Vscon9x_Tick, VSCON9X_POLL_CMS, 0);
    v9x_log("VSCON9X: poll every ");
    logdec(VSCON9X_POLL_CMS);
    v9x_log(" cs, handle ");
    loghex(tick_handle, 8);
    v9x_log("\r\nVSCON9X: result ok=1\r\n");
    return 0;
}

/* ------------------------------------------------------------------ *
 * the DDB and the control procedure
 * ------------------------------------------------------------------ */
/* VMM calls DDB_Control_Proc as a VxD procedure, so the field points at the
 * trampoline in win9x/common/vxdctl.asm; the C handler below is what the
 * trampoline passes the registers to. */
#pragma aux Vxd_Control_Handler "_*"

/* The DDB in the locked data segment, which is where the DDK's
 * Declare_Virtual_Device puts it.  wlink turns that segment into the second
 * LE object with flags 0x2043 ("preload writable data"), a type 9x's loader
 * does not know - tools/vxdpost.py adds the "shared data" bit the in-box VxDs
 * carry, and that pass is part of the build.  See docs/win9x-vxd-load.md for
 * what was measured on the machine. */
#pragma data_seg("_LDATA", "LOCKDATA")
DDB Vscon9x_DDB = {
    0,                              /* DDB_Next (VMM fills in)          */
    DDB_SDK_VERSION,                /* DDB_SDK_Version                  */
    0,                              /* DDB_Req_Device_Number            */
    1, 0,                           /* DDB_Dev_Major/Minor_Version      */
    0,                              /* DDB_Flags                        */
    { 'V','S','C','O','N','9','X',' ' },
    VSCON9X_INIT_ORDER,             /* DDB_Init_Order                   */
    (u32)Vxd_Control_Entry,         /* DDB_Control_Proc                 */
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
        v9x_log("VSCON9X: SYS_DEVICE_INIT\r\n");
        vscon_start();
        break;
    case SYS_DEVICE_EXIT:
        v9x_log("VSCON9X: SYS_DEVICE_EXIT, polls ");
        logdec(polls);
        v9x_log(" rx bytes ");
        logdec(rx_bytes);
        v9x_log("\r\n");
        if (tick_handle) {
            vxd_cancel_time_out(tick_handle);
            tick_handle = 0;
        }
        started = 0;
        break;
    default:
        break;
    }
    return 0;
}

/* Only reached when a loader calls it instead of using the DDB as the entry
 * point (VXDLDR calls DriverEntry for a *dynamic* VxD); the flag in
 * vscon_start() keeps the two paths from doing the work twice. */
#pragma aux DriverEntry "_*"

u32 DriverEntry(u32 hVM, u32 hReg, u32 refdata, u32 cmd)
{
    (void)hVM;
    (void)hReg;
    (void)refdata;
    (void)cmd;

    v9x_log("VSCON9X: DriverEntry\r\n");
    vscon_start();
    return 0x00010000UL;            /* the documented "loaded" answer */
}
