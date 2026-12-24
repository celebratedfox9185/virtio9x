/*
 * virtio.h - virtio 0.9.5 (legacy PCI) definitions and driver-side state
 *
 * Only the pieces the DOS drivers need are here: the transitional (legacy)
 * I/O window in BAR0, the split virtqueue layout, the three device front
 * ends (blk, scsi, rng), and the little state each of them keeps.  The
 * modern (1.0) MMIO transport is deliberately not used: DOS has no
 * protected-mode setup to run a 1.0 driver in, and every virtio device worth
 * talking to from DOS - QEMU's and the 86Box family - is transitional.
 */
#ifndef VIRTIO_H
#define VIRTIO_H

#include "v9x.h"

/* ------------------------------------------------------------------ *
 * transport
 * ------------------------------------------------------------------ */
#define VIRTIO_PCI_VENDOR       0x1AF4

/* PCI device IDs: transitional devices use 0x1000 + the *legacy* numbering
 * (net 0, block 1, balloon 2, console 3, scsi 4, rng 5, 9p 9 - which is NOT
 * the virtio device type); 1.0 devices use 0x1040 + type.  The type is
 * reliably readable from the PCI *subsystem* ID for both, which is what
 * vdev_type_from_ids() prefers. */
#define VIRTIO_PCI_ID_LEGACY_BASE   0x1000
#define VIRTIO_PCI_ID_LEGACY_MAX    0x103F
#define VIRTIO_PCI_ID_MODERN_BASE   0x1040
#define VIRTIO_PCI_ID_MODERN_MAX    0x107F

/* virtio device types (1.0 numbering, used by the subsystem ID) */
#define VTYPE_NET       1
#define VTYPE_BLK       2
#define VTYPE_CONSOLE   3          /* virtio-console/serial: two queues, raw bytes */
#define VTYPE_RNG       4
#define VTYPE_BALLOON   5
#define VTYPE_SCSI      8
#define VTYPE_9P        9
#define VTYPE_GPU       16         /* virtio-gpu:  0x1050 (and virtio-vga,
                                    * which is the same function with a VGA
                                    * compatibility window), modern only */
#define VTYPE_INPUT     18         /* virtio-input: 0x1052, modern only */
#define VTYPE_FS        26         /* virtio-fs:    0x105A, modern only */

/* the modern (virtio 1.0) register block, at the address the capability
 * names.  Offsets are the spec's; a virtio-pci device puts this block in the
 * memory BAR its "common configuration" capability points at (BAR4 here, at
 * 0xFE000000 - above 1 MB, which is why dos/common/flat16.asm exists). */
#define VPCI_COMMON_DEVICE_FEATURE_SELECT   0x00
#define VPCI_COMMON_DEVICE_FEATURE          0x04    /* u32 */
#define VPCI_COMMON_GUEST_FEATURE_SELECT    0x08
#define VPCI_COMMON_GUEST_FEATURE           0x0C    /* u32 */
#define VPCI_COMMON_MSIX_CONFIG             0x10    /* u16 */
#define VPCI_COMMON_NUM_QUEUES              0x12    /* u16 */
#define VPCI_COMMON_DEVICE_STATUS           0x14    /* u8  */
#define VPCI_COMMON_CONFIG_GENERATION       0x15    /* u8  */
#define VPCI_COMMON_QUEUE_SELECT            0x16    /* u16 */
#define VPCI_COMMON_QUEUE_SIZE              0x18    /* u16 */
#define VPCI_COMMON_QUEUE_MSIX_VECTOR       0x1A    /* u16 */
#define VPCI_COMMON_QUEUE_ENABLE            0x1C    /* u16 */
#define VPCI_COMMON_QUEUE_NOTIFY_OFF        0x1E    /* u16 */
#define VPCI_COMMON_QUEUE_DESC              0x20    /* u64 */
#define VPCI_COMMON_QUEUE_DRIVER            0x28    /* u64 */
#define VPCI_COMMON_QUEUE_DEVICE            0x30    /* u64 */

/* PCI capability: what a virtio-pci capability record looks like */
#define VPCI_CAP_ID_VENDOR      0x09
#define VPCI_CAP_TYPE_COMMON    1
#define VPCI_CAP_TYPE_NOTIFY    2
#define VPCI_CAP_TYPE_ISR       3
#define VPCI_CAP_TYPE_DEVICE    4

