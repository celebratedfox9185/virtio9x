/*
 * serout.c - print the command line (and optionally a status) on COM1.
 *
 * Used by the test batches: DOS's own ECHO goes to the console, which a
 * headless run cannot read, so the marker lines a test needs are written
 * through our own UART code instead.
 *
 *   SEROUT text        - print "text" plus a newline
 *   SEROUT /RC         - print "RC=<exit code of the previous program>"
 */
#include "v9x.h"

int main(void)
{
    u16 psp = (u16)dos_getpsp();
    rmaddr cmd = RMK(psp, 0x80);
    u16 len = (u16)rm_getb(cmd, 0);
    u16 i = 1;
    char buf[128];
    u16 n = 0;

    dbg_setup(0x3F8);
    if (!len)
        len = 0;
    /* skip the leading blanks DOS leaves in the command tail */
    while (i <= len && (rm_getb(cmd, i) == ' ' || rm_getb(cmd, i) == 9))
        i++;
    while (i <= len && n < 126) {
        u8 c = rm_getb(cmd, i);

        if (c == 13 || c == 10)
            break;
        buf[n++] = (char)c;
        i++;
    }
    buf[n] = 0;
    dbg_puts(buf);
    dbg_nl();
    return 0;
}
