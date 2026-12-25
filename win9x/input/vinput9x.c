/*
 * vinput9x.c - virtio-input as a Windows 95/98/Me VxD.
 *
 * The 9x side of virtio-input, and the third VxD in this pack that needs
 * nothing but VMM (so it is a plain LE VxD, no import library).  What it does:
 *
 *   * find the virtio-input PCI function, read the device's own name out of
 *     its configuration window ("QEMU Virtio Mouse", "QEMU Virtio Keyboard")
 *     and the absolute range of its x/y axes - the same two configuration
 *     requests a Linux guest makes;
 *   * set up both queues (0 = events, 1 = the status queue the device expects),
 *     post an event buffer and keep it posted;
 *   * poll the event queue from a VMM time-out and print every event on COM1,
 *     decoded: "EV_KEY BTN_LEFT 1" for a click, "EV_ABS ABS_X 8192" for a
 *     pointer position, "EV_REL REL_Y -1" for a wheel step.
 *
 * So a machine with `-device virtio-mouse-pci` (or virtio-keyboard-pci, or
 * virtio-tablet-pci) attached and this VxD loaded proves the whole device path
 * in the guest: PCI discovery, the transport, both queues, the configuration
 * window, and the event format - and the test drives it by injecting input
 * events over QEMU's QMP, so nothing has to be typed at a console.
 *
 * What is *not* here: feeding those events into 9x's mouse/keyboard (VMOUSE and
 * the keyboard VxD).  That is the next step and it is a different kind of work
 * - the 9x virtual device APIs - which is why this file is written as a
 * complete, testable device driver first: the events, the polling and the
 * buffers are what that step consumes.  For DOS the same front end feeds an
 * INT 33h mouse driver.
 */
#include "vxd9x.h"
#include "v9x32.h"

#define VINPUT9X_PAGES      16
#define VINPUT9X_MEM_SIZE   (VINPUT9X_PAGES * 4096UL)
#define VINPUT9X_BUF        512         /* an event buffer: up to 64 events */
#define VINPUT9X_POLL_CMS   2           /* VMM time-outs are in centiseconds:
                                           this is 50 polls a second, and
                                           nothing is lost in between because
                                           the device queues the events */
#define VINPUT9X_INIT_ORDER 0x000000E0UL

static u8 started;
static vdev32_t *input;
static u32 buf_phys;
static u32 tick_handle;
static u32 events_seen;
static u32 keys_seen, moves_seen;
static u32 poll_count;

static vinput_event32_t evbuf[64];
static char devname[132];

/* ------------------------------------------------------------------ *
 * the COM1 log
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

static const char *evname(u16 type)
{
    switch (type) {
    case VINPUT_EV_SYN: return "EV_SYN";
    case VINPUT_EV_KEY: return "EV_KEY";
    case VINPUT_EV_REL: return "EV_REL";
    case VINPUT_EV_ABS: return "EV_ABS";
    default:            return "EV_?";
    }
}

static const char *codename(u16 type, u16 code)
{
    if (type == VINPUT_EV_KEY) {
        switch (code) {
        case VINPUT_BTN_LEFT:
        case VINPUT_BTN_RIGHT:
        case VINPUT_BTN_MIDDLE:
            return "BTN";
        default:
            return "KEY";
        }
    }
    if (type == VINPUT_EV_REL || type == VINPUT_EV_ABS)
        return code == 0 ? "X" : (code == 1 ? "Y" : "Z");
    return "code";
}

/* ------------------------------------------------------------------ *
 * the poll: VMM calls this from the time-out (the trampoline is in
 * win9x/serial/vscon9x_tick.asm, which the serial VxD also links)
 * ------------------------------------------------------------------ */
extern u8 Vscon9x_Tick[];

#pragma aux VscOn9x_Poll "_*"

