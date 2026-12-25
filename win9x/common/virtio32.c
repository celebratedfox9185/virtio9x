/*
 * virtio32.c - the 32-bit virtio core shared by the Windows 9x drivers.
 *
 * Ported from the DOS core (dos/common): same legacy transport, same ring
 * layout, same request formats.  What is different is the world around it -
 * flat 32-bit addressing, page-locked memory instead of DOS paragraphs, and
 * no need for segment gymnastics.
 *
 * Memory: everything the device touches must be at a known *physical*
 * address.  The caller hands us one page-locked, physically contiguous block
 * (VxD `_PageAllocate` with PageContig|PageFixed gives exactly that, and for
 * such memory the linear address is the physical address), and the core
 * carves the virtqueues, the request staging area and the bounce buffer out
 * of it.
 */
#include "v9x32.h"

vctx32_t vx;

void *v9x_mem;                  /* provided by the driver (page locked) */
u32   v9x_mem_phys;
u32   v9x_mem_size;

/* see v9x32.h: the VxD drivers map MMIO before using it */
u32 (*v32_map_phys)(u32 phys, u32 bytes);

/* The page-table lookup v32_phys_claim() cross-checks VMM's physical address
 * with.  A VxD installs win9x/common/vmmsvc.asm's _CopyPageTable wrapper here;
 * a target that leaves it 0 simply gets no cross-check. */
u32 (*v32_pte_of)(u32 linPage, u32 *pteOut);

/* a tiny hex logger for the bring-up paths (v9x_log is each driver's) */
static void v32_loghex(u32 v)
{
    char b[9];
    int i;

    for (i = 0; i < 8; i++)
        b[i] = "0123456789ABCDEF"[(v >> ((7 - i) * 4)) & 0xF];
    b[8] = 0;
    v9x_log(b);
}

/* ------------------------------------------------------------------ *
 * port I/O
 * ------------------------------------------------------------------ */
#pragma aux x_inb = "in al, dx" parm [dx] value [al] modify exact [al]
#pragma aux x_inw = "in ax, dx" parm [dx] value [ax] modify exact [ax]
#pragma aux x_inl = "in eax, dx" parm [dx] value [eax] modify exact [eax]
#pragma aux x_outb = "out dx, al" parm [dx] [al] modify exact []
#pragma aux x_outw = "out dx, ax" parm [dx] [ax] modify exact []
#pragma aux x_outl = "out dx, eax" parm [dx] [eax] modify exact []

/* ------------------------------------------------------------------ *
 * MMIO, for the modern (virtio 1.0) transport
 *
 * virtio-input has no legacy (0.9.5) interface at all: QEMU's
 * virtio-mouse-pci / -tablet-pci / -keyboard-pci are PCI function 1af4:1052
 * with no I/O BAR (BAR1 = 32-bit memory, BAR4 = 64-bit prefetchable), a
 * capability list, and the four virtio-pci windows (common, notify, ISR,
 * device).  These four instructions are the whole of the window access; a VxD
 * runs in ring 0 over the identity-mapped physical address space, so the
 * physical address the capability names is directly addressable.
 * ------------------------------------------------------------------ */
static u8  mmio_r8(u32 a);
static u16 mmio_r16(u32 a);
static u32 mmio_r32(u32 a);
static void mmio_w8(u32 a, u8 v);
static void mmio_w16(u32 a, u16 v);
static void mmio_w32(u32 a, u32 v);

#pragma aux mmio_r8  = "mov al, [eax]"  parm [eax] value [al]  modify exact [al]
#pragma aux mmio_r16 = "mov ax, [eax]"  parm [eax] value [ax]  modify exact [ax]
#pragma aux mmio_r32 = "mov eax, [eax]" parm [eax] value [eax] modify exact [eax]
#pragma aux mmio_w8  = "mov [eax], dl"  parm [eax] [dl]  modify exact []
#pragma aux mmio_w16 = "mov [eax], dx"  parm [eax] [dx]  modify exact []
#pragma aux mmio_w32 = "mov [eax], edx" parm [eax] [edx] modify exact []

/* ------------------------------------------------------------------ *
 * PCI configuration (mechanism #1)
 * ------------------------------------------------------------------ */
static u32 pci_addr(u8 bus, u8 dev, u8 fn, u8 reg)
{
    return 0x80000000UL | ((u32)bus << 16) | ((u32)(dev & 0x1F) << 11) |
           ((u32)(fn & 7) << 8) | (reg & 0xFC);
}

u32 pci_read32(u8 bus, u8 dev, u8 fn, u8 reg)
{
    u32 saved = x_inl(0xCF8);
    u32 v;

    x_outl(0xCF8, pci_addr(bus, dev, fn, reg));
    v = x_inl(0xCFC);
    x_outl(0xCF8, saved);
    return v;
}

void pci_write32(u8 bus, u8 dev, u8 fn, u8 reg, u32 val)
{
    u32 saved = x_inl(0xCF8);

    x_outl(0xCF8, pci_addr(bus, dev, fn, reg));
    x_outl(0xCFC, val);
    x_outl(0xCF8, saved);
}

u16 pci_read16(u8 bus, u8 dev, u8 fn, u8 reg)
{
    u32 v = pci_read32(bus, dev, fn, reg & 0xFC);

    return (u16)((reg & 2) ? (v >> 16) : v);
}

u8 pci_read8(u8 bus, u8 dev, u8 fn, u8 reg)
{
    u32 v = pci_read32(bus, dev, fn, reg & 0xFC);

    return (u8)(v >> ((reg & 3) * 8));
}

void pci_write16(u8 bus, u8 dev, u8 fn, u8 reg, u16 val)
{
    u32 v = pci_read32(bus, dev, fn, reg & 0xFC);

    if (reg & 2)
        v = (v & 0xFFFF) | ((u32)val << 16);
    else
        v = (v & 0xFFFF0000UL) | val;
    pci_write32(bus, dev, fn, reg & 0xFC, v);
}

