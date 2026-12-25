/*
 * vaspi_drv.c - VASPI.SYS: an ASPI manager over virtio-scsi.
 *
 * ASPI is the pass-through layer DOS programs use to reach a SCSI device no
 * driver of theirs covers: a scanner, a tape, a CD writer, a low level disk
 * tool with its own CDBs.  The manager is the thing that owns the host
 * adapter; a *module* (a disk driver, a CD driver, an application) builds an
 * SRB - a SCSI Request Block, the CDB plus the buffer it moves plus the
 * status fields - and hands it to the manager.
 *
 * This file is the manager's C half.  The interface itself (the device name,
 * the IOCTL that returns the entry point, the entry point's stack handling)
 * is in dos/scsi/vaspi_hdr.asm, because the IOCTL is a device driver's job and
 * the entry point has to accept the client's calling convention; what is here
 * is the SRB dispatch, and every command goes through
 * scsi_passthru() - the same chain, the same poll, the same sense and
 * unit-attention retry the block and CD drivers use.  There is no second
 * transport implementation to keep in step.
 *
 * What it does not pretend to do:
 *
 *   - Abort and reset are refused rather than reported as done.  Every command
 *     here completes before the entry point returns (the pack's polled-I/O
 *     rule), so there is never an SRB to abort; and a virtio-scsi device reset
 *     is the control queue's task management function, which this driver does
 *     not set up.  SC_ABORT_SRB therefore answers SS_ABORT_FAIL and
 *     SC_RESET_DEV answers SS_ERR with HASTAT_PHASE_ERR, both with a log line.
 *     A client that gets SS_COMP for a reset it did not get is worse off than
 *     one that gets told.
 *   - Posting/callbacks are not supported: SRB_POSTING and SRB_EVENT_NOTIFY
 *     are ignored, which is safe because the SRB is complete already when the
 *     entry point returns (a client that polls SRB_Status finds it done, and
 *     that is what the polling loop does).
 *   - One host adapter per virtio-scsi controller.  There is no bus to rescan
 *     that would find anything a driver reset did not, but SC_RESCAN_SCSI_BUS
 *     re-runs the device probe and answers SS_COMP.
 *
 * The SRB layouts are Adaptec's, as published in "ASPI for Win32" and in The
 * Programmer's Guide to SCSI (listings 7-6, 7-8, 7-10); the 16-bit SRB has
 * the same field order and the same offsets as the 32-bit one, because every
 * pointer in it is four bytes either way.
 */
#include "v9x.h"
#include "virtio.h"
#include "dosdev.h"

#define V9X_TAG "VASPI: "

#define ASPI_HA_MAX     8               /* host adapters (= controllers) */

/* ---- SRB: the common header (offsets, not a struct) -------------------- */
#define SRB_CMD         0               /* u8  ASPI command code */
#define SRB_STATUS      1               /* u8  out: status */
#define SRB_HAID        2               /* u8  host adapter */
#define SRB_FLAGS       3               /* u8  in: flags */
#define SRB_HDR_RSVD    4               /* dword, must be 0 */

/* SC_HA_INQUIRY */
#define SRB_HA_COUNT    8
#define SRB_HA_SCSI_ID  9
#define SRB_HA_MANAGER  10              /* 16 bytes */
#define SRB_HA_IDENT    26              /* 16 bytes */
#define SRB_HA_UNIQUE   42              /* 16 bytes */

/* SC_GET_DEV_TYPE */
#define SRB_GD_TARGET   8
#define SRB_GD_LUN      9
#define SRB_GD_TYPE     10

/* SC_EXEC_SCSI_CMD */
#define SRB_EX_TARGET   8
#define SRB_EX_LUN      9
#define SRB_EX_BUFLEN   12              /* dword in/out */
#define SRB_EX_BUFPTR   16              /* far: offset, then segment */
#define SRB_EX_SENSELEN 20
#define SRB_EX_CDBLEN   21
#define SRB_EX_HASTAT   22              /* out */
#define SRB_EX_TARGSTAT 23              /* out */
#define SRB_EX_POSTPROC 24              /* far */
#define SRB_EX_RSVD2    28              /* 20 bytes */
#define SRB_EX_CDB      48              /* 16 bytes */
#define SRB_EX_SENSE    64              /* 16 bytes */

