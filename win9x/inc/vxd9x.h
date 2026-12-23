/*
 * vxd9x.h - the little bit of VxD and ScsiPort machinery our Windows 9x
 * drivers need, written out here instead of pulling in Microsoft's DDK
 * headers (which cannot be redistributed).
 *
 * The Device Descriptor Block layout, the VxD service call conventions and
 * the ScsiPort miniport structures are all fixed by the documented
 * interfaces; the 9x versions of them are the same ones the NT 3.5/4 DDK
 * describes, which is why one miniport source can build for both.
 */
#ifndef VXD9X_H
#define VXD9X_H

typedef unsigned char       u8;
typedef unsigned short      u16;
typedef unsigned int        u32;
typedef unsigned __int64    u64;

/* ---------------------------------------------------------------- *
 * Device Descriptor Block (what VMM reads to find a VxD)
 * ---------------------------------------------------------------- */
typedef struct _DDB {
    struct _DDB *DDB_Next;              /*  0 */
    u16  DDB_SDK_Version;               /*  4 */
    u16  DDB_Req_Device_Number;         /*  6 */
    u8   DDB_Dev_Major_Version;         /*  8 */
    u8   DDB_Dev_Minor_Version;         /*  9 */
    u16  DDB_Flags;                     /* 10 */
    char DDB_Name[8];                   /* 12 */
    u32  DDB_Init_Order;                /* 20 */
    u32  DDB_Control_Proc;              /* 24 - VMM calls this for the system
                                               control messages (SYS_DEVICE_INIT
                                               and friends); zero means none */
    u32  DDB_V86_API_Proc;              /* 28 */
    u32  DDB_PM_API_Proc;               /* 32 */
    u32  DDB_V86_API_CSIP;              /* 36 */
    u32  DDB_PM_API_CSIP;               /* 40 */
    u32  DDB_Reference_Data;            /* 44 */
    u32  DDB_Service_Table_Ptr;         /* 48 */
    u32  DDB_Service_Table_Size;        /* 52 */
    u32  DDB_Win32_Service_Table;       /* 56 */
    u32  DDB_Prev;                      /* 60 */
    u32  DDB_Size;                      /* 64 */
    u32  DDB_Reserved1;                 /* 68 */
    u32  DDB_Reserved2;                 /* 72 */
    u32  DDB_Reserved3;                 /* 76 */
} DDB;                                  /* 80 bytes */

#define DDB_SDK_VERSION     0x030A      /* VxD SDK 3.10 */
#define DDB_DEVICE_ID       (-1)        /* dynamic VxD */
#define DDB_INIT_ORDER_DYNAMIC 0x80000000UL

/* VxD system control messages (VMM.INC's numbering) */
#define SYS_CRITICAL_INIT           0x0001
#define SYS_CRITICAL_EXIT           0x0002
#define SYS_DEVICE_INIT             0x0003      /* a statically loaded VxD */
#define SYS_DEVICE_EXIT             0x0004
#define SYS_DYNAMIC_DEVICE_INIT     0x0001      /* a VxD loaded on demand */
#define SYS_DYNAMIC_DEVICE_EXIT     0x0002
#define DEVICE_INIT_ORDER           0x0008      /* query/set init order */
#define W32_DEVICEIOCONTROL         0x0023

/* _PageAllocate's pType flags (VMM.INC) */
#define PageContig      0x00000001UL    /* physically contiguous pages */
#define PageFixed       0x00000010UL    /* locked, never paged out */
#define PageZeroInit    0x00000080UL    /* hand back zeroed memory */

/* PageAllocate and PageFree, through vmmsvc.asm (VMM services need no import
 * library: the device id is always 1) */
void *vxd_page_alloc(u32 nPages, u32 type, u32 *physOut);
void  vxd_page_free(u32 linear, u32 nPages, u32 flags);

/* a VxD "control proc" gets (VM handle, message, refdata ptr, param) */
typedef u32 (__cdecl *vxd_control_fn)(u32 hVM, u32 msg, u32 refdata, u32 param);

/* port I/O (ring 0, so no privilege games required) */
u8   inb9x(u16 port);
u16  inw9x(u16 port);
u32  inl9x(u16 port);
void outb9x(u16 port, u8 val);

#pragma aux inb9x  = "in al, dx"  parm [dx] value [al] modify exact [al]
#pragma aux inw9x  = "in ax, dx"  parm [dx] value [ax] modify exact [ax]
#pragma aux inl9x  = "in eax, dx" parm [dx] value [eax] modify exact [eax]
#pragma aux outb9x = "out dx, al" parm [dx] [al] modify exact []

static inline void com_write(const char *s)
{
    while (*s) {
        while (!(inb9x(0x3FD) & 0x20))
            ;
        outb9x(0x3F8, (u8)*s++);
    }
}

#endif /* VXD9X_H */
