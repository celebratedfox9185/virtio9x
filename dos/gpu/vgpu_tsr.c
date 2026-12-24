/*
 * vgpu_tsr.c - VGPU.EXE: a DOS display driver for virtio-gpu.
 *
 * What it is: a resident VBE (VESA BIOS Extension) *provider*.  On a machine
 * whose firmware has no driver for the virtio-gpu function - q35 has no VGA at
 * all, and QEMU's virtio-gpu-pci has no video BIOS - this program brings the
 * device up, keeps a framebuffer of its own, and answers INT 10h 4F00..4F0A
 * the way a VGA BIOS's VBE implementation would.  A DOS program that asks for
 * 1024x768x32 through VBE gets it, with no knowledge of virtio.
 *
 * How the pixels travel:
 *
 *      DOS program            VGPU.EXE                    the device
 *      -----------            --------                    ----------
 *      writes to the  ---->   a 64 KB banked window  --->  the shadow
 *      VBE window             (a DOS block we allocated)    (contiguous guest
 *      (or to the LFB,                                     memory above 1 MB)
 *      if it can address   --->  TRANSFER_TO_HOST_2D  ---> the resource
 *      it linear)                RESOURCE_FLUSH         ---> the scanout
 *
 * The window is the part that makes this work in *real mode*: VBE's classic
 * banked model needs no extender, only INT 10h 4F05 to move a 64 KB window
 * over the frame, and the same call is where we take the window's content back
 * into the shadow and hand the next bank to the program.  A program with a
 * 32-bit extender (or our own unreal-mode window) writes the LFB directly,
 * which the mode info advertises; presentation is then whatever it calls -
 * 4F07 (the VBE "set display start", i.e. flip), 4FF0, or the tick.
 *
 * Why a shadow at all, when the host has memory: this host has no udmabuf, so
 * a *blob* resource (host memory the guest maps and writes directly, the
 * design docs/virtio-gpu.md §4 describes for 3D-capable hosts) is not
 * available and the resource has to be backed by guest memory the device
 * copies out of.  That memory has to be contiguous, page aligned and above
 * 1 MB - which is what mem_scan() below finds out of the firmware's own map
 * (E820, then E820 with the older entry size, then E801) - and the copy in is
 * TRANSFER_TO_HOST_2D.  The 2D transfer path is the one every host can do,
 * which is why it is the driver's primary path and not a fallback.
 *
 * The 3D question is answered honestly rather than promised: the driver asks
 * the device what capsets it has (GET_CAPSET_INFO) and puts the answer in the
 * 4FF1 block, so a program can see whether this host could speak virgl or
 * venus.  Nothing in this file creates a context: a 3D front end (a Gallium
 * command-stream client, or a Vulkan ICD over venus) is a *client* of the same
 * core, and docs/virtio-gpu.md is that design.  The state machine and every
 * command it needs are already in dos/common/vgpu.c.
 *
 * Usage:
 *
 *      VGPU.EXE [options]      LFB=<hex>  the framebuffer's physical address
 *                              SIZE=<kb>  how much of it to keep
 *                              SYNC=<n>   present from the timer every n ticks
 *                                         (0, the default, means "only when
 *                                         asked": a driver that presents only
 *                                         when asked has no business in the
 *                                         timer chain)
 *                              3D         also ask for the 3D features and
 *                                         record what a context could speak
 *                              DBG        the running commentary on COM1
 *                              QUIET      only the COM1 lines that matter
 *      VGPUTEST.EXE [TICK]     (dos/tools/vgputest.c) is the front-end tool
 */
#include "v9x.h"
#include "virtio.h"
#include "vgpu.h"

/* ------------------------------------------------------------------ *
 * the assembly side (dos/gpu/vgpu_int.asm)
 * ------------------------------------------------------------------ */
extern u16 v_r_ax, v_r_bx, v_r_cx, v_r_dx, v_r_si, v_r_di, v_r_bp;
extern u16 v_r_ds, v_r_es, v_r_flags;
/* the stub's own words (ready, sync, depth, the saved SS:SP) live in its code
 * segment because it reads them with DS still being the caller's; C sets
 * them through this call and keeps its own copy of the tick count */
extern void __cdecl v_set_flags(u16 ready, u16 sync);
extern void __cdecl vbe_stub(void);
extern void __cdecl vtick_stub(void);
extern void __cdecl v_set_dseg(void);
extern void __cdecl v_set_cs(void);
extern void __cdecl v_set_old(u16 off10, u16 seg10, u16 off1c, u16 seg1c);
extern u32  __cdecl v_ss_sp_lin(void);
extern void __cdecl vbe_put(u16 off, u16 len, const void *src);

/* the unreal-mode window (dos/common/flat16.asm): the device's own windows
 * are in a memory BAR above 1 MB, and so is our shadow */
extern int  __cdecl flat_init(void);
extern void __cdecl flat_copy(u32 dst, u32 src, u32 len);
extern void __cdecl flat_fill(u32 dst, u16 val, u32 len);
extern u8   __cdecl mm_rd8(u32 phys);

/* the two INT 15h memory-map calls (dos/common/asm16.asm).  E820 returns 0
 * when an entry was produced, 1 when the firmware set carry (end of list, or
 * no such call - this rig's answer, see the note at mem_scan) and 2 when it
 * answered with something other than 'SMAP'.  E801 (the older two-number map)
 * returns 0 or 1. */
extern u16 __cdecl e820_next_n(u32 *cont, u8 *buf, u16 buflen);
extern u16 __cdecl e801(u32 *kb_1_16, u32 *kb_above_16);

/* the DOS call frame dos_int21() wants (the same shape every tool in this
 * tree declares for itself) */
typedef struct {
    u16 ax, bx, cx, dx, si, di, es, flags;
} dregs;

void __cdecl dos_int21(dregs *frame);

/* our data segment (OWN_PHYS in the core needs it) */
u16 my_ds;

