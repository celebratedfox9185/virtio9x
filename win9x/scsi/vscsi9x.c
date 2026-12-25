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
 *
 * What this miniport gives 9x, and what it still owes it:
 *
 *  - **Pass-through**: the SRB's CDB is sent to the device verbatim, which is
 *    the whole of it.  9x's ASPI is *generic* (the system's WNASPI32.DLL over
 *    APIX.VXD), and it sits on the miniports: a scanner, a tape or a CD writer
 *    reaches the device through this file without a line of ASPI in it.  There
 *    is no DOS-style manager to write here - only a miniport that loads.
 *  - **A CD-ROM**: the CDROM class driver (CDVSD) sends INQUIRY itself, sees
 *    peripheral type 5 and binds, and issues 2048 byte blocks.  Nothing about
 *    that needs the miniport's help - again, only that it loads.
 *  - **A device whose logical blocks are not 512** (a CD-ROM's 2048, a 4Kn
 *    disk's 4096): 9x's storage stack counts in 512 byte sectors, so the CDB
 *    a 4Kn disk gets asks for the wrong *amount* of data and the device writes
 *    it past the SRB's buffer.  The block length is read from READ CAPACITY
 *    here (once, into the SRB's own mapped buffer) and a request whose CDB
 *    would move more than the buffer holds is refused with a log line.  What
 *    is missing is the positive half - the 512-to-4096 translation through a
 *    bounce block, which is what dos/blk/vblk_drv.c does for DOS - and it is
 *    missing on purpose: MEMORY CORRUPTION IS A WORSE ANSWER THAN AN ERROR.
 */
#include <miniport.h>
#include <srb.h>

#include "v9x32.h"
#include "srb32.h"

#define VSCSI9X_MAX_TARGETS     8
#define VSCSI9X_MEM_SIZE        (64 * 1024)

typedef struct _VSCSI9X_DEVICE_EXTENSION {
    vdev32_t    dev;                    /* the virtio-scsi function we drive */
    u8          found;
    u8          *mem;                   /* uncached extension: our DMA memory */
    u32         mem_phys;
    u8          *sense;                 /* per-request sense copy */
    u32         irq;
    /* The runs one request's data buffer is made of (srb32.c).  It lives in
     * the extension rather than on the stack: HwStartIo runs on the port
     * driver's stack, which is small, and this is 408 bytes of it.  A polled
     * miniport has one request in flight, so one list is enough. */
    vbuf32_t    sg[SRB32_MAX_RUNS];
    u32         split;                  /* requests whose buffer was not one
                                         * run - logged, so a run on a real
                                         * machine says whether this happens */
    u32         blklen;                 /* the device's logical block length,
                                         * from READ CAPACITY (0 = not asked
                                         * yet, and 512 until it is) */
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
static ULONG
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

    /* The device extension is ours from the first instruction: SCSIPORT is
     * not documented to hand over zeroed memory, and `ext->found` is what
     * decides whether the adapter is brought up at all - a stale non-zero byte
     * there would register the adapter with a garbage vdev32_t (a random
     * iobase and ring addresses written to a device).  Cheap insurance. */
    memset32(DeviceExtension, 0, sizeof(VSCSI9X_DEVICE_EXTENSION));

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

    /* one bus, a handful of targets (virtio-scsi exposes a single level LUN
     * space; SCSIPORT scans these targets itself, and TargetId/Lun come back
     * on every SRB) */
    ConfigInfo->NumberOfBuses = 1;
    ConfigInfo->MaximumNumberOfTargets = VSCSI9X_MAX_TARGETS;
    ConfigInfo->InitiatorBusId[0] = 7;
    ConfigInfo->AdapterInterfaceType = PCIBus;
    /* polled: no interrupt is requested (see the top of this file) */
    ConfigInfo->BusInterruptLevel = 0;
    ConfigInfo->BusInterruptVector = 0;
    ConfigInfo->InterruptMode = Latched;
    /* We call ScsiPortGetPhysicalAddress() on the SRB's data buffer (through
     * win9x/common/srb32.c), which is what this flag tells the port driver:
     * it is the port driver that makes the buffer's pages addressable for us. */
    ConfigInfo->NeedPhysicalAddresses = TRUE;

    /* memory the device can reach must be physically contiguous, which the
     * device extension is not promised to be */
    mem = ScsiPortGetUncachedExtension(DeviceExtension, ConfigInfo,
                                       VSCSI9X_MEM_SIZE);
    if (!mem) {
        v9x_log("VSCSI9X: no uncached extension\r\n");
        return SP_RETURN_ERROR;
    }
    ext->mem = (u8 *)mem;
    /* The physical address of the extension, with the whole block checked to be
     * one run: the page alignment below shifts *inside* it, which is only
     * correct if it is contiguous for its whole size (srb32.c). */
    {
        u32 phys = 0;

        if (srb32_uncached_phys(DeviceExtension, mem, VSCSI9X_MEM_SIZE,
                                &phys)) {
            v9x_log("VSCSI9X: the uncached extension is not one run\r\n");
            return SP_RETURN_ERROR;
        }
        if (phys & 0xFFF) {
            /* the ring region has to be page aligned: shift to the next page
             * inside the extension */
            u32 aligned = ((u32)mem + 0xFFF) & ~0xFFFUL;

            if (aligned + 4096 > (u32)mem + VSCSI9X_MEM_SIZE) {
                v9x_log("VSCSI9X: extension not page aligned\r\n");
                return SP_RETURN_ERROR;
            }
            ext->mem_phys = phys + (aligned - (u32)mem);
            ext->mem = (u8 *)aligned;
        } else {
            ext->mem_phys = phys;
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

/* The CDB-based fallback for a request that carries neither
 * SRB_FLAGS_DATA_IN nor _OUT (see Vscsi9xStartIo): the commands that bring
 * data *in*.  It is not the primary source - the SRB's flags are - so it only
 * has to cover what a 9x storage stack actually sends. */
static int cdb_reads(u8 op)
{
    switch (op) {
    case 0x03:                          /* REQUEST SENSE */
    case 0x08:                          /* READ(6) */
    case 0x12:                          /* INQUIRY */
    case 0x1A:                          /* MODE SENSE(6) */
    case 0x1C:                          /* RECEIVE DIAGNOSTIC RESULTS */
    case 0x23:                          /* READ FORMAT CAPACITIES */
    case 0x25:                          /* READ CAPACITY(10) */
    case 0x28:                          /* READ(10) */
    case 0x3C:                          /* READ BUFFER */
    case 0x4D:                          /* LOG SENSE */
    case 0x5A:                          /* MODE SENSE(10) */
    case 0x88:                          /* READ(16) */
    case 0x9E:                          /* SERVICE ACTION IN(16) */
    case 0xA0:                          /* REPORT LUNS */
    case 0xA8:                          /* READ(12) */
        return 1;
    default:
        return 0;
    }
}

/* How many logical blocks a data CDB asks for (0 when it is not one of the
 * forms this miniport sees a 9x storage stack send). */
static u32 cdb_blocks(const u8 *cdb, u8 len)
{
    (VOID)len;
    switch (cdb[0]) {
    case 0x08:                          /* READ(6) */
    case 0x0A:                          /* WRITE(6) */
        return cdb[4];
    case 0x28:                          /* READ(10) */
    case 0x2A:                          /* WRITE(10) */
        return ((u32)cdb[7] << 8) | cdb[8];
    case 0xA8:                          /* READ(12) */
    case 0xAA:                          /* WRITE(12) */
        return ((u32)cdb[6] << 24) | ((u32)cdb[7] << 16) |
               ((u32)cdb[8] << 8) | cdb[9];
    case 0x88:                          /* READ(16) */
    case 0x8A:                          /* WRITE(16) */
        return ((u32)cdb[10] << 24) | ((u32)cdb[11] << 16) |
               ((u32)cdb[12] << 8) | cdb[13];
    default:
        return 0;
    }
}

/* The device's logical block length, asked once.
 *
 * The response goes into the SRB's own buffer (which SCSIPORT has already
 * mapped, so the bytes are readable through Srb->DataBuffer) - a read buffer,
 * because the probe overwrites it and a write's contents are the caller's
 * data.  When the device does not answer, 512 is assumed - which is what the
 * 9x storage stack assumes anyway, so the behaviour is the same as before this
 * probe existed. */
static u32 Vscsi9xBlockLength(PVSCSI9X_DEVICE_EXTENSION ext, PSCSI_REQUEST_BLOCK Srb)
{
    srb32_walk_t w;
    u8 cap[10];
    u8 *p;
    u32 phys = 0;
    scsi_res32_t res;

    if (!(Srb->SrbFlags & SRB_FLAGS_DATA_IN) || Srb->DataTransferLength < 8 ||
        !Srb->DataBuffer)
        return 512;
    if (srb32_runs(ext, Srb, Srb->DataBuffer, 8, ext->sg, &w) ||
        w.truncated || w.runs < 1)
        return 512;
    phys = ext->sg[0].addr;
    memset32(cap, 0, sizeof(cap));
    cap[0] = 0x25;                      /* READ CAPACITY(10) */
    if (v32_scsi_cmd(&ext->dev, (u8)Srb->TargetId, (u16)Srb->Lun, cap, 10,
                     phys, 8, SCSI32_IN, &res) || res.status)
        return 512;
    p = Srb->DataBuffer;
    {
        u32 blk = ((u32)p[4] << 24) | ((u32)p[5] << 16) |
                  ((u32)p[6] << 8) | p[7];

        return blk ? blk : 512;
    }
}

static BOOLEAN
Vscsi9xStartIo(IN PVOID DeviceExtension, IN PSCSI_REQUEST_BLOCK Srb)
{
    PVSCSI9X_DEVICE_EXTENSION ext = (PVSCSI9X_DEVICE_EXTENSION)DeviceExtension;
    vdev32_t *v = &ext->dev;
    scsi_res32_t res;
    int dir = SCSI32_NONE;
    int nsg = 0;
    u8 target, cmd;
    u16 lun;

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

    /* PathId is the *bus* - the adapter declares one, so it is 0 for every
     * request - while TargetId is the target and Lun the LUN.  This read the
     * target out of PathId until 2026-12-25, so every command went to target
     * 0 / LUN 0: a second virtio-scsi disk was invisible and its I/O was sent
     * to the first one.  SCSIPORT scans the targets it was told about
     * (MaximumNumberOfTargets below) by itself, so nothing else is needed. */
    target = (u8)Srb->TargetId;
    lun = (u16)Srb->Lun;
    cmd = Srb->Cdb[0];

    /* A CD-ROM's blocks are 2048 and a 4Kn disk's are 4096, while 9x counts in
     * 512 byte sectors: a CDB asking for n blocks would move n*2048 (or
     * n*4096) bytes into a buffer the stack sized for n*512, i.e. the device
     * would write several times the buffer.  The length is asked once and the
     * request is refused if it does not fit - the translation that would make
     * it *work* is dos/blk/vblk_drv.c's, and doing it here without being able
     * to run it would be a guess. */
    if (!ext->blklen)
        ext->blklen = Vscsi9xBlockLength(ext, Srb);
    if (ext->blklen > 512 && Srb->DataTransferLength) {
        u32 blocks = cdb_blocks((const u8 *)Srb->Cdb, Srb->CdbLength);
        u32 need = (blocks > 0xFFFFFFFFUL / ext->blklen)
                   ? 0xFFFFFFFFUL : blocks * ext->blklen;

        if (need > Srb->DataTransferLength) {
            v9x_log("VSCSI9X: refused: "
                    "the device's blocks are larger than a 512 byte sector\r\n");
            Srb->SrbStatus = SRB_STATUS_ERROR;
            ScsiPortNotification(RequestComplete, DeviceExtension, Srb);
            ScsiPortNotification(NextRequest, DeviceExtension);
            return TRUE;
        }
    }

    if (Srb->DataTransferLength && Srb->DataBuffer) {
        srb32_walk_t w;

        /* The direction: SCSIPORT already put it on the SRB (SRB_FLAGS_DATA_IN
         * / _OUT), which is where a miniport is supposed to read it - a list
         * of "CDBs that read" here would be a list to get wrong (READ(16),
         * MODE SENSE, LOG SENSE, REPORT LUNS ... are all reads).  The CDB is
         * only the fallback for a request that carries neither flag. */
        if (Srb->SrbFlags & SRB_FLAGS_DATA_IN)
            dir = SCSI32_IN;
        else if (Srb->SrbFlags & SRB_FLAGS_DATA_OUT)
            dir = SCSI32_OUT;
        else
            dir = cdb_reads(cmd) ? SCSI32_IN : SCSI32_OUT;

        /* One physical address is not the whole transfer: the port driver's
         * Length says how far that run reaches, and this buffer is not
         * promised to be contiguous for DataTransferLength (srb32.c).  So the
         * device is given every run, as one chain. */
        if (srb32_runs(DeviceExtension, Srb, Srb->DataBuffer,
                       Srb->DataTransferLength, ext->sg, &w) || w.truncated) {
            v9x_log(w.truncated ? "VSCSI9X: too many runs in one SRB\r\n"
                                : "VSCSI9X: SRB buffer not mappable\r\n");
            Srb->SrbStatus = SRB_STATUS_ERROR;
            ScsiPortNotification(RequestComplete, DeviceExtension, Srb);
            ScsiPortNotification(NextRequest, DeviceExtension);
            return TRUE;
        }
        if (w.runs > 1) {
            if (!ext->split)
                v9x_log("VSCSI9X: the SRB buffer is not one run, using a "
                        "scatter list\r\n");
            ext->split++;
        }
        nsg = w.runs;
    }

    memset32(&res, 0, sizeof(res));
    if (v32_scsi_cmd_sg(v, target, lun, (const u8 *)Srb->Cdb, Srb->CdbLength,
                        nsg ? ext->sg : 0, nsg, dir, &res)) {
        /* A transport failure: the command never reached the device, so there
         * is no SCSI status - and SRB_STATUS_AUTOSENSE_VALID is only
         * meaningful together with CHECK CONDITION in ScsiStatus, which the
         * class driver reads.  Leaving ScsiStatus at whatever the SRB carried
         * is what this did. */
        Srb->ScsiStatus = 0x02;                 /* CHECK CONDITION */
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


/* ------------------------------------------------------------------ */
/* entry point                                                         */
/* ------------------------------------------------------------------ */

/* The loader (IOS / SCSIPORT.PDR on 9x) loads this PE and calls the exported
 * `DriverEntry`; the C compiler decorates a __stdcall symbol to
 * _DriverEntry@8 - exactly what the DDK's own 9x build produces with cl -Gz.
 * wlink's export and start directives cannot name a symbol containing '@'
 * (the character starts a response file), so the entry carries an explicit
 * name template: the same calling convention, an undecorated name.  The
 * calling convention is what matters - the loader pushes two arguments and
 * the stdcall exit is a `ret 8` (see the same in the reference driver's
 * IDENT9X.MPD at its AddressOfEntryPoint).
 */
#pragma aux DriverEntry "_*"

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
    initData.AdapterInterfaceType = PCIBus;
    initData.DeviceExtensionSize = sizeof(VSCSI9X_DEVICE_EXTENSION);

    status = ScsiPortInitialize(DriverObject, Argument2, &initData, NULL);
    v9x_log("VSCSI9X: ScsiPortInitialize -> ");
    loghex(status);
    v9x_log("\r\n");
    return status;
}
