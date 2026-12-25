/*
 * vblk9x.c - virtio-blk as a Windows 95/98/Me SCSI miniport (.MPD).
 *
 * virtio-blk is not a SCSI device: it takes a 16 byte request header with a
 * type, a sector number and a data buffer, and nothing else.  SCSIPORT.PDR on
 * 9x, on the other hand, only knows how to talk to a miniport through SRBs
 * carrying SCSI CDBs.  So this driver is a *translation layer* - the same
 * shape as RDC's IDENT for ATA, and the same idea as the DOS side, where
 * dos/common/vblk.c and vscsi.c sit behind one block device driver: the
 * protocol core in win9x/common/virtio32.c is used unchanged, and the CDBs
 * that the 9x storage stack sends are turned into virtio requests:
 *
 *   INQUIRY            -> answered here (virtio-blk has no INQUIRY)
 *   READ CAPACITY(10)  -> answered here, from the device's config space
 *   TEST UNIT READY    -> success
 *   READ/WRITE (6/10)  -> v32_blk_rw()
 *   SYNCHRONIZE CACHE  -> v32_blk_flush()
 *   START STOP UNIT    -> success
 *   REQUEST SENSE      -> the sense of the last failed request
 *   MODE SENSE(6)      -> a minimal caching + control page
 *   anything else      -> CHECK CONDITION / ILLEGAL REQUEST (sense 05/20)
 *
 * The rest is the miniport scaffolding that vscsi9x.c also has, and the notes
 * there apply verbatim: a polled driver (no interrupt), the ring memory from
 * ScsiPortGetUncachedExtension (the device needs physical addresses), and
 * HwInitializationDataSize capped at what 9x's SCSIPORT.PDR knows.
 */
#include <miniport.h>
#include <srb.h>

#include "v9x32.h"
#include "srb32.h"

#define VBLK9X_MEM_SIZE         (64 * 1024)
#define VBLK9X_MAX_TARGETS      1
#define VBLK9X_SECTOR           512UL

/* One request's data buffer is cut into this much: the DOS twin does the same,
 * and a 64 KB boundary is a whole number of sectors, so the sector arithmetic
 * of a split transfer stays exact (a *run* boundary is not, which is why the
 * run list goes into one chain instead). */
#define VBLK9X_CHUNK            65536UL

typedef struct _VBLK9X_DEVICE_EXTENSION {
    vdev32_t    dev;                    /* the virtio-blk function we drive */
    u8          found;
    u8          *mem;                   /* uncached extension: DMA memory */
    u32         mem_phys;
    u32         sectors_lo;             /* capacity, in 512 byte sectors */
    u32         sectors_hi;
    u8          sense[VSCSI_SENSE_LEN];
    u8          sense_len;
    u32         irq;
    /* the runs one chunk's buffer is made of (srb32.c), in the extension
     * rather than on HwStartIo's small stack */
    vbuf32_t    sg[SRB32_MAX_RUNS];
    u32         split;                  /* chunks whose buffer was not one run */
} VBLK9X_DEVICE_EXTENSION, *PVBLK9X_DEVICE_EXTENSION;

/* ------------------------------------------------------------------ */
/* the log: COM1, so a headless test rig can read it                   */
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

static void logdec(u32 v)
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

/* ------------------------------------------------------------------ */
/* sense and completion                                                */
/* ------------------------------------------------------------------ */
static void set_sense(PVBLK9X_DEVICE_EXTENSION ext, u8 key, u8 asc, u8 ascq)
{
    memset32(ext->sense, 0, VSCSI_SENSE_LEN);
    ext->sense[0] = 0xF0;               /* current error, valid */
    ext->sense[2] = key;
    ext->sense[12] = asc;
    ext->sense[13] = ascq;
    ext->sense_len = 18;
}

