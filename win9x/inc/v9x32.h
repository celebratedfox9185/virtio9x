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
#define VTYPE_BLK       2
#define VTYPE_RNG       4
#define VTYPE_SCSI      8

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
#define VS_FAILED           0x80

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

typedef struct {
    u16 sel;
    u16 num;
    u32 base;                   /* page aligned ring region (physical==linear) */
    u16 avail_off;
    u16 used_off;
    u16 last_used;
    u16 next_idx;
    u16 desc_next;
} vq32_t;

typedef struct {
    u32 addr;
    u32 len;
    u16 writable;
} vbuf32_t;

typedef struct {
    u8  used;
    u8  type;
    u8  bus, dev, fn;
    u8  irq;
    u16 iobase;
    u32 host_features;
    u32 features;
    vq32_t q[VQ_MAX_QUEUES];
    u32 capacity_lo, capacity_hi;
    u16 sense_len, cdb_len;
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

int  v32_blk_attach(vdev32_t *v);
int  v32_blk_rw(vdev32_t *v, int write, u32 sec_lo, u32 sec_hi,
                u32 buf_phys, u32 len);
int  v32_blk_flush(vdev32_t *v);

int  v32_scsi_attach(vdev32_t *v);
int  v32_rng_attach(vdev32_t *v);
int  v32_rng_read(vdev32_t *v, void *buf, u32 len);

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

/* the driver's own print/panic, provided by the caller */
void v9x_log(const char *s);

#endif /* V9X32_H */
