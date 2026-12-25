/*
 * v9x32.h - base definitions for the 32-bit (Windows 9x) virtio core.
 *
 * The Windows 9x drivers run in ring 0 inside a VxD (the storage driver is a
 * SCSI miniport loaded by SCSIPORT.PDR, the entropy device is a VxD of its
 * own), so the world here is very different from the DOS side: flat 32-bit
 * addressing, no segments, no DOS memory allocation, and port and PCI I/O can
 * be done directly.  What stays the same is the protocol: the legacy PCI
 * transport and the split virtqueue, with the same ring layout, the same
 * queue size problem (the legacy interface cannot shrink a queue, so a
 * 1024 descriptor ring has to be allocated) and the same request formats.
 */
#ifndef V9X32_H
#define V9X32_H

typedef unsigned char       u8;
typedef unsigned short      u16;
typedef unsigned int        u32;
typedef unsigned long long  u64;
typedef signed int          s32;    /* the logs print negative values too */

/* the memory block the driver hands to the transport (see virtio32.c) */
extern void *v9x_mem;
extern unsigned int v9x_mem_phys;
extern unsigned int v9x_mem_size;
typedef unsigned long long  u64;

/* ------------------------------------------------------------------ *
 * port and PCI I/O (ring 0, so the instructions are all we need)
 * ------------------------------------------------------------------ */
u8  x_inb(u16 port);
u16 x_inw(u16 port);
u32 x_inl(u16 port);
void x_outb(u16 port, u8 v);
void x_outw(u16 port, u16 v);
void x_outl(u16 port, u32 v);

u32 pci_read32(u8 bus, u8 dev, u8 fn, u8 reg);
void pci_write32(u8 bus, u8 dev, u8 fn, u8 reg, u32 val);
u16 pci_read16(u8 bus, u8 dev, u8 fn, u8 reg);
u8  pci_read8(u8 bus, u8 dev, u8 fn, u8 reg);
void pci_write16(u8 bus, u8 dev, u8 fn, u8 reg, u16 val);
void pci_write8(u8 bus, u8 dev, u8 fn, u8 reg, u8 val);

/* ------------------------------------------------------------------ *
 * virtio (legacy 0.9.5 PCI transport)
 * ------------------------------------------------------------------ */
#define VTYPE_NET       1
#define VTYPE_BLK       2
#define VTYPE_CONSOLE   3
#define VTYPE_RNG       4
#define VTYPE_SCSI      8
#define VTYPE_9P        9          /* virtio-9p: 1af4:1009 (BAR0, the 0.9.5
                                    * window) or 1af4:1049 (modern only) -
                                    * the host directory the driver mounts */
#define VTYPE_GPU       16         /* virtio-gpu: 1af4:1050 (modern) or
                                    * 1af4:1010 (the legacy numbering), the
                                    * same device DOS drives as VGPU.EXE */
#define VTYPE_INPUT     18

/* The types this tree drives, in one place *next to the definitions*: the PCI
 * scan only picks up a function whose type is in this list, so a device that
 * is not named here is silently not found ("devices seen: 0"), which is what
 * happened to virtio-gpu and virtio-9p while the list lived inside the scanner
 * and was not extended with them. */
#define VTYPE_DRIVEN(t) ((t) == VTYPE_NET  || (t) == VTYPE_BLK   || \
                         (t) == VTYPE_SCSI || (t) == VTYPE_RNG   || \
                         (t) == VTYPE_CONSOLE || (t) == VTYPE_INPUT || \
                         (t) == VTYPE_GPU  || (t) == VTYPE_9P)

#define VQ_HOST_FEATURES    0x00
#define VQ_GUEST_FEATURES   0x04
#define VQ_QUEUE_PFN        0x08
#define VQ_QUEUE_NUM        0x0C
#define VQ_QUEUE_SELECT     0x0E
#define VQ_QUEUE_NOTIFY     0x10
#define VQ_STATUS           0x12
#define VQ_ISR              0x13
#define VQ_CONFIG           0x14

#define VS_ACKNOWLEDGE      0x01
#define VS_DRIVER           0x02
#define VS_DRIVER_OK        0x04
#define VS_FEATURES_OK      0x08          /* virtio 1.0 only */
#define VS_FAILED           0x80

/* ------------------------------------------------------------------ *
 * the modern (virtio 1.0) PCI transport
 *
 * virtio-input has no legacy interface (QEMU's virtio-*-pci are 1af4:1052,
 * BAR1 = 32-bit memory, BAR4 = 64-bit prefetchable, no I/O BAR), so it is
 * driven through the four capability windows.  `vdev32_t.modern` says which
 * transport a found device wants; the core hides the difference below the
 * v32_* API.
 * ------------------------------------------------------------------ */