static void complete(PVOID DeviceExtension, PSCSI_REQUEST_BLOCK Srb, UCHAR status)
{
    PVBLK9X_DEVICE_EXTENSION ext = (PVBLK9X_DEVICE_EXTENSION)DeviceExtension;

    Srb->SrbStatus = status;
    if ((status & ~SRB_STATUS_AUTOSENSE_VALID) == SRB_STATUS_ERROR &&
        ext->sense_len && Srb->SenseInfoBuffer) {
        u32 n = ext->sense_len;

        if (n > Srb->SenseInfoBufferLength)
            n = Srb->SenseInfoBufferLength;
        memcpy32(Srb->SenseInfoBuffer, ext->sense, n);
        Srb->SrbStatus = SRB_STATUS_AUTOSENSE_VALID | SRB_STATUS_ERROR;
    }
    ScsiPortNotification(RequestComplete, DeviceExtension, Srb);
    ScsiPortNotification(NextRequest, DeviceExtension);
}

static void fail(PVOID DeviceExtension, PSCSI_REQUEST_BLOCK Srb,
                 UCHAR key, UCHAR asc)
{
    PVBLK9X_DEVICE_EXTENSION ext = (PVBLK9X_DEVICE_EXTENSION)DeviceExtension;

    set_sense(ext, key, asc, 0);
    Srb->ScsiStatus = 0x02;             /* CHECK CONDITION */
    complete(DeviceExtension, Srb, SRB_STATUS_ERROR);
}

/* copy a synthesised response into the SRB's buffer, and report how much of it
 * actually moved (SCSIPORT's class drivers use DataTransferLength for that) */
static void put_data(PSCSI_REQUEST_BLOCK Srb, const u8 *src, u32 len)
{
    u32 n = len;

    if (!Srb->DataBuffer || !Srb->DataTransferLength) {
        Srb->DataTransferLength = 0;
        return;
    }
    if (n > Srb->DataTransferLength)
        n = Srb->DataTransferLength;
    memcpy32(Srb->DataBuffer, src, n);
    Srb->DataTransferLength = n;
}

/* ------------------------------------------------------------------ */
/* the CDB translation layer                                           */
/* ------------------------------------------------------------------ */
static u32 cdb_be32(const UCHAR *p)
{
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
}

static void do_inquiry(PVOID DeviceExtension, PSCSI_REQUEST_BLOCK Srb)
{
    u8 r[36];
    int i;

    memset32(r, 0, sizeof(r));
    r[0] = 0x00;                        /* direct access block device */
    r[1] = 0x00;                        /* not removable */
    r[2] = 0x04;                        /* SPC-2 */
    r[3] = 0x02;                        /* response data format */
    r[4] = 31;                          /* additional length */
    for (i = 0; i < 8; i++)
        r[8 + i] = (u8)"virtio9x"[i];
    for (i = 0; i < 16; i++)
        r[16 + i] = i < 7 ? (u8)"vblk9x"[i] : (u8)' ';
    for (i = 0; i < 4; i++)
        r[32 + i] = (u8)"1.0 "[i];
    put_data(Srb, r, sizeof(r));
    complete(DeviceExtension, Srb, SRB_STATUS_SUCCESS);
}

static void do_capacity(PVOID DeviceExtension, PSCSI_REQUEST_BLOCK Srb)
{
    PVBLK9X_DEVICE_EXTENSION ext = (PVBLK9X_DEVICE_EXTENSION)DeviceExtension;
    u8 r[8];
    u32 last = ext->sectors_lo ? ext->sectors_lo - 1 : 0;

    r[0] = (u8)(last >> 24);
    r[1] = (u8)(last >> 16);
    r[2] = (u8)(last >> 8);
    r[3] = (u8)last;
    r[4] = 0;
    r[5] = 0;
    r[6] = (u8)(VBLK9X_SECTOR >> 8);
    r[7] = (u8)VBLK9X_SECTOR;
    put_data(Srb, r, sizeof(r));
    complete(DeviceExtension, Srb, SRB_STATUS_SUCCESS);
}