/* ---- SRB_Cmd ----------------------------------------------------------- */
#define SC_HA_INQUIRY       0x00
#define SC_GET_DEV_TYPE     0x01
#define SC_EXEC_SCSI_CMD    0x02
#define SC_ABORT_SRB        0x03
#define SC_RESET_DEV        0x04
#define SC_SET_HA_INFO      0x05
#define SC_GET_DISK_INFO    0x06
#define SC_RESCAN_SCSI_BUS  0x07
#define SC_GETSET_TIMEOUTS  0x08

/* ---- SRB_Status -------------------------------------------------------- */
#define SS_PENDING          0x00
#define SS_COMP             0x01
#define SS_ABORTED          0x02
#define SS_ABORT_FAIL       0x03
#define SS_ERR              0x04
#define SS_INVALID_CMD      0x80
#define SS_INVALID_HA       0x81
#define SS_NO_DEVICE        0x82
#define SS_INVALID_SRB      0xE0

/* ---- SRB_Flags --------------------------------------------------------- */
#define SRB_POSTING         0x01
#define SRB_RESIDUAL        0x04
#define SRB_DIR_IN          0x08
#define SRB_DIR_OUT         0x10
#define SRB_EVENT_NOTIFY    0x40

/* ---- SRB_HaStat -------------------------------------------------------- */
#define HASTAT_OK           0x00
#define HASTAT_TIMEOUT      0x09
#define HASTAT_CMD_TIMEOUT  0x0B
#define HASTAT_BUS_RESET    0x0E
#define HASTAT_PARITY       0x0F
#define HASTAT_SEL_TO       0x11
#define HASTAT_DO_DU        0x12
#define HASTAT_BUS_FREE     0x13
#define HASTAT_PHASE_ERR    0x14

u16 my_ds;

/* from vaspi_hdr.asm */
extern u16 aspi_req_off, aspi_req_seg;
extern u16 aspi_srboff, aspi_srbseg;
extern u8  resident_end;
extern u8  aspi_header;
extern u8  aspi_entry;              /* the entry point, in vaspi_hdr.asm */

/* where each host adapter's controller is in the vdev table */
static u8  ha_dev[ASPI_HA_MAX];
static u8  n_ha;

static rmaddr srb;

/* ---- SRB accessors (the SRB is in the client's segment) ---------------- */
static u8  sb(u16 off)                  { return rm_getb(srb, off); }
static u16 sw(u16 off)                 { return rm_get16(srb, off); }
static u32 sl(u16 off)
{
    return (u32)rm_get16(srb, off) | ((u32)rm_get16(srb, (u16)(off + 2)) << 16);
}
static void s_set8(u16 off, u8 v)       { rm_put8(srb, off, v); }
static void s_set16(u16 off, u16 v)     { rm_put16(srb, off, v); }
static void s_set32(u16 off, u32 v)
{
    rm_put16(srb, off, (u16)v);
    rm_put16(srb, (u16)(off + 2), (u16)(v >> 16));
}
static void s_put(u16 off, const char *src, u16 len)
{
    u16 i;

    for (i = 0; i < len; i++)
        rm_put8(srb, (u16)(off + i), (u8)src[i]);
}

static vdev_t *ha_vdev(u8 haid)
{
    if (haid >= n_ha)
        return 0;
    return vdev_get(ha_dev[haid]);
}

/* ------------------------------------------------------------------ *
 * the SRB commands
 * ------------------------------------------------------------------ */
static u16 cmd_ha_inquiry(void)
{
    vdev_t *v = ha_vdev(sb(SRB_HAID));

    if (!v)
        return SS_INVALID_HA;
    s_set8(SRB_HA_COUNT, n_ha);
    s_set8(SRB_HA_SCSI_ID, 7);          /* the initiator ID a virtio host sees */
    s_put(SRB_HA_MANAGER, "virtio9x VASPI  ", 16);
    s_put(SRB_HA_IDENT, "virtio-scsi     ", 16);
    /* HA_Unique: bytes 0-1 the buffer alignment mask (0 = none), bytes 4-7
     * the maximum transfer length in bytes.  Everything else stays 0, which
     * the spec defines as "no requirement" / reserved. */
    s_set16(SRB_HA_UNIQUE, 0);
    s_set32((u16)(SRB_HA_UNIQUE + 4), 0xFFFFUL);
    return SS_COMP;
}

