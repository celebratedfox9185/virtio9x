/*
 * vscsi9x.c - virtio-scsi as a Windows 95/98/Me SCSI miniport (.MPD).
 *
 * Structure of a 9x storage driver: the system's SCSIPORT.PDR is the port
 * driver, and this file is a miniport under it.  SCSIPORT does the SCSI
 * bookkeeping (CDBs are handed to us in an SRB, completions are reported back
 * with ScsiPortNotification) and we translate each request into a virtio-scsi
 * request on the legacy virtio queue.  The DOS driver for the same device is
 * in dos/blk/vblk_drv.c and uses the same transport and request formats - the
 * protocol code in win9x/common/virtio32.c is the 32-bit twin of the DOS one.
 *
 * Things that matter specifically on 9x (all of them learned from the shape
 * of the in-box drivers, in particular the Retro Driver Consortium's IDENT,
 * which is a SCSIPORT miniport for 9x and NT):
 *
 *  - HwInitializationDataSize must not be larger than the structure 9x's
 *    SCSIPORT.PDR knows (up to and including DeviceId, 0x4c bytes); a larger
 *    value is rejected before HwFindAdapter is ever called.
 *  - the miniport gets a device extension from SCSIPORT, but that memory is
 *    not guaranteed to be physically contiguous, so anything the device
 *    touches (the virtqueues, the request staging area) lives in memory taken
 *    from ScsiPortGetUncachedExtension, whose physical addresses come back
 *    from ScsiPortGetPhysicalAddress.
 *  - we run polled: no interrupt is registered, so HwInterrupt never fires
 *    and every request is completed before HwStartIo returns.  That also
 *    sidesteps the fact that some machines leave their PCI interrupt router
 *    unprogrammed.
 */
#include <miniport.h>
#include <scsi.h>
#include <srb.h>

#include "v9x32.h"

#define VSCSI9X_MAX_TARGETS     8
#define VSCSI9X_MEM_SIZE        (64 * 1024)

typedef struct _VSCSI9X_DEVICE_EXTENSION {
    vdev32_t    dev;                    /* the virtio-scsi function we drive */
    u8          found;
    u8          *mem;                   /* uncached extension: our DMA memory */
    u32         mem_phys;
    u8          *sense;                 /* per-request sense copy */
    u32         irq;
} VSCSI9X_DEVICE_EXTENSION, *PVSCSI9X_DEVICE_EXTENSION;

/* ------------------------------------------------------------------ */
/* the VxD / miniport log: COM1, so a headless test rig can read it    */
/* ------------------------------------------------------------------ */
void v9x_log(const char *s)
{
    while (*s) {
        int guard = 100000;

        while (!(x_inb(0x3FD) & 0x20) && guard--)
            ;
        x_outb(0x3F8, (u8)*s++);
    }
}

static void loghex(u32 v)
{
    char b[9];
    int i;

    for (i = 0; i < 8; i++) {
        u32 d = (v >> ((7 - i) * 4)) & 0xF;

        b[i] = (char)(d < 10 ? '0' + d : 'A' + (d - 10));
    }
    b[8] = 0;
    v9x_log(b);
}

