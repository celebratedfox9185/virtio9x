/*
 * aspitest.c (ASPITEST.EXE) - the client half of the ASPI test.
 *
 * It connects to VASPI.SYS the way the documentation says a client does, and
 * then drives the SRB interface:
 *
 *   1. open the manager's device by name and IOCTL-read (INT 21h AX=4402h)
 *      the four bytes of its entry point;
 *   2. HA_INQUIRY (SC_HA_INQUIRY) - the host adapter count and the manager's
 *      identity strings.  Run twice, once with each word order of the far
 *      pointer on the stack: the entry point accepts either, and this is what
 *      says so;
 *   3. GET_DEV_TYPE (SC_GET_DEV_TYPE) for target 0 - is there a device?;
 *   4. EXECUTE SCSI COMMAND (SC_EXEC_SCSI_CMD) with an INQUIRY CDB, reading
 *      the vendor and product strings out of the device's own answer - the
 *      pass-through path, end to end;
 *   5. EXECUTE with an out of range host adapter - SS_INVALID_HA, i.e. the
 *      manager says no rather than touching the wrong controller.
 *
 * Everything the manager returns is read out of the SRB, which is the only
 * channel an ASPI client has.
 */
#include "v9x.h"
#include "dosdev.h"

/* the DOS call frame used by asm16.asm's dos_int21() */
typedef struct {
    u16 ax, bx, cx, dx, si, di, es, flags;
} dregs;

void __cdecl dos_int21(dregs *frame);

/* asm16.asm: our own data segment - the SRB has to live somewhere the
 * manager can reach it with a far pointer, and a static array in DGROUP is
 * exactly that */
extern u16 __cdecl seg_ds(void);

/* dos/tools/drvcall.asm */
extern u16 __cdecl aspi_send(u16 entry_off, u16 entry_seg,
                             u16 srb_off, u16 srb_seg, u16 style);

/* ---- the SRB, by offset (Adaptec's layout, see dos/scsi/vaspi_drv.c) ---- */
#define SRB_CMD         0
#define SRB_STATUS      1
#define SRB_HAID        2
#define SRB_FLAGS       3
#define SRB_HA_COUNT    8
#define SRB_HA_SCSI_ID  9
#define SRB_HA_MANAGER  10
#define SRB_HA_IDENT    26
#define SRB_GD_TARGET   8
#define SRB_GD_LUN      9
#define SRB_GD_TYPE     10
#define SRB_EX_TARGET   8
#define SRB_EX_LUN      9
#define SRB_EX_BUFLEN   12
#define SRB_EX_BUFPTR   16
#define SRB_EX_SENSELEN 20
#define SRB_EX_CDBLEN   21
#define SRB_EX_HASTAT   22
#define SRB_EX_TARGSTAT 23
#define SRB_EX_CDB      48
#define SRB_EX_SENSE    64

#define SS_COMP         0x01
#define SS_INVALID_HA   0x81

#define SC_HA_INQUIRY       0x00
#define SC_GET_DEV_TYPE     0x01
#define SC_EXEC_SCSI_CMD    0x02

#define SRB_DIR_IN      0x08

static u16  my_ds;
static u16  entry_off, entry_seg;
static u8   srb[80];
static u8   xbuf[64];
static char dev_name[9] = "SCSIMGR$";

/* ---- little accessors, in our own segment ------------------------------ */
static void sb(u16 off, u8 v)     { srb[off] = v; }
static void sw(u16 off, u16 v)   { srb[off] = (u8)v; srb[off + 1] = (u8)(v >> 8); }
static void sl(u16 off, u32 v)
{
    srb[off] = (u8)v;
    srb[off + 1] = (u8)(v >> 8);
    srb[off + 2] = (u8)(v >> 16);
    srb[off + 3] = (u8)(v >> 24);
}
/* the manager's strings are blank padded inside a fixed 16 byte field, so
 * print them without the padding */