static void do_rw(PVOID DeviceExtension, PSCSI_REQUEST_BLOCK Srb, int write)
{
    PVBLK9X_DEVICE_EXTENSION ext = (PVBLK9X_DEVICE_EXTENSION)DeviceExtension;
    vdev32_t *v = &ext->dev;
    u32 lba, count;
    u32 done = 0, left;

    if (Srb->Cdb[0] == 0x08 || Srb->Cdb[0] == 0x0A) {       /* READ/WRITE(6) */
        lba = ((u32)(Srb->Cdb[1] & 0x1F) << 16) | ((u32)Srb->Cdb[2] << 8) |
              Srb->Cdb[3];
        /* In a 6 byte CDB a length of 0 means 256 blocks (SCSI-2), not "no
         * data": this used to complete the request with success and no data
         * at all, which a class driver reads as a read of zeroes. */
        count = Srb->Cdb[4] ? (u32)Srb->Cdb[4] : 256UL;
    } else {                                                /* READ/WRITE(10) */
        lba = cdb_be32(&Srb->Cdb[2]);
        count = ((u32)Srb->Cdb[7] << 8) | Srb->Cdb[8];
    }
    if (!count) {
        complete(DeviceExtension, Srb, SRB_STATUS_SUCCESS);
        return;
    }
    /* `lba + count` can wrap (LBA 0xFFFFFFFF + 1), so the bound is expressed
     * as a subtraction after checking the start */
    if (ext->sectors_lo && (lba >= ext->sectors_lo ||
                            count > ext->sectors_lo - lba)) {
        fail(DeviceExtension, Srb, 0x05, 0x21);             /* LBA out of range */
        return;
    }
    if (!Srb->DataBuffer || !Srb->DataTransferLength) {
        fail(DeviceExtension, Srb, 0x05, 0x20);
        return;
    }
    /* The CDB says how many sectors the request is for; the SRB says how much
     * room the caller's buffer has.  A CDB asking for more than the buffer can
     * hold is not something to guess about (and the device would write past
     * the end of it), so it is refused here. */
    if (Srb->DataTransferLength < count * VBLK9X_SECTOR) {
        fail(DeviceExtension, Srb, 0x05, 0x24);             /* invalid field */
        return;
    }

    /* One physical address is not the whole transfer: the port driver's Length
     * says how far the run it just translated reaches, and the SRB's buffer is
     * not promised to be contiguous for the whole request (srb32.c).  So each
     * 64 KB chunk is walked run by run and the device gets every run as one
     * chain - no bounce buffer, no copy. */
    done = 0;
    left = count * VBLK9X_SECTOR;
    while (done < left) {
        u32 chunk = left - done;
        srb32_walk_t w;

        if (chunk > VBLK9X_CHUNK)
            chunk = VBLK9X_CHUNK;
        if (srb32_runs(DeviceExtension, Srb, (u8 *)Srb->DataBuffer + done,
                       chunk, ext->sg, &w) || w.truncated) {
            v9x_log(w.truncated ? "VBLK9X: too many runs in one SRB\r\n"
                                : "VBLK9X: SRB buffer not mappable\r\n");
            fail(DeviceExtension, Srb, 0x03, 0x02);         /* medium error */
            return;
        }
        if (w.runs > 1) {
            if (!ext->split)
                v9x_log("VBLK9X: the SRB buffer is not one run, using a "
                        "scatter list\r\n");
            ext->split++;
        }
        if (v32_blk_rw_sg(v, write, lba + done / VBLK9X_SECTOR, 0, ext->sg,
                          w.runs, w.bytes)) {
            ext->sense_len = 0;
            Srb->ScsiStatus = 0x02;
            complete(DeviceExtension, Srb, SRB_STATUS_ERROR);
            return;
        }
        done += chunk;
    }
    Srb->DataTransferLength = count * VBLK9X_SECTOR;
    complete(DeviceExtension, Srb, SRB_STATUS_SUCCESS);
}