/* ------------------------------------------------------------------ *
 * the modes we publish
 *
 * 32bpp only, and that is a *measured* property of the device rather than a
 * choice: QEMU's virtio-gpu implements the 32-bit formats in its 2D path
 * (B8G8R8X8 and friends), so an 8bpp or 16bpp resource cannot be created at
 * all.  The numbers are in VBE's vendor-defined range (0x140+) because the
 * standard 0x110-0x11F numbers are 15/16/24bpp modes - claiming 0x118 for a
 * 32bpp mode would be a lie in the one place a program looks first.
 * ------------------------------------------------------------------ */
#define NMODES 5

typedef struct {
    u16 num;
    u16 w, h;
} vbe_mode;

static const vbe_mode modes[NMODES] = {
    { 0x140, 640,  480  },
    { 0x141, 800,  600  },
    { 0x142, 1024, 768  },
    { 0x143, 1280, 1024 },
    { 0x144, 1600, 1200 }
};

/* the mode *list* 4F00 hands out: a 0xFFFF-terminated array our own segment */
static const u16 mode_nums[NMODES + 1] = {
    0x140, 0x141, 0x142, 0x143, 0x144, 0xFFFF
};

static const char oem_string[] = "virtio9x VBE 3.0";
static const char oem_vendor[] = "virtio9x project";
static const char oem_product[] = "virtio-gpu display driver";
static const char oem_rev[] = "0.1";

/* ------------------------------------------------------------------ *
 * state
 * ------------------------------------------------------------------ */
static vdev_t *gdev;
static u32 fmt;                     /* the pixel format the device accepted */
static vgpu_fmt_info fi;            /* ... and its layout */
static u32 shadow_phys;             /* the framebuffer: contiguous guest RAM */
static u32 shadow_len;
static u16 win_seg;                 /* the banked window (a DOS block) */
static u32 win_size;
static u16 cur_mode;                /* the VBE mode number, 0 = none */
static u16 mode_w, mode_h;
static u32 stride;                  /* bytes per line */
static u32 frame_len;               /* the whole frame in bytes */
static u16 bank, banks;
static u32 res_id;
static u32 res_seq = 1;

/* the dirty rectangle, in pixels, inclusive; the window's own content is
 * always folded in before a present (present() calls window_flush()) */
static u16 dx1, dy1, dx2, dy2;
static u8  have_dirty;

static u32 presents;

/* Set when somebody else put something else on the screen - the VGA BIOS, via
 * a 4F02 for a mode we do not own (that call is chained, see vbe_hook).  Our
 * resource is then off the scanout, and the next present has to put it back. */
static u8  stale;

/* SYNC=<n>: ticks between automatic presents (0 = only when asked).  The stub
 * keeps its own copy in its code segment - see v_set_flags */
static u16 sync_ticks;

/* the EDID, if the device offered one */
static u8  edid_buf[256];
static u8  edid_ok;

/* the static blocks the VBE calls hand out (they go to the caller through
 * vbe_put, which writes into its ES:DI) */
static u8 ctrl_block[512];
static u8 mode_block[256];
static vbe_if info_block;

/* the E820 buffer (see asm16.asm's e820_next) */
static u8 e820_buf[24];

/* what the driver was asked for on the command line */
static u32 want_3d;


/* ------------------------------------------------------------------ *
 * the dirty rectangle
 * ------------------------------------------------------------------ */
static void dirty_all(void)
{
    dx1 = 0;
    dy1 = 0;
    dx2 = (u16)(mode_w ? mode_w - 1 : 0);
    dy2 = (u16)(mode_h ? mode_h - 1 : 0);
    have_dirty = 1;
}

static void dirty_rows(u32 first_byte, u32 len)
{
    u32 r0, r1;

    if (!stride)
        return;
    r0 = first_byte / stride;
    r1 = (first_byte + len + stride - 1) / stride;
    if (r1 > mode_h)
        r1 = mode_h;
    if (!have_dirty) {
        dx1 = 0;
        dx2 = (u16)(mode_w - 1);
        dy1 = (u16)r0;
        dy2 = (u16)(r1 ? r1 - 1 : 0);
        have_dirty = 1;
        return;
    }
    if (r0 < dy1)
        dy1 = (u16)r0;
    if (r1 && r1 - 1 > dy2)
        dy2 = (u16)(r1 - 1);
}

/* ------------------------------------------------------------------ *
 * the window
 *
 * One 64 KB DOS block, moved over the frame by 4F05.  Every move takes the
 * window's current content back into the shadow first (that is the only
 * moment the driver learns what the program wrote) and hands the next bank
 * over.  A present folds the window in as well, so a program that writes and
 * then presents without moving the window is still correct.
 * ------------------------------------------------------------------ */
static void window_flush(void)
{
    u32 off = (u32)bank * win_size;
    u32 len;

    if (!shadow_phys || !win_seg)
        return;
    if (off >= frame_len)
        return;
    len = frame_len - off;
    if (len > win_size)
        len = win_size;
    flat_copy(shadow_phys + off, (u32)win_seg << 4, len);
    dirty_rows(off, len);
}

static void window_load(void)
{
    u32 off = (u32)bank * win_size;
    u32 len;

    if (!shadow_phys || !win_seg)
        return;
    if (off >= frame_len)
        return;
    len = frame_len - off;
    if (len > win_size)
        len = win_size;
    flat_copy((u32)win_seg << 4, shadow_phys + off, len);
}

static int window_set(u16 want)
{
    if (!win_seg)
        return -1;
    if (want >= banks)
        return -1;
    window_flush();
    bank = want;
    window_load();
    return 0;
}

/* ------------------------------------------------------------------ *
 * present: the shadow (and the window) to the host
 * ------------------------------------------------------------------ */