void pci_write8(u8 bus, u8 dev, u8 fn, u8 reg, u8 val)
{
    u32 v = pci_read32(bus, dev, fn, reg & 0xFC);
    u32 sh = (u32)((reg & 3) * 8);

    v &= ~(0xFFUL << sh);
    v |= ((u32)val << sh);
    pci_write32(bus, dev, fn, reg & 0xFC, v);
}

/* ------------------------------------------------------------------ *
 * helpers
 * ------------------------------------------------------------------ */
void *memset32(void *d, int c, u32 n)
{
    u8 *p = (u8 *)d;

    while (n--)
        *p++ = (u8)c;
    return d;
}

void *memcpy32(void *d, const void *s, u32 n)
{
    u8 *p = (u8 *)d;
    const u8 *q = (const u8 *)s;

    while (n--)
        *p++ = *q++;
    return d;
}

u32 strlen32(const char *s)
{
    u32 n = 0;

    while (s[n])
        n++;
    return n;
}

/* A VxD has no cheap wall clock, and the only thing the core needs is a
 * value that differs between requests (the SCSI tag), so a counter will do. */
u64 ticks32(void)
{
    static u32 t;
    return (u64)++t;
}

/* carve `bytes` out of the caller's page-locked block; returns the physical
 * address (and the linear one is the same for that kind of memory).
 *
 * Allocations are 16-byte aligned (a descriptor is 16 bytes); the first 512
 * bytes of the block are the request staging area.  A legacy ring needs a
 * page-aligned address for its PFN, which v32_q_setup() arranges for itself
 * by over-allocating and rounding up - so a modern device, whose three ring
 * addresses are handed over individually and whose 64-entry queues fit in a
 * single page, can use the block without the page of slack. */
static u32 arena_alloc_aligned(u32 bytes, u32 align)
{
    u32 off;

    if (!vx.arena_next)
        vx.arena_next = 512;
    off = (vx.arena_next + align - 1) & ~(align - 1);
    if (off + bytes > v9x_mem_size)
        return 0;
    vx.arena_next = off + bytes;
    return v9x_mem_phys + off;
}

static u32 arena_alloc(u32 bytes)
{
    return arena_alloc_aligned(bytes, 16);
}

#define DEV_AT(p)   ((volatile u8 *)(v9x_mem) + ((p) - v9x_mem_phys))
#define LIN(p)      ((u32)(v9x_mem) + ((p) - v9x_mem_phys))

/* the same, for the front ends that live in their own file */
u32 v32_arena(u32 bytes)
{
    return arena_alloc(bytes);
}

/* the same, page aligned: a resource's backing has to be (the device refuses
 * an entry whose address has low bits set), and so does anything a device
 * writes a whole page into */
u32 v32_arena_page(u32 bytes)
{
    return arena_alloc_aligned(bytes, 4096);
}

u32 v32_lin(u32 phys)
{
    return LIN(phys);
}

/* ------------------------------------------------------------------ *
 * the physical address of a page-locked block: what VMM says, cross-checked
 *
 * Everything this core hands a device is a *guest physical* address, and the
 * pages a VxD gets from _PageAllocate are not: their ring-0 linear addresses
 * live at 0xC0000000 and above, where the machine's 1 GB identity mapping does
 * not reach.  Three drivers here used to take "the linear address is the
 * physical one" from a note in vinput9x and hand the device addresses like
 * 0xCB739200 on a machine with 128 MB of RAM.  The device was being told to
 * read descriptors and write events into memory that does not exist - every
 * request timed out (`control queue failed (2)`), and it looked exactly like a
 * driver bug.
 *
 * The answer was in the DDK all along: its own DMA driver allocates
 * device-reachable memory with
 *
 *     _PageAllocate(pages, PG_SYS, 0, align, 0, maxPhys, &phys,
 *                   PageUseAlign|PageContig|PageFixed)
 *
 * and *reads the physical address back* (BASE/SAMPLES/VDMAD/VDMAD.ASM,
 * RB_Alloc_Buffer).  Without PageUseAlign - which the first version of this
 * did not pass - this VMM does not fill that argument in at all, which is why
 * it came back 0 and why the drivers then fell back to the linear address.
 * The call that passes it is win9x/common/vmmsvc.asm, the flags are
 * VXD_ALLOC_FLAGS in win9x/inc/vxd9x.h, and this function is what a driver
 * calls afterwards to have the answer checked before anything is given to a
 * device.
 *
 * What is checked, and why not more:
 *
 *   - the address is plausible (page aligned, non-zero, inside the 2 GB a 9x
 *     machine can have).  A linear address fails all three.
 *   - the page table entry for the block's first page (_CopyPageTable) agrees
 *     with it.  A disagreement is printed rather than hidden: it means one of
 *     the two answers is being read wrongly, and the *device* is then the
 *     judge - a wrong physical address makes the first command time out, which
 *     is precisely the failure this function exists to make impossible.
 *
 * _MapPhysToLinear is deliberately *not* used to check: it maps memory-mapped
 * I/O and ROM, and the DDK's samples never map a RAM page back with it.  That
 * measurement is how the previous version of this function got it wrong - the
 * mapping did not show the bytes the CPU had written, and the driver refused
 * to run with a perfectly good block.
 *
 * Returns 0 and the physical address in *phys, or -1 (having said why).
 * ------------------------------------------------------------------ */