static void do_flush(PVOID DeviceExtension, PSCSI_REQUEST_BLOCK Srb)
{
    PVBLK9X_DEVICE_EXTENSION ext = (PVBLK9X_DEVICE_EXTENSION)DeviceExtension;

    if (v32_blk_flush(&ext->dev)) {
        ext->sense_len = 0;
        Srb->ScsiStatus = 0x02;
        complete(DeviceExtension, Srb, SRB_STATUS_ERROR);
        return;
    }
    complete(DeviceExtension, Srb, SRB_STATUS_SUCCESS);
}

static void do_mode_sense(PVOID DeviceExtension, PSCSI_REQUEST_BLOCK Srb)
{
    /* a 6 byte MODE SENSE: header + one caching page (WCE = 0, the device's
     * write cache is not advertised as user switchable here) */
    u8 r[16];

    memset32(r, 0, sizeof(r));
    r[0] = 0x0B;                        /* mode data length */
    r[2] = 0x00;                        /* device specific parameter */
    r[3] = 0x08;                        /* block descriptor length */
    r[4] = 0;                           /* density */
    r[5] = 0;
    r[6] = 0;
    r[7] = 0;                           /* number of blocks (0 = whole device) */
    r[9] = 0;
    r[10] = (u8)(VBLK9X_SECTOR >> 8);
    r[11] = (u8)VBLK9X_SECTOR;
    r[12] = 0x08;                       /* page code: caching */
    r[13] = 0x12;                       /* page length */
    put_data(Srb, r, sizeof(r));
    complete(DeviceExtension, Srb, SRB_STATUS_SUCCESS);
}

static void do_request_sense(PVOID DeviceExtension, PSCSI_REQUEST_BLOCK Srb)
{
    PVBLK9X_DEVICE_EXTENSION ext = (PVBLK9X_DEVICE_EXTENSION)DeviceExtension;
    u8 r[18];

    memset32(r, 0, sizeof(r));
    if (ext->sense_len)
        memcpy32(r, ext->sense, sizeof(r));
    else {
        r[0] = 0xF0;                    /* no sense */
        r[2] = 0x00;
    }
    ext->sense_len = 0;
    put_data(Srb, r, sizeof(r));
    complete(DeviceExtension, Srb, SRB_STATUS_SUCCESS);
}