static void present_rect(u16 x, u16 y, u16 w, u16 h)
{
    u32 off;

    if (!cur_mode || !res_id)
        return;
    if (stale) {
        /* somebody else's mode is on the screen (the VGA BIOS's, most likely:
         * a 4F02 we chain answers).  Put our resource back before presenting */
        if (vgpu_set_scanout(res_id, 0, 0, mode_w, mode_h) == 0) {
            stale = 0;
            dirty_all();
        } else {
            return;
        }
    }
    if (x >= mode_w || y >= mode_h || !w || !h)
        return;
    if ((u32)x + w > mode_w)
        w = (u16)(mode_w - x);
    if ((u32)y + h > mode_h)
        h = (u16)(mode_h - y);

    window_flush();                     /* the window is a view of the frame */
    off = (u32)y * stride + (u32)x * (fi.bpp / 8);
    if (vgpu_transfer_to_host(res_id, x, y, w, h, off) == 0)
        vgpu_flush(res_id, x, y, w, h);
    presents++;
}

static void present(void)
{
    if (!cur_mode)
        return;
    if (!have_dirty)
        window_flush();
    if (!have_dirty)
        return;
    present_rect(dx1, dy1, (u16)(dx2 - dx1 + 1), (u16)(dy2 - dy1 + 1));
    have_dirty = 0;
}

/* ------------------------------------------------------------------ *
 * the VBE blocks
 * ------------------------------------------------------------------ */
static void put_dword(u8 *p, u32 v)
{
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
    p[2] = (u8)(v >> 16);
    p[3] = (u8)(v >> 24);
}

static void put_far(u8 *p, u16 off, u16 seg)
{
    p[0] = (u8)off;
    p[1] = (u8)(off >> 8);
    p[2] = (u8)seg;
    p[3] = (u8)(seg >> 8);
}

/* the controller info (VBE 3.0, function 4F00).  512 bytes: the caller's
 * buffer is that long, and VBE 2.0 asks for a shorter one - filling all of it
 * is what every VBE driver does.
 *
 * The signature is "VESA", not "VBE2": "VBE2" is what the *caller* writes
 * into the first four bytes to ask for the VBE 2.0 (longer) structure, and
 * overwriting it with something else is how a driver tells a program that it
 * only knows VBE 1.2.  The first version of this file answered "VBE2" and the
 * tool that checks the interface printed the wrong thing back - which is
 * exactly what a VBE-aware program would have done with it. */
static void build_ctrl(void)
{
    u32 total_kb = shadow_len / 1024;

    zero_bytes(ctrl_block, (u16)sizeof(ctrl_block));
    ctrl_block[0] = 'V';
    ctrl_block[1] = 'E';
    ctrl_block[2] = 'S';
    ctrl_block[3] = 'A';
    ctrl_block[4] = 0x00;               /* version 3.00 */
    ctrl_block[5] = 0x03;
    put_far(ctrl_block + 0x06, (u16)(u32)oem_string, my_ds);
    put_dword(ctrl_block + 0x0A, 0x00000001UL);   /* DAC is switchable */
    put_far(ctrl_block + 0x0E, (u16)(u32)mode_nums, my_ds);
    ctrl_block[0x12] = (u8)(total_kb / 64);       /* total memory, 64K blocks */
    ctrl_block[0x13] = (u8)((total_kb / 64) >> 8);
    put_dword(ctrl_block + 0x14, 0x00010000UL);   /* OEM software revision */
    put_far(ctrl_block + 0x16, (u16)(u32)oem_vendor, my_ds);
    put_far(ctrl_block + 0x1A, (u16)(u32)oem_product, my_ds);
    put_far(ctrl_block + 0x1E, (u16)(u32)oem_rev, my_ds);
}

/* mode information (function 4F01).  The masks come from the *negotiated*
 * format, not from an assumption: which of the 32-bit layouts the device took
 * decides where red is, and a VBE program reads exactly these fields */
static void build_mode_info(u16 num)
{
    int i;
    const vbe_mode *m = 0;

    for (i = 0; i < NMODES; i++)
        if (modes[i].num == num)
            m = &modes[i];
    zero_bytes(mode_block, (u16)sizeof(mode_block));
    if (!m)
        return;

    mode_block[0x00] = 0x1B;            /* supported | color | graphics | LFB */
    mode_block[0x01] = 0x00;
    mode_block[0x02] = 0x07;            /* window A: exists, readable, writable */
    mode_block[0x03] = 0x00;            /* no window B */
    mode_block[0x04] = (u8)(win_size / 1024);        /* granularity, KB */
    mode_block[0x05] = (u8)((win_size / 1024) >> 8);
    mode_block[0x06] = (u8)(win_size / 1024);        /* window size, KB */
    mode_block[0x07] = (u8)((win_size / 1024) >> 8);
    mode_block[0x08] = (u8)win_seg;                  /* window A segment */
    mode_block[0x09] = (u8)(win_seg >> 8);
    /* window B segment (none) and the protected-mode windowing function: we
     * have no VBE 2.0 PM interface, so a program must use the banked model or
     * the LFB */
    mode_block[0x10] = (u8)((u32)m->w * 4);          /* bytes per scan line */
    mode_block[0x11] = (u8)(((u32)m->w * 4) >> 8);
    mode_block[0x12] = (u8)m->w;
    mode_block[0x13] = (u8)(m->w >> 8);
    mode_block[0x14] = (u8)m->h;
    mode_block[0x15] = (u8)(m->h >> 8);
    mode_block[0x16] = 8;               /* character cell */
    mode_block[0x17] = 16;
    mode_block[0x18] = 1;               /* planes */
    mode_block[0x19] = fi.bpp;
    mode_block[0x1A] = (u8)(banks > 1 ? banks - 1 : 0);
    mode_block[0x1B] = 6;               /* direct colour */
    mode_block[0x1C] = (u8)(win_size / 1024);        /* bank size, KB */
    mode_block[0x1F] = fi.r_size;
    mode_block[0x20] = fi.r_pos;
    mode_block[0x21] = fi.g_size;
    mode_block[0x22] = fi.g_pos;
    mode_block[0x23] = fi.b_size;
    mode_block[0x24] = fi.b_pos;
    mode_block[0x25] = fi.a_size;       /* reserved mask == alpha when there is
                                         * one: a 32bpp resource with an alpha
                                         * channel needs it named */
    mode_block[0x26] = 24;
    put_dword(mode_block + 0x28, shadow_phys);       /* the linear framebuffer */
    mode_block[0x34] = (u8)((u32)m->w * 4);          /* LinBytesPerScanLine */
    mode_block[0x35] = (u8)(((u32)m->w * 4) >> 8);
    mode_block[0x38] = fi.r_size;
    mode_block[0x39] = fi.r_pos;
    mode_block[0x3A] = fi.g_size;
    mode_block[0x3B] = fi.g_pos;
    mode_block[0x3C] = fi.b_size;
    mode_block[0x3D] = fi.b_pos;
    mode_block[0x3E] = fi.a_size;
    mode_block[0x3F] = 24;
    put_dword(mode_block + 0x40, 0);                 /* max pixel clock: none */
}