/* legacy register window, BAR0 (I/O space) */
#define VQ_HOST_FEATURES        0x00    /* r  u32 */
#define VQ_GUEST_FEATURES       0x04    /* w  u32 */
#define VQ_QUEUE_PFN            0x08    /* rw u32 */
#define VQ_QUEUE_NUM            0x0C    /* r  u16 */
#define VQ_QUEUE_SELECT         0x0E    /* w  u16 */
#define VQ_QUEUE_NOTIFY         0x10    /* w  u16 */
#define VQ_STATUS               0x12    /* rw u8  */
#define VQ_ISR                  0x13    /* r  u8; reading it clears it */
#define VQ_CONFIG               0x14    /* device specific config */

#define VS_ACKNOWLEDGE          0x01
#define VS_DRIVER               0x02
#define VS_DRIVER_OK            0x04
#define VS_FEATURES_OK          0x08
#define VS_NEEDS_RESET          0x40
#define VS_FAILED               0x80

#define VF_NOTIFY_ON_EMPTY      24
#define VF_ANY_LAYOUT           25
#define VF_RING_INDIRECT_DESC   28
#define VF_RING_EVENT_IDX       29
#define VF_VERSION_1            32

/* virtio-blk features / request types */
#define VBLK_F_SIZE_MAX         1
#define VBLK_F_SEG_MAX          2
#define VBLK_F_GEOMETRY         4
#define VBLK_F_RO               5
#define VBLK_F_BLK_SIZE         6
#define VBLK_F_FLUSH            9
#define VBLK_F_TOPOLOGY         10
#define VBLK_T_IN               0
#define VBLK_T_OUT              1
#define VBLK_T_FLUSH            4

/* virtio-net: 0 = receive, 1 = transmit, 2 = control */
#define VNET_Q_RX               0
#define VNET_Q_TX               1
#define VNET_F_CSUM             0
#define VNET_F_GUEST_CSUM       1
#define VNET_F_MAC              5
#define VNET_F_GSO              6
#define VNET_F_MRG_RXBUF        15
#define VNET_F_STATUS           16
#define VNET_Q_CTRL             2

/* virtio-scsi queues: QEMU and the 86Box device both number them control 0,
 * event 1, requests 2.., which is also what a Linux guest expects */
#define VSCSI_Q_CTRL            0
#define VSCSI_Q_EVENT           1
#define VSCSI_Q_REQ             2
#define VSCSI_SENSE_LEN         96
#define VSCSI_CDB_LEN           32

/* descriptor flags */
#define VDESC_F_NEXT            1
#define VDESC_F_WRITE           2       /* buffer is device-writable */
#define VDESC_F_INDIRECT        4

/* ------------------------------------------------------------------ *
 * virtqueue
 * ------------------------------------------------------------------ */
typedef struct vq {
    u16  sel;                  /* queue index on the device */
    u16  num;                  /* size we use (= what the device reports) */
    u16  max_num;
    u16  base_seg;             /* page aligned block holding the rings */
    u32  base_lin;             /* its physical address (= PFN << 12) */
    u16  alloc_seg;            /* paragraph block start (for the MCB) */
    u16  alloc_paras;
    u16  avail_off;            /* offset of the avail ring in the block */
    u16  used_off;             /* offset of the used ring in the block */
    u16  notify_off;           /* modern: this queue's doorbell offset */
    u16  last_used;            /* last used->idx we consumed */
    u16  next_idx;             /* next avail ring slot */
    u16  desc_next;            /* next descriptor index to hand out */
    u16  busy;
} vq_t;

/* one virtio-input event, the Linux input-event layout the device uses */
typedef struct {
    u16 type;
    u16 code;
    u32 value;
} vinput_event;

/* the event types/codes a mouse (and a keyboard) needs */
#define VINPUT_EV_SYN       0
#define VINPUT_EV_KEY       1
#define VINPUT_EV_REL       2
#define VINPUT_EV_ABS       3
#define VINPUT_BTN_LEFT     0x110
#define VINPUT_BTN_RIGHT    0x111
#define VINPUT_BTN_MIDDLE   0x112
#define VINPUT_REL_X        0
#define VINPUT_REL_Y        1
#define VINPUT_REL_WHEEL    8
#define VINPUT_ABS_X        0
#define VINPUT_ABS_Y        1

