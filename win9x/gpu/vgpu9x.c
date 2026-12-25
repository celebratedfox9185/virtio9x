/*
 * vgpu9x.c - virtio-gpu as a Windows 95/98/Me VxD.
 *
 * The 9x side of the display device, and the 9x twin of dos/gpu/vgpu_tsr.c.
 * It is written as a *complete, testable device driver first* - on purpose, and
 * for the same reason vinput9x.vxd was: what a 9x display driver needs on top
 * of the device (GDI's DIB engine, BeginAccess/EndAccess, the mode list, the
 * DDI entry points) is a different kind of work, and none of it can be
 * debugged until the pixels really reach the host.  So this file does the part
 * that can be proved today:
 *
 *   * find the virtio-gpu function and bring the modern (virtio 1.0) transport
 *     up - the same capability walk and per-queue addresses vinput9x uses;
 *   * probe the 2D pixel format the *device* accepts rather than assuming one
 *     (the 2D path implements the 32-bit layouts);
 *   * create a 2D resource out of a page-locked block of the driver's own
 *     memory, attach that as the resource's backing, and put it on scanout 0;
 *   * draw eight colour bars into it, transfer and flush them, and *say what it
 *     drew* ("GPUBAR 1 20,60 255 0 0") - the same lines the DOS tool prints, so
 *     the same checker (tests/gpu_pixels.py) compares the host's screenshot
 *     with the guest's own claim on both guests;
 *   * re-issue the scanout and present again from a VMM time-out, because a 9x
 *     guest keeps drawing into the VGA window and can take the display back -
 *     which is also the first half of what the real driver will do at
 *     EndAccess.
 *
 * What is deliberately *not* here: GDI.  The next step is the DIB engine
 * (docs/virtio-gpu.md ÃÂÃÂÃÂÃÂÃÂÃÂÃÂÃÂ§5): 9x draws into a system-memory DIB and asks the
 * driver for BeginAccess/EndAccess, which is the same shape as the DOS banked
 * window plus shadow - and the copy from that DIB into the resource below is
 * exactly the transfer this file already does.
 *
 * One thing about the memory: the resource's backing must be contiguous and
 * page aligned, and _PageAllocate(PageContig|PageFixed|PageLocked) is what
 * gives that on 9x.  A large request can fail, so the sizes are tried in order
 * and the one that came back is in the log - and the display mode follows from
 * it, because a framebuffer with no memory behind it is not a mode.
 */
#include "vxd9x.h"
#include "vxdmem.h"
#include "v9x32.h"
#include "vgpu32.h"

/* ------------------------------------------------------------------ *
 * the sizes we try, in pages (4096 bytes each, contiguous and locked)
 *
 *   640x480x32 = 1 228 800 bytes     = 300 pages + rings and buffers
 *   512x384x32 =   786 432 bytes     = 192 pages + ...
 *   320x240x32 =   307 200 bytes     =  75 pages + ...
 *
 * The pack's DOS driver gets its framebuffer from the firmware's memory map
 * (4 MB above 1 MB, no allocator involved); on 9x the page allocator decides,
 * and the honest thing is to ask for what the mode needs and fall back.  The
 * page count includes what the two control-queue rings, the request area, the
 * response area and the EDID buffer take.
 * ------------------------------------------------------------------ */
typedef struct {
    u16 w, h;
    u32 pages;
} vgpu9x_mode;

static const vgpu9x_mode modes[] = {
    { 640, 480, 340 },
    { 512, 384, 224 },
    { 320, 240, 112 },
    { 256, 192,  80 }
};
#define VGPU9X_NMODES   (sizeof(modes) / sizeof(modes[0]))

#define VGPU9X_REQ_LEN   1024           /* the biggest request the core builds */
#define VGPU9X_RESP_LEN  4096           /* display info, capset info, EDID */
#define VGPU9X_TIMEOUT   200            /* VMM time-outs are centiseconds: the
                                         * re-present runs every 2 s */
