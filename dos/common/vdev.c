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

    /* transitional (and 1.0) devices: the type is in the subsystem ID */
    type = subsystem & 0x7F;
    if (type >= VTYPE_NET && type <= 0x10)
        return (u8)type;

    /* non-transitional or an emulator that did not fill the subsystem ID:
     * fall back to the legacy PCI device numbering */
    if ((device & 0xFF00) == VIRTIO_PCI_ID_LEGACY_BASE)
        return legacy_id_to_type[device & 0x0F];
    if (device >= VIRTIO_PCI_ID_MODERN_BASE && device <= VIRTIO_PCI_ID_MODERN_MAX)
        return (u8)(device - VIRTIO_PCI_ID_MODERN_BASE);

    return 0;
}

void vdev_scan(void)
{
    u8 bus, dev, fn;
    u16 vendor, device, subsys;
    u16 bar0;
    u8  hdr;

    g_ndevs = 0;
    zero_bytes(g_devs, (u16)sizeof(g_devs));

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

                    /* only transitional functions have the legacy I/O
                     * window in BAR0; a modern-only function (0x1040+)
                     * needs the 1.0 transport, which DOS has no way of
                     * driving here */
                    if (device < VIRTIO_PCI_ID_LEGACY_BASE ||
                        device > VIRTIO_PCI_ID_LEGACY_MAX)
                        continue;
                    if (!t || t == VTYPE_BALLOON
                        || t == VTYPE_CONSOLE || t == VTYPE_9P)
                        continue;       /* not a device we drive */
                    v->used = 1;
                    v->type = t;
                    v->bus = bus; v->dev = dev; v->fn = fn;
                    v->irq = pci_cfg_read8(bus, dev, fn, 0x3C);
                    v->irq_pin = pci_cfg_read8(bus, dev, fn, 0x3D);
                    bar0 = (u16)(pci_cfg_read32(bus, dev, fn, 0x10) & 0xFFFC);
                    if (!bar0) {
                        /* the firmware did not place BAR0: do it ourselves */
                        u32 a = pci_assign_io_bar(bus, dev, fn, 0x10, 0x2000);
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