/* a buffer handed to vq_submit() */
typedef struct {
    u32 addr;                  /* physical address */
    u32 len;                   /* byte count */
    u16 writable;              /* 1: device writes into it */
} vbuf_t;

/* ------------------------------------------------------------------ *
 * a virtio device
 *
 * Two transports live in this struct.  A legacy (0.9.5 / transitional)
 * function is driven through the I/O window in BAR0 (iobase).  A modern
 * (virtio 1.0) function - virtio-input and virtio-fs are modern only - has
 * no I/O BAR at all: it is reached through the four windows the PCI
 * capability list names, which sit in a memory BAR above 1 MB, and every
 * access to them goes through dos/common/flat16.asm.
 * ------------------------------------------------------------------ */
typedef struct vdev {
    u8   used;
    u8   type;                 /* VTYPE_* */
    u8   bus, dev, fn;
    u8   irq;
    u8   irq_pin;
    u8   modern;               /* 1: virtio 1.0, m_* windows below */
    u32  m_common;             /* common configuration window */
    u32  m_notify;             /* notification (doorbell) window */
    u32  m_isr;                /* ISR status window */
    u32  m_device;             /* device-specific configuration window */
    u16  m_notify_mult;        /* notify_off_multiplier from the capability */
    u16  iobase;
    u32  host_features;
    u32  features;             /* features we accepted */
    u32  dev_features;
    u16  num_queues;
    vq_t q[3];                 /* [0] = the queue we use; scsi: request queue */
    u32  capacity_lo, capacity_hi;   /* blk: 512 byte sectors */
    u16  blk_size;
    u32  seg_max;
    u32  size_max;
    u8   mac[6];               /* net */
    u8   link_up;
    u16  sense_len;            /* scsi */
    u16  cdb_len;
    u16  ready;
} vdev_t;

/* scsi result of one command */
typedef struct {
    u8  sense[VSCSI_SENSE_LEN];
    u8  sense_len;
    u8  status;                 /* SCSI status byte */
    u8  response;               /* virtio-scsi response code */
    u8  residual_0, residual_1, residual_2, residual_3;
} scsi_result;

#define SCSI_DIR_NONE   0
#define SCSI_DIR_IN     1
#define SCSI_DIR_OUT    2

/* ------------------------------------------------------------------ *
 * PCI helpers
 * ------------------------------------------------------------------ */
u32  pci_cfg_read32(u8 bus, u8 dev, u8 fn, u8 reg);
void pci_cfg_write32(u8 bus, u8 dev, u8 fn, u8 reg, u32 val);
u16  pci_cfg_read16(u8 bus, u8 dev, u8 fn, u8 reg);
u8   pci_cfg_read8(u8 bus, u8 dev, u8 fn, u8 reg);
void pci_cfg_write16(u8 bus, u8 dev, u8 fn, u8 reg, u16 val);
void pci_cfg_write8(u8 bus, u8 dev, u8 fn, u8 reg, u8 val);
u8   pci_header_type(u8 bus, u8 dev, u8 fn);
u32  pci_mem_bar_size(u8 bus, u8 dev, u8 fn, u8 bar);
u32  pci_assign_mem_bar(u8 bus, u8 dev, u8 fn, u8 bar, u32 want);
u8   pci_irq_line(u8 bus, u8 dev, u8 fn);
u32  pci_io_bar_size(u8 bus, u8 dev, u8 fn, u8 bar);
u32  pci_assign_io_bar(u8 bus, u8 dev, u8 fn, u8 bar, u16 want);
void pci_enable(u8 bus, u8 dev, u8 fn);
void pci_disable_irq(u8 bus, u8 dev, u8 fn);

/* ------------------------------------------------------------------ *
 * device discovery / setup
 * ------------------------------------------------------------------ */
void vdev_scan(void);
int  vdev_count(void);
vdev_t *vdev_get(int i);
vdev_t *vdev_find_type(u8 type, int nth);
u8   vdev_type_from_ids(u16 vendor, u16 device, u16 subsystem);
int  vdev_setup(vdev_t *v, u32 want_features);
void vdev_ready(vdev_t *v);
void vdev_reset(vdev_t *v);
void vdev_dump(vdev_t *v);

