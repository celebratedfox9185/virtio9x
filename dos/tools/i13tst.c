/*
 * i13tst.c - the C half of the minimal INT 13h hook test driver.
 *
 * Structure of this test: a character device driver that does nothing except
 * install an INT 13h hook and report what arrives, so that the hook can be
 * debugged without any virtio code involved.  "XX" on the CONFIG.SYS line
 * puts it in claim mode (never chain), which is useful to separate "our stub
 * mangles the entry/exit" from "the chained call misbehaves".
 */
#include "v9x.h"
#include "dosdev.h"
#include "virtio.h"

extern u16 t_req_off, t_req_seg;
extern u16 t_i13_count;
extern u32 t_i13_old;
extern u8  t_resident_end;
extern void __cdecl t_int13_stub(void);
extern u16 t_entry_ss, t_entry_sp;
extern u16 t_last_ax, t_last_flags;
u16 my_ds;

void __cdecl tst_request(void);
int  __cdecl tst_i13(u16 fseg, u16 foff);

static u16 t_i13_seg, t_i13_off;
static u8  t_claim;

static u16 fr16(u16 off) { return rm_get16(RMK(t_i13_seg, t_i13_off), off); }

static void dump_call(u16 n)
{
    u16 k;

    if (n > 1) {
        dbg_puts("  (previous chain returned ax=");
        dbg_hex16(t_last_ax);
        dbg_puts(" flags=");
        dbg_hex16(t_last_flags);
        dbg_puts(")\n");
    }
    dbg_puts("  [i13 ");
    dbg_dec(n);
    dbg_puts("] frame:");
    for (k = 0; k <= 20; k += 2) {
        dbg_putc(' ');
        dbg_hex16(fr16(k));
    }
    dbg_puts("  entry-stack ");
    dbg_hex16(t_entry_ss);
    dbg_putc(':');
    dbg_hex16(t_entry_sp);
    dbg_putc(':');
    for (k = 0; k < 8; k++) {
        dbg_putc(' ');
        dbg_hex16(rm_get16(RMK(t_entry_ss, t_entry_sp), (u16)(k * 2)));
    }
    dbg_nl();
}

/* every INT 13h call: report the first few and let the stub chain it */
int __cdecl tst_i13(u16 fseg, u16 foff)
{
    t_i13_seg = fseg;
    t_i13_off = foff;
    t_i13_count++;
    if (t_i13_count <= 400 &&
        (t_i13_count <= 12 || (t_i13_count % 50) == 0))
        dump_call(t_i13_count);
    if (t_claim)
        return 1;                       /* debug: never chain */
    return 0;                           /* chain */
}

void __cdecl tst_request(void)
{
    rmaddr h = RMK(t_req_seg, t_req_off);
    u8 cmd = rm_getb(h, RH_CMD);
    u16 seg = 0, off = 0;

    my_ds = seg_cs();
    dbg_setup(0x3F8);

    if (cmd == CMD_INIT) {
        u16 cl = rm_get16(h, RH_BPBLIST);
        u16 cs_ = rm_get16(h, (u16)(RH_BPBLIST + 2));
        u16 p;

        for (p = 0; p < 80 && cl; p++) {
            if (rm_getb(RMK(cs_, cl), p) == 'X' &&
                rm_getb(RMK(cs_, cl), (u16)(p + 1)) == 'X') {
                t_claim = 1;
                break;
            }
        }
        dbg_puts("\nI13TEST: minimal INT 13h hook test\n");
        dbg_puts(t_claim ? "I13TEST: claim mode\n" : "I13TEST: chain mode\n");
        dbg_puts("I13TEST: init at ");
        dbg_hex16(my_ds);
        dbg_nl();

        /* sanity: does the BIOS's own int 13h work at this point? */
        {
            u16 cx = 0, dx = 0;
            u16 rc;

            dbg_puts("I13TEST: direct int13 before hooking:\n");
            rc = i13_reset(0x00);
            dbg_puts("  reset 0x00 -> ");
            dbg_hex16(rc);
            dbg_nl();
            rc = i13_params(0x00, &cx, &dx);
            dbg_puts("  params 0x00 -> ");
            dbg_hex16(rc);
            dbg_puts(" cx=");
            dbg_hex16(cx);
            dbg_puts(" dx=");
            dbg_hex16(dx);
            dbg_nl();
        }

        dos_getvect(0x13, &seg, &off);
        t_i13_old = ((u32)seg << 16) | off;
        dbg_puts("I13TEST: old vector ");
        dbg_hex16(seg);
        dbg_putc(':');
        dbg_hex16(off);
        dbg_puts(" new ");
        dbg_hex16(my_ds);
        dbg_putc(':');
        dbg_hex16((u16)(u32)&t_int13_stub);
        dbg_nl();
        dos_setvect(0x13, my_ds, (u16)(u32)&t_int13_stub);

        /* and now the interesting test: call int 13h again, so that our own
         * hook sees it and has to chain it */
        {
            u16 cx = 0, dx = 0;
            u16 rc;

            dbg_puts("I13TEST: int13 through our own hook:\n");
            rc = i13_params(0x00, &cx, &dx);
            dbg_puts("  params 0x00 -> ");
            dbg_hex16(rc);
            dbg_puts(" cx=");
            dbg_hex16(cx);
            dbg_puts(" dx=");
            dbg_hex16(dx);
            dbg_nl();
        }

        rm_put16(h, RH_ENDADDR, (u16)(u32)&t_resident_end);
        rm_put16(h, (u16)(RH_ENDADDR + 2), my_ds);
        rm_put16(h, RH_STATUS, ST_DONE);
        return;
    }
    rm_put16(h, RH_STATUS, ST_DONE);
}