int v32_phys_claim(u32 lin, u32 bytes, u32 *phys)
{
    u32 pte = 0;
    u32 have_pte = 0;
    u32 p;

    (void)bytes;
    if (!lin || !phys)
        return -1;
    p = *phys;
    if (v32_pte_of && v32_pte_of(lin >> 12, &pte) &&
        (pte & 0xFFFFF000UL) && !(pte & 0x80))
        have_pte = 1;

    v9x_log("virtio: physical address ");
    v32_loghex(p);
    v9x_log(", page table entry ");
    v32_loghex(pte);

    if (!p) {
        if (!have_pte) {
            v9x_log(" - no physical address at all for the block at ");
            v32_loghex(lin);
            v9x_log("\r\n");
            return -1;
        }
        p = pte & 0xFFFFF000UL;
        v9x_log(" (from the page table: ");
        v32_loghex(p);
        v9x_log(")\r\n");
    } else if ((p & 0xFFF) || p >= 0x80000000UL) {
        v9x_log(" - not a plausible physical address\r\n");
        return -1;
    } else if (!have_pte) {
        v9x_log(" (no page table to cross-check)\r\n");
    } else if ((pte & 0xFFFFF000UL) == p) {
        v9x_log(" (the page table agrees)\r\n");
    } else {
        v9x_log(" - but the page table says ");
        v32_loghex(pte & 0xFFFFF000UL);
        v9x_log(": using VMM's answer, and the device will settle it\r\n");
    }
    *phys = p;
    return 0;
}

/* ------------------------------------------------------------------ *
 * device discovery
 * ------------------------------------------------------------------ */
static u8 type_from(u16 vendor, u16 device, u16 subsys)
{
    u16 t;

    if (vendor != 0x1AF4)
        return 0;
    /* the legacy numbering puts the *virtio type* in the subsystem id */
    if (device < 0x1040) {
        t = subsys & 0x7F;
        if (t >= 1 && t <= 0x40)
            return (u8)t;               /* subsystem ID carries the type */
    }
    if (device >= 0x1040 && device <= 0x107F) {
        /* the modern PCI numbering: 1af4:1040 + the virtio device id.  Its
         * subsystem id is 1af4:1100 on every one of them, so the type can
         * only come from the function number.  This has to be tested *before*
         * the legacy branch below: 0x1052 & 0xFF00 is 0x1000 too, so the old
         * order read every modern device as a legacy one and dropped it. */
        switch (device) {
        case 0x1041: return VTYPE_NET;
        case 0x1042: return VTYPE_BLK;
        case 0x1043: return VTYPE_CONSOLE;
        case 0x1044: return VTYPE_RNG;
        case 0x1048: return VTYPE_SCSI;
        case 0x1049: return VTYPE_9P;
        case 0x1050: return VTYPE_GPU;
        case 0x1052: return VTYPE_INPUT;
        default: return 0;
        }
    }
    if (device >= 0x1000 && device <= 0x103F) {
        /* the legacy PCI numbering (which is *not* the virtio type): net 0,
         * block 1, console 3, scsi 4, rng 5, 9p 9, input 0x12.  The whole
         * low byte matters, not just its low nibble: 0x12 is input, and
         * masking it with 0x0F would read as the block device. */
        switch (device & 0xFF) {
        case 0x00: return VTYPE_NET;
        case 0x01: return VTYPE_BLK;
        case 0x03: return VTYPE_CONSOLE;
        case 0x04: return VTYPE_SCSI;
        case 0x05: return VTYPE_RNG;
        case 0x09: return VTYPE_9P;
        case 0x10: return VTYPE_GPU;
        case 0x12: return VTYPE_INPUT;
        default: return 0;
        }
    }
    return 0;
}

/* a PCI BAR's address: memory BARs only (bit 0 clear); a 64-bit BAR takes
 * two slots of the BAR array */
static u32 pci_bar_addr(vdev32_t *v, u8 bar)
{
    u32 lo = pci_read32(v->bus, v->dev, v->fn, (u8)(0x10 + 4 * bar));

    if (lo & 1)
        return 0;                       /* I/O BAR: not a window address */
    return lo & ~0xFUL;
}

/* walk the capability list for the four virtio-pci windows */
static int v32_find_caps(vdev32_t *v)
{
    u8 ptr = (u8)(pci_read8(v->bus, v->dev, v->fn, 0x34) & 0xFC);
    int guard = 0;

    v->m_common = v->m_notify = v->m_isr = v->m_device = 0;
    v->m_notify_mult = 0;
    while (ptr && guard++ < 48) {
        u8 id = pci_read8(v->bus, v->dev, v->fn, ptr);
        u8 nxt = (u8)(pci_read8(v->bus, v->dev, v->fn, (u8)(ptr + 1)) & 0xFC);

        if (id == 0x09) {               /* vendor specific: a virtio one */
            u8 type = pci_read8(v->bus, v->dev, v->fn, (u8)(ptr + 3));
            u8 bar = pci_read8(v->bus, v->dev, v->fn, (u8)(ptr + 4));
            u32 off = pci_read32(v->bus, v->dev, v->fn, (u8)(ptr + 8));
            u32 len = pci_read32(v->bus, v->dev, v->fn, (u8)(ptr + 12));
            u32 base = (bar < 6) ? pci_bar_addr(v, bar) : 0;
            u32 win;

            if (base) {
                /* the window's page, mapped through the driver's hook if it
                 * has one (a VxD: ring 0 does not see all of physical memory
                 * linearly) */
                win = (base + off) & ~0xFFFUL;
                if (v32_map_phys)
                    win = v32_map_phys(win, len ? ((len + 0xFFFUL) & ~0xFFFUL)
                                                : 0x1000UL);
                if (!win)
                    base = 0;
                else
                    base = win - off;
            }
            if (base) {
                switch (type) {
                case 1: v->m_common = base + off; break;
                case 2: v->m_notify = base + off;
                        v->m_notify_mult = pci_read32(v->bus, v->dev,
                                                      v->fn, (u8)(ptr + 16));
                        break;
                case 3: v->m_isr = base + off; break;
                case 4: v->m_device = base + off; break;
                default: break;
                }
            }
        }
        ptr = nxt;
    }
    return (v->m_common && v->m_notify && v->m_isr && v->m_device) ? 0 : -1;
}

