/*
 * vdev.c - finding virtio PCI functions and bringing them up.
 *
 * Device identification: a transitional virtio function reports the virtio
 * device type in its PCI *subsystem* device ID (net=1, block=2, console=3,
 * rng=4, balloon=5, scsi=8, 9p=9); that is what Linux uses and it is what
 * both QEMU and the 86Box virtio device family put there (0x2E).  The PCI
 * device ID itself is only the legacy numbering (0x1000 + {net=0, block=1,
 * balloon=2, console=3, scsi=4, rng=5}), which some emulators do not follow
 * exactly, so it is only used as a fallback when the subsystem ID is not a
 * plausible virtio type.
 *
 * Every request polls the used ring instead of taking an interrupt: DOS
 * gains nothing from an interrupt here, the requests are short, and it keeps
 * a shared PCI interrupt line out of an environment whose interrupt
 * controllers are usually already virtualised by EMM386.  The PCI command
 * register's "interrupt disable" bit is set as well.
 */
#include "v9x.h"
#include "virtio.h"

#define PCI_CLASS_STORAGE   0x01
#define PCI_CLASS_NETWORK   0x02

static vdev_t g_devs[MAX_VDEVS];
static u8     g_ndevs;

static const u8 legacy_id_to_type[16] = {
    /* 0 */ VTYPE_NET,
    /* 1 */ VTYPE_BLK,
    /* 2 */ VTYPE_BALLOON,
    /* 3 */ VTYPE_CONSOLE,
    /* 4 */ VTYPE_SCSI,
    /* 5 */ VTYPE_RNG,
    /* 6 */ 0,
    /* 7 */ 0,
    /* 8 */ 0,
    /* 9 */ VTYPE_9P,
    /* a */ 0, 0, 0, 0, 0, 0
};

u8 vdev_type_from_ids(u16 vendor, u16 device, u16 subsystem)
{
    u16 type;

    if (vendor != VIRTIO_PCI_VENDOR)
        return 0;

    /* The modern (virtio 1.0) PCI numbering puts the *virtio device type* in
     * the PCI device ID: 0x1040 + type (input 0x1052 = 18, virtio-fs 0x105A
     * = 26).  Its subsystem ID is 1af4:1100 on every one of them, which is
     * not a type at all - and 0x1052 & 0xFF00 is 0x1000, so the legacy
     * fallback below would read a virtio-input as a block device.  Hence
     * this branch comes first. */
    if (device >= VIRTIO_PCI_ID_MODERN_BASE && device <= VIRTIO_PCI_ID_MODERN_MAX) {
        type = (u16)(device - VIRTIO_PCI_ID_MODERN_BASE);
        switch (type) {
        case VTYPE_NET:
        case VTYPE_BLK:
        case VTYPE_CONSOLE:
        case VTYPE_RNG:
        case VTYPE_BALLOON:
        case VTYPE_SCSI:
        case VTYPE_9P:
        case VTYPE_INPUT:
        case VTYPE_FS:
        case VTYPE_GPU:
            return (u8)type;
        default:
            return 0;
        }
    }

    /* transitional: the type is in the subsystem ID */
    type = subsystem & 0x7F;
    if (type >= VTYPE_NET && type <= 0x40)
        return (u8)type;

    /* an emulator that did not fill the subsystem ID in: fall back to the
     * legacy PCI device numbering */
    if ((device & 0xFF00) == VIRTIO_PCI_ID_LEGACY_BASE)
        return legacy_id_to_type[device & 0x0F];

    return 0;
}

/* The modern (virtio 1.0) transport is compiled in only for the drivers and
 * tools that need it (-DWITH_MODERN).  It costs a few KB of code and a
 * kilobyte of data, which a DOS driver's 64K segment cannot always spare -
 * VBLK.SYS is already within 3 KB of the limit - and a device that is
 * modern-only (virtio-input, virtio-fs) is never what the legacy drivers are
 * looking for anyway. */
