/*
 * vnet_drv.c - VNET.SYS: virtio-net as a packet driver for DOS.
 *
 * The device side lives in dos/common/vnet.c (attach, tx, rx post/poll); this
 * file is the DOS wrapper:
 *
 *   - a character device ("VNET$") so DOS keeps the driver resident, with the
 *     usual strategy/interrupt pair that only has to handle INIT;
 *   - the PC/TCP ("Crynwr") packet driver API on INT 0x60, whose handler is
 *     the assembly stub in vnet_hdr.asm (it starts with "jmp short" + the
 *     "PKT DRVR" signature, as the spec requires, and it saves the caller's
 *     register set into a frame this file reads and writes);
 *   - receive: the BIOS user timer tick (INT 0x1C) polls the receive queue at
 *     ~18 Hz and upcalls the client's receiver() twice per frame (once to ask
 *     for a buffer, once to say the copy is done), exactly as the spec
 *     describes.  There is no interrupt from the card: polling from INT 0x1C
 *     needs no EOI handling and works even where the firmware never
 *     programmed the PCI interrupt router.
 *
 * Implemented functions: driver_info, access_type, release_type, send_pkt,
 * terminate, get_address, reset_interface, get_parameters, set_rcv_mode,
 * get_rcv_mode, get_statistics.  Everything else answers BAD_COMMAND.
 */
#include "v9x.h"
#include "virtio.h"
#include "dosdev.h"

#define PKT_INT             0x60
#define PKT_CLASS           1           /* DIX Ethernet */
#define PKT_TYPE            0x00FF      /* "virtio-net" (unregistered) */
#define PKT_NUMBER          0
#define PKT_VERSION         0x0109
#define PKT_NAME            "virtio-net"
#define PKT_MTU             1500
#define PKT_FRAME_MAX       1514
#define VNET_HDR            10
#define RXB_SIZE            (VNET_HDR + PKT_FRAME_MAX)
#define MAX_HANDLES         10

/* error codes from the spec */
#define E_BAD_HANDLE        1
#define E_NO_CLASS          2
#define E_NO_TYPE           3
#define E_NO_NUMBER         4
#define E_BAD_TYPE          5
#define E_NO_MULTICAST      6
#define E_CANT_TERMINATE    7
#define E_BAD_MODE          8
#define E_NO_SPACE          9
#define E_TYPE_INUSE        10
#define E_BAD_COMMAND       11
#define E_CANT_SEND         12
#define E_BAD_ADDRESS       14

typedef struct {
    u16 ax, bx, cx, dx, si, di, es, flags;
} dregs;

/* the assembly side */
extern dregs pkt_regs;              /* caller's register frame */
extern u16   pkt_caller_ds;         /* caller's DS (send_pkt/access_type) */
extern u16   i1c_old_off, i1c_old_seg;
extern u16   net_req_off, net_req_seg;
extern void __cdecl tick_int1c_entry(void);
extern void __cdecl pkt_int60_entry(void);  /* INT 0x60 handler */
extern void __cdecl pkt_upcall(u16 rseg, u16 roff, u16 handle, u16 flag,
                               u16 len, u16 bseg, u16 boff,
                               u16 *out_es, u16 *out_di);

u16 my_ds;

static int net_bring_up(void);

static vdev_t *net;
static u16 arena_seg;              /* resident memory kept for the two queues */
static u32 arena_bytes;
static u8  rxb[RXB_SIZE];
static u8  rx_posted;

typedef struct {
    u16 used;
    u16 type;
    u16 typelen;
    u16 r_off, r_seg;
} handle_t;

static handle_t handles[MAX_HANDLES];
static u16 rcv_mode = 3;
static u16 st_in, st_out, st_bin, st_bout, st_err, st_lost;

/* the get_parameters() structure: packed, 14 bytes */
static struct {
    u8  major_rev;
    u8  minor_rev;
    u8  length;
    u8  addr_len;
    u16 mtu;
    u16 multicast_aval;
    u16 rcv_bufs;
    u16 xmt_bufs;
    u16 int_num;
} params;

/* ------------------------------------------------------------------ *
 * device request handler (the only command we care about is INIT)
 * ------------------------------------------------------------------ */