#define VPCI_COMMON_DEVICE_FEATURE_SELECT   0x00
#define VPCI_COMMON_DEVICE_FEATURE          0x04
#define VPCI_COMMON_GUEST_FEATURE_SELECT    0x08
#define VPCI_COMMON_GUEST_FEATURE           0x0C
#define VPCI_COMMON_MSIX_CONFIG             0x10
#define VPCI_COMMON_NUM_QUEUES              0x12
#define VPCI_COMMON_DEVICE_STATUS           0x14
#define VPCI_COMMON_CONFIG_GENERATION       0x15
#define VPCI_COMMON_QUEUE_SELECT            0x16
#define VPCI_COMMON_QUEUE_SIZE              0x18
#define VPCI_COMMON_QUEUE_MSIX_VECTOR       0x1A
#define VPCI_COMMON_QUEUE_ENABLE            0x1C
#define VPCI_COMMON_QUEUE_NOTIFY_OFF        0x1E
#define VPCI_COMMON_QUEUE_DESC              0x20   /* u64 */
#define VPCI_COMMON_QUEUE_DRIVER            0x28   /* u64 */
#define VPCI_COMMON_QUEUE_DEVICE            0x30   /* u64 */

#define VBLK_F_FLUSH        9
#define VBLK_T_IN           0
#define VBLK_T_OUT          1
#define VBLK_T_FLUSH        4

#define VSCSI_Q_REQ         2
#define VSCSI_SENSE_LEN     96
#define VSCSI_CDB_LEN       32

#define VDESC_F_NEXT        1
#define VDESC_F_WRITE       2

#define VQ_MAX_NUM          1024
#define VQ_MAX_QUEUES       3
#define MAX_VDEVS32         8

/* virtio-net: 0 = receive, 1 = transmit, 2 = control */
#define VNET_Q_RX           0
#define VNET_Q_TX           1
#define VNET_F_MAC          5
#define VNET_F_STATUS       16
#define VNET_HDR_LEN        10
#define VNET_MTU            1500
#define VNET_FRAME_MAX      (VNET_MTU + 14)
#define VNET32_RX_SLOTS     8

/* virtio-console / virtio-serial: 0 = host -> guest, 1 = guest -> host, and
 * the port list (a max_ports/ports pair per port) in configuration space */
#define VCON_Q_RX           0
#define VCON_Q_TX           1
#define VCON_QSIZE          256

typedef struct {
    u16 sel;
    u16 num;
    u32 base;                   /* page aligned ring region (physical==linear) */
    u16 avail_off;
    u16 used_off;
    u16 last_used;
    u16 next_idx;
    u16 desc_next;
    u16 notify_off;             /* modern: queue_notify_off for the doorbell */
    u8  broken;                 /* a request timed out: the ring is out of step
                                 * with the device until it is reset (see
                                 * v32_submit - the timed-out chain is still in
                                 * the avail ring) */
} vq32_t;

typedef struct {
    u32 addr;
    u32 len;
    u16 writable;
} vbuf32_t;

typedef struct {
    u8  used;
    u8  type;
    u8  modern;                 /* 1: virtio 1.0 (modern-only) function */
    u8  bus, dev, fn;
    u8  irq;
    u16 iobase;                 /* legacy: the 0.9.5 I/O window (BAR0) */
    u32 host_features;
    u32 features;
    u32 host_features_hi;       /* modern: device_feature word 1 */
    u32 features_hi;
    u32 m_common;               /* modern: the four window addresses */
    u32 m_notify;
    u32 m_isr;
    u32 m_device;
    u32 m_notify_mult;
    vq32_t q[VQ_MAX_QUEUES];
    u32 capacity_lo, capacity_hi;
    u16 sense_len, cdb_len;
    u8  mac[6];                     /* net */
    u8  link_up;
    u16 num_queues;                 /* the DOS core's vdev_t carries it and
                                     * the shared 9P client sets it; nothing
                                     * on 9x reads it */
} vdev32_t;

/* a place to keep the request staging area and a small bounce buffer */
typedef struct {
    vdev32_t dev[MAX_VDEVS32];
    u16 ndev;
    u8  req[64];
    u8  status;
    u8  resp[12 + VSCSI_SENSE_LEN];
    u8  arena[VQ_MAX_NUM * 18 + 4096 + 4096];   /* ring + alignment slack */
    u32 arena_next;
} vctx32_t;

