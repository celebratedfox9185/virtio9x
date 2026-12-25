/*
 * vscsi.c - virtio-scsi front end.
 *
 * Queue order: QEMU and the 86Box virtio-scsi device both put the control
 * queue at index 0, the event queue at 1 and the request queues from 2 up,
 * which is also what a Linux guest expects; the request queue is therefore
 * queue 2.
 *
 * Request (legacy layout, no ANY_LAYOUT): the OUT buffer holds
 *      lun[8] tag[8] task_attr prio crn cdb[32]     (19 + 32 bytes = 51)
 * and the response IN buffer holds
 *      sense_len[4] residual[4] status_qualifier[2] status response sense[96]
 * i.e. 12 + 96 = 108 bytes.  Both sizes match what the Linux virtio-scsi
 * driver uses and what the device side validates against (the LUN for a
 * target is the SAM-5 single-level encoding: lun[0] = 1, lun[1] = target).
 *
 * The IN buffers have to come response-first: without ANY_LAYOUT both QEMU
 * and our own device take the first IN buffer as the response and everything
 * after it as payload.
 */
#include "v9x.h"
#include "virtio.h"

#define REQ_LEN     51          /* 19 byte header + 32 byte CDB            */
#define REQ_HDR     19
#define RESP_LEN    108         /* 12 byte header + 96 byte sense area     */
#define RESP_HDR    12

static u32 scsi_tag = 1;

static void put32(u8 *p, u32 v)
{
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
    p[2] = (u8)(v >> 16);
    p[3] = (u8)(v >> 24);
}

int scsi_attach(vdev_t *v)
{
    u32 cfg;

    if (vq_setup(v, VSCSI_Q_REQ, &v->q[0]) < 0)
        return -1;
    v->num_queues = 1;
    v->q[0].sel = VSCSI_Q_REQ;

    cfg = io_ind(v->iobase + VQ_CONFIG + 20);
    v->sense_len = (u16)(cfg & 0xFFFF);
    if (v->sense_len > VSCSI_SENSE_LEN)
        v->sense_len = VSCSI_SENSE_LEN;
    cfg = io_ind(v->iobase + VQ_CONFIG + 24);
    v->cdb_len = (u16)(cfg & 0xFFFF);
    if (v->cdb_len > VSCSI_CDB_LEN)
        v->cdb_len = VSCSI_CDB_LEN;

    /* The driver tells the device how much sense data and how large a CDB
     * it will use; the device's own values are the upper bound. */
    io_outd(v->iobase + VQ_CONFIG + 20, (u32)(v->sense_len ? v->sense_len : VSCSI_SENSE_LEN));
    io_outd(v->iobase + VQ_CONFIG + 24, (u32)(v->cdb_len ? v->cdb_len : VSCSI_CDB_LEN));
    if (!v->sense_len)
        v->sense_len = VSCSI_SENSE_LEN;
    if (!v->cdb_len)
        v->cdb_len = VSCSI_CDB_LEN;

    if (dbg_level >= 2) {
        dbg_puts("  virtio-scsi sense_size=");
        dbg_dec(v->sense_len);
        dbg_puts(" cdb_size=");
        dbg_dec(v->cdb_len);
        dbg_nl();
    }
    return 0;
}