static u8  rh8(rmaddr h, u16 off);
static u16 rh16(rmaddr h, u16 off);
static void rh_set8(rmaddr h, u16 off, u8 v);
static void rh_setptr(rmaddr h, u16 off, u16 seg, u16 o);

static u8 rh8(rmaddr h, u16 off)  { return rm_getb(h, off); }

/* the INIT request carries the CONFIG.SYS command line in RH_BPBLIST */
static int config_has_init(rmaddr h, const char *word)
{
    rmaddr c = RMK(rh16(h, (u16)(RH_BPBLIST + 2)), rh16(h, RH_BPBLIST));
    u16 i, j, n = str_len(word);

    if (RM_IS_NULL(c) || !n)
        return 0;
    for (i = 0; i < 120; i++) {
        for (j = 0; j < n; j++) {
            u8 a = rm_getb(c, (u16)(i + j));
            if (!a || cmpi((char)a) != cmpi(word[j]))
                break;
        }
        if (j == n)
            return 1;
        if (!rm_getb(c, i))
            break;
    }
    return 0;
}

static void rh_done_(rmaddr h)
{
    rm_put16(h, RH_STATUS, (u16)(ST_DONE));
}
static u16 rh16(rmaddr h, u16 off) { return rm_get16(h, off); }
static void rh_set8(rmaddr h, u16 off, u8 v) { rm_put8(h, off, v); }
static void rh_setptr(rmaddr h, u16 off, u16 seg, u16 o)
{
    rm_put16(h, off, o);
    rm_put16(h, (u16)(off + 2), seg);
}

extern u8 resident_end;

static int net_bring_up(void)
{
    vdev_t *v;
    u16 arena_seg, alloc_seg, alloc_paras;
    u32 arena_bytes;
    int i;

    vdev_scan();
    v = vdev_find_type(VTYPE_NET, 0);
    if (!v) {
        dbg_puts("VNET: no virtio-net function found\n");
        return -1;
    }
    if (vdev_setup(v, (1UL << VNET_F_MAC) | (1UL << VNET_F_STATUS)) != 0)
        return -1;

    /* the two queue regions live in the extra resident memory the driver
     * reserved for itself at INIT time (see net_dos_request): asking DOS for
     * a block later, while a client is running, hands back memory that is
     * inside the client's own program block - writing rings there kills the
     * calling program */
    {
        u32 num = 1024UL;
        u32 used_off = (18UL * num + 6UL + 4095UL) & ~4095UL;
        u32 region = used_off + 4UL + 8UL * num;

        arena_bytes = 2UL * region + 0x3000UL;      /* + page align slack */
        arena_seg = (u16)(my_ds + (u16)(((u16)(u32)&resident_end + 15) / 16));
    }
    vq_set_arena(arena_seg, arena_bytes);
    if (dbg_level) {
        dbg_puts("VNET: arena ");
        dbg_hex16(arena_seg);
        dbg_puts(" bytes ");
        dbg_dec((u16)(arena_bytes >> 10));
        dbg_puts("K\n");
    }

    if (vnet_attach(v)) {
        dbg_puts("VNET: attach failed\n");
        return -1;
    }
    vdev_ready(v);
    net = v;

    params.major_rev = 1;
    params.minor_rev = 9;
    params.length = 14;
    params.addr_len = 6;
    params.mtu = PKT_MTU + 14;
    params.multicast_aval = 0;
    params.rcv_bufs = 0;
    params.xmt_bufs = 0;
    params.int_num = 0;             /* polled from INT 0x1C */

    for (i = 0; i < MAX_HANDLES; i++)
        handles[i].used = 0;

    /* first receive buffer */
    if (vnet_rx_post(v, RMK(my_ds, (u16)(u32)rxb)) == 0)
        rx_posted = 1;

    if (dbg_level) {
        dbg_puts("VNET: mac ");
        for (i = 0; i < 6; i++) {
            dbg_hex8(v->mac[i]);
            if (i < 5) dbg_putc(':');
        }
        dbg_puts(" link ");
        dbg_dec(v->link_up);
        dbg_puts(" int 0x");
        dbg_hex8(PKT_INT);
        dbg_nl();
    }
    return 0;
}

static u8 net_installed;

/* INT 0x60 and INT 0x1C are installed at CONFIG.SYS time; the card itself is
 * brought up on the first API call instead.  DOS memory taken during
 * CONFIG.SYS processing cannot be trusted (see the note in
 * dos/common/vq.c), whereas the same allocation made later, from a client's
 * context once the system is up, is fine. */