/* ------------------------------------------------------------------ *
 * the modern (virtio 1.0) transport, dos/common/virtio1.c
 *
 * vdev1_caps() is called by vdev_scan() for every modern-only function;
 * the rest is the same shape as the legacy calls above, so a front end can
 * drive either transport with one if.
 * ------------------------------------------------------------------ */
int  vdev1_caps(vdev_t *v);
int  vdev1_setup(vdev_t *v, u32 want_features);
void vdev1_ready(vdev_t *v);
void vdev1_reset(vdev_t *v);
u8   vdev1_cfg_read8(vdev_t *v, u32 off);
u16  vdev1_cfg_read16(vdev_t *v, u32 off);
u32  vdev1_cfg_read32(vdev_t *v, u32 off);
void vdev1_cfg_write8(vdev_t *v, u32 off, u8 val);
void vdev1_cfg_write32(vdev_t *v, u32 off, u32 val);
int  vq1_setup(vdev_t *v, u16 sel, vq_t *q);
void vq1_set_arena(u16 seg, u32 bytes);
int  vq1_submit(vdev_t *v, vq_t *q, vbuf_t *bufs, int nbufs, u32 *out_len);
int  vq1_submit_at(vdev_t *v, vq_t *q, u16 head, vbuf_t *bufs, int nbufs);
int  vq1_poll_used(vdev_t *v, vq_t *q, u32 *out_len, u16 *out_id);
void vq1_notify(vdev_t *v, vq_t *q);
void vq1_ack_isr(vdev_t *v);
u16  vq1_max_num(void);

/* ------------------------------------------------------------------ *
 * virtqueues
 * ------------------------------------------------------------------ */
int  vq_setup(vdev_t *v, u16 sel, vq_t *q);
void vq_set_arena(u16 seg, u32 bytes);
int  vq_submit_nowait(vdev_t *v, vq_t *q, vbuf_t *bufs, int nbufs);
int  vq_poll_used(vdev_t *v, vq_t *q, u32 *out_len);
int  vq_submit(vdev_t *v, vq_t *q, vbuf_t *bufs, int nbufs, u32 *out_len);
void vq_free(vq_t *q);
void vq_dump(vdev_t *v, vq_t *q);

/* ------------------------------------------------------------------ *
 * front ends
 * ------------------------------------------------------------------ */
int  blk_attach(vdev_t *v);
int  scsi_attach(vdev_t *v);
int  rng_attach(vdev_t *v);

int  blk_rw(vdev_t *v, int write, u32 sec_lo, u32 sec_hi, rmaddr buf, u16 nsec);
int  blk_read(vdev_t *v, u32 lo, u32 hi, rmaddr buf, u16 nsec);
int  blk_write(vdev_t *v, u32 lo, u32 hi, rmaddr buf, u16 nsec);
int  blk_flush(vdev_t *v);
int  blk_peek_sector(vdev_t *v, u32 lo, u32 hi, u8 *dst, u16 bytes);

int  scsi_cmd(vdev_t *v, u8 target, u16 lun, u8 *cdb, u8 cdblen,
              rmaddr data, u32 datalen, u8 dir, scsi_result *res);
int  scsi_inquiry(vdev_t *v, u8 target, u16 lun, u8 *out36);
int  scsi_read_capacity(vdev_t *v, u8 target, u16 lun, u32 *last_lba, u32 *blklen);
int  scsi_rw10(vdev_t *v, u8 target, u16 lun, int write, u32 lba, u16 blocks,
               rmaddr buf, scsi_result *res);
int  scsi_test_unit_ready(vdev_t *v, u8 target, u16 lun, scsi_result *res);
int  scsi_sync_cache(vdev_t *v, u8 target, u16 lun);

int  vnet_attach(vdev_t *v);
int  vnet_tx(vdev_t *v, rmaddr frame, u16 len);
int  vnet_rx_post(vdev_t *v, rmaddr buf);
int  vnet_rx_poll(vdev_t *v);

int  rng_read(vdev_t *v, rmaddr buf, u32 len);
int  rng_read_near(vdev_t *v, u8 *dst, u16 len);
u32  rng_word(vdev_t *v);