void vdev_scan(void)
{
    u8 bus, dev, fn;
    u16 vendor, device, subsys;
    u16 bar0;
    u8  hdr;
    u8  bridges;

    g_ndevs = 0;
    zero_bytes(g_devs, (u16)sizeof(g_devs));

    /* A function hot-plugged behind a PCIe root port sits at a bus number the
     * firmware never programmed into that port (the port was empty when the
     * firmware ran), so the sweep below cannot reach it and the driver
     * honestly reports "0 virtio function(s)".  Program the bridges first -
     * the same "the firmware did not, so we do" this pack already applies to
     * an unplaced BAR - and then the bus walk finds the device.  On a machine
     * with no such bridge (or with all of them programmed) this is reads
     * only, so it costs one probe and nothing else. */
    bridges = pci_program_bridges();
    if (bridges && dbg_level) {
        dbg_puts("virtio: programmed ");
        dbg_dec(bridges);
        dbg_puts(" PCI bridge(s) the firmware left unprogrammed\n");
    }

    /* every bus: q35/PCIe topologies put functions behind root ports, which
     * can be on any bus number.  A bus with nothing at device 0 is empty (and
     * the read is one configuration cycle, so the whole sweep is cheap). */
    for (bus = 0; bus < 0xFF && g_ndevs < MAX_VDEVS; bus++) {
        if (bus && pci_cfg_read16(bus, 0, 0, 0x00) == 0xFFFF)
            continue;
        for (dev = 0; dev < 32 && g_ndevs < MAX_VDEVS; dev++) {
            hdr = pci_header_type(bus, dev, 0);
            if (hdr == 0xFF)
                continue;               /* nothing there */
            for (fn = 0; fn < 8 && g_ndevs < MAX_VDEVS; fn++) {
                if (fn && !(hdr & 0x80))
                    break;              /* single function device */
                vendor = pci_cfg_read16(bus, dev, fn, 0x00);
                if (vendor != VIRTIO_PCI_VENDOR)
                    continue;
                device  = pci_cfg_read16(bus, dev, fn, 0x02);
                subsys  = pci_cfg_read16(bus, dev, fn, 0x2E);
                {
                    u8 t = vdev_type_from_ids(vendor, device, subsys);
                    vdev_t *v = &g_devs[g_ndevs];

                    if (!t || t == VTYPE_BALLOON)
                        continue;       /* not a device we drive (yet) */

#ifdef WITH_MODERN
                    if (device >= VIRTIO_PCI_ID_MODERN_BASE &&
                        device <= VIRTIO_PCI_ID_MODERN_MAX) {
                        /* modern only (virtio 1.0): no I/O BAR at all - the
                         * device is reached through the four capability
                         * windows, which live in a memory BAR above 1 MB and
                         * are driven through the unreal-mode window in
                         * dos/common/flat16.asm */
                        u32 mbar = pci_cfg_read32(bus, dev, fn, 0x20);

                        zero_bytes(v, (u16)sizeof(vdev_t));
                        v->used = 1;
                        v->modern = 1;
                        v->type = t;
                        v->bus = bus; v->dev = dev; v->fn = fn;
                        v->irq = pci_cfg_read8(bus, dev, fn, 0x3C);
                        v->irq_pin = pci_cfg_read8(bus, dev, fn, 0x3D);
                        /* a memory BAR the firmware left unassigned has to
                         * be placed before the capability walk can mean
                         * anything.  (SeaBIOS places it; this is for the
                         * BIOSes that do not.) */
                        if (!(mbar & 1) && !(mbar & ~0xFUL)) {
                            if (pci_assign_mem_bar(bus, dev, fn, 0x20,
                                                   0xF0000000UL) && dbg_level) {
                                dbg_puts("virtio1: assigned the memory BAR\n");
                            }
                        }
                        if (vdev1_caps(v) < 0) {
                            zero_bytes(v, (u16)sizeof(vdev_t));
                            continue;
                        }
                        g_ndevs++;
                        continue;
                    }
#endif /* WITH_MODERN */

                    /* a transitional function: the legacy 0.9.5 window in
                     * BAR0 */
                    if (device < VIRTIO_PCI_ID_LEGACY_BASE ||
                        device > VIRTIO_PCI_ID_LEGACY_MAX)
                        continue;
                    v->used = 1;
                    v->type = t;
                    v->bus = bus; v->dev = dev; v->fn = fn;
                    v->irq = pci_cfg_read8(bus, dev, fn, 0x3C);
                    v->irq_pin = pci_cfg_read8(bus, dev, fn, 0x3D);
                    bar0 = (u16)(pci_cfg_read32(bus, dev, fn, 0x10) & 0xFFFC);
                    if (!bar0) {
                        /* The firmware did not place BAR0: do it ourselves,
                         * inside the window of whatever bridge is in front
                         * of this bus (pci_program_bridges() has just made
                         * sure there is one - see pci16.c and STATUS.md
                         * round 4).  On the root bus that base is the
                         * 0x2000 it has always been. */
                        u32 a = pci_assign_io_bar(bus, dev, fn, 0x10,
                                                  pci_bus_io_base(bus));
                        if (!a)
                            continue;
                        bar0 = (u16)(a & 0xFFFC);
                        dbg_puts("virtio: assigned BAR0 ");
                        dbg_hex16(bar0);
                        dbg_nl();
                    }
                    v->iobase = bar0;
                    g_ndevs++;
                }
            }
        }
    }
}

