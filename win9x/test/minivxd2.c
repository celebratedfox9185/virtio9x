/*
 * minivxd2.c - the smallest VxD this toolchain builds that says something.
 *
 * It exists to answer one question with a boot: does Windows 9x load a VxD
 * that wlink produced *at all*?  Everything else in this tree (the console,
 * input and entropy VxDs) is bigger and carries the virtio core, so when the
 * loader rejects one of those it is not clear whether the subject is the file's
 * shape or its contents.  This file has no contents: a DDB, the control
 * procedure trampoline (win9x/common/vxdctl.asm) and one line of COM1 output
 * from SYS_DEVICE_INIT.
 *
 * It is deployed by hand in the load experiments (docs/win9x-vxd-load.md):
 *
 *   tools/build_win9x.sh minivxd
 *   tests/win9x_deploy.py --vxd-file build/minivxd2.vxd:WINDOWS/SYSTEM/MINIVXD2.VXD \
 *                         --system-ini-interface MINIVXD2.VXD
 */
#include "vxd9x.h"
#include "v9x32.h"

#define MINIVXD2_INIT_ORDER 0xA0030100UL

static char *msg = "\r\nMINIVXD2: SYS_DEVICE_INIT - a wlink-built VxD ran\r\n";

#define V9X_TAG "MINIVXD2"

#pragma aux Vxd_Control_Handler "_*"

#pragma data_seg("_LDATA", "LOCKDATA")
DDB Minivxd2_DDB = {
    0,                              /* DDB_Next (VMM fills in)          */
    DDB_SDK_VERSION,                /* DDB_SDK_Version                  */
    0,                              /* DDB_Req_Device_Number            */
    1, 0,                           /* DDB_Dev_Major/Minor_Version      */
    0,                              /* DDB_Flags                        */
    { 'M','I','N','I','V','X','D','2' },
    MINIVXD2_INIT_ORDER,            /* DDB_Init_Order                   */
    (u32)Vxd_Control_Entry,         /* DDB_Control_Proc (VxD procedure) */
    0, 0, 0, 0, 0,                  /* V86/PM API procs, CSIPs, refdata */
    0, 0, 0,                        /* service tables                   */
    0,                              /* DDB_Prev                         */
    0,                              /* DDB_Size                         */
    0, 0, 0                         /* reserved                         */
};
#pragma data_seg()

u32 Vxd_Control_Handler(u32 hVM, u32 msg_id, u32 refdata, u32 param)
{
    (void)hVM;
    (void)refdata;
    (void)param;

    if (msg_id == SYS_DEVICE_INIT) {
        const char *s = msg;

        while (*s) {
            u32 guard = 1000000UL;

            while (!(x_inb(0x3FD) & 0x20) && --guard)
                ;
            x_outb(0x3F8, (u8)*s++);
        }
    }
    return 0;
}