void v32_scan(void)
{
    u8 bus, dev, fn;
    u8 hdr;

    vx.ndev = 0;
    memset32(vx.dev, 0, sizeof(vx.dev));
    for (bus = 0; bus < 2 && vx.ndev < MAX_VDEVS32; bus++) {
        for (dev = 0; dev < 32 && vx.ndev < MAX_VDEVS32; dev++) {
            hdr = pci_read8(bus, dev, 0, 0x0E);
            if (hdr == 0xFF)
                continue;
            for (fn = 0; fn < 8 && vx.ndev < MAX_VDEVS32; fn++) {
                u16 vendor, device, subsys;
                u32 bar0;
                vdev32_t *v;

                if (fn && !(hdr & 0x80))
                    break;
                vendor = pci_read16(bus, dev, fn, 0x00);
                if (vendor != 0x1AF4)
                    continue;
                device = pci_read16(bus, dev, fn, 0x02);
                subsys = pci_read16(bus, dev, fn, 0x2E);
                {
                    u8 t = type_from(vendor, device, subsys);

                    /* every type a driver in this tree drives, and the list
                     * is VTYPE_DRIVEN() in v9x32.h - next to the definitions
                     * rather than here, because when it lived here virtio-gpu
                     * and virtio-9p were added to type_from() and not to it,
                     * and both drivers spent a round reporting "no device on
                     * the PCI bus (devices seen: 0)" with the device sitting
                     * in the machine.  A device of another type is skipped,
                     * which is deliberate: scanning it would only give it a
                     * BAR and state it may not need */
                    if (!t || !VTYPE_DRIVEN(t))
                        continue;
                    if (device >= 0x1000 && device <= 0x103F) {
                        /* legacy (transitional) function: the 0.9.5 window
                         * in BAR0 */
                        bar0 = pci_read32(bus, dev, fn, 0x10);
                        if (!(bar0 & 1) || !(bar0 & 0xFFFC))
                            continue;   /* no legacy I/O window in BAR0 */
                        v = &vx.dev[vx.ndev];
                        v->used = 1;
                        v->modern = 0;
                        v->type = t;
                        v->bus = bus;
                        v->dev = dev;
                        v->fn = fn;
                        v->irq = pci_read8(bus, dev, fn, 0x3C);
                        v->iobase = (u16)(bar0 & 0xFFFC);
                        if (v32_find_caps(v))
                            v->m_common = v->m_notify = v->m_isr = 0;
                        vx.ndev++;
                    } else if (device >= 0x1040 && device <= 0x107F) {
                        /* modern only (virtio 1.0): no I/O BAR at all - the
                         * device is reached through the capability windows */
                        v = &vx.dev[vx.ndev];
                        memset32(v, 0, sizeof(*v));
                        v->used = 1;
                        v->modern = 1;
                        v->type = t;
                        v->bus = bus;
                        v->dev = dev;
                        v->fn = fn;
                        v->irq = pci_read8(bus, dev, fn, 0x3C);
                        if (v32_find_caps(v))
                            continue;
                        vx.ndev++;
                    }
                }
            }
        }
    }
}

vdev32_t *v32_find(u8 type, int nth)
{
    int i;

    for (i = 0; i < (int)vx.ndev; i++) {
        if (vx.dev[i].type == type) {
            if (!nth)
                return &vx.dev[i];
            nth--;
        }
    }
    return 0;
}

void v32_reset(vdev32_t *v)
{
    if (v->modern) {
        mmio_w8(v->m_common + VPCI_COMMON_DEVICE_STATUS, 0);
        return;
    }
    x_outb(v->iobase + VQ_STATUS, 0);
}

int v32_setup(vdev32_t *v, u32 want)
{
    u32 host, guest;

    /* enable I/O decoding and keep INTx out of Windows' way: we poll */
    {
        u16 cmd = pci_read16(v->bus, v->dev, v->fn, 0x04);

        cmd |= 0x0003;                  /* I/O + memory space */
        cmd |= 0x0400;                  /* interrupt disable */
        pci_write16(v->bus, v->dev, v->fn, 0x04, cmd);
    }

    if (v->modern) {
        u32 host_lo, host_hi, guest_lo, guest_hi;

        v32_reset(v);
        mmio_w8(v->m_common + VPCI_COMMON_DEVICE_STATUS, VS_ACKNOWLEDGE);
        mmio_w8(v->m_common + VPCI_COMMON_DEVICE_STATUS,
                VS_ACKNOWLEDGE | VS_DRIVER);

        mmio_w32(v->m_common + VPCI_COMMON_DEVICE_FEATURE_SELECT, 0);
        host_lo = mmio_r32(v->m_common + VPCI_COMMON_DEVICE_FEATURE);
        mmio_w32(v->m_common + VPCI_COMMON_DEVICE_FEATURE_SELECT, 1);
        host_hi = mmio_r32(v->m_common + VPCI_COMMON_DEVICE_FEATURE);
        v->host_features = host_lo;
        v->host_features_hi = host_hi;
        if (!(host_hi & 1))             /* VIRTIO_F_VERSION_1: mandatory */
            return -1;
        guest_lo = host_lo & want;
        guest_hi = 1;                   /* VIRTIO_F_VERSION_1 */
        mmio_w32(v->m_common + VPCI_COMMON_GUEST_FEATURE_SELECT, 0);
        mmio_w32(v->m_common + VPCI_COMMON_GUEST_FEATURE, guest_lo);
        mmio_w32(v->m_common + VPCI_COMMON_GUEST_FEATURE_SELECT, 1);
        mmio_w32(v->m_common + VPCI_COMMON_GUEST_FEATURE, guest_hi);
        v->features = guest_lo;
        v->features_hi = guest_hi;

        mmio_w8(v->m_common + VPCI_COMMON_DEVICE_STATUS,
                VS_ACKNOWLEDGE | VS_DRIVER | VS_FEATURES_OK);
        if (!(mmio_r8(v->m_common + VPCI_COMMON_DEVICE_STATUS) & VS_FEATURES_OK))
            return -1;                  /* the device rejected our features */
        return 0;
    }

    v32_reset(v);
    x_outb(v->iobase + VQ_STATUS, VS_ACKNOWLEDGE);
    x_outb(v->iobase + VQ_STATUS, VS_ACKNOWLEDGE | VS_DRIVER);
    host = x_inl(v->iobase + VQ_HOST_FEATURES);
    v->host_features = host;
    guest = host & want;
    x_outl(v->iobase + VQ_GUEST_FEATURES, guest);
    v->features = guest;
    return 0;
}