static int scsi_cmd_once(vdev_t *v, u8 target, u16 lun, u8 *cdb, u8 cdblen,
                         rmaddr data, u32 datalen, u8 dir, scsi_result *res)
{
    vbuf_t bufs[3];
    u32 ulen = 0;
    u16 i;
    int nb = 0;
    int rc;

    if (cdblen > VSCSI_CDB_LEN)
        return -1;

    zero_bytes(&rs.req[0], REQ_LEN);
    rs.req[0] = 1;                       /* SAM-5 single level LUN */
    rs.req[1] = target;
    rs.req[2] = (u8)((lun >> 8) & 0x3F);
    rs.req[3] = (u8)(lun & 0xFF);
    put32(&rs.req[8], scsi_tag);
    put32(&rs.req[12], 0);
    scsi_tag++;
    rs.req[16] = 0;                      /* task attribute: simple */
    rs.req[17] = 0;                      /* priority */
    rs.req[18] = 0;                      /* crn */
    for (i = 0; i < cdblen; i++)
        rs.req[REQ_HDR + i] = cdb[i];

    zero_bytes(&rs.resp[0], RESP_LEN);
    rs.resp[10] = 0xFF;                  /* status: device must overwrite */
    rs.resp[11] = 0xFF;

    /* The chain follows the layout of spec 5.6.6.1: request, data-out,
       response, data-in.  The response is therefore the *first*
       device-writable buffer and the data-in comes after it - which is also
       what QEMU (whose legacy path takes the first IN buffer as the
       response) and the Linux driver do. */
    /* Chain order (spec 5.6.6.1, and what QEMU's legacy path expects):
     *   request (out), data-out (out), response (in), data-in (in)
     * The response is the *first* device-writable buffer, so for a read it
     * comes before the data.  Getting this wrong makes the device write the
     * response into the data buffer and the payload somewhere else. */
    bufs[nb].addr = OWN_PHYS(&rs.req[0]);
    bufs[nb].len = REQ_LEN;
    bufs[nb].writable = 0;
    nb++;

    if (datalen && dir == SCSI_DIR_OUT) {
        bufs[nb].addr = phys_of(data.seg, data.off);
        bufs[nb].len = datalen;
        bufs[nb].writable = 0;
        nb++;
    }

    bufs[nb].addr = OWN_PHYS(&rs.resp[0]);
    bufs[nb].len = RESP_LEN;
    bufs[nb].writable = 1;
    nb++;

    if (datalen && dir == SCSI_DIR_IN) {
        bufs[nb].addr = phys_of(data.seg, data.off);
        bufs[nb].len = datalen;
        bufs[nb].writable = 1;
        nb++;
    }

    rc = vq_submit(v, &v->q[0], bufs, nb, &ulen);
    if (rc)
        return rc;

    if (res) {
        u32 sense_len = (u32)rs.resp[0] | ((u32)rs.resp[1] << 8) |
                        ((u32)rs.resp[2] << 16) | ((u32)rs.resp[3] << 24);
        if (sense_len > VSCSI_SENSE_LEN)
            sense_len = VSCSI_SENSE_LEN;
        res->sense_len = (u8)sense_len;
        res->residual_0 = rs.resp[4];
        res->residual_1 = rs.resp[5];
        res->residual_2 = rs.resp[6];
        res->residual_3 = rs.resp[7];
        res->status = rs.resp[10];
        res->response = rs.resp[11];
        for (i = 0; i < (u16)sense_len; i++)
            res->sense[i] = rs.resp[RESP_HDR + i];
    }
    if (rs.resp[11] != 0)               /* virtio transport response != OK */
        return 0x300 | rs.resp[11];
    return 0;
}

/* A device that has just been reset (or powered on) answers the first
 * command with CHECK CONDITION and a UNIT ATTENTION sense key; every driver
 * is expected to notice that and issue the command again.  Do that here so
 * that the callers do not have to. */
#define SCSI_STATUS_CHECK_CONDITION 0x02
#define SCSI_SENSE_UNIT_ATTENTION   0x06

int scsi_cmd(vdev_t *v, u8 target, u16 lun, u8 *cdb, u8 cdblen,
             rmaddr data, u32 datalen, u8 dir, scsi_result *res)
{
    int attempt;
    int rc = 0;

    for (attempt = 0; attempt < 3; attempt++) {
        rc = scsi_cmd_once(v, target, lun, cdb, cdblen, data, datalen, dir, res);
        if (rc)
            return rc;
        if (!res || res->status != SCSI_STATUS_CHECK_CONDITION)
            return 0;
        if (res->sense_len < 3 || (res->sense[2] & 0x0F) != SCSI_SENSE_UNIT_ATTENTION)
            return 0;
        if (dbg_level >= 2) {
            dbg_puts("  scsi: unit attention, retrying (");
            dbg_dec(attempt + 1);
            dbg_puts(")\n");
        }
    }
    return rc;
}

int scsi_inquiry(vdev_t *v, u8 target, u16 lun, u8 *out36)
{
    u8 cdb[6];
    scsi_result res;
    rmaddr buf;
    int rc;

    zero_bytes(cdb, sizeof(cdb));
    cdb[0] = 0x12;              /* INQUIRY */
    cdb[4] = 36;
    buf.seg = my_ds;
    buf.off = (u16)(u32)out36;
    rc = scsi_cmd(v, target, lun, cdb, 6, buf, 36, SCSI_DIR_IN, &res);
    if (rc)
        return rc;
    if (res.status)
        return 0x400 | res.status;
    return 0;
}

