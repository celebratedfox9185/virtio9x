/*
 * vxdmem.h - the page-locked block a driver hands a device.
 *
 * One call, because the three things that make it work (which _PageAllocate
 * flags make VMM report the *physical* address, that the address is checked
 * before use, and that a block it cannot place is given back) are things no
 * driver should have to remember.  See win9x/common/vxdmem.c for the whole
 * story; the drivers call it once, at bring-up, and log what it found.
 */
#ifndef VXDMEM_H
#define VXDMEM_H

#include "v9x32.h"

/* A page-locked, physically contiguous block of `pages` 4 KB pages, at an
 * address a device can be given.  Returns the *linear* address of the block
 * (0 if this machine will not give us one with a physical address) and, through
 * `phys`, the verified physical address of its first page.  The block is zeroed
 * and page aligned. */
void *vxd_block_alloc(u32 pages, u32 *phys);

#endif /* VXDMEM_H */