/* ------------------------------------------------------------------ *
 * set mode (4F02)
 * ------------------------------------------------------------------ */
static int mode_set(u16 num)
{
    int i;
    const vbe_mode *m = 0;
    u32 need;

    for (i = 0; i < NMODES; i++)
        if (modes[i].num == num)
            m = &modes[i];
    if (!m)
        return -1;

    need = (u32)m->w * m->h * 4;
    if (need > shadow_len) {
        if (dbg_level) {
            dbg_puts("VGPU: mode ");
            dbg_hex16(num);
            dbg_puts(" needs ");
            dbg_dec(need / 1024);
            dbg_puts(" KB but the shadow is ");
            dbg_dec(shadow_len / 1024);
            dbg_nl();
        }
        return -1;
    }

    /* a new resource per mode: the old one is unreferenced first, so the
     * device's memory does not grow with every mode change */
    if (res_id) {
        vgpu_flush(res_id, 0, 0, mode_w, mode_h);
        vgpu_unref(res_id);
        res_id = 0;
    }

    cur_mode = num;                     /* present() needs a mode to work
                                         * from, and it runs below */
    mode_w = m->w;
    mode_h = m->h;
    stride = (u32)m->w * (fi.bpp / 8);
    frame_len = stride * m->h;
    banks = (u16)((frame_len + win_size - 1) / win_size);
    if (!banks)
        banks = 1;
    bank = 0;

    res_id = res_seq++;
    if (vgpu_res_create_2d(res_id, fmt, mode_w, mode_h) < 0) {
        dbg_puts("VGPU: the device refused the resource\n");
        res_id = 0;
        return -1;
    }
    if (vgpu_attach_backing(res_id, shadow_phys, shadow_len) < 0) {
        dbg_puts("VGPU: the device refused the backing memory\n");
        res_id = 0;
        return -1;
    }
    if (vgpu_set_scanout(res_id, 0, 0, mode_w, mode_h) < 0) {
        dbg_puts("VGPU: the device refused the scanout\n");
        return -1;
    }

    flat_fill(shadow_phys, 0, frame_len);
    dirty_all();
    window_load();
    present();                          /* the host sees the cleared screen */

    build_mode_info(num);
    if (dbg_level) {
        dbg_puts("VGPU: mode ");
        dbg_hex16(num);
        dbg_puts(" = ");
        dbg_dec(mode_w);
        dbg_putc('x');
        dbg_dec(mode_h);
        dbg_putc('x');
        dbg_dec(fi.bpp);
        dbg_puts(" banks=");
        dbg_dec(banks);
        dbg_puts(" resource=");
        dbg_dec(res_id);
        dbg_nl();
    }
    return 0;
}

/* ------------------------------------------------------------------ *
 * the INT 10h handler
 *
 * Returns 1 when the call is ours, 0 to let the previous handler have it.
 * The contract with dos/gpu/vgpu_int.asm: decide *before* writing anything to
 * the register block, because a "not ours" answer is followed by the stub
 * restoring the caller's registers from that same block.
 * ------------------------------------------------------------------ */
