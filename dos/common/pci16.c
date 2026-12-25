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

/* Find how large a memory BAR is (0 if it is not one).  Restores the
 * original value, and takes the two slots a 64-bit BAR occupies. */
u32 pci_mem_bar_size(u8 bus, u8 dev, u8 fn, u8 bar)
{
    u32 orig = pci_cfg_read32(bus, dev, fn, bar);
    u32 orig_hi = 0;
    u32 size;
    u8  is64 = (u8)((orig & 0x6) == 0x4);

    if (orig & 1)
        return 0;                       /* an I/O BAR */
    if (is64 && bar < 5)
        orig_hi = pci_cfg_read32(bus, dev, fn, (u8)(bar + 4));
    pci_cfg_write32(bus, dev, fn, bar, 0xFFFFFFFFUL);
    if (is64 && bar < 5)
        pci_cfg_write32(bus, dev, fn, (u8)(bar + 4), 0xFFFFFFFFUL);
    size = pci_cfg_read32(bus, dev, fn, bar);
    if (is64 && bar < 5)
        size &= pci_cfg_read32(bus, dev, fn, (u8)(bar + 4));
    pci_cfg_write32(bus, dev, fn, bar, orig);
    if (is64 && bar < 5)
        pci_cfg_write32(bus, dev, fn, (u8)(bar + 4), orig_hi);
    size &= ~0xFUL;
    if (!size)
        return 0;
    return (~size + 1) & 0xFFFFFFFFUL;
}

/* Assign a memory base to a BAR the firmware left at zero.  Only the low
 * 32 bits are placed: every BAR this pack drives is well below 4 GB, and a
 * 64-bit BAR with zero high half is exactly what the firmware would have
 * left.  Returns the base written, or 0. */
u32 pci_assign_mem_bar(u8 bus, u8 dev, u8 fn, u8 bar, u32 want)
{
    u32 size = pci_mem_bar_size(bus, dev, fn, bar);
    u32 flags;
    u32 base;

    if (!size || size > 0x100000UL)
        return 0;
    flags = pci_cfg_read32(bus, dev, fn, bar) & 0xFUL;
    if (bar < 5 && (flags & 0x4))
        pci_cfg_write32(bus, dev, fn, (u8)(bar + 4), 0);
    base = want & ~(size - 1UL);
    /* walk down from the firmware-free end of the 32-bit space, where a
     * device that nothing placed is very unlikely to collide */
    while (base >= 0x00100000UL) {
        pci_cfg_write32(bus, dev, fn, bar, base | flags);
        if ((pci_cfg_read32(bus, dev, fn, bar) & ~0xFUL) == base)
            return base;
        base -= size;
    }
    return 0;
}

/* ------------------------------------------------------------------ *
 * PCI-to-PCI bridges: the bus numbers and the windows the firmware left
 * ------------------------------------------------------------------ *
 * A PCIe topology puts a function behind a bridge (a root port, a switch),
 * and a bridge forwards a configuration cycle only if the bus number in the
 * cycle falls inside its secondary..subordinate window, and its BARs only if
 * the BAR address is inside its I/O and memory windows.  SeaBIOS programs
 * both for the bridges it finds *with something behind them*; a q35
 * `pcie-root-port` that was empty at boot keeps its empty window, and a
 * device hot-plugged behind it afterwards is then doubly unreachable (that
 * is `0 virtio function(s)` on q35: STATUS.md round 3 and 4).
 *
 * This is the pack's philosophy for the rest of the machine - "the firmware
 * did not, so we do" - applied to the bridge instead of to a BAR:
 *
 *   * a bridge whose secondary bus is still 0 gets a bus number nothing else
 *     is using (so the configuration cycles arrive at all);
 *   * a bridge whose I/O window does not contain where pci_assign_io_bar()
 *     is about to put the device's BAR gets that window (so the BAR is
 *     reachable).  The base is derived from the *bus number* - bus 1 gets
 *     0x2000, bus 2 gets 0x3000 and so on - because two ports that both
 *     opened a window at 0x2000 would shadow each other in the flat I/O
 *     space, and the address is one the caller can compute again (see
 *     pci_bus_io_base) without remembering anything.
 *
 * Nothing the firmware already covers is touched, and a machine with no such
 * bridge does configuration reads only.
 *
 * The sweep is deliberately the flat one: probing an unreachable bus costs
 * one configuration read that answers 0xFFFF, so there is no need to know
 * which buses exist before looking at them - pass 0 collects the numbers the
 * firmware did program, and each later pass assigns the ones it did not
 * (a second pass, because a bus number just assigned can reveal a switch
 * behind the port it named).
 * ------------------------------------------------------------------ */

