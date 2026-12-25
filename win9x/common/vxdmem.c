/*
 * vxdmem.c - the one place that knows how to ask VMM for memory a *device* can
 * be given.
 *
 * Every driver in this pack needs the same thing: a page-locked, physically
 * contiguous block, at a *physical* address it can hand a virtio device.  Three
 * things about that had to be established on the machine rather than assumed,
 * and all three are here because getting any of them wrong looks exactly like a
 * driver bug:
 *
 *   1. _PageAllocate returns the **linear** address of the block and writes the
 *      physical one through its PhysAddr argument - and it only fills that
 *      argument in for some flag combinations.  Without it the drivers took the
 *      linear address for a physical one, gave the device addresses like
 *      0xCB739200 on a 128 MB machine, and every command timed out ("control
 *      queue failed (2)").  Which combination makes VMM report the physical
 *      address is *measured* below (the table), because the DDK documents the
 *      call but the 98 VMM is the one that answers.
 *   2. The DDK's own DMA driver (BASE/SAMPLES/VDMAD/VDMAD.ASM, RB_Alloc_Buffer)
 *      is the recipe: PG_SYS, PageUseAlign in the flags, a non-zero AlignMask,
 *      and the physical address read back from the argument.  Its AlignMask
 *      comes out of a size calculation capped with `and eax, 1Fh`, and its
 *      comment calls that cap "128K" - so the unit is not settled by reading
 *      the sample alone, which is the second thing the table settles.
 *   3. The physical address has to be checked before it is used.  That is
 *      v32_phys_claim() (win9x/common/virtio32.c), and the drivers call it
 *      through this function so no driver can forget.
 *
 * The table is tried in order and the first combination that gives *both* a
 * block and a physical address wins; each attempt is logged, so a machine where
 * only the last one works says so.  The block is page aligned either way (the
 * physical address is a page address, and v32_arena_page() aligns inside the
 * block), so the alignment argument is only about what VMM accepts.
 */
#include "vxd9x.h"
#include "v9x32.h"

typedef struct {
    u32 flags;
    u32 align;
    const char *what;
} block_try;

/* in order of how likely each one is to be the one that reports a physical
 * address; the first group is the DDK's DMA recipe, the last is what the
 * drivers used before (it allocates, and reports nothing) */
static const block_try tries[] = {
    { PageUseAlign | PageContig | PageFixed,                          0x1F,
      "usealign 0x1F" },
    { PageUseAlign | PageContig | PageFixed,                          0xFFF,
      "usealign 0xFFF" },
    { PageUseAlign | PageContig | PageFixed | PageLocked | PageZeroInit, 0x1F,
      "usealign+locked+zero 0x1F" },
    { PageContig | PageFixed | PageLocked | PageZeroInit,             0,
      "contig only (no PageUseAlign)" },
};
#define NBLOCK_TRIES (sizeof(tries) / sizeof(tries[0]))

static void loghex(u32 v)
{
    char b[9];
    int i;

    for (i = 0; i < 8; i++)
        b[i] = "0123456789ABCDEF"[(v >> ((7 - i) * 4)) & 0xF];
    b[8] = 0;
    v9x_log(b);
}

void *vxd_block_alloc(u32 pages, u32 *phys)
{
    u32 i;

    for (i = 0; i < NBLOCK_TRIES; i++) {
        u32 p = 0;
        /* maxPhys -1: anywhere will do.  The DDK's DMA driver passes a limit
         * there because ISA DMA can only reach 16 MB; PCI virtio can reach all
         * of guest memory. */
        u8 *mem = (u8 *)vxd_page_alloc(pages, tries[i].flags, tries[i].align,
                                       0xFFFFFFFFUL, &p);

        v9x_log("VXD: alloc ");
        v9x_log(tries[i].what);
        v9x_log(": ");
        v9x_log(mem ? "linear " : "refused");
        if (mem) {
            loghex((u32)mem);
            v9x_log(" physical ");
            loghex(p);
        }
        v9x_log("\r\n");

        if (mem && p) {
            /* and before it is believed: the address is checked against the
             * page table (v32_phys_claim, below in virtio32.c) */
            if (v32_phys_claim((u32)mem, pages * 4096UL, &p) == 0) {
                if (phys)
                    *phys = p;
                return mem;
            }
        }
        if (mem) {
            /* allocated but VMM did not say where - give it straight back, so
             * the next attempt is not starved of contiguous memory */
            u32 h = vxd_page_free((u32)mem, tries[i].flags);
            v9x_log("VXD: freed " );
            loghex(h);
            v9x_log("\r\n");
        }
    }
    v9x_log("VXD: no page-locked block with a physical address on this "
            "machine\r\n");
    return 0;
}