int __cdecl vbe_hook(void)
{
    u16 ax = v_r_ax, bx = v_r_bx, cx = v_r_cx, dx = v_r_dx;
    u8  fn = (u8)(ax >> 8);
    u8  sub = (u8)(ax & 0xFF);

    if (fn != 0x4F)
        return 0;

    switch (sub) {
    case 0x00:                          /* controller information */
        build_ctrl();
        vbe_put(v_r_di, 512, ctrl_block);
        v_r_ax = 0x004F;
        return 1;

    case 0x01:                          /* mode information */
        build_mode_info(cx);
        vbe_put(v_r_di, 256, mode_block);
        v_r_ax = 0x004F;
        return 1;

    case 0x02:                          /* set mode */
        /* bit 14 asks for the linear framebuffer (we always offer one), bit
         * 15 asks not to clear - which matters for a new resource: the host's
         * copy is undefined until we transfer one */
        if (mode_set((u16)(bx & 0x3FFF)) == 0) {
            v_r_ax = 0x004F;
            return 1;
        }
        /* a mode this driver does not publish: the *previous* handler may
         * well have it (on this rig the virtio-vga video BIOS has a full VBE
         * mode list of its own), and on a machine with a real VGA that is
         * where 320x200x8 lives.  Chain the call: the VGA BIOS sets its mode
         * and its own display takes over, and the next present puts our
         * resource back (see present_rect). */
        stale = 1;
        return 0;

    case 0x03:                          /* get mode */
        v_r_bx = cur_mode;
        v_r_ax = 0x004F;
        return 1;

    case 0x04:                          /* save/restore state */
    case 0x09:                          /* palette data */
        /* the VGA BIOS owns those two: we have no state to save beyond the
         * device's, and a palette means nothing in a direct colour mode.
         * Chained, deliberately, and without touching the block. */
        return 0;

    case 0x05:                          /* display window control */
        {
            u8 wfn = (u8)(bx >> 8);

            if (wfn == 0x00 || wfn == 0x02) {       /* set window A (or B) */
                if (!window_set(dx))
                    v_r_ax = 0x004F;
                else
                    v_r_ax = 0x034F;
                return 1;
            }
            if (wfn == 0x01 || wfn == 0x03) {       /* get window A (or B) */
                v_r_dx = bank;
                v_r_ax = 0x004F;
                return 1;
            }
            v_r_ax = 0x014F;
            return 1;
        }

    case 0x06:                          /* logical scan line length */
        if ((u8)(bx & 0xFF) == 0x00) {  /* get */
            v_r_bx = (u16)stride;
            v_r_cx = (u16)stride;
            v_r_dx = (u16)(win_size / stride);
            v_r_ax = 0x004F;
        } else {
            /* a virtual width we do not have: the program can fall back to
             * the mode's own stride, and the rect it presents is what we
             * support */
            v_r_ax = 0x014F;
        }
        return 1;

    case 0x07:                          /* display start (a flip, to us) */
        if ((u8)(bx & 0xFF) == 0x00) {
            present();
            v_r_ax = 0x004F;
        } else {
            v_r_cx = 0;
            v_r_dx = 0;
            v_r_ax = 0x004F;
        }
        return 1;

    case 0x08:                          /* DAC palette format */
        if ((u8)(bx & 0xFF) == 0x00) {
            v_r_ax = 0x004F;            /* setting it is a no-op for us */
        } else {
            v_r_bx = (u16)((bx & 0xFF00) | 8);
            v_r_ax = 0x004F;
        }
        return 1;

    case 0x0A:                          /* protected-mode interface */
        /* there is none: a DOS extender asking for it has to fall back to
         * real mode calls, which is exactly what 0x014F means */
        v_r_ax = 0x014F;
        return 1;

    case 0x15:                          /* DDC / EDID */
        if ((u8)(bx & 0xFF) == 0x00) {
            v_r_bx = (u16)((bx & 0xFF00) | 0x03);   /* DDC1 + DDC2 supported */
            v_r_ax = 0x004F;
            return 1;
        }
        if ((u8)(bx & 0xFF) == 0x01 && edid_ok && (cx & 0xFF) == 0) {
            vbe_put(v_r_di, 128, edid_buf);
            v_r_ax = 0x004F;
            return 1;
        }
        return 0;                       /* the VGA BIOS's monitor, if any */

    case 0xF0:                          /* present now */
        window_flush();
        if (!have_dirty)
            dirty_all();
        present();
        v_r_ax = 0x004F;
        return 1;

    case 0xF1:                          /* the driver's own state */
        info_block.magic = VBE_IF_MAGIC;
        info_block.version = VBE_IF_VERSION;
        info_block.ok = 1;
        info_block.mode = cur_mode;
        info_block.width = mode_w;
        info_block.height = mode_h;
        info_block.bpp = fi.bpp;
        info_block.stride = stride;
        info_block.lfb_phys = shadow_phys;
        info_block.back_phys = shadow_phys;
        info_block.back_len = shadow_len;
        info_block.engine = vgpu.engine;
        info_block.modern = vgpu.modern;
        info_block.scanouts = vgpu.scanouts;
        info_block.capsets = vgpu.capsets;
        info_block.f_virgl = vgpu.f_virgl;
        info_block.f_edid = vgpu.f_edid;
        info_block.f_blob = vgpu.f_blob;
        info_block.f_uuid = vgpu.f_uuid;
        info_block.f_ctx_init = vgpu.f_ctx_init;
        info_block.disp_w = vgpu.disp_w;
        info_block.disp_h = vgpu.disp_h;
        copy_bytes(info_block.capset_id, vgpu.capset_id, 16);
        copy_bytes(info_block.capset_ver, vgpu.capset_ver, 16);
        copy_bytes(info_block.capset_size, vgpu.capset_size, 16);
        info_block.win_seg = win_seg;
        info_block.win_size = win_size;
        info_block.bank = bank;
        info_block.banks = banks;
        info_block.sync = sync_ticks;
        info_block.res_id = res_id;
        info_block.fmt = fmt;
        info_block.cmds = vgpu.cmds;
        info_block.errors = vgpu.errors;
        info_block.presents = presents;
        vbe_put(v_r_di, (u16)sizeof(vbe_if), &info_block);
        v_r_ax = 0x004F;
        return 1;

    case 0xF2:                          /* present a rectangle */
        window_flush();
        present_rect(cx, dx, v_r_si, v_r_di);
        v_r_ax = 0x004F;
        return 1;

    default:
        /* a VBE function we do not implement - including 0x0B and 0x0C
         * (pixel clock, VBE 3.0) - is answered the way VBE says: "not
         * supported", so the program knows to use the real-mode calls */
        v_r_ax = 0x014F;
        return 1;
    }
}

/* the tick: present whatever is dirty, at most every v_sync ticks.
 *
 * This runs inside the timer interrupt (see dos/gpu/vgpu_int.asm: the stub
does its work *first* and hands the untouched interrupt frame to the previous
handler afterwards), with interrupts off and on the driver's own stack - so
the work here has to be bounded and must not wait for anything that needs an
interrupt.  It is the one place in the pack where a device request is issued
from an interrupt, and that is safe for the same reason it is safe in the INT
10h path: the control queue is polled, never interrupt-driven. */
static u16 sync_count;
static u32 tick_logged;                 /* how many ticks have been logged */

void __cdecl vbe_tick(void)
{
    if (!sync_ticks)
        return;
    if (++sync_count < sync_ticks)
        return;
    sync_count = 0;
    /* the first few ticks say "the hook is alive" at the normal log level; the
     * running commentary is for DBG (it is one COM1 line per present, and it
     * comes out of an interrupt handler) */
    if (dbg_level && (tick_logged < 3 || dbg_level >= 2)) {
        tick_logged++;
        dbg_puts("VGPU: tick presents=");
        dbg_dec(presents);
        dbg_puts(" dirty=");
        dbg_dec((u32)have_dirty);
        dbg_nl();
    }
    window_flush();
    present();
}