static u16 cmd_get_dev_type(void)
{
    vdev_t *v = ha_vdev(sb(SRB_HAID));
    u8 inq[36];
    scsi_result res;

    if (!v)
        return SS_INVALID_HA;
    if (scsi_test_unit_ready(v, sb(SRB_GD_TARGET), sb(SRB_GD_LUN), &res))
        return SS_ERR;
    if (res.status != 0)
        return SS_NO_DEVICE;
    if (scsi_inquiry(v, sb(SRB_GD_TARGET), sb(SRB_GD_LUN), inq))
        return SS_ERR;
    s_set8(SRB_GD_TYPE, (u8)(inq[0] & 0x1F));
    return SS_COMP;
}

static u16 cmd_exec_scsi(void)
{
    u8 haid = sb(SRB_HAID);
    vdev_t *v = ha_vdev(haid);
    u8 cdb[16];
    u8 cdblen = sb(SRB_EX_CDBLEN);
    u8 flags = sb(SRB_FLAGS);
    u32 len = sl(SRB_EX_BUFLEN);
    u32 phys;
    rmaddr buf;
    u8 dir = SCSI_DIR_NONE;
    scsi_result res;
    u16 i;
    int rc;

    if (!v)
        return SS_INVALID_HA;
    if (cdblen < 1 || cdblen > 16)
        return SS_INVALID_SRB;
    for (i = 0; i < cdblen; i++)
        cdb[i] = sb((u16)(SRB_EX_CDB + i));

    buf.off = sw(SRB_EX_BUFPTR);
    buf.seg = sw((u16)(SRB_EX_BUFPTR + 2));
    phys = rm_phys(buf.seg, buf.off);

    if (flags & SRB_DIR_IN)
        dir = SCSI_DIR_IN;
    else if (flags & SRB_DIR_OUT)
        dir = SCSI_DIR_OUT;

    if (!len) {
        buf = RMK(0, 0);
        dir = SCSI_DIR_NONE;
    } else {
        /* The buffer has to be one physically contiguous run for the device
         * to be given one address.  A real mode buffer is, up to 1 MB; past
         * that (or past the end of conventional memory) the request is
         * refused rather than truncated: a pass-through that moves *some* of
         * the data and says SS_COMP is the failure mode this check exists to
         * make impossible. */
        if (dir == SCSI_DIR_NONE)
            return SS_INVALID_SRB;
        if (phys >= 0x100000UL || len > 0x100000UL - phys) {
            if (dbg_level)
                dbg_puts(V9X_TAG "SRB buffer outside real memory, refused\n");
            s_set8(SRB_EX_HASTAT, HASTAT_PHASE_ERR);
            return SS_ERR;
        }
    }

    rc = scsi_passthru(v, sb(SRB_EX_TARGET), sb(SRB_EX_LUN),
                       cdb, cdblen, buf, len, dir, &res);
    if (rc) {
        /* the virtio device itself refused the request (its response byte is
         * in the low bits of rc) - the command never ran on the bus */
        if (dbg_level) {
            dbg_puts(V9X_TAG "exec rc=");
            dbg_dec((u16)rc);
            dbg_nl();
        }
        s_set8(SRB_EX_HASTAT, HASTAT_BUS_FREE);
        s_set8(SRB_EX_TARGSTAT, 0);
        return SS_ERR;
    }

    s_set8(SRB_EX_TARGSTAT, res.status);
    if (flags & SRB_RESIDUAL)
        s_set32(SRB_EX_BUFLEN, (u32)res.residual_0 |
                                ((u32)res.residual_1 << 8) |
                                ((u32)res.residual_2 << 16) |
                                ((u32)res.residual_3 << 24));

    /* the sense area lives at the end of the SRB: never write past what the
     * client said it allocated there */
    if (res.status) {
        u8 want = sb(SRB_EX_SENSELEN);
        u8 have = res.sense_len;

        if (want > have)
            want = have;
        if (want > 16)
            want = 16;
        for (i = 0; i < want; i++)
            s_set8((u16)(SRB_EX_SENSE + i), res.sense[i]);
        s_set8(SRB_EX_HASTAT, HASTAT_OK);
        return SS_ERR;                  /* the target said CHECK CONDITION */
    }
    s_set8(SRB_EX_HASTAT, HASTAT_OK);
    return SS_COMP;
}