int vdev_count(void)
{
    return (int)g_ndevs;
}

vdev_t *vdev_get(int i)
{
    if (i < 0 || i >= (int)g_ndevs)
        return 0;
    return &g_devs[i];
}

vdev_t *vdev_find_type(u8 type, int nth)
{
    int i;

    for (i = 0; i < (int)g_ndevs; i++) {
        if (g_devs[i].type == type) {
            if (nth == 0)
                return &g_devs[i];
            nth--;
        }
    }
    return 0;
}

void vdev_reset(vdev_t *v)
{
    io_outb(v->iobase + VQ_STATUS, 0);
    io_delay();
    /* A device that was in the middle of something needs a moment; the
     * legacy interface has no other way to reset it than status = 0. */
    io_outb(v->iobase + VQ_ISR, 0xFF);
}

int vdev_setup(vdev_t *v, u32 want_features)
{
    u32 host, guest;
    u8  st;

    if (dbg_level >= 2)
        dbg_puts("  vdev: enabling\n");
    pci_enable(v->bus, v->dev, v->fn);
    pci_disable_irq(v->bus, v->dev, v->fn);
    if (dbg_level >= 2)
        dbg_puts("  vdev: status handshake\n");

    /* status handshake, legacy order: reset, ACK, DRIVER, features, queues,
     * then DRIVER_OK (which vdev_ready() does once the queues are set up) */
    io_outb(v->iobase + VQ_STATUS, 0);
    io_delay();
    st = VS_ACKNOWLEDGE;
    io_outb(v->iobase + VQ_STATUS, st);
    st |= VS_DRIVER;
    io_outb(v->iobase + VQ_STATUS, st);

    host = io_ind(v->iobase + VQ_HOST_FEATURES);
    v->host_features = host;

    guest = host & want_features;

    /* We always support the legacy layout; ask for ANY_LAYOUT if offered,
     * because the devices we care about accept the legacy chain order
     * anyway, and it makes the ring bookkeeping simpler. */
    if (host & (1UL << VF_ANY_LAYOUT))
        guest |= (1UL << VF_ANY_LAYOUT);

    if (dbg_level >= 2) {
        dbg_puts("  vdev: host feat ");
        dbg_hex32(host);
        dbg_nl();
    }
    io_outd(v->iobase + VQ_GUEST_FEATURES, guest);
    v->features = guest;
    if (dbg_level >= 2)
        dbg_puts("  vdev: features written\n");

    if (dbg_level >= 2) {
        dbg_puts("virtio: iobase=");
        dbg_hex16(v->iobase);
        dbg_puts(" hostfeat=");
        dbg_hex32(host);
        dbg_puts(" guestfeat=");
        dbg_hex32(guest);
        dbg_nl();
    }
    return 0;
}

void vdev_ready(vdev_t *v)
{
    io_outb(v->iobase + VQ_STATUS, VS_ACKNOWLEDGE | VS_DRIVER | VS_DRIVER_OK);
    v->ready = 1;
}

static const char *type_name(u8 t)
{
    switch (t) {
    case VTYPE_BLK:     return "block";
    case VTYPE_SCSI:    return "scsi";
    case VTYPE_RNG:     return "rng";
    case VTYPE_NET:     return "net";
    case VTYPE_BALLOON: return "balloon";
    case VTYPE_CONSOLE: return "console";
    case VTYPE_9P:      return "9p";
    case VTYPE_INPUT:   return "input";
    case VTYPE_FS:      return "virtio-fs";
    default:            return "?";
    }
}

void vdev_dump(vdev_t *v)
{
    dbg_puts("virtio ");
    dbg_puts(type_name(v->type));
    dbg_puts(" at ");
    dbg_dec(v->bus); dbg_putc(':'); dbg_dec(v->dev); dbg_putc('.'); dbg_dec(v->fn);
    dbg_puts(" io=");
    dbg_hex16(v->iobase);
    dbg_puts(" irq=");
    dbg_dec(v->irq);
    dbg_puts(" feat=");
    dbg_hex32(v->host_features);
    dbg_nl();
}