extern vctx32_t vx;

/* ------------------------------------------------------------------ *
 * API
 * ------------------------------------------------------------------ */
void v32_scan(void);
vdev32_t *v32_find(u8 type, int nth);
int  v32_setup(vdev32_t *v, u32 want_features);
void v32_ready(vdev32_t *v);
void v32_reset(vdev32_t *v);

int  v32_q_setup(vdev32_t *v, u16 sel, vq32_t *q);
int  v32_submit(vdev32_t *v, vq32_t *q, vbuf32_t *bufs, int n, u32 *out_len);

/* The receive path cannot use v32_submit: it posts a buffer and looks at the
 * used ring later, and it has to know *which* buffer the device filled.  The
 * descriptor slot is therefore explicit (v32_submit_at) and the poll reports
 * the used entry's descriptor index (v32_poll_used). */
int  v32_submit_at(vdev32_t *v, vq32_t *q, u16 head, vbuf32_t *bufs, int n);
int  v32_poll_used(vdev32_t *v, vq32_t *q, u32 *out_len, u16 *out_id);

/* A modern device's windows are named by *physical* address.  A flat SCSIPORT
 * miniport can use those directly, but a VxD has to map them with VMM's
 * _MapPhysToLinear first, so the driver installs this hook before v32_scan()
 * (0 = leave the addresses as they are). */
extern u32 (*v32_map_phys)(u32 phys, u32 bytes);

/* The cross-check v32_phys_claim() uses: the page table entry of a linear
 * page (win9x/common/vmmsvc.asm wraps VMM's _CopyPageTable).  A driver that
 * hands a device blocks of its own installs it; one that leaves it 0 simply
 * gets no cross-check for VMM's answer. */
extern u32 (*v32_pte_of)(u32 linPage, u32 *pteOut);

/* the device-specific configuration space, through whichever transport the
 * device has */
u8   v32_cfg_read8(vdev32_t *v, u32 off);
u16  v32_cfg_read16(vdev32_t *v, u32 off);
u32  v32_cfg_read32(vdev32_t *v, u32 off);
void v32_cfg_write8(vdev32_t *v, u32 off, u8 val);
void v32_cfg_write32(vdev32_t *v, u32 off, u32 val);

/* Memory out of the caller's page-locked block, addressed both ways: the
 * device needs the *physical* address, this CPU the linear one - and on 9x they
 * are not the same thing (a VxD's pages are mapped high), which is what
 * v32_phys_claim() below settles, once, per driver. */
u32  v32_arena(u32 bytes);
u32  v32_arena_page(u32 bytes);
u32  v32_lin(u32 phys);

/* The physical address of a page-locked block, checked before it is used:
 * `*phys` is what _PageAllocate reported (VXD_ALLOC_FLAGS is what makes VMM
 * fill it in), and the page table has to agree with it.  Returns 0 and leaves
 * the address in *phys, or -1 having said why in the log.  Every driver that
 * hands a device an address of its own calls this once, after its block is
 * allocated and before the first command. */
int  v32_phys_claim(u32 lin, u32 bytes, u32 *phys);

/* The most descriptors one chain may use.
 *
 * Three buffers are what a request normally needs (header/request, data,
 * status/response), but a *storage* request's data part is one descriptor per
 * physically contiguous run of the buffer the port driver handed over - and
 * an SRB's buffer is not promised to be contiguous.  win9x/common/srb32.c
 * walks a buffer into at most SRB32_MAX_RUNS runs (34: a 64 KB transfer whose
 * pages are all separate), and the chain adds the request and the response, so
 * this has to be above that.  The ring itself has 1024 entries. */
#define V32_MAX_CHAIN   40

int  v32_blk_attach(vdev32_t *v);
int  v32_blk_rw(vdev32_t *v, int write, u32 sec_lo, u32 sec_hi,
                u32 buf_phys, u32 len);
int  v32_blk_rw_sg(vdev32_t *v, int write, u32 sec_lo, u32 sec_hi,
                   const vbuf32_t *data, int ndata, u32 len);
int  v32_blk_flush(vdev32_t *v);

int  v32_scsi_attach(vdev32_t *v);
int  v32_rng_attach(vdev32_t *v);
int  v32_rng_read(vdev32_t *v, void *buf, u32 len);