#define BR_PRIMARY      0x18
#define BR_SECONDARY    0x19
#define BR_SUBORD       0x1A
#define BR_SEC_LATENCY  0x1B
#define BR_IO_BASE      0x1C
#define BR_IO_LIMIT     0x1D

/* one bit per bus number: 256 numbers is 32 bytes, and every DOS driver in
 * this pack is within a few KB of its 64K segment ceiling (VBLK.SYS in
 * particular), so the 256-byte form of this did not fit */
static u8 br_bus[32];
#define BR_SET(n)   (br_bus[(n) >> 3] |=  (u8)(1u << ((n) & 7)))
#define BR_GET(n)   (br_bus[(n) >> 3] &   (u8)(1u << ((n) & 7)))

u16 pci_bus_io_base(u8 bus)
{
    if (bus < 1 || bus > 0x0E)
        return 0x2000;                  /* the root bus: as it always was */
    return (u16)(0x2000 + ((u16)(bus - 1) << 12));
}

/* Does the bridge's I/O window contain `want`?  Base and limit are 8-bit
 * registers in 4K units, and base > limit means "no window" (which is what
 * the firmware leaves behind an empty port). */
static void br_io_window(u8 bus, u8 dev, u8 fn, u8 sec)
{
    u8 rb = pci_cfg_read8(bus, dev, fn, BR_IO_BASE);
    u8 rl = pci_cfg_read8(bus, dev, fn, BR_IO_LIMIT);
    u8 want = (u8)(pci_bus_io_base(sec) >> 8);

    if ((u8)(rb & 0xF0) <= want && want <= (u8)(rl & 0xF0))
        return;                         /* already covers it */
    pci_cfg_write8(bus, dev, fn, BR_IO_BASE, want);
    pci_cfg_write8(bus, dev, fn, BR_IO_LIMIT, (u8)(want | 0x0F));
    pci_enable(bus, dev, fn);
}

/* Walk every bridge in the machine.  `pass` 0 remembers the buses the
 * firmware programmed; later passes program the ones it did not, and the
 * caller stops when a pass found nothing. */
static u8 br_walk(u8 pass, u8 *count)
{
    u8 bus, dev, fn, hdr, sec, did = 0;

    for (bus = 0; bus < 0xFF; bus++) {
        for (dev = 0; dev < 32; dev++) {
            hdr = pci_header_type(bus, dev, 0);
            if (hdr == 0xFF)
                continue;                       /* nothing on this bus */
            for (fn = 0; fn < 8; fn++) {
                if (fn && !(hdr & 0x80))
                    break;                      /* single function */
                if ((pci_header_type(bus, dev, fn) & 0x7F) != 0x01)
                    continue;                   /* not a bridge */
                if (pci_cfg_read16(bus, dev, fn, 0x00) == 0xFFFF)
                    continue;
                sec = pci_cfg_read8(bus, dev, fn, BR_SECONDARY);
                if (!sec) {
                    u8 n;

                    if (pass == 0) {
                        continue;   /* let pass 0 finish the marking */
                    }
                    for (n = 1; n < 0xFF && BR_GET(n); n++)
                        ;
                    if (n == 0xFF)
                        continue;               /* no free bus number */
                    pci_cfg_write8(bus, dev, fn, BR_PRIMARY, bus);
                    pci_cfg_write8(bus, dev, fn, BR_SECONDARY, n);
                    pci_cfg_write8(bus, dev, fn, BR_SUBORD, n);
                    pci_cfg_write8(bus, dev, fn, BR_SEC_LATENCY, 0x20);
                    BR_SET(n);
                    sec = n;
                    (*count)++;
                    did = 1;
                } else if (pass == 0) {
                    u8 sub = pci_cfg_read8(bus, dev, fn, BR_SUBORD);

                    if (sub < sec)
                        sub = sec;
                    for (; sec <= sub; sec++)
                        BR_SET(sec);
                    continue;
                }
                br_io_window(bus, dev, fn, sec);
            }
        }
    }
    return did;
}

u8 pci_program_bridges(void)
{
    u8 pass, count = 0;

    zero_bytes(br_bus, (u16)sizeof(br_bus));
    BR_SET(0);

    for (pass = 0; pass < 4; pass++) {
        u8 did = br_walk(pass, &count);

        if (pass && !did)
            break;
    }
    return count;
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