static void put_str(u16 off, u16 len)
{
    u16 i, end = 0;

    for (i = 0; i < len; i++) {
        u8 c = srb[off + i];

        if (c > 32 && c < 127)
            end = (u16)(i + 1);
    }
    for (i = 0; i < end; i++) {
        u8 c = srb[off + i];

        dbg_putc((c >= 32 && c < 127) ? (char)c : '.');
    }
}

static void clear_srb(void)
{
    u16 i;

    for (i = 0; i < sizeof(srb); i++)
        srb[i] = 0;
}

static u16 run(u16 style)
{
    return aspi_send(entry_off, entry_seg, (u16)(u32)srb, my_ds, style);
}

/* ---- 1. the documented way to find the entry point --------------------- */
static int get_entry(void)
{
    dregs r;
    u16 handle;
    u8  ret[4];

    r.ax = 0x3D00;                  /* DOS open, read only */
    r.dx = (u16)(u32)dev_name;
    r.flags = 0;
    dos_int21(&r);
    if (r.flags & 1)
        return -1;
    handle = r.ax;

    r.ax = 0x4402;                  /* IOCTL read: four bytes, the address */
    r.bx = handle;
    r.cx = 4;
    r.dx = (u16)(u32)ret;
    r.flags = 0;
    dos_int21(&r);
    {
        int fail = (r.flags & 1) ? 1 : 0;

        r.ax = 0x3E00;              /* close (the handle is not needed again) */
        r.bx = handle;
        dos_int21(&r);
        if (fail)
            return -1;
    }
    entry_off = (u16)(ret[0] | (ret[1] << 8));
    entry_seg = (u16)(ret[2] | (ret[3] << 8));
    return 0;
}