/* ------------------------------------------------------------------ *
 * memory: a contiguous, page aligned buffer above 1 MB
 *
 * INT 15h E820 is the portable answer to "where is there usable RAM": the
 * buffer has to be *contiguous* (one RESOURCE_ATTACH_BACKING entry) and page
 * aligned (the device refuses anything else), and the top of the largest
 * usable block above 1 MB is where nothing else lives.  DOS itself cannot
 * describe such a buffer - it has no API that hands out extended memory *with
 * an address* - so this is the documented way a DOS display driver takes a
 * framebuffer, and LFB= overrides it when the machine's memory map is odd.
 * ------------------------------------------------------------------ */
/* the framebuffer hunt, and the fallback order matters:
 *
 *   1. E820, 24-byte entries - the modern map, one entry per region;
 *   2. E820, 20-byte entries - the same call as an older BIOS or a memory
 *      manager expects to see it;
 *   3. E801 - two numbers, implemented by essentially everything.
 *
 * The order is not academic: on this rig (QEMU 10 + SeaBIOS + FreeDOS 1.3)
 * E820 sets the carry on the *first* call for both entry sizes - `E820TEST`
 * prints `call 1 on the first entry` - while E801 answers immediately
 * (`1-16 MB 15360 KB`).  Which of the three answered is part of the driver's
 * log, because "the firmware has no usable memory above 1 MB" and "my map
 * reader is broken" are very different statements and a display driver that
 * cannot tell them apart is not diagnosable.
 */
static u16 mem_method;                  /* 1 = E820/24, 2 = E820/20, 3 = E801 */

static u32 mem_scan(u32 want)
{
    u32 best_base = 0, best_end = 0;
    u16 len_i;

    for (len_i = 0; len_i < 2 && !best_end; len_i++) {
        u16 buflen = len_i ? 20 : 24;
        u16 code = 0;
        u16 guard = 0;
        u32 cont = 0;

        for (;;) {
            u32 base, len, type;

            if (guard++ > 64)           /* a BIOS that never ends its list */
                break;
            code = e820_next_n(&cont, e820_buf, buflen);
            if (code)
                break;
            base = (u32)e820_buf[0] | ((u32)e820_buf[1] << 8) |
                   ((u32)e820_buf[2] << 16) | ((u32)e820_buf[3] << 24);
            len  = (u32)e820_buf[8] | ((u32)e820_buf[9] << 8) |
                   ((u32)e820_buf[10] << 16) | ((u32)e820_buf[11] << 24);
            type = (u32)e820_buf[16] | ((u32)e820_buf[17] << 8) |
                   ((u32)e820_buf[18] << 16) | ((u32)e820_buf[19] << 24);
            if (dbg_level >= 2) {
                dbg_puts("VGPU: e820 ");
                dbg_hex32(base);
                dbg_putc('+');
                dbg_hex32(len);
                dbg_puts(" type ");
                dbg_dec(type);
                dbg_nl();
            }
            if (type != 1 || base < 0x100000UL)
                continue;
            if (len > (best_end - best_base))
                best_base = base, best_end = base + len;
            if (!cont)
                break;
        }
        if (best_end) {
            mem_method = (u16)(len_i + 1);
            if (dbg_level) {
                dbg_puts("VGPU: memory map: E820 with ");
                dbg_dec((u32)buflen);
                dbg_puts(" byte entries\n");
            }
        } else if (dbg_level) {
            dbg_puts("VGPU: E820 with ");
            dbg_dec((u32)buflen);
            dbg_puts(" byte entries answered ");
            dbg_dec((u32)code);
            dbg_puts(" on the ");
            dbg_dec((u32)(guard > 1 ? guard - 1 : 1));
            dbg_puts("th entry\n");
        }
    }

    if (!best_end) {
        u32 kb1 = 0, kb2 = 0;

        if (e801(&kb1, &kb2) == 0) {
            mem_method = 3;
            if (dbg_level) {
                dbg_puts("VGPU: memory map: E801, 1-16 MB ");
                dbg_dec(kb1);
                dbg_puts(" KB, above 16 MB ");
                dbg_dec(kb2);
                dbg_puts(" KB\n");
            }
            /* the two blocks E801 describes: [1 MB, 1 MB + kb1) and
             * [16 MB, 16 MB + kb2).  Both are candidates; the larger one
             * wins, and the *top* of it is taken below */
            if (kb1 > kb2) {
                best_base = 0x100000UL;
                best_end = 0x100000UL + kb1 * 1024UL;
            } else if (kb2) {
                best_base = 0x1000000UL;
                best_end = 0x1000000UL + kb2 * 1024UL;
            }
        }
    }

    if (best_end < best_base + want)
        return 0;
    /* the top of the block, 4 KB aligned down */
    best_base = (best_end - want) & 0xFFFFF000UL;
    if (best_base < 0x100000UL)
        return 0;
    return best_base;
}

/* prove the memory is really there and really ours: write a pattern, read it
 * back, and check both the start and the last dword - which also catches an
 * A20 gate that is off (then the second write lands on top of the first) */
static int mem_verify(u32 base, u32 len)
{
    flat_fill(base, 0xA5, len);
    if (mm_rd8(base) != 0xA5)
        return -1;
    if (mm_rd8(base + len - 1) != 0xA5)
        return -1;
    flat_fill(base, 0x5A, 16);
    if (mm_rd8(base) != 0x5A)
        return -1;
    if (mm_rd8(base + 16) != 0xA5)
        return -1;
    flat_fill(base, 0, len);
    return 0;
}

/* ------------------------------------------------------------------ *
 * install
 * ------------------------------------------------------------------ */
static u16 residency;                   /* paragraphs to keep */

static u16 resident_paras(void)
{
    u16 psp = dos_getpsp();
    u32 top = v_ss_sp_lin() + 0x200;
    u32 keep = (top >> 4) - psp;

    if (keep < 0x100)
        keep = 0x100;
    if (keep > 0xFFF0UL)
        keep = 0xFFF0UL;
    return (u16)keep;
}

static void tsr(void)
{
    dregs r;

    residency = resident_paras();
    zero_bytes(&r, (u16)sizeof(r));
    r.ax = 0x4A00;
    r.es = dos_getpsp();
    r.bx = residency;
    dos_int21(&r);
    zero_bytes(&r, (u16)sizeof(r));
    r.ax = 0x3100;
    r.dx = residency;
    dos_int21(&r);
}