void VscOn9x_Poll(void)
{
    int n, i;

    if (!started || !input)
        return;

    if (poll_count < 4) {
        const u8 *ring = (const u8 *)v32_lin(input->q[0].base);

        poll_count++;
        v9x_log("VINPUT9X: poll ");
        logdec((s32)poll_count);
        v9x_log(" used_idx ");
        loghex((u32)(ring[input->q[0].used_off + 2] |
                     ((u16)ring[input->q[0].used_off + 3] << 8)), 4);
        v9x_log(" last_used ");
        logdec((s32)input->q[0].last_used);
        v9x_log("\r\n");
    }

    n = v32_input_poll(input, buf_phys, VINPUT9X_BUF, evbuf, 64);
    for (i = 0; i < n; i++) {
        events_seen++;
        if (evbuf[i].type == VINPUT_EV_KEY)
            keys_seen++;
        else
            moves_seen++;
        v9x_log("VINPUT9X: ");
        v9x_log(evname(evbuf[i].type));
        v9x_log(" ");
        v9x_log(codename(evbuf[i].type, evbuf[i].code));
        v9x_log(" ");
        logdec((s32)evbuf[i].value);
        v9x_log(" (type ");
        loghex(evbuf[i].type, 4);
        v9x_log(" code ");
        loghex(evbuf[i].code, 4);
        v9x_log(")\r\n");
    }

    tick_handle = vxd_set_time_out((u32)Vscon9x_Tick, VINPUT9X_POLL_CMS, 0);
}

/* ------------------------------------------------------------------ *
 * bring-up
 * ------------------------------------------------------------------ */
/* the modern windows are physical addresses; a VxD maps them with VMM's
 * _MapPhysToLinear before touching them (see v9x32.h) */
static u32 input_map_phys(u32 phys, u32 bytes)
{
    return (u32)vxd_map_phys(phys, bytes, 0);
}

static int vinput_start(void)
{
    vdev32_t *v;
    u8 *mem;
    u32 phys = 0;
    vinput_absinfo32_t abs_x, abs_y;
    u32 pages;
    int have_abs = 0;

    if (started)
        return 0;
    started = 1;

    v9x_log("\r\nVINPUT9X: virtio-input VxD for Windows 9x\r\n");

    v32_map_phys = input_map_phys;
    v32_pte_of = vxd_pte_of;        /* the probe below needs both hooks */
    v32_scan();
    v = v32_find(VTYPE_INPUT, 0);
    if (!v) {
        v9x_log("VINPUT9X: no virtio-input device on the PCI bus (devices seen: ");
        logdec((s32)vx.ndev);
        v9x_log(")\r\n");
        return -1;
    }
    input = v;

    pages = VINPUT9X_PAGES;
    mem = (u8 *)vxd_page_alloc(pages, VXD_ALLOC_FLAGS, VXD_ALLOC_ALIGN,
                               VXD_ALLOC_ANY, &phys);
    v9x_log("VINPUT9X: _PageAllocate(16, contig|fixed|locked|zero) -> ");
    loghex((u32)mem, 8);
    v9x_log(" phys ");
    loghex(phys, 8);
    v9x_log("\r\n");
    if (!mem) {
        /* a modern device's rings are addressed individually; one page is
         * enough when the large allocation fails */
        pages = 1;
        phys = 0;
        mem = (u8 *)vxd_page_alloc(pages, VXD_ALLOC_FLAGS, VXD_ALLOC_ALIGN,
                                   VXD_ALLOC_ANY, &phys);
        v9x_log("VINPUT9X: _PageAllocate(1, contig|fixed|locked|zero) -> ");
        loghex((u32)mem, 8);
        v9x_log(" phys ");
        loghex(phys, 8);
        v9x_log("\r\n");
    }
    if (!mem) {
        v9x_log("VINPUT9X: no contiguous page locked memory\r\n");
        return -1;
    }
    /* Where the block really is in *physical* memory.  _PageAllocate's PhysAddr
     * output comes back 0 on this machine (the log above says so), and the
     * linear address is *not* a usable substitute: a VxD's ring-0 pages live at
     * 0xC0000000 and above, where the identity mapping does not reach.  This
     * driver used to take it anyway, which is why its events never arrived -
     * the device was told to write them into memory that does not exist.
     * VXD_ALLOC_FLAGS makes VMM report the address, and v32_phys_claim()
     * checks it against the page table before it is used
     * (win9x/common/virtio32.c). */
    v9x_mem = mem;
    v9x_mem_phys = phys;
    v9x_mem_size = pages * 4096UL;
    if (v32_phys_claim((u32)mem, v9x_mem_size, &v9x_mem_phys) < 0) {
        v9x_log("VINPUT9X: no physical address for the arena: stopping\r\n");
        return -1;
    }
    vx.arena_next = 0;

    v9x_log("VINPUT9X: at ");
    loghex(v->bus, 2);
    v9x_log(":");
    loghex(v->dev, 2);
    v9x_log(".");
    loghex(v->fn, 2);
    v9x_log(" io ");
    loghex(v->iobase, 4);
    v9x_log(" arena ");
    loghex(phys, 8);
    v9x_log("\r\n");
    if (v->modern) {
        /* virtio-input is a modern-only function: no I/O window, the four
         * capability windows instead */
        v9x_log("VINPUT9X: modern (virtio 1.0): common ");
        loghex(v->m_common, 8);
        v9x_log(" notify ");
        loghex(v->m_notify, 8);
        v9x_log(" isr ");
        loghex(v->m_isr, 8);
        v9x_log(" device ");
        loghex(v->m_device, 8);
        v9x_log(" mult ");
        loghex(v->m_notify_mult, 4);
        v9x_log("\r\n");
    } else {
        v9x_log("VINPUT9X: legacy (0.9.5) I/O window\r\n");
    }

    if (v32_setup(v, 0)) {
        v9x_log("VINPUT9X: transport setup failed\r\n");
        return -1;
    }
    if (v32_input_attach(v) < 0) {
        v9x_log("VINPUT9X: queue setup failed\r\n");
        return -1;
    }
    v32_ready(v);

    /* the configuration window: what is this device, and how wide is it? */
    if (v32_input_name(v, devname, sizeof(devname) - 1) > 0) {
        v9x_log("VINPUT9X: device name \"");
        v9x_log(devname);
        v9x_log("\"\r\n");
    }
    if (v32_input_absinfo(v, VINPUT_ABS_X, &abs_x) == 0 &&
        v32_input_absinfo(v, VINPUT_ABS_Y, &abs_y) == 0) {
        have_abs = 1;
        v9x_log("VINPUT9X: absolute x ");
        logdec((s32)abs_x.min);
        v9x_log("..");
        logdec((s32)abs_x.max);
        v9x_log(" y ");
        logdec((s32)abs_y.min);
        v9x_log("..");
        logdec((s32)abs_y.max);
        v9x_log("\r\n");
    }
    v9x_log(have_abs ? "VINPUT9X: a pointer device (absolute)\r\n"
                     : "VINPUT9X: not a pointer device (no ABS axes)\r\n");

    buf_phys = v32_arena(VINPUT9X_BUF + 16);
    if (!buf_phys) {
        v9x_log("VINPUT9X: no room for the event buffer\r\n");
        return -1;
    }
    if (v32_input_post(v, buf_phys, VINPUT9X_BUF)) {
        v9x_log("VINPUT9X: could not post the event buffer\r\n");
        return -1;
    }

    tick_handle = vxd_set_time_out((u32)Vscon9x_Tick, VINPUT9X_POLL_CMS, 0);
    v9x_log("VINPUT9X: event buffer posted, polling every ");
    logdec(VINPUT9X_POLL_CMS);
    v9x_log(" cs, time-out handle ");
    loghex(tick_handle, 8);
    v9x_log("\r\nVINPUT9X: result ok=1\r\n");
    return 0;
}