int main(void);
int main(void)
{
    u16 st;
    u8  count = 0, type = 0;
    int ok_inquiry = 0, ok_style2 = 0, ok_type = 0, ok_exec = 0, ok_badha = 0;

    my_ds = seg_ds();
    dbg_setup(0x3F8);
    dbg_puts("ASPITEST: the ASPI manager, from a client\n");

    if (get_entry() < 0) {
        dbg_puts("ASPITEST: no ASPI manager (open \"SCSIMGR$\" failed)\n");
        dbg_puts("ASPIRESULT entry=0\n");
        dos_exit(1);
        return 1;
    }
    dbg_puts("ASPITEST: entry point ");
    dbg_hex16(entry_seg);
    dbg_putc(':');
    dbg_hex16(entry_off);
    dbg_nl();

    /* ---- HA_INQUIRY, both word orders ---- */
    clear_srb();
    sb(SRB_CMD, SC_HA_INQUIRY);
    sb(SRB_HAID, 0);
    st = run(0);
    dbg_puts("ASPITEST: HA_INQUIRY (stack, segment first) status ");
    dbg_hex8(srb[SRB_STATUS]);
    dbg_puts(" ha_count=");
    dbg_dec(srb[SRB_HA_COUNT]);
    dbg_nl();
    if (srb[SRB_STATUS] == SS_COMP && st == SS_COMP) {
        count = srb[SRB_HA_COUNT];
        dbg_puts("ASPITEST: manager \"");
        put_str(SRB_HA_MANAGER, 16);
        dbg_puts("\" adapter \"");
        put_str(SRB_HA_IDENT, 16);
        dbg_puts("\" scsi_id=");
        dbg_dec(srb[SRB_HA_SCSI_ID]);
        dbg_nl();
        ok_inquiry = 1;
    }

    clear_srb();
    sb(SRB_CMD, SC_HA_INQUIRY);
    sb(SRB_HAID, 0);
    st = run(1);
    dbg_puts("ASPITEST: HA_INQUIRY (stack, offset first) status ");
    dbg_hex8(srb[SRB_STATUS]);
    dbg_nl();
    if (srb[SRB_STATUS] == SS_COMP && st == SS_COMP &&
        srb[SRB_HA_COUNT] == count)
        ok_style2 = 1;

    /* ---- GET_DEV_TYPE for target 0 ---- */
    clear_srb();
    sb(SRB_CMD, SC_GET_DEV_TYPE);
    sb(SRB_HAID, 0);
    sb(SRB_GD_TARGET, 0);
    st = run(0);
    dbg_puts("ASPITEST: GET_DEV_TYPE 0:0 status ");
    dbg_hex8(srb[SRB_STATUS]);
    dbg_puts(" type ");
    dbg_dec(srb[SRB_GD_TYPE]);
    dbg_nl();
    if (srb[SRB_STATUS] == SS_COMP) {
        type = srb[SRB_GD_TYPE];
        ok_type = 1;
    }

    /* ---- EXECUTE SCSI COMMAND: an INQUIRY through the pass-through ---- */
    clear_srb();
    sb(SRB_CMD, SC_EXEC_SCSI_CMD);
    sb(SRB_HAID, 0);
    sb(SRB_FLAGS, SRB_DIR_IN);
    sb(SRB_EX_TARGET, 0);
    sb(SRB_EX_LUN, 0);
    sl(SRB_EX_BUFLEN, 36);
    sw(SRB_EX_BUFPTR, (u16)(u32)xbuf);
    sw((u16)(SRB_EX_BUFPTR + 2), my_ds);
    sb(SRB_EX_SENSELEN, 16);
    sb(SRB_EX_CDBLEN, 6);
    sb(SRB_EX_CDB, 0x12);           /* INQUIRY */
    sb((u16)(SRB_EX_CDB + 4), 36);
    st = run(0);
    dbg_puts("ASPITEST: EXEC_SCSI INQUIRY status ");
    dbg_hex8(srb[SRB_STATUS]);
    dbg_puts(" targstat ");
    dbg_hex8(srb[SRB_EX_TARGSTAT]);
    dbg_nl();
    if (srb[SRB_STATUS] == SS_COMP) {
        u16 i;

        dbg_puts("ASPITEST: vendor \"");
        for (i = 8; i < 16; i++)
            dbg_putc((xbuf[i] >= 32 && xbuf[i] < 127) ? (char)xbuf[i] : '.');
        dbg_puts("\" product \"");
        for (i = 16; i < 32; i++)
            dbg_putc((xbuf[i] >= 32 && xbuf[i] < 127) ? (char)xbuf[i] : '.');
        dbg_puts("\"\n");
        ok_exec = 1;
    }

    /* ---- EXECUTE with a host adapter that does not exist ---- */
    clear_srb();
    sb(SRB_CMD, SC_EXEC_SCSI_CMD);
    sb(SRB_HAID, 200);
    sb(SRB_FLAGS, SRB_DIR_IN);
    sb(SRB_EX_CDBLEN, 6);
    sb(SRB_EX_CDB, 0x12);
    st = run(0);
    if (srb[SRB_STATUS] == SS_INVALID_HA)
        ok_badha = 1;
    dbg_puts("ASPITEST: bad host adapter -> status ");
    dbg_hex8(srb[SRB_STATUS]);
    dbg_nl();

    dbg_puts("ASPIRESULT entry=1 inquiry=");
    dbg_dec((u16)ok_inquiry);
    dbg_puts(" order2=");
    dbg_dec((u16)ok_style2);
    dbg_puts(" adapters=");
    dbg_dec(count);
    dbg_puts(" devtype=");
    dbg_dec(ok_type);
    dbg_puts(" exec=");
    dbg_dec((u16)ok_exec);
    dbg_puts(" targettype=");
    dbg_dec(type);
    dbg_puts(" badha=");
    dbg_dec((u16)ok_badha);
    dbg_nl();
    dbg_puts("ASPITEST: done\n");
    dos_exit(0);
    return (ok_inquiry && ok_style2 && ok_type && ok_exec && ok_badha) ? 0 : 1;
}