void v32_ready(vdev32_t *v)
{
    u8 st = VS_ACKNOWLEDGE | VS_DRIVER | VS_DRIVER_OK;

    if (v->modern) {
        mmio_w8(v->m_common + VPCI_COMMON_DEVICE_STATUS, st | VS_FEATURES_OK);
        return;
    }
    x_outb(v->iobase + VQ_STATUS, st);
}

/* the queue's doorbell: legacy writes the queue index to the I/O window,
 * modern writes it to notify_base + queue_notify_off * notify_off_multiplier */
static void v32_notify(vdev32_t *v, vq32_t *q)
{
    if (v->modern) {
        mmio_w16(v->m_notify + (u32)q->notify_off * v->m_notify_mult,
                 q->sel);
        return;
    }
    x_outw(v->iobase + VQ_QUEUE_NOTIFY, q->sel);
}

static void v32_ack_isr(vdev32_t *v)
{
    if (v->modern) {
        (void)mmio_r8(v->m_isr);
        return;
    }
    (void)x_inb(v->iobase + VQ_ISR);
}

/* the device-specific configuration space (the same offsets in both
 * transports; only the way in differs) */
u8 v32_cfg_read8(vdev32_t *v, u32 off)
{
    if (v->modern)
        return mmio_r8(v->m_device + off);
    return x_inb(v->iobase + VQ_CONFIG + off);
}

u16 v32_cfg_read16(vdev32_t *v, u32 off)
{
    if (v->modern)
        return mmio_r16(v->m_device + off);
    return x_inw(v->iobase + VQ_CONFIG + off);
}

u32 v32_cfg_read32(vdev32_t *v, u32 off)
{
    if (v->modern)
        return mmio_r32(v->m_device + off);
    return x_inl(v->iobase + VQ_CONFIG + off);
}

void v32_cfg_write8(vdev32_t *v, u32 off, u8 val)
{
    if (v->modern) {
        mmio_w8(v->m_device + off, val);
        return;
    }
    x_outb(v->iobase + VQ_CONFIG + off, val);
}

void v32_cfg_write32(vdev32_t *v, u32 off, u32 val)
{
    if (v->modern) {
        mmio_w32(v->m_device + off, val);
        return;
    }
    x_outl(v->iobase + VQ_CONFIG + off, val);
}

/* ------------------------------------------------------------------ *
 * virtqueues
 * ------------------------------------------------------------------ */
int v32_q_setup(vdev32_t *v, u16 sel, vq32_t *q)
{
    u16 num;
    u32 avail_off, used_off, region;

    memset32(q, 0, sizeof(*q));
    q->sel = sel;
    if (v->modern) {
        /* modern: the device tells us how large its queue can be, we write
         * that number back (or less) and hand it the three ring addresses */
        mmio_w16(v->m_common + VPCI_COMMON_QUEUE_SELECT, sel);
        num = mmio_r16(v->m_common + VPCI_COMMON_QUEUE_SIZE);
        v9x_log("virtio: modern queue ");
        v32_loghex(sel);
        v9x_log(" size ");
        v32_loghex(num);
        v9x_log("\r\n");
        if (num < 2 || num > VQ_MAX_NUM || (num & (num - 1)))
            return -1;                  /* not a power of two: no ring */
        q->num = num;
        avail_off = 16UL * num;
        used_off = (avail_off + 4 + 2UL * num + 2 + 63UL) & ~63UL;
        region = used_off + 4 + 8UL * num;
        q->base = arena_alloc(region);
        if (!q->base) {
            v9x_log("virtio: no arena for queue\r\n");
            return -1;
        }
        q->avail_off = (u16)avail_off;
        q->used_off = (u16)used_off;
        v9x_log("virtio: ring ");
        v32_loghex(q->base);
        v9x_log(" avail ");
        v32_loghex(q->base + q->avail_off);
        v9x_log(" used ");
        v32_loghex(q->base + q->used_off);
        v9x_log("\r\n");
        memset32((void *)LIN(q->base), 0, region);
        mmio_w16(v->m_common + VPCI_COMMON_QUEUE_SIZE, num);
        mmio_w32(v->m_common + VPCI_COMMON_QUEUE_DESC, q->base);
        mmio_w32(v->m_common + VPCI_COMMON_QUEUE_DESC + 4, 0);
        mmio_w32(v->m_common + VPCI_COMMON_QUEUE_DRIVER,
                 q->base + q->avail_off);
        mmio_w32(v->m_common + VPCI_COMMON_QUEUE_DRIVER + 4, 0);
        mmio_w32(v->m_common + VPCI_COMMON_QUEUE_DEVICE,
                 q->base + q->used_off);
        mmio_w32(v->m_common + VPCI_COMMON_QUEUE_DEVICE + 4, 0);
        q->notify_off = mmio_r16(v->m_common + VPCI_COMMON_QUEUE_NOTIFY_OFF);
        mmio_w16(v->m_common + VPCI_COMMON_QUEUE_ENABLE, 1);
        return 0;
    }
    x_outw(v->iobase + VQ_QUEUE_SELECT, sel);
    num = x_inw(v->iobase + VQ_QUEUE_NUM);
    if (num < 2 || num > VQ_MAX_NUM)
        return -1;
    q->num = num;
    avail_off = 16UL * num;
    used_off = (avail_off + 4 + 2UL * num + 2 + 4095UL) & ~4095UL;
    region = used_off + 4 + 8UL * num;
    {   /* the ring region has to be page aligned for the legacy PFN
         * register: over-allocate one page and round the base up */
        u32 raw = arena_alloc(region + 4096UL);
        u32 aligned;

        if (!raw)
            return -1;
        aligned = (raw + 0xFFFUL) & ~0xFFFUL;
        q->base = aligned;
        if (aligned + region > v9x_mem_phys + v9x_mem_size)
            return -1;
        /* the linear address is the physical one for this memory */
        if ((aligned - v9x_mem_phys) + region > v9x_mem_size)
            return -1;
    }
    q->avail_off = (u16)avail_off;
    q->used_off = (u16)used_off;
    memset32((void *)LIN(q->base), 0, region);
    x_outl(v->iobase + VQ_QUEUE_PFN, q->base >> 12);
    return 0;
}

