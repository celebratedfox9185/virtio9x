/*
 * vgputest.c (VGPUTEST.EXE) - does a DOS program really get a framebuffer out
 * of virtio-gpu?
 *
 * This is the client half of the VBE provider in dos/gpu/vgpu_tsr.c.  It only
 * uses the interface a DOS program has - INT 10h, functions 4F00..4F07 plus the
 * driver's own 4FF0..4FF2 - and it is written the way such a program is: ask
 * for the controller info, pick a mode out of the mode list, set it, then draw
 * through the *banked window* (there is no extender here: this is what real
 * mode can do without one).
 *
 * What it proves, and how:
 *
 *   1. the VBE interface answers (4F00/4F01/4F02/4F03), with the masks and the
 *      linear framebuffer address coming out of the *device's* negotiated
 *      format rather than out of an assumption;
 *   2. the pixels a program writes are really in the framebuffer - by reading
 *      them back out of the shadow memory above 1 MB (the same trick the
 *      packet driver's test uses: read the memory the device was told about);
 *   3. the pixels really reach the host - that one cannot be answered from
 *      inside the guest, so the tool prints, for each colour bar, the position
 *      and the RGB it expects (GPUBAR), and the harness's screenshot is what
 *      has to agree (tests/run_all.sh gpu, tests/gpu_pixels.py);
 *   4. the device was actually commanded - the 4FF1 block carries the driver's
 *      command and present counters, and the 3D question is answered in it
 *      too (what capsets the host offered).
 *
 * The pattern: eight vertical colour bars, black / red / green / blue / yellow
 * / cyan / magenta / white, each exactly width/8 wide and full height, so the
 * sampling point the checker uses (the middle of a bar, a few rows down) is
 * unambiguous at every resolution this driver publishes.
 */
#include "v9x.h"
#include "virtio.h"
#include "vgpu.h"

/* the INT 10h call and the window writers (dos/tools/vbeint.asm) */
extern u16  __cdecl vbe_call(u16 ax, u16 bx, u16 cx, u16 dx, u16 si, u16 di,
                             u16 es, u16 *obx, u16 *ocx, u16 *odx);
extern void __cdecl vpoke32(u16 seg, u16 off, u32 val);
extern u32  __cdecl vpeek32(u16 seg, u16 off);
extern void __cdecl vfill32(u16 seg, u16 off, u32 val, u32 count);

/* the unreal-mode window, to read the shadow back (dos/common/flat16.asm) */
extern int  __cdecl flat_init(void);
extern u32  __cdecl mm_rd32(u32 phys);

/* does the command line contain `want'?  (one word, upper or lower case)
 * VGPUTEST.EXE TICK: draw but never present - the driver's own tick has to
 * do it, which is what a program that knows nothing about 4FF0 sees */
static int cmdline_has(const char *want)
{
    u32 psp = (u32)dos_getpsp() << 4;
    u16 n = (u16)lin_getb(psp + 0x80);
    u16 i = 1;

    while (i <= n) {
        u16 j = 0;
        u16 start;

        while (i <= n && lin_getb(psp + 0x80 + i) == ' ')
            i++;
        start = i;
        while (i <= n && lin_getb(psp + 0x80 + i) != ' ')
            i++;
        while (want[j] && start + j < i &&
               cmpi((char)lin_getb(psp + 0x80 + start + j)) == cmpi(want[j]))
            j++;
        if (!want[j] && start + j == i)
            return 1;
    }
    return 0;
}

static u16 obx, ocx, odx;

u16 my_ds;      /* the driver's interface is a real-memory one: the mode and
                 * controller blocks are handed out as ES:DI, so the segment
                 * they live in has to be known (virtio.h declares it) */

/* the blocks VBE hands out; both are the caller's, so they live here */
static u8 ctrl[512];
static u8 minfo[256];
static vbe_if info;

/* ------------------------------------------------------------------ *
 * the interface
 * ------------------------------------------------------------------ */
static u16 vbe(u16 ax, u16 bx, u16 cx, u16 dx, u16 off)
{
    return vbe_call(ax, bx, cx, dx, 0, off, my_ds, &obx, &ocx, &odx);
}

/* the same, with SI (4FF2's rectangle lives in CX/DX/SI/DI) */
static u16 vbe_si(u16 ax, u16 bx, u16 cx, u16 dx, u16 si, u16 di)
{
    return vbe_call(ax, bx, cx, dx, si, di, my_ds, &obx, &ocx, &odx);
}

