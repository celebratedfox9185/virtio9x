/*
 * srb32.h - the one thing both 9x storage miniports need from the port driver
 * beyond the SRB itself: the list of physically contiguous runs an SRB's data
 * buffer is made of.
 *
 * The declaration has to include the DDK's headers, because a
 * PSCSI_REQUEST_BLOCK is what the walk takes - so this header is only usable
 * where a 9x DDK is (which is also the only place a .MPD can be linked:
 * docs/win9x-plan.md).
 */
#ifndef SRB32_H
#define SRB32_H

#include <miniport.h>
#include <srb.h>

#include "v9x32.h"

/* How many runs one request may be split into.
 *
 * 9x's IOS caps an SRB's data transfer at 64 KB, and a 64 KB buffer whose 4 KB
 * pages are all separate has 17 runs; 34 leaves room for a badly fragmented
 * buffer without making the chain (which adds the request and the response)
 * longer than V32_MAX_CHAIN. */
#define SRB32_MAX_RUNS  34

typedef struct {
    int runs;                           /* runs in `sg` */
    u32 bytes;                          /* how many bytes they cover */
    u8  truncated;                      /* 1: the buffer has more than
                                         * SRB32_MAX_RUNS runs */
} srb32_walk_t;

/* Walk `len` bytes at `buffer` (an SRB's data buffer, so `Srb` is the request
 * it belongs to) into at most SRB32_MAX_RUNS entries of `sg`.  Returns 0 when
 * the list is usable - `w->truncated` says whether it covers all of `len` -
 * and -1 when the port driver could not translate an address, which the caller
 * reports as a failed request. */
int srb32_runs(PVOID DeviceExtension, PSCSI_REQUEST_BLOCK Srb,
               PVOID buffer, u32 len, vbuf32_t *sg, srb32_walk_t *w);

/* The physical address of a block from ScsiPortGetUncachedExtension() - and
 * the proof that the *whole* block is one run.  Both miniports shift inside
 * that block to get a page aligned ring region, and that arithmetic is only
 * correct if the block is contiguous for its whole size, so the Length the
 * port driver reports is checked here rather than assumed.  Returns 0 and
 * leaves the address in *phys, or -1 (which the caller reports as "no
 * device-reachable memory"). */
int srb32_uncached_phys(PVOID DeviceExtension, PVOID mem, u32 size, u32 *phys);

#endif