/* Lay `n` descriptors out as a chain starting at `head` and put it in the
 * avail ring, then tell the device.  The caller owns the descriptor slots
 * (v32_submit takes them from the queue's bump pointer, v32_submit_at is given
 * them), which is what makes it possible to know later which buffer the device
 * filled. */
static int post_chain(vdev32_t *v, vq32_t *q, u16 head, vbuf32_t *bufs,
                      int n)
{
    u16 i, slot;
    u32 desc = LIN(q->base);
    u32 avail = LIN(q->base) + q->avail_off;

    if (n < 1 || n > V32_MAX_CHAIN)
        return -1;
    for (i = 0; i < (u16)n; i++) {
        u16 idx = (u16)((head + i) & (q->num - 1));
        volatile u32 *d = (volatile u32 *)(desc + (u32)idx * 16);
        u32 flags = 0;
        u16 next = (u16)((head + i + 1) & (q->num - 1));

        if (i + 1 < (u16)n)
            flags |= VDESC_F_NEXT;
        if (bufs[i].writable)
            flags |= VDESC_F_WRITE;
        d[0] = bufs[i].addr;
        d[1] = 0;
        d[2] = bufs[i].len;
        *(volatile u16 *)(desc + (u32)idx * 16 + 12) = (u16)flags;
        *(volatile u16 *)(desc + (u32)idx * 16 + 14) = next;
    }
    slot = (u16)(q->next_idx & (q->num - 1));
    *(volatile u16 *)(avail + 4 + (u32)slot * 2) = head;
    q->next_idx++;
    *(volatile u16 *)(avail + 2) = q->next_idx;

    v32_notify(v, q);
    return 0;
}

int v32_submit_at(vdev32_t *v, vq32_t *q, u16 head, vbuf32_t *bufs, int n)
{
    if (post_chain(v, q, head, bufs, n))
        return -1;
    /* the descriptors are the caller's, so the bump pointer only has to stay
     * ahead of them if the same queue is also used for one-shot chains */
    q->desc_next = (u16)((head + n) & (q->num - 1));
    return 0;
}

/* Take the next used entry off the ring, if there is one.  Returns 0 and
 * fills in the entry's length and the descriptor index it used, or -1 when
 * nothing has completed.  This is the polling half of the receive path. */
int v32_poll_used(vdev32_t *v, vq32_t *q, u32 *out_len, u16 *out_id)
{
    u32 used = LIN(q->base) + q->used_off;
    u16 used_idx = *(volatile u16 *)(used + 2);

    if (used_idx == q->last_used)
        return -1;
    {
        u16 elem = (u16)(q->last_used & (q->num - 1));
        u32 ulen = *(volatile u32 *)(used + 4 + (u32)elem * 8 + 4);
        u16 uid = *(volatile u16 *)(used + 4 + (u32)elem * 8 + 0);
        u16 rid = *(volatile u16 *)(used + 4 + (u32)elem * 8 + 2);

        q->last_used++;
        if (out_len)
            *out_len = ulen;
        if (out_id)
            *out_id = uid;
        (void)rid;
    }
    v32_ack_isr(v);                     /* acknowledge: we poll */
    return 0;
}

int v32_submit(vdev32_t *v, vq32_t *q, vbuf32_t *bufs, int n, u32 *out_len)
{
    u16 head, id;
    u32 used = LIN(q->base) + q->used_off;
    u32 spins;

    head = q->desc_next;
    if (post_chain(v, q, head, bufs, n))
        return -1;
    q->desc_next = (u16)((head + n) & (q->num - 1));

    /* A queue that has already lost a request cannot be trusted again without
     * a device reset (the timed-out chain is still in the avail ring and its
     * used entry will be read as the answer to somebody else's request), so
     * once that has happened every later submit fails *immediately* instead of
     * spending the spin budget over and over. */
    if (q->broken)
        return -3;

    for (spins = 0; spins < 200000000UL; spins++) {
        u16 used_idx = *(volatile u16 *)(used + 2);

        if (used_idx != q->last_used) {
            if (v32_poll_used(v, q, out_len, &id) == 0) {
                /* The used entry has to be *ours*.  Without this check a
                 * request that timed out left its entry in the ring, and the
                 * next submit consumed it and returned success with the
                 * previous command's response - a wrong answer that looks like
                 * a right one.  Comparing the descriptor index turns that into
                 * a detected failure. */
                if (id == head)
                    return 0;
                q->broken = 1;
                v9x_log("virtio: used ring out of step - a request timed out; "
                        "the device needs a reset\r\n");
                return -3;
            }
        }
    }
    q->broken = 1;
    v9x_log("virtio: request timed out; the device needs a reset\r\n");
    return -2;                          /* timed out */
}