#define VGPU9X_PRESENTS  150            /* ... and stops after this many.  That
                                         * is five minutes, and the number is
                                         * about the *test*: the driver takes the
                                         * scanout at SYS_DEVICE_INIT, i.e. before
                                         * 9x's own VGA driver has set a mode, so
                                         * it has to keep taking it back until the
                                         * desktop - and the screendump - are there
                                         * (each present is one SET_SCANOUT and one
                                         * small TRANSFER_TO_HOST_2D, on the
                                         * driver's own stack, from a VMM time-out) */
#define VGPU9X_REPORT    10             /* say so every tenth present, so the
                                         * log shows the loop is really running */
#define VGPU9X_INIT_ORDER 0x000000E1UL  /* after VINPUT9X (0xE0) */

static u8 started;
static u8 present_left;
static vdev32_t *gpu;
static u32 fb_phys, fb_len;
static u32 res_id;
static u32 fmt;
static vgpu_fmt_info fi;
static u16 mode_w, mode_h;
static u32 tick_handle;
static u32 presents;

/* ------------------------------------------------------------------ *
 * the COM1 log (every 9x driver in this pack has its own; this one prints
 * numbers as well, for the bring-up)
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
    char b[10];
    int i;

    for (i = 0; i < digits; i++)
        b[i] = "0123456789ABCDEF"[(v >> ((digits - 1 - i) * 4)) & 0xF];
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

/* ------------------------------------------------------------------ *
 * the pixels
 * ------------------------------------------------------------------ */
static u32 pixel(u8 r, u8 g, u8 b)
{
    return ((u32)r << fi.r_pos) | ((u32)g << fi.g_pos) | ((u32)b << fi.b_pos);
}

static const u8 bars[8][3] = {
    {   0,   0,   0 }, { 255,   0,   0 }, {   0, 255,   0 }, {   0,   0, 255 },
    { 255, 255,   0 }, {   0, 255, 255 }, { 255,   0, 255 }, { 255, 255, 255 }
};

/* eight vertical bars, full height, with each bar's sample point and its
 * expected colour printed in the same form the DOS tool uses */
static void draw_bars(u32 phys)
{
    u32 *fb = (u32 *)v32_lin(phys);
    u32 stride = mode_w * (u32)(fi.bpp / 8);
    int i;
    u32 x, y;

    for (i = 0; i < 8; i++) {
        u32 x0 = ((u32)mode_w * (u32)i) / 8;
        u32 x1 = ((u32)mode_w * (u32)(i + 1)) / 8;
        u32 val = pixel(bars[i][0], bars[i][1], bars[i][2]);

        for (y = 0; y < mode_h; y++) {
            u32 *row = (u32 *)((u8 *)fb + y * stride);

            for (x = x0; x < x1; x++)
                row[x] = val;
        }
        v9x_log("GPUBAR ");
        logdec(i);
        v9x_log(" ");
        logdec((s32)((x0 + x1) / 2));
        v9x_log(",");
        logdec((s32)(mode_h / 4));
        v9x_log(" ");
        logdec(bars[i][0]);
        v9x_log(" ");
        logdec(bars[i][1]);
        v9x_log(" ");
        logdec(bars[i][2]);
        v9x_log("\r\n");
    }
}

static void report_presents(void)
{
    v9x_log("VGPU9X: present ");
    logdec((s32)presents);
    v9x_log(" (errors ");
    logdec((s32)vgpu.errors);
    v9x_log(")\r\n");
}

/* the pair that puts the picture on the screen: the scanout is re-issued every
 * time as well, because a 9x guest's VGA driver can take the display back */
static int present_all(void)
{
    if (!gpu || !res_id)
        return -1;
    if (v32_gpu_set_scanout(res_id, 0, 0, mode_w, mode_h) < 0)
        return -1;
    if (v32_gpu_present(res_id, 0, 0, mode_w, mode_h) < 0)
        return -1;
    presents++;
    return 0;
}

/* ------------------------------------------------------------------ *
 * the re-present, from a VMM time-out (the trampoline is the shared one,
 * win9x/serial/vscon9x_tick.asm - it calls this by name)
 * ------------------------------------------------------------------ */
extern u8 Vscon9x_Tick[];

#pragma aux VscOn9x_Poll "_*"

void VscOn9x_Poll(void)
{
    if (!started)
        return;
    if (present_left && present_all() == 0) {
        present_left--;
        if (!(presents % VGPU9X_REPORT))
            report_presents();
    }
    if (!present_left) {
        v9x_log("VGPU9X: presents done (");
        logdec((s32)presents);
        v9x_log("), commands ");
        logdec((s32)vgpu.cmds);
        v9x_log(" errors ");
        logdec((s32)vgpu.errors);
        v9x_log("\r\n");
        if (tick_handle) {
            vxd_cancel_time_out(tick_handle);
            tick_handle = 0;
        }
        return;
    }
    tick_handle = vxd_set_time_out((u32)Vscon9x_Tick, VGPU9X_TIMEOUT, 0);
}

/* ------------------------------------------------------------------ *
 * bring-up
 * ------------------------------------------------------------------ */
static u32 gpu_map_phys(u32 phys, u32 bytes)
{
    return (u32)vxd_map_phys(phys, bytes, 0);
}

/* the page-table lookup v32_phys_claim() uses (win9x/common/vmmsvc.asm) */

static int vgpu9x_start(void)
{
    vdev32_t *v;
    u8 *mem;
    u32 phys = 0;
    u32 pages, req_phys, resp_phys, edid_phys;
    int i, got = 0;

    if (started)
        return 0;
    started = 1;

    v9x_log("\r\nVGPU9X: virtio-gpu VxD for Windows 9x\r\n");

    v32_map_phys = gpu_map_phys;
    v32_pte_of = vxd_pte_of;        /* the probe below needs both hooks */
    v32_scan();
    v = v32_find(VTYPE_GPU, 0);
    if (!v) {
        v9x_log("VGPU9X: no virtio-gpu device on the PCI bus (devices seen: ");
        logdec((s32)vx.ndev);
        v9x_log(")\r\n");
        return -1;
    }
    gpu = v;
    v9x_log("VGPU9X: at ");
    loghex(v->bus, 2);
    v9x_log(":");
    loghex(v->dev, 2);
    v9x_log(".");
    loghex(v->fn, 2);
    v9x_log(v->modern ? " (modern, virtio 1.0)\r\n" : " (legacy 0.9.5)\r\n");

    /* the memory: contiguous, page locked, and the driver's own.  The largest
     * mode whose page count the allocator gives us wins. */
    mem = 0;
    for (i = 0; i < (int)VGPU9X_NMODES; i++) {
        phys = 0;
        mem = (u8 *)vxd_block_alloc(modes[i].pages, &phys);
        if (mem)
            break;
        v9x_log("VGPU9X: ");
        logdec((s32)modes[i].w);
        v9x_log("x");
        logdec((s32)modes[i].h);
        v9x_log(" needs ");
        logdec((s32)modes[i].pages);
        v9x_log(" pages: not available\r\n");
    }
    if (!mem) {
        v9x_log("VGPU9X: no device-reachable block on this machine\r\n");
        return -1;
    }
    mode_w = modes[i].w;
    mode_h = modes[i].h;
    pages = modes[i].pages;
    v9x_log("VGPU9X: memory ");
    logdec((s32)pages);
    v9x_log(" pages, linear ");
    loghex((u32)mem, 8);
    v9x_log("\r\n");

    /* The block and the *physical* address of its first page come from
     * vxd_block_alloc(), the one place that knows how to ask VMM for memory a
     * device can be given - and how to check the answer before anything is
     * handed over (see win9x/common/vxdmem.c: this is where the first version
     * of this driver went wrong, by handing the device a *linear* address). */
    v9x_mem = mem;
    v9x_mem_phys = phys;
    v9x_mem_size = pages * 4096UL;
    vx.arena_next = 0;

    v9x_log("VGPU9X: ");
    logdec((s32)(pages * 4));
    v9x_log(" KB for ");
    logdec((s32)mode_w);
    v9x_log("x");
    logdec((s32)mode_h);
    v9x_log("\r\n");

    /* the buffers the device reads and writes come out of the same block, and
     * they come first: the rings take what is left.  The framebuffer is page
     * aligned, because that is what a resource's backing has to be (the device
     * refuses an entry whose address has low bits set). */
    req_phys = v32_arena(VGPU9X_REQ_LEN);
    resp_phys = v32_arena(VGPU9X_RESP_LEN);
    edid_phys = v32_arena(256);
    fb_len = (u32)mode_w * (u32)mode_h * 4;
    fb_phys = v32_arena_page(fb_len);
    if (!req_phys || !resp_phys || !edid_phys || !fb_phys) {
        v9x_log("VGPU9X: the block is too small for the buffers\r\n");
        return -1;
    }
    if (v32_gpu_set_buffers(req_phys, VGPU9X_REQ_LEN, resp_phys,
                            VGPU9X_RESP_LEN) < 0) {
        v9x_log("VGPU9X: could not hand the core its buffers\r\n");
        return -1;
    }
    v9x_log("VGPU9X: request ");
    loghex(req_phys, 8);
    v9x_log(" response ");
    loghex(resp_phys, 8);
    v9x_log(" framebuffer ");
    loghex(fb_phys, 8);
    v9x_log(" (");
    logdec((s32)(fb_len / 1024));
    v9x_log(" KB, page aligned ");
    logdec((fb_phys & 0xFFF) ? 0 : 1);
    v9x_log(")\r\n");

    if (v32_gpu_attach(v, 0) < 0) {
        v9x_log("VGPU9X: the device did not come up\r\n");
        return -1;
    }
    v32_gpu_dump();

    /* the pixel format: try the 32-bit layouts in turn, exactly as the DOS
     * driver does - the format is the device's answer, not our assumption */
    {
        static const u32 try_fmt[5] = {
            VGPU_FMT_B8G8R8X8_UNORM, VGPU_FMT_X8R8G8B8_UNORM,
            VGPU_FMT_B8G8R8A8_UNORM, VGPU_FMT_A8R8G8B8_UNORM,
            VGPU_FMT_R8G8B8X8_UNORM
        };

        for (i = 0; i < 5 && !got; i++) {
            if (v32_gpu_create_2d(0x7FFF0000UL + (u32)i, try_fmt[i], 16, 16) == 0) {
                v32_gpu_unref(0x7FFF0000UL + (u32)i);
                got = 1;
                fmt = try_fmt[i];
            }
        }
        if (!got) {
            v9x_log("VGPU9X: the device took none of the 32bpp formats\r\n");
            return -1;
        }
        if (v32_gpu_fmt(fmt, &fi) < 0) {
            v9x_log("VGPU9X: unknown format\r\n");
            return -1;
        }
        v9x_log("VGPU9X: pixel format ");
        logdec((s32)fmt);
        v9x_log(" (");
        logdec((s32)fi.bpp);
        v9x_log("bpp, red@");
        logdec((s32)fi.r_pos);
        v9x_log(" green@");
        logdec((s32)fi.g_pos);
        v9x_log(" blue@");
        logdec((s32)fi.b_pos);
        v9x_log(")\r\n");
    }

    /* the EDID, if the device has one (it is the same command the DOS driver
     * answers 4F15 from) */
    {
        u32 got_len = 0;

        if (v32_gpu_edid(edid_phys, 256, &got_len) == 0 && got_len >= 128) {
            v9x_log("VGPU9X: EDID from the host (");
            logdec((s32)got_len);
            v9x_log(" bytes)\r\n");
        }
    }

    /* the resource, its backing and the scanout */
    res_id = 1;
    if (v32_gpu_create_2d(res_id, fmt, mode_w, mode_h) < 0) {
        v9x_log("VGPU9X: the device refused the resource\r\n");
        res_id = 0;
        return -1;
    }
    if (v32_gpu_attach_backing(res_id, fb_phys, fb_len) < 0) {
        v9x_log("VGPU9X: the device refused the backing memory\r\n");
        return -1;
    }
    v9x_log("VGPU9X: resource ");
    logdec((s32)res_id);
    v9x_log(" ");
    logdec((s32)mode_w);
    v9x_log("x");
    logdec((s32)mode_h);
    v9x_log(" backed by ");
    loghex(fb_phys, 8);
    v9x_log("\r\n");

    /* what is on the screen, in the form the checker reads it: the DOS tool
     * prints "VGPUTEST: mode 0x141 set: 800x600x32" and tests/gpu_pixels.py
     * insists the host's screenshot is exactly that size - the 9x driver has
     * no VBE call to answer, so it says the same thing its own way */
    v9x_log("VGPU9X: mode ");
    logdec((s32)mode_w);
    v9x_log("x");
    logdec((s32)mode_h);
    v9x_log("x");
    logdec((s32)fi.bpp);
    v9x_log(" on scanout 0\r\n");

    /* the picture, and what the guest claims about it */
    draw_bars(fb_phys);
    v9x_log("VGPU9X: drew 8 bars, presenting\r\n");
    if (present_all() < 0) {
        v9x_log("VGPU9X: the device refused the scanout or the transfer\r\n");
        return -1;
    }
    v9x_log("VGPU9X: presents=");
    logdec((s32)presents);
    v9x_log(" commands=");
    logdec((s32)vgpu.cmds);
    v9x_log(" errors=");
    logdec((s32)vgpu.errors);
    v9x_log("\r\n");

    present_left = VGPU9X_PRESENTS;
    tick_handle = vxd_set_time_out((u32)Vscon9x_Tick, VGPU9X_TIMEOUT, 0);
    v9x_log("VGPU9X: re-presenting every ");
    logdec(VGPU9X_TIMEOUT);
    v9x_log(" cs, time-out handle ");
    loghex(tick_handle, 8);
    v9x_log("\r\nVGPU9X: result ok=1\r\n");
    return 0;
}

/* ------------------------------------------------------------------ *
 * the DDB and the control procedure
 * ------------------------------------------------------------------ */
#pragma aux Vxd_Control_Handler "_*"

#pragma data_seg("_LDATA", "LOCKDATA")
DDB Vgpu9x_DDB = {
    0,                              /* DDB_Next (VMM fills in)          */
    DDB_SDK_VERSION,                /* DDB_SDK_Version                  */
    0,                              /* DDB_Req_Device_Number            */
    1, 0,                           /* DDB_Dev_Major/Minor_Version      */
    0,                              /* DDB_Flags                        */
    { 'V','G','P','U','9','X',0,0 },
    VGPU9X_INIT_ORDER,              /* DDB_Init_Order                   */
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
        v9x_log("VGPU9X: SYS_DEVICE_INIT\r\n");
        vgpu9x_start();
        break;
    case SYS_DEVICE_EXIT:
        v9x_log("VGPU9X: SYS_DEVICE_EXIT, presents ");
        logdec((s32)presents);
        v9x_log(" commands ");
        logdec((s32)vgpu.cmds);
        v9x_log(" errors ");
        logdec((s32)vgpu.errors);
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

#pragma aux DriverEntry "_*"

u32 DriverEntry(u32 hVM, u32 hReg, u32 refdata, u32 cmd)
{
    (void)hVM;
    (void)hReg;
    (void)refdata;
    (void)cmd;

    v9x_log("VGPU9X: DriverEntry\r\n");
    vgpu9x_start();
    return 0x00010000UL;
}