static void install_handlers(void)
{
    u16 seg = 0, off = 0;

    dos_setvect(PKT_INT, my_ds, (u16)(u32)pkt_int60_entry);
    dos_getvect(0x1C, &seg, &off);
    i1c_old_seg = seg;
    i1c_old_off = off;
    dos_setvect(0x1C, my_ds, (u16)(u32)tick_int1c_entry);
}

static int ensure_up(void)
{
    if (net)
        return 0;
    if (!net_installed)
        return -1;
    return net_bring_up();
}

void __cdecl net_dos_request(void)
{
    rmaddr h = RMK(net_req_seg, net_req_off);
    u8 cmd = rh8(h, RH_CMD);

    if (cmd == CMD_INIT) {
        my_ds = seg_cs();
        dbg_level = 0;
        if (config_has_init(h, "DEBUG")) {
            dbg_setup(0x3F8);
            dbg_level = 1;
            if (config_has_init(h, "DEBUG2"))
                dbg_level = 2;
        }
        dbg_puts("\nVNET: virtio-net packet driver for DOS\n");

        /* Reserve the queue memory as part of our own resident block: the
         * INIT response's end address is what DOS shrinks us to, so pointing
         * it past the image keeps that memory ours (and page aligned slots
         * can be carved out of it). */
        {
            u32 num = 1024UL;
            u32 used_off = (18UL * num + 6UL + 4095UL) & ~4095UL;
            u32 region = used_off + 4UL + 8UL * num;
            u16 img_paras = (u16)(((u16)(u32)&resident_end + 15) / 16);
            u16 arena_paras;

            arena_bytes = 2UL * region + 0x3000UL;      /* + page align slack */
            arena_paras = (u16)((arena_bytes + 15UL) / 16UL);
            arena_seg = (u16)(my_ds + img_paras);
            net_installed = 1;
            install_handlers();
            rh_set8(h, RH_NUNITS, 0);
            rh_setptr(h, RH_ENDADDR, (u16)(my_ds + img_paras + arena_paras), 0);
            rh_done_(h);
            if (dbg_level) {
                dbg_puts("VNET: resident, image ");
                dbg_dec(img_paras);
                dbg_puts(" para, arena ");
                dbg_hex16(arena_seg);
                dbg_puts(" ");
                dbg_dec((u16)(arena_bytes >> 10));
                dbg_puts("K, packet driver at INT 0x60\n");
            }
        }
        return;
    }
    /* anything else: succeed quietly, we are not a data path */
    rm_put16(h, RH_STATUS, (u16)(ST_DONE));
}

/* ------------------------------------------------------------------ *
 * packet driver API
 * ------------------------------------------------------------------ */
static void err(dregs *f, u16 code)
{
    f->flags |= 1;                          /* carry */
    f->dx = (u16)((f->dx & 0x00FF) | (u16)(code << 8));
}

static void ok(dregs *f)
{
    f->flags &= (u16)~1;
}

static int handle_index(u16 bx)
{
    if (bx < 1 || bx > MAX_HANDLES)
        return -1;
    if (!handles[bx - 1].used)
        return -1;
    return (int)(bx - 1);
}

static void do_driver_info(dregs *f)
{
    f->bx = PKT_VERSION;
    f->cx = (u16)((PKT_CLASS << 8) | PKT_NUMBER);
    f->dx = PKT_TYPE;
    f->si = (u16)(u32)PKT_NAME;
    f->ax = (u16)((f->ax & 0xFF00) | 2);    /* basic + extended */
    ok(f);
}

static void do_access_type(dregs *f)
{
    u16 i;
    u8 need_len = (u8)f->cx;
    u16 type = 0;

    if ((u8)f->ax != PKT_CLASS) { err(f, E_NO_CLASS); return; }
    if (need_len > 8 || need_len < 2) { err(f, E_BAD_TYPE); return; }

    /* the type is in the caller's DS:SI */
    type = (u16)(((u16)rm_getb(RMK(pkt_caller_ds, f->si), 0) << 8) |
                 (u16)rm_getb(RMK(pkt_caller_ds, (u16)(f->si + 1)), 0));

    for (i = 0; i < MAX_HANDLES; i++)
        if (handles[i].used && handles[i].type == type &&
            handles[i].typelen == (u16)need_len) {
            err(f, E_TYPE_INUSE);
            return;
        }
    for (i = 0; i < MAX_HANDLES; i++)
        if (!handles[i].used) {
            handles[i].used = 1;
            handles[i].type = type;
            handles[i].typelen = (u16)need_len;
            handles[i].r_seg = f->es;       /* receiver ES:DI */
            handles[i].r_off = f->di;
            f->ax = (u16)(i + 1);
            ok(f);
            return;
        }
    err(f, E_NO_SPACE);
}