/* ------------------------------------------------------------------ *
 * the DDB and the control procedure
 * ------------------------------------------------------------------ */
#pragma aux Vxd_Control_Handler "_*"

#pragma data_seg("_LDATA", "LOCKDATA")
DDB Vinput9x_DDB = {
    0,                              /* DDB_Next (VMM fills in)          */
    DDB_SDK_VERSION,                /* DDB_SDK_Version                  */
    0,                              /* DDB_Req_Device_Number            */
    1, 0,                           /* DDB_Dev_Major/Minor_Version      */
    0,                              /* DDB_Flags                        */
    { 'V','I','N','P','U','T','9','X' },
    VINPUT9X_INIT_ORDER,            /* DDB_Init_Order                   */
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
        v9x_log("VINPUT9X: SYS_DEVICE_INIT\r\n");
        vinput_start();
        break;
    case SYS_DEVICE_EXIT:
        v9x_log("VINPUT9X: SYS_DEVICE_EXIT, events ");
        logdec((s32)events_seen);
        v9x_log(" (keys ");
        logdec((s32)keys_seen);
        v9x_log(", motion ");
        logdec((s32)moves_seen);
        v9x_log(")\r\n");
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

#pragma aux DriverEntry "_*"

u32 DriverEntry(u32 hVM, u32 hReg, u32 refdata, u32 cmd)
{
    (void)hVM;
    (void)hReg;
    (void)refdata;
    (void)cmd;

    v9x_log("VINPUT9X: DriverEntry\r\n");
    vinput_start();
    return 0x00010000UL;
}
