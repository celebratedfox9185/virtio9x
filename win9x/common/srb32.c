/*
 * srb32.c - the run list of an SRB's data buffer, shared by the two 9x storage
 * miniports (win9x/scsi/vscsi9x.c and win9x/blk/vblk9x.c).
 *
 * Why this exists.  ScsiPortGetPhysicalAddress() translates *one address* and
 * reports through its OUT Length how many bytes are physically contiguous from
 * there.  It does not promise that the SRB's data buffer is contiguous for
 * DataTransferLength: the port driver hands over a buffer whose pages may be
 * scattered (the DDK's own wording is that Length receives the number of bytes
 * "that are contiguous with the returned address"), and a driver that takes the
 * first physical address and gives the device the whole transfer length is
 * telling it to write past the end of that run, into whatever physical memory
 * happens to follow.  That is silent memory corruption - and a polled miniport
 * with no completion interrupt cannot even watch it happen.
 *
 * So the buffer is walked run by run: translate at the current address, take
 * the Length the port driver reported (clamped to what is left of the
 * transfer), record the run, continue.  What comes out is exactly what a
 * virtio chain can carry without a bounce buffer - one descriptor per run -
 * which is also how the DOS twin treats the segment:offset a DOS request
 * carries, and why neither side needs a copy.
 *
 * The walk is bounded: a buffer that needs more than SRB32_MAX_RUNS runs comes
 * back flagged as truncated and the caller fails the request with a log line,
 * instead of sending a chain that does not cover the transfer.  It cannot be
 * split around the problem, because a run boundary is not sector aligned and a
 * read's CDB has to stay sector aligned - the same reason the DOS side keeps a
 * transfer inside one 64 KB window.
 */
#include "srb32.h"

int srb32_uncached_phys(PVOID DeviceExtension, PVOID mem, u32 size, u32 *phys)
{
    ULONG run = 0;
    SCSI_PHYSICAL_ADDRESS pa;

    pa = ScsiPortGetPhysicalAddress(DeviceExtension, NULL, mem, &run);
    if (!pa.LowPart || pa.HighPart || run < size)
        return -1;
    *phys = pa.LowPart;
    return 0;
}

int srb32_runs(PVOID DeviceExtension, PSCSI_REQUEST_BLOCK Srb,
               PVOID buffer, u32 len, vbuf32_t *sg, srb32_walk_t *w)
{
    u8 *p = (u8 *)buffer;
    u32 done = 0;

    w->runs = 0;
    w->bytes = 0;
    w->truncated = 0;

    if (!buffer || !len)
        return 0;                       /* no data part: nothing to walk */

    while (done < len) {
        ULONG run = 0;
        SCSI_PHYSICAL_ADDRESS pa;
        u32 left = len - done;

        pa = ScsiPortGetPhysicalAddress(DeviceExtension, Srb, p + done, &run);
        /* A zero low part means the port driver could not translate the
         * address; a non-zero high part means the answer is above 4 GB, which
         * a virtio descriptor (a 32 bit field) cannot name; and a zero Length
         * means it would not say how far the run reaches, which would leave
         * this loop unable to advance.  All three are a failed request, not a
         * run to record. */
        if (!pa.LowPart || pa.HighPart || !run)
            return -1;
        if (run > left)
            run = left;                 /* never hand over more than the SRB's */
        if (w->runs >= SRB32_MAX_RUNS) {
            w->truncated = 1;
            return 0;
        }
        sg[w->runs].addr = pa.LowPart;
        sg[w->runs].len = run;
        sg[w->runs].writable = 0;       /* the caller sets the direction */
        w->runs++;
        w->bytes += run;
        done += run;
    }
    return 0;
}