static u32 rd32(const u8 *p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static u16 rd16(const u8 *p)
{
    return (u16)((u16)p[0] | ((u16)p[1] << 8));
}

static u32 far_off(u8 *p)
{
    return (u32)rd16(p);
}

static u32 far_seg(u8 *p)
{
    return (u32)rd16(p + 2);
}

/* a NUL-terminated string behind a far pointer (the OEM string lives in the
 * driver's own segment, so it is read linearly like the mode list) */
static void far_str(u16 seg, u16 off, char *out, u16 maxlen)
{
    u32 lin = ((u32)seg << 4) + off;
    u16 i = 0;

    while (i + 1 < maxlen) {
        u8 c = lin_getb(lin + i);

        if (!c)
            break;
        out[i++] = (char)c;
    }
    out[i] = 0;
}

/* a byte out of a segment we only have a far pointer to: the driver's mode
 * list lives in *its* segment, which is why this goes through a linear read */
static u16 far_u16(u16 seg, u16 off)
{
    u32 lin = ((u32)seg << 4) + off;

    return (u16)((u16)lin_getb(lin) | ((u16)lin_getb(lin + 1) << 8));
}

/* ------------------------------------------------------------------ *
 * the drawing: through the banked window
 * ------------------------------------------------------------------ */
static u16 win_seg;
static u32 win_size;
static u16 cur_bank;
static u16 mode, width, height, bpp;
static u32 stride, lfb;
static u8  r_pos, g_pos, b_pos;

/* move the window (4F05) - the driver takes the old bank's content back into
 * the shadow on the way, which is the only moment it learns what we wrote */
static int bank_set(u16 b)
{
    if (b == cur_bank)
        return 0;
    if (vbe(0x4F05, 0x0000, 0, b, 0) != 0x004F)
        return -1;
    cur_bank = b;
    return 0;
}

/* fill `bytes` at frame offset `off` with a pixel value, splitting the run at
 * window boundaries */
static int paint(u32 off, u32 bytes, u32 val)
{
    while (bytes) {
        u32 in_win = off % win_size;
        u32 room = win_size - in_win;
        u32 n = (bytes < room) ? bytes : room;

        if (bank_set((u16)(off / win_size)) < 0)
            return -1;
        n &= ~3UL;                       /* dwords; every bar is 4-aligned */
        if (!n)
            return -1;
        vfill32(win_seg, (u16)in_win, val, n / 4);
        off += n;
        bytes -= n;
    }
    return 0;
}

static u32 pixel(u8 r, u8 g, u8 b)
{
    return ((u32)r << r_pos) | ((u32)g << g_pos) | ((u32)b << b_pos);
}

static const u8 bars[8][3] = {
    {   0,   0,   0 }, { 255,   0,   0 }, {   0, 255,   0 }, {   0,   0, 255 },
    { 255, 255,   0 }, {   0, 255, 255 }, { 255,   0, 255 }, { 255, 255, 255 }
};

/* ------------------------------------------------------------------ *
 * main
 * ------------------------------------------------------------------ */
int main(void)
{
    u16 ctrl_ax;
    u16 list_off, list_seg;
    u16 nmodes = 0;
    u16 want = 0x140;                   /* 640x480x32 unless told otherwise */
    u16 i;
    u32 drawn = 0;
    int ok_if = 0, ok_info = 0, ok_set = 0, ok_draw = 0, ok_present = 0;
    int ok_shadow = 0, ok_dev = 0;
    u8 tick_only;

    my_ds = seg_ds();
    dbg_setup(0x3F8);
    dbg_level = 1;
    tick_only = (u8)cmdline_has("TICK");

    dbg_puts("\nVGPUTEST: virtio-gpu through the VBE interface\n");

    /* ---- the controller: 4F00 ---- */
    zero_bytes(ctrl, (u16)sizeof(ctrl));
    ctrl_ax = vbe(0x4F00, 0, 0, 0, (u16)(u32)ctrl);
    if (ctrl_ax != 0x004F) {
        dbg_puts("VGPUTEST: no VBE driver (4F00 answered ");
        dbg_hex16(ctrl_ax);
        dbg_puts(")\n");
        dbg_puts("GPURESULT vbe=0\n");
        dos_exit(1);
        return 1;
    }
    dbg_puts("VGPUTEST: VBE signature ");
    dbg_putc((char)ctrl[0]);
    dbg_putc((char)ctrl[1]);
    dbg_putc((char)ctrl[2]);
    dbg_putc((char)ctrl[3]);
    dbg_puts(" version ");
    dbg_hex16(rd16(ctrl + 4));
    dbg_puts(" total memory ");
    dbg_dec((u32)rd16(ctrl + 0x12) * 64);
    dbg_puts(" KB\n");
    /* the OEM string is how a program tells *which* VBE driver answered: on a
     * machine with a video BIOS of its own the previous handler would answer
     * this call if ours had not taken INT 10h over */
    {
        char oem[40];

        far_str((u16)far_seg(ctrl + 0x06), (u16)far_off(ctrl + 0x06),
                oem, (u16)sizeof(oem));
        dbg_puts("VGPUTEST: OEM string \"");
        dbg_puts(oem);
        dbg_puts("\"\n");
    }
    list_off = (u16)far_off(ctrl + 0x0E);
    list_seg = (u16)far_seg(ctrl + 0x0E);
    dbg_puts("VGPUTEST: mode list at ");
    dbg_hex16(list_seg);
    dbg_putc(':');
    dbg_hex16(list_off);
    dbg_nl();

    /* ---- the modes: 4F01 for every number in the list ---- */
    for (i = 0; i < 64; i++) {
        u16 num = far_u16(list_seg, (u16)(list_off + 2 * i));

        if (num == 0xFFFF)
            break;
        if (vbe(0x4F01, 0, num, 0, (u16)(u32)minfo) != 0x004F)
            continue;
        nmodes++;
        dbg_puts("VGPUTEST: mode ");
        dbg_hex16(num);
        dbg_puts(" ");
        dbg_dec(rd16(minfo + 0x12));
        dbg_putc('x');
        dbg_dec(rd16(minfo + 0x14));
        dbg_putc('x');
        dbg_dec((u32)minfo[0x19]);
        dbg_puts(" lin=");
        dbg_dec(rd16(minfo + 0x10));
        dbg_puts("b masks r");
        dbg_dec((u32)minfo[0x1F]);
        dbg_putc('@');
        dbg_dec((u32)minfo[0x20]);
        dbg_puts(" g");
        dbg_dec((u32)minfo[0x21]);
        dbg_putc('@');
        dbg_dec((u32)minfo[0x22]);
        dbg_puts(" b");
        dbg_dec((u32)minfo[0x23]);
        dbg_putc('@');
        dbg_dec((u32)minfo[0x24]);
        dbg_puts(" lfb=");
        dbg_hex32(rd32(minfo + 0x28));
        dbg_puts(" attrs=");
        dbg_hex16(rd16(minfo + 0x00));
        dbg_nl();
        if (!want || want == 0x140)
            want = num;                 /* the first mode the driver lists */
    }
    if (!nmodes) {
        dbg_puts("VGPUTEST: the driver listed no modes\n");
        dbg_puts("GPURESULT vbe=1 modes=0\n");
        dos_exit(1);
        return 1;
    }
    ok_if = 1;

    /* ---- the driver's own state: 4FF1 ---- */
    zero_bytes(&info, (u16)sizeof(info));
    if (vbe(0x4FF1, 0, 0, 0, (u16)(u32)&info) == 0x004F &&
        info.magic == VBE_IF_MAGIC) {
        ok_info = 1;
        dbg_puts("VGPUTEST: driver v");
        dbg_dec((u32)info.version);
        dbg_puts(" engine=");
        dbg_dec((u32)info.engine);
        dbg_puts(" modern=");
        dbg_dec((u32)info.modern);
        dbg_puts(" window=");
        dbg_hex16((u16)info.win_seg);
        dbg_puts("/");
        dbg_dec(info.win_size / 1024);
        dbg_puts("K lfb=");
        dbg_hex32(info.lfb_phys);
        dbg_puts(" (" );
        dbg_dec(info.back_len / 1024);
        dbg_puts(" KB)\n");
        dbg_puts("VGPUTEST: features virgl=");
        dbg_dec((u32)info.f_virgl);
        dbg_puts(" edid=");
        dbg_dec((u32)info.f_edid);
        dbg_puts(" blob=");
        dbg_dec((u32)info.f_blob);
        dbg_puts(" ctxinit=");
        dbg_dec((u32)info.f_ctx_init);
        dbg_puts(" scanouts=");
        dbg_dec((u32)info.scanouts);
        dbg_puts(" capsets=");
        dbg_dec((u32)info.capsets);
        for (i = 0; i < info.capsets && i < 4; i++) {
            dbg_puts(" [id=");
            dbg_dec(info.capset_id[i]);
            dbg_puts(" v=");
            dbg_dec(info.capset_ver[i]);
            dbg_puts(" size=");
            dbg_dec(info.capset_size[i]);
            dbg_putc(']');
        }
        dbg_nl();
        if (info.f_virgl) {
            dbg_puts("VGPUTEST: this host offers 3D (a context could speak "
                     "one of the capsets above)\n");
        } else {
            dbg_puts("VGPUTEST: this host offers 2D only (no VIRGL feature: "
                     "no capset, so no 3D context)\n");
        }
    }

    /* ---- set the mode, with the linear framebuffer bit ---- */
    if (vbe(0x4F02, (u16)(want | 0x4000), 0, 0, 0) != 0x004F) {
        dbg_puts("VGPUTEST: 4F02 refused mode ");
        dbg_hex16(want);
        dbg_nl();
        dbg_puts("GPURESULT vbe=1 modes=");
        dbg_dec(nmodes);
        dbg_puts(" set=0\n");
        dos_exit(1);
        return 1;
    }
    if (vbe(0x4F03, 0, 0, 0, 0) != 0x004F) {
        dbg_puts("VGPUTEST: 4F03 failed\n");
        dos_exit(1);
        return 1;
    }
    mode = obx;
    if (vbe(0x4F01, 0, mode, 0, (u16)(u32)minfo) != 0x004F) {
        dbg_puts("VGPUTEST: 4F01 failed for the mode we just set\n");
        dos_exit(1);
        return 1;
    }
    width = rd16(minfo + 0x12);
    height = rd16(minfo + 0x14);
    bpp = minfo[0x19];
    stride = rd16(minfo + 0x10);
    lfb = rd32(minfo + 0x28);
    r_pos = minfo[0x20];
    g_pos = minfo[0x22];
    b_pos = minfo[0x24];
    win_seg = (u16)((u16)minfo[0x08] | ((u16)minfo[0x09] << 8));
    win_size = (u32)rd16(minfo + 0x06) * 1024;
    ok_set = 1;
    cur_bank = 0xFFFF;                  /* force the first 4F05 */

    dbg_puts("VGPUTEST: mode ");
    dbg_hex16(mode);
    dbg_puts(" set: ");
    dbg_dec(width);
    dbg_putc('x');
    dbg_dec(height);
    dbg_putc('x');
    dbg_dec((u32)bpp);
    dbg_puts(" stride=");
    dbg_dec(stride);
    dbg_puts(" window=");
    dbg_hex16(win_seg);
    dbg_puts(" (");
    dbg_dec(win_size / 1024);
    dbg_puts(" KB), physbase=");
    dbg_hex32(lfb);
    dbg_nl();

    /* ---- draw eight colour bars, through the window ---- */
    for (i = 0; i < 8; i++) {
        u32 x0 = ((u32)width * i) / 8;
        u32 x1 = ((u32)width * (i + 1)) / 8;
        u32 val = pixel(bars[i][0], bars[i][1], bars[i][2]);
        u32 y;

        for (y = 0; y < height; y++) {
            u32 off = y * stride + x0 * 4;
            u32 bytes = (x1 - x0) * 4;

            if (paint(off, bytes, val) < 0) {
                dbg_puts("VGPUTEST: painting stopped in bar ");
                dbg_dec(i);
                dbg_nl();
                goto draw_done;
            }
            drawn += bytes;
        }
        /* what the host should show at this bar: the checker reads this line */
        dbg_puts("GPUBAR ");
        dbg_dec(i);
        dbg_putc(' ');
        dbg_dec((x0 + x1) / 2);
        dbg_putc(',');
        dbg_dec(height / 4);
        dbg_putc(' ');
        dbg_dec(bars[i][0]);
        dbg_putc(' ');
        dbg_dec(bars[i][1]);
        dbg_putc(' ');
        dbg_dec(bars[i][2]);
        dbg_nl();
    }
    ok_draw = 1;

draw_done:
    /* ---- the last bank is still open: present (4F07 is the VBE flip) ---- */
    if (tick_only) {
        /* TICK: no VBE call here presents anything at all - the driver's own
         * timer tick has to notice the dirty window and flush it, which is
         * what a program that has never heard of 4FF0 relies on */
        u32 t0 = ticks();

        dbg_puts("VGPUTEST: TICK: drawing only, waiting for the driver's tick\n");
        while (!ms_expired(t0, 1200)) { }
    } else {
        if (vbe(0x4F07, 0x0000, 0, 0, 0) == 0x004F) {
            ok_present = 1;
            dbg_puts("VGPUTEST: 4F07 (display start) presented\n");
        }
        /* and once more through the driver's own call, plus a rectangle */
        if (vbe(0x4FF0, 0, 0, 0, 0) == 0x004F)
            dbg_puts("VGPUTEST: 4FF0 presented\n");
        if (vbe_si(0x4FF2, 0, 8, (u16)(height / 4), (u16)(width / 16),
                   16) == 0x004F)
            dbg_puts("VGPUTEST: 4FF2 presented a rectangle\n");
    }

    /* ---- is it really in the shadow?  Read the memory the device was told
     * about, which is the only way to tell \"the window worked\" from \"the
     * window buffered it and nothing else happened\" ---- */
    if (flat_init() == 0 && lfb) {
        u32 mism = 0;
        u16 k;

        for (k = 0; k < 8; k++) {
            u32 x = ((u32)width * (2 * k + 1)) / 16;   /* the middle of a bar */
            u32 y = height / 4;
            u32 val = pixel(bars[k][0], bars[k][1], bars[k][2]);
            u32 got = mm_rd32(lfb + y * stride + x * 4);

            if (got != val) {
                mism++;
                if (dbg_level) {
                    dbg_puts("VGPUTEST: bar ");
                    dbg_dec(k);
                    dbg_puts(" at ");
                    dbg_dec(x);
                    dbg_putc(',');
                    dbg_dec(y);
                    dbg_puts(" reads ");
                    dbg_hex32(got);
                    dbg_puts(" wanted ");
                    dbg_hex32(val);
                    dbg_nl();
                }
            }
        }
        ok_shadow = (mism == 0);
        dbg_puts("VGPUTEST: shadow readback ");
        if (mism) {
            dbg_dec(mism);
            dbg_puts(" bars differ\n");
        } else {
            dbg_puts("8/8 bars correct\n");
        }
    }

    /* ---- what did the device do with it? ---- */
    zero_bytes(&info, (u16)sizeof(info));
    if (vbe(0x4FF1, 0, 0, 0, (u16)(u32)&info) == 0x004F &&
        info.magic == VBE_IF_MAGIC) {
        dbg_puts("VGPUTEST: driver counters commands=");
        dbg_dec(info.cmds);
        dbg_puts(" presents=");
        dbg_dec(info.presents);
        dbg_puts(" errors=");
        dbg_dec(info.errors);
        dbg_puts(" resource=");
        dbg_dec(info.res_id);
        dbg_puts(" format=");
        dbg_dec(info.fmt);
        dbg_nl();
        /* the resource is on a scanout, commands ran and none failed: the
         * device accepted what the driver asked of it */
        ok_dev = (u8)(info.cmds > 0 && info.errors == 0 && info.presents > 0 &&
                      info.res_id != 0 && info.mode == mode);
        if (tick_only)
            ok_present = (u8)(info.presents > 0);
        if (!ok_dev)
            dbg_puts("VGPUTEST: the device's side did not report a clean run\n");
    }

    /* ---- and keep flushing for a moment.  The host's display is updated
     * from QEMU's main loop, and the harness takes its screenshot the moment
     * the log says the run is over: a driver that presented once, half a
     * second ago, is a race rather than a test. ---- */
    if (!tick_only) {
        u32 t0 = ticks();

        while (!ms_expired(t0, 500))
            vbe_si(0x4FF2, 0, 0, 0, width, 1);
    }

    dbg_puts("VGPUTEST: drew ");
    dbg_dec(drawn / 1024);
    dbg_puts(" KB through the banked window\n");
    dbg_puts("GPURESULT vbe=");
    dbg_dec((u32)ok_if);
    dbg_puts(" modes=");
    dbg_dec(nmodes);
    dbg_puts(" info=");
    dbg_dec((u32)ok_info);
    dbg_puts(" set=");
    dbg_dec((u32)ok_set);
    dbg_puts(" draw=");
    dbg_dec((u32)ok_draw);
    dbg_puts(" present=");
    dbg_dec((u32)ok_present);
    dbg_puts(" shadow=");
    dbg_dec((u32)ok_shadow);
    dbg_puts(" dev=");
    dbg_dec((u32)ok_dev);
    dbg_puts("\n");
    dbg_puts("VGPUTEST: done\n");
    return 0;
}