/* ------------------------------------------------------------------ */
/* adapter discovery and initialisation                                */
/* ------------------------------------------------------------------ */
static BOOLEAN
Vscsi9xFindAdapter(
    IN PVOID DeviceExtension,
    IN PVOID HwContext,
    IN PVOID BusInformation,
    IN PCHAR ArgumentString,
    IN OUT PPORT_CONFIGURATION_INFORMATION ConfigInfo,
    OUT PBOOLEAN Again
)
{
    PVSCSI9X_DEVICE_EXTENSION ext = (PVSCSI9X_DEVICE_EXTENSION)DeviceExtension;
    PVOID mem;

    (VOID)HwContext;
    (VOID)BusInformation;
    (VOID)ArgumentString;
    *Again = FALSE;

    if (!ext->found) {
        vdev32_t *v;

        v32_scan();
        v = v32_find(VTYPE_SCSI, 0);
        if (!v) {
            v9x_log("VSCSI9X: no virtio-scsi device\r\n");
            return SP_RETURN_NOT_FOUND;
        }
        ext->dev = *v;
        ext->found = 1;
        ext->irq = v->irq;
        v9x_log("VSCSI9X: found virtio-scsi at io ");
        loghex(v->iobase);
        v9x_log("\r\n");
    }

    /* one bus, a handful of targets, one LUN each (virtio-scsi exposes a
     * single level LUN space; we scan the targets in HwInitialize) */
    ConfigInfo->NumberOfBuses = 1;
    ConfigInfo->MaximumNumberOfTargets = VSCSI9X_MAX_TARGETS;
    ConfigInfo->MaximumNumberOfLogicalUnits = 1;
    ConfigInfo->InitiatorBusId[0] = 7;
    ConfigInfo->SrbType = SRB_TYPE_SCSI_REQUEST_BLOCK;
    ConfigInfo->AddressType = SCSI_ADDRESS_TYPE_SCSI;
    ConfigInfo->AdapterInterfaceType = PCIBus;
    /* polled: no interrupt is requested (see the top of this file) */
    ConfigInfo->BusInterruptLevel = 0;
    ConfigInfo->BusInterruptVector = 0;
    ConfigInfo->InterruptMode = Latched;

    /* memory the device can reach must be physically contiguous, which the
     * device extension is not promised to be */
    mem = ScsiPortGetUncachedExtension(DeviceExtension, ConfigInfo,
                                       VSCSI9X_MEM_SIZE);
    if (!mem) {
        v9x_log("VSCSI9X: no uncached extension\r\n");
        return SP_RETURN_ERROR;
    }
    ext->mem = (u8 *)mem;
    {
        ULONG phys = 0;
        ULONG len = 0;

        phys = (ULONG)ScsiPortGetPhysicalAddress(DeviceExtension, NULL, mem, &len);
        if (!phys || (phys & 0xFFF)) {
            /* the ring region has to be page aligned: if the extension is not,
             * shift to the next page inside it */
            u32 aligned = ((u32)mem + 0xFFF) & ~0xFFFUL;

            if (aligned + 4096 > (u32)mem + VSCSI9X_MEM_SIZE) {
                v9x_log("VSCSI9X: extension not page aligned\r\n");
                return SP_RETURN_ERROR;
            }
            /* phys address of the aligned offset (same offset, since the
             * extension is contiguous) */
            ext->mem_phys = (u32)(phys + (aligned - (u32)mem));
            ext->mem = (u8 *)aligned;
        } else {
            ext->mem_phys = (u32)phys;
        }
    }
    if (ext->mem_phys & 0xFFF) {
        v9x_log("VSCSI9X: no page aligned DMA memory\r\n");
        return SP_RETURN_ERROR;
    }

    v9x_log("VSCSI9X: dma memory at ");
    loghex(ext->mem_phys);
    v9x_log("\r\n");
    return SP_RETURN_FOUND;
}

static BOOLEAN
Vscsi9xInitialize(IN PVOID DeviceExtension)
{
    PVSCSI9X_DEVICE_EXTENSION ext = (PVSCSI9X_DEVICE_EXTENSION)DeviceExtension;
    vdev32_t *v = &ext->dev;

    if (!ext->found)
        return FALSE;

    /* hand the core the page locked block it carves its rings out of */
    v9x_mem = ext->mem;
    v9x_mem_phys = ext->mem_phys;
    v9x_mem_size = VSCSI9X_MEM_SIZE;
    vx.arena_next = 0;

    if (v32_setup(v, 0))
        return FALSE;
    if (v32_scsi_attach(v)) {
        v9x_log("VSCSI9X: attach failed\r\n");
        return FALSE;
    }
    v32_ready(v);
    v9x_log("VSCSI9X: virtio-scsi ready\r\n");
    return TRUE;
}