/* ------------------------------------------------------------------ *
 * virtio-net device configuration
 * ------------------------------------------------------------------ */
void v32_read_mac(vdev32_t *v)
{
    u32 lo = v32_cfg_read32(v, 0);
    u32 hi = v32_cfg_read32(v, 4);

    v->mac[0] = (u8)(lo);
    v->mac[1] = (u8)(lo >> 8);
    v->mac[2] = (u8)(lo >> 16);
    v->mac[3] = (u8)(lo >> 24);
    v->mac[4] = (u8)(hi);
    v->mac[5] = (u8)(hi >> 8);
    v->link_up = 1;
    if (v->features & (1UL << VNET_F_STATUS))
        v->link_up = (u8)(v32_cfg_read16(v, 6) & 1);
}

/* ------------------------------------------------------------------ *
 * virtio-blk
 * ------------------------------------------------------------------ */
int v32_blk_attach(vdev32_t *v)
{
    if (v32_q_setup(v, 0, &v->q[0]) < 0)
        return -1;
    v->capacity_lo = v32_cfg_read32(v, 0);
    v->capacity_hi = v32_cfg_read32(v, 4);
    return 0;
}

/* One virtio-blk request: the 16 byte header (device-readable), the data (out
 * for a write, in for a read) and the one byte status - which has to be the
 * *last* device-writable byte, because that is where QEMU takes it from.
 *
 * The data part is a list of physically contiguous runs rather than one
 * buffer, because the buffer a 9x port driver hands over is not promised to be
 * contiguous: ScsiPortGetPhysicalAddress() reports how far the run it just
 * translated reaches, and win9x/common/srb32.c walks a buffer run by run.  The
 * device takes the whole list as one chain, so no copy is involved. */
static int blk_do(vdev32_t *v, u8 type, u32 sec_lo, u32 sec_hi,
                  const vbuf32_t *data, int ndata)
{
    vbuf32_t bufs[V32_MAX_CHAIN];
    u8 *req = (u8 *)v9x_mem + 32;       /* staging inside the handed block */
    u32 req_phys = v9x_mem_phys + 32;
    u8 *st = (u8 *)v9x_mem + 24;
    u32 st_phys = v9x_mem_phys + 24;
    int nb = 0;
    int i;

    if (ndata < 0 || ndata > V32_MAX_CHAIN - 2)
        return -1;

    *(u32 *)(req + 0) = type;
    *(u32 *)(req + 4) = 0;
    *(u32 *)(req + 8) = sec_lo;
    *(u32 *)(req + 12) = sec_hi;
    *st = 0xEE;

    bufs[nb].addr = req_phys;
    bufs[nb].len = 16;
    bufs[nb].writable = 0;
    nb++;
    for (i = 0; i < ndata; i++) {
        bufs[nb] = data[i];
        bufs[nb].writable = (u16)(type == VBLK_T_IN);
        nb++;
    }
    bufs[nb].addr = st_phys;
    bufs[nb].len = 1;
    bufs[nb].writable = 1;
    nb++;

    if (v32_submit(v, &v->q[0], bufs, nb, 0))
        return -1;
    return *st ? -1 : 0;
}

/* A transfer whose data is one physically contiguous buffer, cut into 64 KB
 * requests: a chunk boundary is a whole number of sectors, so the sector
 * arithmetic stays exact.  A flush is a request with no data at all. */
int v32_blk_rw(vdev32_t *v, int write, u32 sec_lo, u32 sec_hi,
               u32 buf_phys, u32 len)
{
    u32 done = 0;

    while (done < len) {
        u32 n = len - done;
        vbuf32_t b;

        if (n > 65536UL)
            n = 65536UL;
        n &= ~511UL;
        if (!n)
            n = len - done;
        b.addr = buf_phys + done;
        b.len = n;
        b.writable = 0;                 /* blk_do sets the direction */
        if (blk_do(v, (u8)(write ? VBLK_T_OUT : VBLK_T_IN),
                   sec_lo + done / 512, sec_hi, &b, 1))
            return -1;
        done += n;
    }
    return 0;
}

/* The same request, for a caller that had to walk the buffer itself (it is the
 * only side that holds the SRB's *virtual* address): `data` is the run list
 * for one chunk of the transfer and has to add up to `len`.  Splitting the
 * transfer is the caller's business, because only it can ask the port driver
 * for the next run - and a chunk boundary is sector aligned, a run boundary is
 * not. */
int v32_blk_rw_sg(vdev32_t *v, int write, u32 sec_lo, u32 sec_hi,
                  const vbuf32_t *data, int ndata, u32 len)
{
    u32 sum = 0;
    int i;

    if (!data || ndata < 1 || ndata > V32_MAX_CHAIN - 2 || !len || len > 65536UL)
        return -1;
    for (i = 0; i < ndata; i++)
        sum += data[i].len;
    if (sum != len)
        return -1;                      /* the runs have to cover all of it */
    return blk_do(v, (u8)(write ? VBLK_T_OUT : VBLK_T_IN), sec_lo, sec_hi,
                  data, ndata);
}

int v32_blk_flush(vdev32_t *v)
{
    if (!(v->features & (1UL << VBLK_F_FLUSH)))
        return 0;
    return blk_do(v, VBLK_T_FLUSH, 0, 0, 0, 0);
}