int scsi_read_capacity(vdev_t *v, u8 target, u16 lun, u32 *last_lba, u32 *blklen)
{
    u8 cdb[10];
    scsi_result res;
    u8 buf[8];
    int rc;

    zero_bytes(cdb, sizeof(cdb));
    cdb[0] = 0x25;              /* READ CAPACITY (10) */
    rc = scsi_cmd(v, target, lun, cdb, 10, RMK(my_ds, (u16)(u32)buf), 8, SCSI_DIR_IN, &res);
    if (rc)
        return rc;
    if (res.status)
        return 0x500 | res.status;
    if (last_lba)
        *last_lba = (u32)buf[0] << 24 | (u32)buf[1] << 16 | (u32)buf[2] << 8 | buf[3];
    if (blklen)
        *blklen = (u32)buf[4] << 24 | (u32)buf[5] << 16 | (u32)buf[6] << 8 | buf[7];
    return 0;
}

/* READ(10)/WRITE(10) in the device's own block length.
 *
 * The block length comes from READ CAPACITY and is part of the answer: a
 * 512-byte assumption gives the wrong *amount* of data on any other device -
 * a CD-ROM's 2048 byte blocks or a 4Kn disk's 4096 would have a quarter (or
 * an eighth) of every block delivered into a buffer sized for 512 byte
 * sectors, and the device would report a residual rather than an error.  So
 * the length is a parameter and every front end passes the one the device
 * reported; the transfer length of the request is blocks * blklen. */
int scsi_rw_blocks(vdev_t *v, u8 target, u16 lun, int write, u32 lba,
                   u16 blocks, u16 blklen, rmaddr buf, scsi_result *res)
{
    u8 cdb[10];

    zero_bytes(cdb, sizeof(cdb));
    cdb[0] = write ? 0x2A : 0x28;
    cdb[2] = (u8)(lba >> 24);           /* big-endian, per SCSI */
    cdb[3] = (u8)(lba >> 16);
    cdb[4] = (u8)(lba >> 8);
    cdb[5] = (u8)lba;
    cdb[7] = (u8)(blocks >> 8);
    cdb[8] = (u8)blocks;
    return scsi_cmd(v, target, lun, cdb, 10, buf, (u32)blocks * (u32)blklen,
                    write ? SCSI_DIR_OUT : SCSI_DIR_IN, res);
}

/* the 512 byte special case the block/INT 13h paths have always used */
int scsi_rw10(vdev_t *v, u8 target, u16 lun, int write, u32 lba,
              u16 blocks, rmaddr buf, scsi_result *res)
{
    return scsi_rw_blocks(v, target, lun, write, lba, blocks, 512, buf, res);
}

/* The pass-through layer, and the only one there is.
 *
 * A caller hands over a CDB it built itself (a scanner's SET WINDOW, a tape's
 * READ, a CD writer's commands), the direction and the buffer; what comes
 * back is the SCSI status and the sense bytes.  This deliberately goes
 * through the very same path every read and write above uses - one chain
 * built response-first, one poll, one sense/unit-attention retry - so
 * "pass-through" cannot become a second, quietly different implementation of
 * the transport.  ASPI's SC_EXEC_SCSI_CMD is this function; so is a block
 * driver's IOCTL pass-through. */
int scsi_passthru(vdev_t *v, u8 target, u16 lun, u8 *cdb, u8 cdblen,
                  rmaddr buf, u32 len, u8 dir, scsi_result *res)
{
    return scsi_cmd(v, target, lun, cdb, cdblen, buf, len, dir, res);
}

int scsi_test_unit_ready(vdev_t *v, u8 target, u16 lun, scsi_result *res)
{
    u8 cdb[6];

    zero_bytes(cdb, sizeof(cdb));
    cdb[0] = 0x00;
    return scsi_cmd(v, target, lun, cdb, 6, RMK(0, 0), 0, SCSI_DIR_NONE, res);
}

int scsi_sync_cache(vdev_t *v, u8 target, u16 lun)
{
    u8 cdb[10];
    scsi_result res;

    zero_bytes(cdb, sizeof(cdb));
    cdb[0] = 0x35;              /* SYNCHRONIZE CACHE (10) */
    return scsi_cmd(v, target, lun, cdb, 10, RMK(0, 0), 0, SCSI_DIR_NONE, &res);
}