/* ------------------------------------------------------------------ *
 * staging area: one request in flight at a time per driver instance
 * ------------------------------------------------------------------ */
typedef struct {
    u8  req[64];
    u8  status;
    u8  resp[12 + VSCSI_SENSE_LEN];
} reqstage_t;

extern reqstage_t rs;

/* the segment our own data lives in: the program/driver entry point fills
 * this in, and everything that needs the physical address of a buffer of
 * ours goes through OWN_PHYS() */
extern u16 my_ds;
#define OWN_PHYS(p)     phys_of(my_ds, (u16)(u32)(p))

u16 __cdecl seg_ds(void);
u16 __cdecl seg_cs(void);

/* ------------------------------------------------------------------ *
 * virtio-console (dos/common/vserial.c)
 *
 * Two queues - 0 host->guest, 1 guest->host - and raw bytes: no header and
 * nothing to negotiate.  The arena has to come from DOS (dos_alloc), like
 * VNET.SYS's: two 1024-entry rings do not fit in a driver's 64K segment.
 * ------------------------------------------------------------------ */
/* virtio-9p (dos/common/v9p.c): a 9P2000.L client over one queue - the host
 * directory QEMU's -virtfs serves, one request/reply pair at a time */
int  __cdecl v9p_init(vdev_t *v);
const char *__cdecl v9p_mount_tag(void);
int  __cdecl v9p_version(void);
int  __cdecl v9p_attach(u32 fid, const char *aname);
int  __cdecl v9p_walk(u32 fid, u32 newfid, const char *name);
int  __cdecl v9p_open(u32 fid, u32 flags);
int  __cdecl v9p_read(u32 fid, u32 off, void *dst, u32 count, u16 max);
int  __cdecl v9p_readdir(u32 fid, u32 off_lo, u32 off_hi, void *dst, u32 count,
                         u16 max);
int  __cdecl v9p_clunk(u32 fid);
int  __cdecl v9p_walkpath(u32 fid, u32 newfid, const char *path);
int  __cdecl v9p_getattr(u32 fid, u32 *mode, u32 *size, u32 *mtime);
int  __cdecl v9p_is_modern(void);
u16  __cdecl v9p_dirent(const u8 *p, const u8 **name, u16 *name_len);
u32  __cdecl v9p_dirent_offset(const u8 *p);
u32  __cdecl v9p_dirent_offset_hi(const u8 *p);

/* virtio-input (dos/common/vinput.c): the event queue, 8-byte events, plus
 * the device's configuration request window (its name, its event bits and a
tablet's axis range) */
int  __cdecl vinput_init(vdev_t *v);
int  __cdecl vinput_name(char *dst, u16 max);
u32  __cdecl vinput_evbits(u8 evtype, u32 *out);
int  __cdecl vinput_probe(void);
u32  __cdecl vinput_relbits(void);
u32  __cdecl vinput_absbits(void);
int  __cdecl vinput_is_rel(void);
int  __cdecl vinput_is_abs(void);
int  __cdecl vinput_absinfo(u8 axis, s32 *min, s32 *max, s32 *res);
int  __cdecl vinput_post(void);
int  __cdecl vinput_poll(vinput_event *out, int max);
int  __cdecl vinput_ready(void);
#define VINPUT_MAX_EVENTS   16      /* one poll call can return this many */

/* the config selectors, so a caller can ask for something this front end
 * does not wrap (the device id block, its serial number, ...) */
#define VINPUT_CFG_ID_NAME      1
#define VINPUT_CFG_ID_SERIAL    2
#define VINPUT_CFG_ID_DEVIDS    3
#define VINPUT_CFG_PROP_BITS    0x10
#define VINPUT_CFG_EVBITS       0x11
#define VINPUT_CFG_ABS_INFO     0x12
u8   __cdecl vinput_cfg8(u8 select, u8 subsel, u16 off);

int  __cdecl vserial_init(vdev_t *v, u16 arena_seg, u32 arena_bytes);
int  __cdecl vserial_write(const void *src, u16 len);
int  __cdecl vserial_read(void *dst, u16 max);
vdev_t *__cdecl vserial_device(void);

#endif /* VIRTIO_H */