static void do_release_type(dregs *f)
{
    int i = handle_index(f->bx);

    if (i < 0) { err(f, E_BAD_HANDLE); return; }
    handles[i].used = 0;
    ok(f);
}

static void do_send_pkt(dregs *f)
{
    rmaddr frame = RMK(pkt_caller_ds, f->si);
    u16 len = f->cx;

    if (!net || !len || len > PKT_FRAME_MAX) { err(f, E_CANT_SEND); return; }
    if (vnet_tx(net, frame, len)) {
        st_err++;
        err(f, E_CANT_SEND);
        return;
    }
    st_out++;
    st_bout += len;
    if (dbg_level >= 2) {
        dbg_puts("  tx ");
        dbg_dec(len);
        dbg_puts(" ok\n");
    }
    ok(f);
}

static void do_get_address(dregs *f)
{
    u16 i;

    if (handle_index(f->bx) < 0) { err(f, E_BAD_HANDLE); return; }
    if (f->cx < 6) { err(f, E_NO_SPACE); return; }
    for (i = 0; i < 6; i++)
        lin_putb(phys_of(f->es, (u16)(f->di + i)), net ? net->mac[i] : 0);
    f->cx = 6;
    ok(f);
}

static void do_reset_interface(dregs *f)
{
    if (handle_index(f->bx) < 0) { err(f, E_BAD_HANDLE); return; }
    ok(f);
}

static void do_get_parameters(dregs *f)
{
    f->di = (u16)(u32)&params;
    f->es = my_ds;
    ok(f);
}

static void do_set_rcv_mode(dregs *f)
{
    u16 mode = f->cx;

    if (handle_index(f->bx) < 0) { err(f, E_BAD_HANDLE); return; }
    if (mode < 1 || mode > 6) { err(f, E_BAD_MODE); return; }
    rcv_mode = mode;
    ok(f);
}

static void do_get_rcv_mode(dregs *f)
{
    if (handle_index(f->bx) < 0) { err(f, E_BAD_HANDLE); return; }
    f->ax = rcv_mode;
    ok(f);
}

static void do_get_statistics(dregs *f)
{
    static u16 st[14];

    if (handle_index(f->bx) < 0) { err(f, E_BAD_HANDLE); return; }
    zero_bytes(st, (u16)sizeof(st));
    st[0] = st_in;      /* packets_in  (lo) */
    st[2] = st_out;     /* packets_out */
    st[4] = st_bin;     /* bytes_in */
    st[6] = st_bout;    /* bytes_out */
    st[8] = st_err;     /* errors_in */
    st[10] = st_err;    /* errors_out */
    st[12] = st_lost;   /* packets_lost */
    f->si = (u16)(u32)st;
    ok(f);
}

void __cdecl pkt_dispatch(void)
{
    dregs *f = &pkt_regs;
    u8 fn = (u8)(f->ax >> 8);

    if (!net && ensure_up() != 0) {
        err(f, E_BAD_COMMAND);
        return;
    }
    if (dbg_level >= 2) {
        dbg_puts("  pkt fn ");
        dbg_dec(fn);
        dbg_puts(" frame ");
        dbg_hex16((u16)(u32)&pkt_regs);
        dbg_nl();
    }

    switch (fn) {
    case 0x01: do_driver_info(f); break;
    case 0x02: do_access_type(f); break;
    case 0x03: do_release_type(f); break;
    case 0x04: do_send_pkt(f); break;
    case 0x05: err(f, E_CANT_TERMINATE); break;
    case 0x06: do_get_address(f); break;
    case 0x07: do_reset_interface(f); break;
    case 0x0A: do_get_parameters(f); break;
    case 0x14: do_set_rcv_mode(f); break;
    case 0x15: do_get_rcv_mode(f); break;
    case 0x18: do_get_statistics(f); break;
    default:   err(f, E_BAD_COMMAND); break;
    }
    if (dbg_level >= 2) {
        dregs *chk = (dregs *)&pkt_regs;
        dbg_puts("  pkt out ax=");
        dbg_hex16(chk->ax);
        dbg_puts(" bx=");
        dbg_hex16(chk->bx);
        dbg_puts(" fl=");
        dbg_hex16(chk->flags);
        dbg_nl();
    }
}

