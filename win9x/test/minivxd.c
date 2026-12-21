/*
 * minivxd.c - the smallest useful VxD: a DDB plus an entry point that says
 * hello on COM1.  Its only purpose is to prove that OpenWatcom on Linux can
 * produce a loadable VxD (an LE file with the device descriptor block in the
 * right place), which is what the Windows 9x part of this project needs.
 *
 * For a *dynamic* VxD, Windows loads the file when a program opens the device
 * (CreateFile("\\\\.\\MINIVXD")), which is how our entropy driver will be
 * loaded; a static one would be listed in SYSTEM.INI's [386Enh] instead.
 */
#include "vxd9x.h"

#pragma data_seg("_LDATA", "LOCKDATA")
DDB Minivxd_DDB = {
    0,                              /* DDB_Next (VMM fills in)          */
    DDB_SDK_VERSION,                /* DDB_SDK_Version                  */
    (u16)DDB_DEVICE_ID,             /* DDB_Req_Device_Number            */
    1, 0,                           /* DDB_Dev_Major/Minor_Version      */
    0,                              /* DDB_Flags                        */
    /* DDB_Name: exactly eight characters, no terminator */
    { 'M','I','N','I','V','X','D',' ' },

    DDB_INIT_ORDER_DYNAMIC,         /* DDB_Init_Order                   */
    0,                              /* DDB_Control_Proc                 */
    0, 0, 0, 0, 0,                  /* V86/PM API procs and CSIPs       */

    0, 0, 0, 0,                     /* service tables                   */
    0,                              /* DDB_Prev                         */
    0,                              /* DDB_Size                         */
    0, 0, 0                         /* reserved                         */
};
#pragma data_seg()

/* VMM calls this for the generic messages; ours says hello at load time. */
static u32 Minivxd_Control(u32 hVM, u32 msg, u32 refdata, u32 param);

u32 DriverEntry(u32 hVM, u32 hReg, u32 refdata, u32 cmd)
{
    com_write("MINIVXD: DriverEntry\r\n");
    return 0x00010000UL;            /* the documented "loaded" return */
}

static u32 Minivxd_Control(u32 hVM, u32 msg, u32 refdata, u32 param)
{
    if (msg == SYS_DYNAMIC_DEVICE_INIT || msg == DEVICE_INIT_ORDER)
        com_write("MINIVXD: device init\r\n");
    return 0;
}
