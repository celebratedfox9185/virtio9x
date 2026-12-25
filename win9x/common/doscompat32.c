/*
 * doscompat32.c - the handful of DOS-side helpers the shared host-directory
 * code calls, spelled the 9x way.
 *
 * dos/common/{v9p.c,vfs.c,vfat.c} are compiled for both guests (see
 * win9x/inc/v9p32compat.h).  They log with the DOS core's dbg_* names, compare
 * names with ci_eq(), and ask for the physical address of a buffer with
 * OWN_PHYS().  On DOS all three come from dos/common/util.c and the segment
 * arithmetic in dos/inc/v9x.h.  On 9x they are these:
 *
 *   dbg_*       the 9x drivers' COM1 log (v9x_log), so the host-directory
 *               bring-up on 98 reads like the same driver's on DOS
 *   ci_eq       case-insensitive compare, to a maximum length (the FAT layer
 *               asks whether a name is already taken)
 *   OWN_PHYS    a pointer inside the driver's page-locked block -> its
 *               physical address, because that is the only form the device
 *               can be handed.  Unlike DOS there is no segment arithmetic: the
 *               block's base is known both ways (v9x_mem / v9x_mem_phys) and
 *               v32_lin()/v9p_own_phys() are the two directions.
 *
 * Nothing here allocates and nothing here can fail: the driver has already
 * brought its block up (and said so in the log) before any of it is called.
 */
#include "v9x32.h"

/* ------------------------------------------------------------------ *
 * logging: the DOS core's dbg_* over the 9x logger
 * ------------------------------------------------------------------ */
void dbg_puts(const char *s)
{
    v9x_log(s);
}

void dbg_putc(char c)
{
    char b[2];

    b[0] = c;
    b[1] = 0;
    v9x_log(b);
}

void dbg_dec(u32 v)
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

void dbg_hex8(u8 v)
{
    char b[3];

    b[0] = "0123456789ABCDEF"[(v >> 4) & 0xF];
    b[1] = "0123456789ABCDEF"[v & 0xF];
    b[2] = 0;
    v9x_log(b);
}

void dbg_hex16(u16 v)
{
    dbg_hex8((u8)(v >> 8));
    dbg_hex8((u8)v);
}

void dbg_hex32(u32 v)
{
    dbg_hex16((u16)(v >> 16));
    dbg_hex16((u16)v);
}

void dbg_nl(void)
{
    v9x_log("\r\n");
}

/* ------------------------------------------------------------------ *
 * ci_eq - case-insensitive comparison, up to maxlen bytes
 *
 * The FAT synthesis uses it to decide whether a name it is about to give a
 * `~1` alias to is already taken by another entry, so it has to agree with the
 * DOS one byte for byte - and with DOS's own idea, which is that two names
 * that differ only in case are the same name.
 * ------------------------------------------------------------------ */
static char lower(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
}

int ci_eq(const char *a, const char *b, u16 maxlen)
{
    u16 i;

    for (i = 0; i < maxlen; i++) {
        if (lower(a[i]) != lower(b[i]))
            return 0;
        if (!a[i])
            return 1;                   /* both ended together */
    }
    return 1;
}

/* ------------------------------------------------------------------ *
 * the device list, as the shared vfs layer walks it
 *
 * dos/common/vfs.c mounts the first device that answers, and it finds them
 * with vdev_count()/vdev_get(i) - the DOS core's own array.  Here those two
 * are the 9x core's (vx.ndev and vx.dev[]), which is the same list of PCI
 * functions v32_scan() filled in.
 * ------------------------------------------------------------------ */
int v9p_ndev(void)
{
    return (int)vx.ndev;
}

vdev32_t *v9p_dev(int i)
{
    if (i < 0 || i >= (int)vx.ndev)
        return 0;
    return &vx.dev[i];
}

/* ------------------------------------------------------------------ *
 * OWN_PHYS - where the device thinks a buffer of ours is
 * ------------------------------------------------------------------ */
u32 v9p_own_phys(const void *p)
{
    const u8 *b = (const u8 *)p;

    if (!v9x_mem || (u32)b < (u32)v9x_mem ||
        (u32)b >= (u32)v9x_mem + v9x_mem_size) {
        /* Not our block.  Everything the *device* is handed must be inside it,
         * so a pointer from anywhere else is a bug in the caller - and the one
         * thing that must not happen is a plausible-looking wrong address, so
         * this says so loudly and returns an address no device will accept. */
        v9x_log("9PX: a buffer outside the driver's block ("
                "OWN_PHYS of a static?)\\r\\n");
        return 0;
    }
    return v9x_mem_phys + (u32)(b - (const u8 *)v9x_mem);
}