/* the command line, straight out of the PSP */
static u16 cmd_byte(u16 off)
{
    return (u16)lin_getb(((u32)dos_getpsp() << 4) + off);
}

/* returns 0 when the option is one we know */
/* a decimal number after the `=' of a NAME=<n> option (tok[0..3] is the name,
 * tok[4] the `=', the digits start at tok[5]), or 0 when there is none.  The
 * first version started at tok[4], so every option read zero and SYNC=3 was
 * silently the same as no SYNC at all */
static u32 dec_at(const char *tok)
{
    u32 v = 0;
    u16 i = 5;

    while (tok[i] >= '0' && tok[i] <= '9') {
        v = v * 10 + (u32)(tok[i] - '0');
        i++;
    }
    return v;
}

/* a hex number after the `=' of a NAME=<hex> option, or 0 when there is none */
static u32 hex_at(const char *tok)
{
    u32 v = 0;
    u16 i = 5;

    for (;;) {
        u8 c = (u8)cmpi(tok[i]);
        u8 d;

        if (c >= '0' && c <= '9')
            d = (u8)(c - '0');
        else if (c >= 'A' && c <= 'F')
            d = (u8)(c - 'A' + 10);
        else
            break;
        v = (v << 4) | d;
        i++;
    }
    return v;
}

static int opt_is(const char *tok, const char *name)
{
    u16 i;

    for (i = 0; name[i]; i++)
        if (cmpi(tok[i]) != name[i])
            return 0;
    return tok[i] == '=' || tok[i] == 0;
}

static int do_option(const char *tok)
{
    if (opt_is(tok, "LFB")) {
        shadow_phys = hex_at(tok);
        return 1;
    }
    if (opt_is(tok, "SIZE")) {
        u32 kb = dec_at(tok);

        if (kb >= 256) {
            shadow_len = kb * 1024;
            return 1;
        }
        return 0;
    }
    if (opt_is(tok, "SYNC")) {
        sync_ticks = (u16)dec_at(tok);
        return 1;
    }
    if (opt_is(tok, "3D")) {
        want_3d = 1;
        return 1;
    }
    if (opt_is(tok, "DBG")) {
        dbg_level = 2;
        return 1;
    }
    if (opt_is(tok, "QUIET")) {
        dbg_level = 0;
        return 1;
    }
    return 0;
}

static void parse_cmdline(void)
{
    u16 len = (u16)lin_getb(((u32)dos_getpsp() << 4) + 0x80);
    u16 i = 1;
    char tok[24];

    while (i <= len) {
        u16 n = 0;

        while (i <= len && cmd_byte((u16)(0x80 + i)) == ' ')
            i++;
        while (i <= len && cmd_byte((u16)(0x80 + i)) != ' ' && n < 23) {
            tok[n++] = (char)cmd_byte((u16)(0x80 + i));
            i++;
        }
        tok[n] = 0;
        if (n && !do_option(tok)) {
            dbg_puts("VGPU: unknown option \"");
            dbg_puts(tok);
            dbg_puts("\"\n");
        }
    }
}