static u16 cmd_rescan(void)
{
    u8 i;

    /* re-probe the targets of the controller this SRB names: the only thing a
     * rescan could find here is a target that was not answering a moment ago */
    for (i = 0; i < n_ha; i++) {
        vdev_t *v = vdev_get(ha_dev[i]);
        u8 t;

        if (!v)
            continue;
        if (sb(SRB_HAID) < ASPI_HA_MAX && sb(SRB_HAID) != i)
            continue;
        for (t = 0; t < 8; t++) {
            scsi_result res;

            (void)scsi_test_unit_ready(v, t, 0, &res);
        }
    }
    return SS_COMP;
}

/* ------------------------------------------------------------------ *
 * the entry point's C half (called from vaspi_hdr.asm with DS = CS)
 * ------------------------------------------------------------------ */
/* the asm entry stub calls this; __cdecl so the symbol is _aspi_run, which
 * is the name the stub's `call` resolves to */
u16 __cdecl aspi_run(void);
u16 __cdecl aspi_run(void)
{
    u16 st;

    my_ds = seg_cs();
    srb = RMK(aspi_srbseg, aspi_srboff);

    if (dbg_level >= 2) {
        dbg_puts("  srb cmd ");
        dbg_dec(sb(SRB_CMD));
        dbg_puts(" ha ");
        dbg_dec(sb(SRB_HAID));
        dbg_nl();
    }

    /* The command is in flight now, and a client's polling loop is the
     * documented way to wait for it; the entry point completes it before it
     * returns, so the poll sees SS_COMP on its first test. */
    s_set8(SRB_STATUS, SS_PENDING);

    switch (sb(SRB_CMD)) {
    case SC_HA_INQUIRY:
        st = cmd_ha_inquiry();
        break;

    case SC_GET_DEV_TYPE:
        st = cmd_get_dev_type();
        break;

    case SC_EXEC_SCSI_CMD:
        st = cmd_exec_scsi();
        break;

    case SC_RESCAN_SCSI_BUS:
        st = cmd_rescan();
        break;

    case SC_ABORT_SRB:
        /* nothing is ever pending (every command is complete before the entry
         * point returns), so there is no SRB to abort and SS_ABORT_FAIL is
         * the true answer */
        st = SS_ABORT_FAIL;
        break;

    case SC_RESET_DEV:
        /* a virtio-scsi device reset is the control queue's task management
         * function, and this driver sets up only the request queue - so the
         * command is refused (with the host adapter status the spec has for
         * "the adapter could not carry it out") instead of answered */
        dbg_puts(V9X_TAG "SC_RESET_DEV: refused (no control queue)\n");
        s_set8(SRB_EX_HASTAT, HASTAT_PHASE_ERR);
        st = SS_ERR;
        break;

    default:
        st = SS_INVALID_CMD;
        break;
    }

    s_set8(SRB_STATUS, (u8)st);
    return st;
}

/* ------------------------------------------------------------------ *
 * init and the device requests
 * ------------------------------------------------------------------ */
static u8 rh8(rmaddr h, u16 off)                { return rm_getb(h, off); }
static u16 rh16(rmaddr h, u16 off)              { return rm_get16(h, off); }
static void rh_set8(rmaddr h, u16 off, u8 v)    { rm_put8(h, off, v); }
static void rh_set16(rmaddr h, u16 off, u16 v)  { rm_put16(h, off, v); }
static void rh_setptr(rmaddr h, u16 off, u16 seg, u16 o)
{
    rm_put16(h, off, o);
    rm_put16(h, (u16)(off + 2), seg);
}
static void rh_done(rmaddr h, u16 status)       { rm_put16(h, RH_STATUS, status); }
static void rh_fail(rmaddr h, u8 err)           { rh_done(h, (u16)(ST_ERROR | ST_DONE | err)); }

static int config_has(rmaddr cfg, const char *word)
{
    u16 p, w;

    for (p = 0; p < 120; p++) {
        if (!rm_getb(cfg, p))
            return 0;
        for (w = 0; word[w]; w++) {
            if (cmpi((char)rm_getb(cfg, (u16)(p + w))) != cmpi(word[w]))
                break;
            if (!word[w + 1])
                return 1;
        }
    }
    return 0;
}