/* ------------------------------------------------------------------ */
/* adapter discovery and initialisation                                */
/* ------------------------------------------------------------------ */
static ULONG
Vblk9xFindAdapter(
    IN PVOID DeviceExtension,
    IN PVOID HwContext,
    IN PVOID BusInformation,
    IN PCHAR ArgumentString,
    IN OUT PPORT_CONFIGURATION_INFORMATION ConfigInfo,
    OUT PBOOLEAN Again
)
{
    PVBLK9X_DEVICE_EXTENSION ext = (PVBLK9X_DEVICE_EXTENSION)DeviceExtension;
    PVOID mem;

    /* SCSIPORT is not documented to hand over a zeroed device extension, and
     * `ext->found` is what decides whether the adapter comes up at all */
    memset32(DeviceExtension, 0, sizeof(VBLK9X_DEVICE_EXTENSION));

    (VOID)HwContext;
    (VOID)BusInformation;
    (VOID)ArgumentString;
    *Again = FALSE;

    if (!ext->found) {
        vdev32_t *v;

        v32_scan();
        v = v32_find(VTYPE_BLK, 0);
        if (!v) {
            v9x_log("VBLK9X: no virtio-blk device\r\n");
            return SP_RETURN_NOT_FOUND;
        }
        ext->dev = *v;
        ext->found = 1;
        ext->irq = v->irq;
        v9x_log("VBLK9X: found virtio-blk at io ");
        loghex(v->iobase);
        v9x_log("\r\n");
    }

    ConfigInfo->NumberOfBuses = 1;
    ConfigInfo->MaximumNumberOfTargets = VBLK9X_MAX_TARGETS;
    ConfigInfo->InitiatorBusId[0] = 7;
    ConfigInfo->AdapterInterfaceType = PCIBus;
    ConfigInfo->BusInterruptLevel = 0;
    ConfigInfo->BusInterruptVector = 0;
    ConfigInfo->InterruptMode = Latched;
    /* we translate the SRB's data buffer ourselves (win9x/common/srb32.c) */
    ConfigInfo->NeedPhysicalAddresses = TRUE;

    mem = ScsiPortGetUncachedExtension(DeviceExtension, ConfigInfo,
                                       VBLK9X_MEM_SIZE);
    if (!mem) {
        v9x_log("VBLK9X: no uncached extension\r\n");
        return SP_RETURN_ERROR;
    }
    ext->mem = (u8 *)mem;
    /* the physical address of the extension, with the whole block checked to be
     * one run (the page alignment below shifts inside it - srb32.c) */
    {
        u32 phys = 0;

        if (srb32_uncached_phys(DeviceExtension, mem, VBLK9X_MEM_SIZE,
                                &phys)) {
            v9x_log("VBLK9X: the uncached extension is not one run\r\n");
            return SP_RETURN_ERROR;
        }
        if (phys & 0xFFF) {
            u32 aligned = ((u32)mem + 0xFFF) & ~0xFFFUL;

            if (aligned + 4096 > (u32)mem + VBLK9X_MEM_SIZE) {
                v9x_log("VBLK9X: extension not page aligned\r\n");
                return SP_RETURN_ERROR;
            }
            ext->mem_phys = phys + (aligned - (u32)mem);
            ext->mem = (u8 *)aligned;
        } else {
            ext->mem_phys = phys;
        }
    }
    if (ext->mem_phys & 0xFFF) {
        v9x_log("VBLK9X: no page aligned DMA memory\r\n");
        return SP_RETURN_ERROR;
    }
    return SP_RETURN_FOUND;
}

static BOOLEAN
Vblk9xInitialize(IN PVOID DeviceExtension)
{
    PVBLK9X_DEVICE_EXTENSION ext = (PVBLK9X_DEVICE_EXTENSION)DeviceExtension;
    vdev32_t *v = &ext->dev;

    if (!ext->found)
        return FALSE;

    v9x_mem = ext->mem;
    v9x_mem_phys = ext->mem_phys;
    v9x_mem_size = VBLK9X_MEM_SIZE;
    vx.arena_next = 0;

    if (v32_setup(v, 0))
        return FALSE;
    if (v32_blk_attach(v)) {
        v9x_log("VBLK9X: attach failed\r\n");
        return FALSE;
    }
    ext->sectors_lo = v->capacity_lo;
    ext->sectors_hi = v->capacity_hi;
    v32_ready(v);
    v9x_log("VBLK9X: virtio-blk ready, ");
    logdec(ext->sectors_lo);
    v9x_log(" sectors\r\n");
    return TRUE;
}