int main(void)
{
    u16 off10 = 0, seg10 = 0, off08 = 0, seg08 = 0;
    u16 win_paras;

    my_ds = seg_ds();
    v_set_dseg();
    v_set_cs();
    dbg_setup(0x3F8);
    dbg_level = 1;
    shadow_phys = 0;
    shadow_len = 4UL * 1024UL * 1024UL;
    sync_ticks = 0;

    dbg_puts("\nVGPU: virtio-gpu as a DOS VBE display driver\n");

    parse_cmdline();

    /* --- the unreal-mode window first: our framebuffer is above 1 MB, and
     * so are the device's own configuration windows, so this driver needs it
     * whatever the transport turns out to be */
    if (flat_init() < 0) {
        dbg_puts("VGPU: the unreal-mode window does not work here "
                 "(a V86 task: EMM386/DPMI)\n");
        dos_exit(1);
        return 1;
    }

    /* --- the window: a 64 KB DOS block, then 32 KB if that is all there is.
     * dos_alloc() counts paragraphs, win_size is in bytes - a 0x1000 paragraph
     * block is 0x10000 bytes, and getting that wrong is how the first version
     * reported a 4 KB VBE window to the world */
    win_paras = dos_alloc(0x1000);              /* 0x1000 paragraphs = 64 KB */
    if (win_paras) {
        win_size = 0x10000UL;
    } else {
        win_paras = dos_alloc(0x0800);          /* 0x0800 paragraphs = 32 KB */
        if (win_paras) {
            win_size = 0x8000UL;
            dbg_puts("VGPU: only a 32 KB window is available\n");
        }
    }
    if (!win_paras) {
        dbg_puts("VGPU: no DOS memory for the VBE window\n");
        dos_exit(1);
        return 1;
    }
    win_seg = win_paras;

    /* --- the transport: virtio-gpu is modern-only in QEMU, and its windows
     * are in a memory BAR, so the unreal-mode switch has to work here */
    vdev_scan();
    gdev = vdev_find_type(VTYPE_GPU, 0);
    if (!gdev) {
        dbg_puts("VGPU: no virtio-gpu device\n");
        dos_exit(1);
        return 1;
    }
    if (vgpu_attach(gdev, (int)want_3d) < 0) {
        dbg_puts("VGPU: the device did not come up\n");
        dos_exit(1);
        return 1;
    }
    vgpu_dump();

    /* --- the pixel format: try the 32-bit layouts in turn.  QEMU's 2D path
     * takes the first three or four; the order is "the one whose memory bytes
     * are B,G,R,X first", because that is what every VESA program expects from
     * a 32bpp mode */
    {
        static const u32 try_fmt[5] = {
            VGPU_FMT_B8G8R8X8_UNORM, VGPU_FMT_X8R8G8B8_UNORM,
            VGPU_FMT_B8G8R8A8_UNORM, VGPU_FMT_A8R8G8B8_UNORM,
            VGPU_FMT_R8G8B8X8_UNORM
        };
        u32 i;
        int got = 0;

        for (i = 0; i < 5 && !got; i++) {
            if (vgpu_res_create_2d(0x7FFF0000UL + i, try_fmt[i], 640, 480) == 0) {
                vgpu_unref(0x7FFF0000UL + i);
                got = 1;
                fmt = try_fmt[i];
            }
        }
        if (!got) {
            dbg_puts("VGPU: the device took none of the 32bpp formats\n");
            dos_exit(1);
            return 1;
        }
        if (vgpu_fmt(fmt, &fi) < 0) {
            dbg_puts("VGPU: unknown format\n");
            dos_exit(1);
            return 1;
        }
        dbg_puts("VGPU: pixel format ");
        dbg_dec(fmt);
        dbg_puts(" (");
        dbg_dec(fi.bpp);
        dbg_puts("bpp, red@");
        dbg_dec(fi.r_pos);
        dbg_puts(" green@");
        dbg_dec(fi.g_pos);
        dbg_puts(" blue@");
        dbg_dec(fi.b_pos);
        dbg_puts(")\n");
    }

    /* --- the framebuffer: the top of the largest usable E820 block, or the
     * address the command line named */
    if (!shadow_phys) {
        u32 want = shadow_len;

        shadow_phys = mem_scan(want);
        if (!shadow_phys) {
            dbg_puts("VGPU: no room above 1 MB for a ");
            dbg_dec(shadow_len / 1024);
            dbg_puts(" KB framebuffer; pass LFB=<hex> SIZE=<kb>\n");
            dos_exit(1);
            return 1;
        }
    }
    if (mem_verify(shadow_phys, shadow_len) < 0) {
        dbg_puts("VGPU: the framebuffer memory at ");
        dbg_hex32(shadow_phys);
        dbg_puts(" does not read back\n");
        dos_exit(1);
        return 1;
    }
    dbg_puts("VGPU: framebuffer at ");
    dbg_hex32(shadow_phys);
    dbg_puts(" (");
    dbg_dec(shadow_len / 1024);
    dbg_puts(" KB) from map method ");
    dbg_dec((u32)mem_method);
    dbg_puts(", window at ");
    dbg_hex16(win_seg);
    dbg_nl();

    /* --- the EDID, if the device has one: 4F15 is then a real answer */
    {
        u16 got = 0;

        if (vgpu_edid(edid_buf, (u16)sizeof(edid_buf), &got) == 0 && got >= 128) {
            edid_ok = 1;
            dbg_puts("VGPU: EDID from the host (");
            dbg_dec((u32)got);
            dbg_puts(" bytes)\n");
        }
    }

    /* --- the first mode, so the machine is showing *our* framebuffer even
     * before a program asks for one */
    build_mode_info(0x140);
    if (mode_set(0x140) < 0) {
        dbg_puts("VGPU: could not set the default mode\n");
        dos_exit(1);
        return 1;
    }

    /* --- the vectors.  INT 10h always; the timer (INT 08h) only when SYNC
     * asked for it - a driver that presents only when asked has no business
     * in the timer chain, and every hook that is not there is a hook that
     * cannot break somebody else's */
    dos_getvect(0x10, &seg10, &off10);
    if (sync_ticks)
        dos_getvect(0x08, &seg08, &off08);
    v_set_old(off10, seg10, off08, seg08);
    dbg_puts("VGPU: INT 10h was at ");
    dbg_hex16(seg10);
    dbg_putc(':');
    dbg_hex16(off10);
    if (sync_ticks) {
        dbg_puts(", INT 08h at ");
        dbg_hex16(seg08);
        dbg_putc(':');
        dbg_hex16(off08);
        dbg_puts(" (tick presents every ");
        dbg_dec((u32)sync_ticks);
        dbg_puts(" ticks)");
    } else {
        dbg_puts(" (no tick presents: SYNC=0)");
    }
    dbg_nl();

    dos_setvect(0x10, seg_cs(), (u16)(u32)&vbe_stub);
    if (sync_ticks)
        dos_setvect(0x08, seg_cs(), (u16)(u32)&vtick_stub);
    v_set_flags(1, sync_ticks);         /* the stub starts answering */

    dbg_puts("VGPU: modes");
    {
        int i;
        for (i = 0; i < NMODES; i++) {
            u32 need = (u32)modes[i].w * modes[i].h * 4;
            dbg_putc(' ');
            dbg_hex16(modes[i].num);
            dbg_putc('=');
            dbg_dec(modes[i].w);
            dbg_putc('x');
            dbg_dec(modes[i].h);
            if (need > shadow_len)
                dbg_puts("(too big)");
        }
    }
    dbg_nl();
    /* read the hooks back: a driver that installs one should never assume
     * the write landed, and on this rig INT 10h is shared (the VGA BIOS is
     * below us in the chain) */
    {
        u16 o10 = 0, s10 = 0, o08 = 0, s08 = 0;

        dos_getvect(0x10, &s10, &o10);
        dbg_puts("VGPU: vector 10 read back ");
        dbg_hex16(s10);
        dbg_putc(':');
        dbg_hex16(o10);
        dbg_puts(", ours ");
        dbg_hex16(seg_cs());
        dbg_putc(':');
        dbg_hex16((u16)(u32)&vbe_stub);
        if (sync_ticks) {
            dos_getvect(0x08, &s08, &o08);
            dbg_puts("; 08 read back ");
            dbg_hex16(s08);
            dbg_putc(':');
            dbg_hex16(o08);
            dbg_puts(", ours ");
            dbg_hex16(seg_cs());
            dbg_putc(':');
            dbg_hex16((u16)(u32)&vtick_stub);
        }
        dbg_nl();
    }

    dbg_puts("VGPU: resident (INT 10h VBE, banked window), ");
    dbg_dec((u32)resident_paras());
    dbg_puts(" paragraphs kept\n");
    dbg_puts("VGPU: installed\n");

    tsr();
    return 0;                           /* not reached */
}
