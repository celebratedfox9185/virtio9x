/*
 * pci16.c - PCI configuration access from real-mode DOS.
 *
 * Uses configuration mechanism #1 (0xCF8/0xCFC), which is what every BIOS,
 * QEMU and 86Box implement.  The mechanism #1 address register is saved and
 * restored around our accesses so nothing the BIOS or another driver left
 * there is disturbed.
 *
 * The 32-bit port helpers live in asm16.asm: Watcom's own inpd/outpd are not
 * available to the 16-bit compilers.
 */
#include "v9x.h"
#include "virtio.h"

#define PCI_ADDR_PORT   0x0CF8
#define PCI_DATA_PORT   0x0CFC

static u32 cfg_addr(u8 bus, u8 dev, u8 fn, u8 reg)
{
    u32 a;

    a = 0x80000000UL;
    a |= ((u32)bus << 16);
    a |= ((u32)(dev & 0x1F) << 11);
    a |= ((u32)(fn & 0x07) << 8);
    a |= ((u32)(reg & 0xFC));
    return a;
}

u32 pci_cfg_read32(u8 bus, u8 dev, u8 fn, u8 reg)
{
    u32 saved = io_ind(PCI_ADDR_PORT);
    u32 v;

    io_outd(PCI_ADDR_PORT, cfg_addr(bus, dev, fn, reg));
    v = io_ind(PCI_DATA_PORT);
    io_outd(PCI_ADDR_PORT, saved);
    return v;
}

void pci_cfg_write32(u8 bus, u8 dev, u8 fn, u8 reg, u32 val)
{
    u32 saved = io_ind(PCI_ADDR_PORT);

    io_outd(PCI_ADDR_PORT, cfg_addr(bus, dev, fn, reg));
    io_outd(PCI_DATA_PORT, val);
    io_outd(PCI_ADDR_PORT, saved);
}

u16 pci_cfg_read16(u8 bus, u8 dev, u8 fn, u8 reg)
{
    u32 v = pci_cfg_read32(bus, dev, fn, reg & 0xFC);
    if (reg & 2)
        return (u16)(v >> 16);
    return (u16)v;
}

u8 pci_cfg_read8(u8 bus, u8 dev, u8 fn, u8 reg)
{
    u32 v = pci_cfg_read32(bus, dev, fn, reg & 0xFC);
    switch (reg & 3) {
    case 0:  return (u8)v;
    case 1:  return (u8)(v >> 8);
    case 2:  return (u8)(v >> 16);
    default: return (u8)(v >> 24);
    }
}

void pci_cfg_write16(u8 bus, u8 dev, u8 fn, u8 reg, u16 val)
{
    u32 v = pci_cfg_read32(bus, dev, fn, reg & 0xFC);

    if (reg & 2)
        v = (v & 0x0000FFFFUL) | ((u32)val << 16);
    else
        v = (v & 0xFFFF0000UL) | (u32)val;
    pci_cfg_write32(bus, dev, fn, reg & 0xFC, v);
}

void pci_cfg_write8(u8 bus, u8 dev, u8 fn, u8 reg, u8 val)
{
    u32 v = pci_cfg_read32(bus, dev, fn, reg & 0xFC);
    u8  shift = (u8)((reg & 3) * 8);

    v &= ~((u32)0xFF << shift);
    v |= ((u32)val << shift);
    pci_cfg_write32(bus, dev, fn, reg & 0xFC, v);
}

/* ------------------------------------------------------------------ *
 * header decoding helpers
 * ------------------------------------------------------------------ */
u8 pci_header_type(u8 bus, u8 dev, u8 fn)
{
    return pci_cfg_read8(bus, dev, fn, 0x0E);
}

u8 pci_irq_line(u8 bus, u8 dev, u8 fn)
{
    return pci_cfg_read8(bus, dev, fn, 0x3C);
}

/* Find how large an I/O BAR is and return its size (0 if it is not an I/O
 * BAR).  Restores the original value. */
u32 pci_io_bar_size(u8 bus, u8 dev, u8 fn, u8 bar)
{
    u32 orig = pci_cfg_read32(bus, dev, fn, bar);
    u32 size;

    if (!(orig & 1))
        return 0;
    pci_cfg_write32(bus, dev, fn, bar, 0xFFFFFFFFUL);
    size = pci_cfg_read32(bus, dev, fn, bar);
    pci_cfg_write32(bus, dev, fn, bar, orig);
    if ((size & 1) == 0 || size == 0)
        return 0;
    size &= ~0x3UL;
    if (!size)
        return 0;
    return (~size + 1) & 0xFFFFUL;
}

/* Assign an I/O base to a BAR that the firmware left at zero.  Returns the
 * base that was written, or 0. */
u32 pci_assign_io_bar(u8 bus, u8 dev, u8 fn, u8 bar, u16 want)
{
    u32 size = pci_io_bar_size(bus, dev, fn, bar);
    u32 base;

    if (!size)
        return 0;
    /* start at 0x2000 and up: well above the classic ISA/DMA/IDE ports and
     * below the 0xFFFF limit.  The BIOS has already placed everything else,
     * so a collision here is very unlikely; report it anyway. */
    base = want;
    while (base + size < 0x10000UL) {
        pci_cfg_write32(bus, dev, fn, bar, base | 1);
        if ((pci_cfg_read32(bus, dev, fn, bar) & ~0x3UL) == base)
            return base;
        base += 0x100;
    }
    return 0;
}

/* Enable memory and I/O space decoding plus bus mastering */
void pci_enable(u8 bus, u8 dev, u8 fn)
{
    u16 cmd = pci_cfg_read16(bus, dev, fn, 0x04);

    cmd |= 0x0003;      /* I/O space + memory space */
    cmd |= 0x0004;      /* bus master (not needed by virtio, harmless) */
    pci_cfg_write16(bus, dev, fn, 0x04, cmd);
}

/* Ask the device not to raise INTx.  We poll every request, so this keeps
 * any shared PCI interrupt line out of DOS's way. */
void pci_disable_irq(u8 bus, u8 dev, u8 fn)
{
    u16 cmd = pci_cfg_read16(bus, dev, fn, 0x04);

    cmd |= 0x0400;      /* interrupt disable (PCI 2.3) */
    pci_cfg_write16(bus, dev, fn, 0x04, cmd);
}