static BOOLEAN
Vblk9xStartIo(IN PVOID DeviceExtension, IN PSCSI_REQUEST_BLOCK Srb)
{
    u8 op;

    Srb->SrbStatus = SRB_STATUS_PENDING;
    if (Srb->Function != SRB_FUNCTION_EXECUTE_SCSI) {
        switch (Srb->Function) {
        case SRB_FUNCTION_RESET_BUS:
        case SRB_FUNCTION_RESET_DEVICE:
        case SRB_FUNCTION_ABORT_COMMAND:
            complete(DeviceExtension, Srb, SRB_STATUS_SUCCESS);
            break;
        default:
            complete(DeviceExtension, Srb, SRB_STATUS_INVALID_REQUEST);
            break;
        }
        return TRUE;
    }

    op = Srb->Cdb[0];
    switch (op) {
    case 0x00:                          /* TEST UNIT READY */
    case 0x1B:                          /* START STOP UNIT */
        complete(DeviceExtension, Srb, SRB_STATUS_SUCCESS);
        return TRUE;

    case 0x12:                          /* INQUIRY */
        do_inquiry(DeviceExtension, Srb);
        return TRUE;

    case 0x25:                          /* READ CAPACITY(10) */
        do_capacity(DeviceExtension, Srb);
        return TRUE;

    case 0x08: case 0x28:               /* READ(6), READ(10) */
        do_rw(DeviceExtension, Srb, 0);
        return TRUE;

    case 0x0A: case 0x2A:               /* WRITE(6), WRITE(10) */
        do_rw(DeviceExtension, Srb, 1);
        return TRUE;

    case 0x35:                          /* SYNCHRONIZE CACHE(10) */
    case 0x91:                          /* SYNCHRONIZE CACHE(16) */
        do_flush(DeviceExtension, Srb);
        return TRUE;

    case 0x1A:                          /* MODE SENSE(6) */
        do_mode_sense(DeviceExtension, Srb);
        return TRUE;

    case 0x03:                          /* REQUEST SENSE */
        do_request_sense(DeviceExtension, Srb);
        return TRUE;

    default:
        v9x_log("VBLK9X: unsupported CDB ");
        loghex((u32)op);
        v9x_log("\r\n");
        fail(DeviceExtension, Srb, 0x05, 0x20);     /* ILLEGAL REQUEST */
        return TRUE;
    }
}

static BOOLEAN
Vblk9xInterrupt(IN PVOID DeviceExtension)
{
    (VOID)DeviceExtension;
    return FALSE;
}

static BOOLEAN
Vblk9xResetBus(IN PVOID DeviceExtension, IN ULONG PathId)
{
    PVBLK9X_DEVICE_EXTENSION ext = (PVBLK9X_DEVICE_EXTENSION)DeviceExtension;

    (VOID)PathId;
    if (ext->found)
        v32_reset(&ext->dev);
    ScsiPortNotification(NextRequest, DeviceExtension);
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* entry point                                                         */
/* ------------------------------------------------------------------ */

/* The 9x loader calls the exported `DriverEntry`; the compiler decorates a
 * __stdcall symbol to _DriverEntry@8, and wlink cannot name a symbol that
 * contains '@' - so the entry keeps the calling convention and drops the
 * decoration (the same thing vscsi9x.c does, see docs/win9x-plan.md). */
#pragma aux DriverEntry "_*"

ULONG DriverEntry(IN PVOID DriverObject, IN PVOID Argument2)
{
    HW_INITIALIZATION_DATA initData;
    ULONG status;

    v9x_log("\r\nVBLK9X: virtio-blk miniport for Windows 9x\r\n");

    memset32(&initData, 0, sizeof(initData));
    /* 9x's SCSIPORT rejects anything past DeviceId */
    initData.HwInitializationDataSize =
        (ULONG)FIELD_OFFSET(HW_INITIALIZATION_DATA, DeviceId) + sizeof(PVOID);
    initData.HwInitialize = Vblk9xInitialize;
    initData.HwStartIo = Vblk9xStartIo;
    initData.HwInterrupt = Vblk9xInterrupt;
    initData.HwResetBus = Vblk9xResetBus;
    initData.HwFindAdapter = Vblk9xFindAdapter;
    initData.AdapterInterfaceType = PCIBus;
    initData.DeviceExtensionSize = sizeof(VBLK9X_DEVICE_EXTENSION);

    status = ScsiPortInitialize(DriverObject, Argument2, &initData, NULL);
    v9x_log("VBLK9X: ScsiPortInitialize -> ");
    loghex(status);
    v9x_log("\r\n");
    return status;
}