static BOOLEAN
Vscsi9xStartIo(IN PVOID DeviceExtension, IN PSCSI_REQUEST_BLOCK Srb)
{
    PVSCSI9X_DEVICE_EXTENSION ext = (PVSCSI9X_DEVICE_EXTENSION)DeviceExtension;
    vdev32_t *v = &ext->dev;
    scsi_res32_t res;
    u32 data_phys = 0;
    u32 datalen = 0;
    int dir = SCSI32_NONE;
    u8 target, cmd;

    Srb->SrbStatus = SRB_STATUS_PENDING;
    if (Srb->Function != SRB_FUNCTION_EXECUTE_SCSI) {
        switch (Srb->Function) {
        case SRB_FUNCTION_RESET_BUS:
        case SRB_FUNCTION_RESET_DEVICE:
        case SRB_FUNCTION_ABORT_COMMAND:
            Srb->SrbStatus = SRB_STATUS_SUCCESS;
            break;
        default:
            Srb->SrbStatus = SRB_STATUS_INVALID_REQUEST;
            break;
        }
        ScsiPortNotification(RequestComplete, DeviceExtension, Srb);
        return TRUE;
    }

    target = (u8)Srb->PathId;           /* PathId carries the target here */
    cmd = Srb->Cdb[0];

    if (Srb->DataTransferLength && Srb->DataBuffer) {
        ULONG len = 0;
        ULONG p = (ULONG)ScsiPortGetPhysicalAddress(DeviceExtension, Srb,
                                                    Srb->DataBuffer, &len);

        data_phys = (u32)p;
        datalen = Srb->DataTransferLength;
        /* the direction comes from the CDB: reads bring data in */
        switch (cmd) {
        case 0x08: case 0x28: case 0x12: case 0x25: case 0x37: case 0xA8:
            dir = SCSI32_IN;
            break;
        default:
            dir = SCSI32_OUT;
            break;
        }
    }

    memset32(&res, 0, sizeof(res));
    if (v32_scsi_cmd(v, target, 0, (const u8 *)Srb->Cdb, Srb->CdbLength,
                     data_phys, datalen, dir, &res)) {
        Srb->SrbStatus = SRB_STATUS_ERROR;
        if (res.sense_len && Srb->SenseInfoBuffer) {
            u32 n = res.sense_len;

            if (n > Srb->SenseInfoBufferLength)
                n = Srb->SenseInfoBufferLength;
            memcpy32(Srb->SenseInfoBuffer, res.sense, n);
            Srb->SrbStatus = SRB_STATUS_AUTOSENSE_VALID | SRB_STATUS_ERROR;
        }
    } else {
        Srb->ScsiStatus = res.status;
        Srb->SrbStatus = res.status ? SRB_STATUS_ERROR : SRB_STATUS_SUCCESS;
        if (res.status && res.sense_len && Srb->SenseInfoBuffer) {
            u32 n = res.sense_len;

            if (n > Srb->SenseInfoBufferLength)
                n = Srb->SenseInfoBufferLength;
            memcpy32(Srb->SenseInfoBuffer, res.sense, n);
            Srb->SrbStatus = SRB_STATUS_AUTOSENSE_VALID | SRB_STATUS_ERROR;
        }
    }
    if (Srb->SrbStatus == SRB_STATUS_PENDING)
        Srb->SrbStatus = SRB_STATUS_SUCCESS;

    ScsiPortNotification(RequestComplete, DeviceExtension, Srb);
    ScsiPortNotification(NextRequest, DeviceExtension);
    return TRUE;
}

static BOOLEAN
Vscsi9xInterrupt(IN PVOID DeviceExtension)
{
    /* polled driver: nothing to do, but SCSIPORT expects a handler */
    (VOID)DeviceExtension;
    return FALSE;
}

static BOOLEAN
Vscsi9xResetBus(IN PVOID DeviceExtension, IN ULONG PathId)
{
    PVSCSI9X_DEVICE_EXTENSION ext = (PVSCSI9X_DEVICE_EXTENSION)DeviceExtension;

    (VOID)PathId;
    if (ext->found)
        v32_reset(&ext->dev);
    ScsiPortNotification(NextRequest, DeviceExtension);
    return TRUE;
}

static BOOLEAN
Vscsi9xAdapterState(IN PVOID DeviceExtension, IN PVOID Status)
{
    PSCSI_ADAPTER_STATUS st = (PSCSI_ADAPTER_STATUS)Status;

    (VOID)DeviceExtension;
    if (!st)
        return FALSE;
    switch (st->AdapterStateCode) {
    case AdapterPowerDown:
    case AdapterPowerUp:
    case AdapterSaveState:
    case AdapterRestoreState:
        st->AdapterStatus = SCSISTAT_GOOD;
        return TRUE;
    default:
        return FALSE;
    }
}

/* ------------------------------------------------------------------ */
/* entry point                                                         */
/* ------------------------------------------------------------------ */
ULONG DriverEntry(IN PVOID DriverObject, IN PVOID Argument2)
{
    HW_INITIALIZATION_DATA initData;
    ULONG status;

    v9x_log("\r\nVSCSI9X: virtio-scsi miniport for Windows 9x\r\n");

    memset32(&initData, 0, sizeof(initData));
    /* 9x's SCSIPORT rejects anything past DeviceId */
    initData.HwInitializationDataSize =
        (ULONG)FIELD_OFFSET(HW_INITIALIZATION_DATA, DeviceId) + sizeof(PVOID);
    initData.HwInitialize = Vscsi9xInitialize;
    initData.HwStartIo = Vscsi9xStartIo;
    initData.HwInterrupt = Vscsi9xInterrupt;
    initData.HwResetBus = Vscsi9xResetBus;
    initData.HwFindAdapter = Vscsi9xFindAdapter;
    initData.HwAdapterState = Vscsi9xAdapterState;
    initData.AdapterInterfaceType = PCIBus;
    initData.DeviceExtensionSize = sizeof(VSCSI9X_DEVICE_EXTENSION);

    status = ScsiPortInitialize(DriverObject, Argument2, &initData, NULL);
    v9x_log("VSCSI9X: ScsiPortInitialize -> ");
    loghex(status);
    v9x_log("\r\n");
    return status;
}