static void drv_init(rmaddr h)
{
    rmaddr cfg = RMK(rh16(h, RH_BPBLIST + 2), rh16(h, RH_BPBLIST));
    u16 ver = dos_version();
    u16 img_paras, arena_paras, arena_seg;
    u32 arena_bytes, region, used_off, num = 1024UL;
    int i;

    my_ds = seg_cs();
    dbg_port = 0;
    dbg_level = 0;
    if (config_has(cfg, "DEBUG")) {
        dbg_setup(0x3F8);
        dbg_level = 1;
        if (config_has(cfg, "DEBUG2"))
            dbg_level = 2;
    }

    dbg_puts("\n" V9X_TAG "ASPI manager for virtio-scsi, for DOS\n");
    dbg_puts(V9X_TAG "dos ");
    dbg_dec((ver >> 8) & 0xFF);
    dbg_putc('.');
    dbg_dec(ver & 0xFF);
    dbg_nl();

    vdev_scan();

    /* count the controllers first: the ring memory for one request queue each
     * has to be in place before the first queue is set up */
    for (i = 0; i < vdev_count() && n_ha < ASPI_HA_MAX; i++) {
        vdev_t *v = vdev_get(i);

        if (v->type == VTYPE_SCSI)
            ha_dev[n_ha++] = (u8)i;
    }

    used_off = (18UL * num + 6UL + 4095UL) & ~4095UL;
    region = used_off + 4UL + 8UL * num;
    arena_bytes = region * (u32)(n_ha ? n_ha : 1) + 0x3000UL;
    img_paras = (u16)(((u16)(u32)&resident_end + 15) / 16);
    arena_paras = (u16)((arena_bytes + 15UL) / 16UL);
    arena_seg = (u16)(my_ds + img_paras);
    vq_set_arena(arena_seg, arena_bytes);

    for (i = 0; i < (int)n_ha; i++) {
        vdev_t *v = vdev_get(ha_dev[i]);

        dbg_puts(V9X_TAG "host adapter ");
        dbg_dec(i);
        dbg_puts(": virtio-scsi ");
        dbg_dec(v->bus); dbg_putc(':'); dbg_dec(v->dev); dbg_putc('.');
        dbg_dec(v->fn);
        dbg_puts(" io=");
        dbg_hex16(v->iobase);
        dbg_nl();
        if (vdev_setup(v, 0) != 0 || scsi_attach(v)) {
            dbg_puts(V9X_TAG "controller refused, dropped\n");
            n_ha = (u8)i;
            break;
        }
        vdev_ready(v);
    }

    /* a character device's INIT reply carries no unit count (MS-DOS makes
     * this call and expects 0) */
    rh_set8(h, RH_NUNITS, 0);
    rh_done(h, ST_DONE);

    if (!n_ha) {
        dbg_puts(V9X_TAG "no virtio-scsi controller, driver dropped\n");
        rh_setptr(h, RH_ENDADDR, my_ds, 0);
        return;
    }
    dbg_puts(V9X_TAG "");
    dbg_dec(n_ha);
    dbg_puts(" host adapter(s), device SCSIMGR$\n");
    rh_setptr(h, RH_ENDADDR, (u16)(my_ds + img_paras + arena_paras), 0);
}

/* The one IOCTL this driver answers.  A client's INT 21h AX=4402h arrives
 * here as command 3 with the four byte buffer as the transfer address, and
 * what it wants back is the entry point address (offset, then segment). */
static void do_ioctl_in(rmaddr h)
{
    rmaddr buf = RMK(rh16(h, (u16)(RH_XFER + 2)), rh16(h, RH_XFER));
    u16 count = rh16(h, RH_COUNT);

    if (count < 4) {
        rh_fail(h, E_LENGTH);
        return;
    }
    rm_put16(buf, 0, (u16)(u32)&aspi_entry);
    rm_put16(buf, 2, my_ds);
    rh_done(h, ST_DONE);
}

static void drv_request(rmaddr h)
{
    u8 cmd = rh8(h, RH_CMD);

    if (dbg_level >= 2) {
        dbg_puts("  req cmd ");
        dbg_dec(cmd);
        dbg_nl();
    }

    switch (cmd) {
    case CMD_INIT:
        drv_init(h);
        return;

    case CMD_IOCTLIN:
        do_ioctl_in(h);
        return;

    case CMD_OPEN:
    case CMD_CLOSE:
    case CMD_IOCTLOUT:
    case CMD_IFLUSH:
    case CMD_OFLUSH:
        rh_done(h, ST_DONE);
        return;

    default:
        rh_fail(h, E_CMD);
        return;
    }
}

void __cdecl aspi_dos_request(void);
void __cdecl aspi_dos_request(void)
{
    my_ds = seg_cs();
    drv_request(RMK(aspi_req_seg, aspi_req_off));
}