/* ------------------------------------------------------------------ *
 * virtio-rng
 * ------------------------------------------------------------------ */
int v32_rng_attach(vdev32_t *v)
{
    return v32_q_setup(v, 0, &v->q[0]);
}

int v32_rng_read(vdev32_t *v, void *buf, u32 len)
{
    vbuf32_t b;

    b.addr = v9x_mem_phys + ((u32)(u8 *)buf - (u32)(u8 *)v9x_mem);
    b.len = len;
    b.writable = 1;
    return v32_submit(v, &v->q[0], &b, 1, 0);
}

/* ------------------------------------------------------------------ *
 * virtio-scsi
 * ------------------------------------------------------------------ */
int v32_scsi_attach(vdev32_t *v)
{
    if (v32_q_setup(v, VSCSI_Q_REQ, &v->q[0]) < 0)
        return -1;
    v->sense_len = (u16)v32_cfg_read32(v, 20);
    v->cdb_len = (u16)v32_cfg_read32(v, 24);
    if (!v->sense_len || v->sense_len > VSCSI_SENSE_LEN)
        v->sense_len = VSCSI_SENSE_LEN;
    if (!v->cdb_len || v->cdb_len > VSCSI_CDB_LEN)
        v->cdb_len = VSCSI_CDB_LEN;
    /* tell the device how much sense data and how large a CDB we will use */
    v32_cfg_write32(v, 20, v->sense_len);
    v32_cfg_write32(v, 24, v->cdb_len);
    return 0;
}

/* One virtio-scsi request.  The chain order is the one spec 5.6.6.1 lays down
 * and the one QEMU's legacy path (no ANY_LAYOUT) reads back:
 *
 *      request (out), data-out (out), response (in), data-in (in)
 *
 * so the response is the *first* device-writable buffer of a read.  Queueing
 * the data-in before it makes the device write the response into the data
 * buffer and the payload into the response area - which is exactly what
 * dos/common/vscsi.c warns about, and what tools/check_pitfalls.py's rule 2
 * checks on the DOS side.  This twin had the data first for a read until
 * 2026-12-25: nothing had ever run it (the miniport does not load on this 98
 * install yet, docs/win9x-plan.md), so the two files were read against each
 * other instead.  The rule now covers both. */
int v32_scsi_cmd_sg(vdev32_t *v, u8 target, u16 lun, const u8 *cdb, u8 cdblen,
                    const vbuf32_t *data, int ndata, int dir,
                    scsi_res32_t *res)
{
    vbuf32_t bufs[V32_MAX_CHAIN];
    u32 req_phys = v9x_mem_phys + 128;  /* request staging */
    u32 resp_phys = v9x_mem_phys + 256; /* response staging */
    u8 *req = (u8 *)v9x_mem + 128;
    u8 *resp = (u8 *)v9x_mem + 256;
    u32 tag = (u32)ticks32();                   /* any unique value will do */
    u16 i;
    int nb = 0;
    int d;

    if (ndata < 0 || ndata > V32_MAX_CHAIN - 2)
        return -1;
    if (ndata && dir == SCSI32_NONE)
        return -1;
    if (!ndata)
        data = 0;

    memset32(req, 0, 51);
    req[0] = 1;                         /* SAM-5 single level LUN */
    req[1] = target;
    req[2] = (u8)(lun >> 8);
    req[3] = (u8)lun;
    *(u32 *)(req + 8) = tag;
    *(u32 *)(req + 12) = 0;
    for (i = 0; i < cdblen && i < VSCSI_CDB_LEN; i++)
        req[19 + i] = cdb[i];

    memset32(resp, 0, 12 + VSCSI_SENSE_LEN);
    resp[10] = 0xFF;
    resp[11] = 0xFF;

    bufs[nb].addr = req_phys;  bufs[nb].len = 51;    bufs[nb].writable = 0; nb++;
    if (dir == SCSI32_OUT) {                    /* data-out, before the response */
        for (d = 0; d < ndata; d++) {
            bufs[nb] = data[d];
            bufs[nb].writable = 0;
            nb++;
        }
    }
    bufs[nb].addr = resp_phys; bufs[nb].len = 12 + VSCSI_SENSE_LEN; bufs[nb].writable = 1; nb++;
    if (dir == SCSI32_IN) {                     /* data-in, after it */
        for (d = 0; d < ndata; d++) {
            bufs[nb] = data[d];
            bufs[nb].writable = 1;
            nb++;
        }
    }

    if (v32_submit(v, &v->q[0], bufs, nb, 0))
        return -1;
    if (res) {
        u32 sl = *(u32 *)(resp + 0);

        if (sl > VSCSI_SENSE_LEN)
            sl = VSCSI_SENSE_LEN;
        res->sense_len = (u8)sl;
        res->status = resp[10];
        res->response = resp[11];
        memcpy32(res->sense, resp + 12, sl);
        if (resp[11])
            return -1;
    }
    return 0;
}

/* The one-buffer form of the above, for a caller whose data really is one
 * contiguous run (or which has none at all: a TEST UNIT READY, a START STOP
 * UNIT).  Everything else goes through v32_scsi_cmd_sg(). */
int v32_scsi_cmd(vdev32_t *v, u8 target, u16 lun, const u8 *cdb, u8 cdblen,
                 u32 data_phys, u32 datalen, int dir, scsi_res32_t *res)
{
    vbuf32_t b;

    if (!datalen || dir == SCSI32_NONE)
        return v32_scsi_cmd_sg(v, target, lun, cdb, cdblen, 0, 0, dir, res);
    b.addr = data_phys;
    b.len = datalen;
    b.writable = (u16)(dir == SCSI32_IN);
    return v32_scsi_cmd_sg(v, target, lun, cdb, cdblen, &b, 1, dir, res);
}