/* ------------------------------------------------------------------ *
 * virtio-net (win9x/common/vnet32.c)
 *
 * Two queues (0 receive, 1 transmit), a 10 byte virtio_net_hdr in front of
 * every frame, and - like the DOS packet driver - nothing negotiated that
 * would put more than a fixed header in the way.  The receive side keeps
 * several buffers posted at once so a burst of frames is not lost between two
 * timer ticks.
 * ------------------------------------------------------------------ */
typedef struct {
    vdev32_t dev;
    u32 txhdr_phys;
    u32 txbuf_phys;
    u32 rxhdr_phys[VNET32_RX_SLOTS];
    u32 rxbuf_phys[VNET32_RX_SLOTS];
    u8  posted[VNET32_RX_SLOTS];
    u32 rxbytes;                    /* frames received, for the log */
} vnet32_t;

int  v32_net_attach(vnet32_t *n, vdev32_t *v);
int  v32_net_tx(vnet32_t *n, const void *frame, u32 len);
int  v32_net_rx_post_all(vnet32_t *n);
int  v32_net_rx_poll(vnet32_t *n, void **frame, u32 *len);
int  v32_net_rx_release(vnet32_t *n, int slot);

/* ------------------------------------------------------------------ *
 * virtio-input (win9x/input/vinput9x.c)
 *
 * Not a request-response device: it has an event queue (8 byte events:
 * type / code / value) and a status queue for LED state, and its
 * configuration space is a selector window (write the selector, read the
 * answer from offset 8).  The unpacked halves keep the driver out of the
 * interface details it does not need.
 * ------------------------------------------------------------------ */
typedef struct {
    u16 type;
    u16 code;
    u32 value;
} vinput_event32_t;

typedef struct {
    u32 min, max, fuzz, flat, res;
} vinput_absinfo32_t;

#define VINPUT_EV_SYN       0
#define VINPUT_EV_KEY       1
#define VINPUT_EV_REL       2
#define VINPUT_EV_ABS       3
#define VINPUT_BTN_LEFT     0x110
#define VINPUT_BTN_RIGHT    0x111
#define VINPUT_BTN_MIDDLE   0x112
#define VINPUT_REL_X        0
#define VINPUT_REL_Y        1
#define VINPUT_ABS_X        0
#define VINPUT_ABS_Y        1

int  v32_input_attach(vdev32_t *v);
int  v32_input_name(vdev32_t *v, char *dst, u32 max);
int  v32_input_absinfo(vdev32_t *v, u8 axis, vinput_absinfo32_t *info);
int  v32_input_post(vdev32_t *v, u32 buf_phys, u32 len);
int  v32_input_poll(vdev32_t *v, u32 buf_phys, u32 buflen,
                    vinput_event32_t *out, int max);

/* virtio-console (win9x/serial/vserial9x.c): raw bytes, no header.  The
 * receive buffer is the caller's own page-locked memory and is named by its
 * physical address, because that is what the descriptor needs and the driver
 * is the one that owns the block. */
int  v32_console_attach(vdev32_t *v);
int  v32_console_post(vdev32_t *v, u32 rxbuf_phys, u32 len);
int  v32_console_read(vdev32_t *v, u32 rxbuf_phys, void *dst, u32 max);
int  v32_console_write(vdev32_t *v, const void *src, u32 len);

/* SCSI command entry: the CDB, an optional data buffer (physical address) and
 * a place for the response */
typedef struct {
    u8  sense[VSCSI_SENSE_LEN];
    u8  sense_len;
    u8  status;
    u8  response;
} scsi_res32_t;

int  v32_scsi_cmd(vdev32_t *v, u8 target, u16 lun, const u8 *cdb, u8 cdblen,
                  u32 data_phys, u32 datalen, int dir, scsi_res32_t *res);
/* ... and the form a miniport uses when the port driver said the buffer is not
 * one run: `data` is the run list (vbuf32_t, device physical addresses). */
int  v32_scsi_cmd_sg(vdev32_t *v, u8 target, u16 lun, const u8 *cdb, u8 cdblen,
                     const vbuf32_t *data, int ndata, int dir,
                     scsi_res32_t *res);
#define SCSI32_NONE     0
#define SCSI32_IN       1
#define SCSI32_OUT      2

/* ------------------------------------------------------------------ *
 * small helpers
 * ------------------------------------------------------------------ */
void *memset32(void *d, int c, u32 n);
void *memcpy32(void *d, const void *s, u32 n);
u32  strlen32(const char *s);
u64  ticks32(void);

/* read the 6 byte MAC out of the device configuration space (offset 0) */
void v32_read_mac(vdev32_t *v);

/* the driver's own print/panic, provided by the caller */
void v9x_log(const char *s);

#endif /* V9X32_H */
