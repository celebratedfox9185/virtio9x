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
typedef void                VOID;
typedef char                *PCHAR;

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

/* _PageAllocate: the second argument is a page *type* (an enum), and the
 * flags are the eighth argument.  Both tables are VMM.INC's (the Windows 95
 * DDK's INC32/VMM.INC, lines 5451 and 1105 - the 98 DDK header declares the
 * call but ships none of the constants):
 *
 *     pType:  PG_VM 0, PG_SYS 1, PG_PRIVATE 3, ...
 *     flags:  PAGEZEROINIT 0x01, PAGEUSEALIGN 0x02, PAGECONTIG 0x04,
 *             PAGEFIXED 0x08, ..., PAGELOCKED 0x80
 *
 * The earlier constants here (Contig 1, Fixed 0x10, ZeroInit 0x80) were none
 * of the three, and passing them as the page type made _PageAllocate fail
 * always - which is what "no contiguous page locked memory" in the first VxD
 * to run really meant.  The DDK's own sample call (EATPAGES.ASM) is
 * _PageAllocate(1, PG_SYS, 0, 0, 0, -1, 0, PageLocked). */
#define PG_VM           0
#define PG_SYS          1
#define PageZeroInit    0x00000001UL    /* hand back zeroed pages */
#define PageUseAlign    0x00000002UL
#define PageContig      0x00000004UL    /* physically contiguous pages */
#define PageFixed       0x00000008UL    /* fixed pages */
#define PageLocked      0x00000080UL    /* locked in memory */

/* system pages (PG_SYS), physically contiguous, fixed, locked and zeroed:
 * `flags` is the _PageAllocate flag word, `alignMask` is the alignment the
 * pages must have (0xFFF for page alignment, and it is *required*: VMM only
 * fills in the physical address when PageUseAlign is set) and `maxPhys` limits
 * how high the physical memory may be (-1 for anywhere).  *(u32*)physOut gets
 * the physical address; the linear one comes back as the return value.
 *
 * The recipe is the DDK's own DMA driver's (BASE/SAMPLES/VDMAD/VDMAD.ASM,
 * RB_Alloc_Buffer - see win9x/common/vmmsvc.asm): PageUseAlign in the flags, a
 * non-zero AlignMask, and the physical address read back from the argument. */
void *vxd_page_alloc(u32 nPages, u32 flags, u32 alignMask, u32 maxPhys,
                     u32 *physOut);

/* the flag word and the two numbers every driver here passes: page aligned
 * (PageUseAlign *with* a non-zero AlignMask - that is what makes VMM fill in
 * the physical address), physically contiguous, fixed, locked in memory and
 * zeroed.  This is the DDK's DMA recipe, and it is the one combination that
 * has been measured to work on this machine. */
#define VXD_ALLOC_FLAGS  (PageUseAlign | PageContig | PageFixed | PageLocked | \
                          PageZeroInit)
#define VXD_ALLOC_ALIGN  0xFFF          /* page aligned */
#define VXD_ALLOC_ANY    0xFFFFFFFFUL   /* any physical address */
u32   vxd_page_free(u32 hMem, u32 flags);

/* _MapPhysToLinear (VMM): the linear address for a physical range - how a
 * ring-0 VxD reaches device MMIO (the modern virtio windows) and firmware
 * ROM. */
void *vxd_map_phys(u32 phys, u32 nBytes, u32 flags);

/* _CopyPageTable (VMM, service 97): the page table entry for one linear page
 * (the argument is a *linear page number*, address >> 12), which is where the
 * physical page frame of a page-locked block can be read - the high 20 bits.
 * This is the only way to learn it: _PageAllocate's PhysAddr output comes back
 * 0 on this machine, and a VxD's linear addresses (0xC0000000 and up) are not
 * the physical ones (see v32_phys_claim() in win9x/common/virtio32.c).
 * Returns 1 if the entry was copied into *pteOut. */
u32   vxd_pte_of(u32 linPage, u32 *pteOut);

/* VMM time-outs, which is how a plain VxD polls periodically: the callback is
 * one-shot and re-arms itself.  The signature is the DDK's own wrapper's
 * (BASE/VXDWRAPS/VMM/VMM15Z.ASM): three arguments - the callback, a delay in
 * *centiseconds* and a reference value - and the handle comes back in ESI,
 * which is why this helper is assembly.  The service number is the position of
 * the service in the DDK's VMM table (win9x/common/vmmsvc.asm has it). */
u32   vxd_set_time_out(u32 callback, u32 centiseconds, u32 refdata);
void  vxd_cancel_time_out(u32 handle);

/* ------------------------------------------------------------------ *
 * the control procedure
 *
 * VMM does *not* call DDB_Control_Proc as a C function.  It is a VxD
 * procedure: ebx = VM handle, eax = the system control message, esi =
 * reference data, edi = the message's parameter, the result in eax and the
 * carry flag as the success answer - no stack arguments, and a plain `ret`
 * (the DDK's End_Control_Dispatch ends with `clc / ret`).  A C function is
 * therefore the wrong shape for the field, which is what a VxD that loads but
 * never prints looks like.
 *
 * win9x/common/vxdctl.asm is the trampoline that bridges the two: it passes
 * the four registers as stack arguments to Vxd_Control_Handler (which every
 * VxD in this tree implements, and which carries the "_*" name template so
 * its symbol stays undecorated while the build's __stdcall convention makes
 * it pop its arguments), preserves the registers a VxD procedure must
 * preserve, and returns the handler's value with the carry clear.
 * ------------------------------------------------------------------ */
extern u8 Vxd_Control_Entry[];          /* the trampoline (vxdctl.asm) */
u32 Vxd_Control_Handler(u32 hVM, u32 msg, u32 refdata, u32 param);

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