/* ------------------------------------------------------------------ *
 * receive: one frame per timer tick
 * ------------------------------------------------------------------ */
static void deliver(handle_t *h, rmaddr fr, u16 len)
{
    u16 bes = 0, boff = 0;
    u16 handle = (u16)((h - &handles[0]) + 1);

    if (dbg_level >= 2) {
        dbg_puts("  upcall0 ");
        dbg_hex16(h->r_seg);
        dbg_putc(':');
        dbg_hex16(h->r_off);
        dbg_puts(" len ");
        dbg_dec(len);
        dbg_nl();
    }
    pkt_upcall(h->r_seg, h->r_off, handle, 0, len, my_ds,
               (u16)(u32)&rxb[0], &bes, &boff);
    if (dbg_level >= 2) {
        dbg_puts("  buf ");
        dbg_hex16(bes);
        dbg_putc(':');
        dbg_hex16(boff);
        dbg_nl();
    }
    if (!bes && !boff) {
        st_lost++;
        return;                             /* client has no buffer */
    }
    lin_copy(phys_of(bes, boff), phys_of(fr.seg, fr.off), len);
    if (dbg_level >= 2)
        dbg_puts("  upcall1\n");
    pkt_upcall(h->r_seg, h->r_off, handle, 1, len, bes, boff, &bes, &boff);
    if (dbg_level >= 2)
        dbg_puts("  upcall1 done\n");
    st_in++;
    st_bin += len;
}

void __cdecl pkt_tick(void)
{
    rmaddr fr;
    u16 len, type, i;
    static u16 tick_count;

    tick_count++;
    if (!net || !rx_posted)
        return;
    {
        int rl = vnet_rx_poll(net);

        if (!rl) {
            if (dbg_level >= 2 && (tick_count % 20) == 0) {
                dbg_puts("  tick ");
                dbg_dec(tick_count);
                dbg_nl();
            }
            return;
        }
        if (rl < 0) {
            /* a completion that carried no frame: the used entry is consumed,
             * so this buffer is ours again and has to be posted before
             * anything else can arrive (see vnet_rx_poll) */
            if (vnet_rx_post(net, RMK(my_ds, (u16)(u32)rxb)) == 0)
                rx_posted = 1;
            else
                rx_posted = 0;
            return;
        }
        len = (u16)rl;
    }
    if (dbg_level >= 2) {
        dbg_puts("  rx ");
        dbg_dec(len);
        dbg_nl();
    }
    rx_posted = 0;
    if (len > PKT_FRAME_MAX)
        len = PKT_FRAME_MAX;
    fr = RMK(my_ds, (u16)(u32)&rxb[0]);   /* header lives in its own buffer */

    type = (u16)(((u16)rm_getb(fr, 12) << 8) | (u16)rm_getb(fr, 13));
    if (dbg_level >= 2) {
        dbg_puts("  type ");
        dbg_hex16(type);
        for (i = 0; i < MAX_HANDLES; i++) {
            if (!handles[i].used)
                continue;
            dbg_puts(" h");
            dbg_dec((u16)(i + 1));
            dbg_putc('=');
            dbg_hex16(handles[i].type);
            dbg_putc('/');
            dbg_dec(handles[i].typelen);
            dbg_puts(" at ");
            dbg_hex16(handles[i].r_seg);
            dbg_putc(':');
            dbg_hex16(handles[i].r_off);
        }
        dbg_nl();
    }
    for (i = 0; i < MAX_HANDLES; i++) {
        if (!handles[i].used)
            continue;
        if (handles[i].typelen == 2 && handles[i].type != type)
            continue;                       /* other ethertype */
        deliver(&handles[i], fr, len);
    }
    if (vnet_rx_post(net, RMK(my_ds, (u16)(u32)rxb)) == 0)
        rx_posted = 1;
}
