# virtio-net for DOS: what is done, and how the packet driver will look

## Done (verified)

`dos/common/vnet.c` is the virtio-net front end: legacy transport, the two
queues virtio-net defines (0 = receive, 1 = transmit), the 10 byte
`virtio_net_hdr` in front of every frame (no offload features negotiated),
and the MAC address out of the device configuration space.

`dos/tools/vnettest.c` proves the whole path in both directions under
FreeDOS in QEMU:

    net: queue arena at 2E00
    virtio net at 0:3.0 io=2000
      q0: num=1024 max=1024 phys=0002E000
      q1: num=1024 max=1024 phys=00036000
    net: mac 52:54:00:12:34:56 link 1
    net: sending ARP request for 10.0.2.15 -> 10.0.2.2
    net: received 64 byte frame: dst 52:54:00:12:34:56 src 52:55:0A:00:02:02 type 0806
    net: ARP op=2 sender 10.0.2.2 is at 52:55:0A:00:02:02
    NETRESULT tx=1 rx=1

Two things had to change in the shared code for this:

* the queue arena can now be pointed at a block the caller owns
  (`vq_set_arena(seg, bytes)`) - two virtio-net queues need ~57K, which does
  not fit in a .EXE's 64K data segment (and would not fit in a .SYS image
  either), so the caller takes the memory from DOS and hands it over;
* the virtqueue engine grew a non-blocking pair (`vq_submit_nowait`,
  `vq_poll_used`) because receive is "post a buffer, look later", not
  "send and wait".

Note for the next person: `64 * 1024` is 0 in a 16-bit `int`. That cost one
debug cycle.

## VNET.SYS (packet driver) - WORKING

`dos/net/vnet_drv.c` + `dos/net/vnet_hdr.asm`, a 64K image, loaded from
CONFIG.SYS (`DEVICE=A:\\VNET.SYS [DEBUG [DEBUG2]]`), verified under FreeDOS in
QEMU with virtio-net on slirp, driven by `dos/tools/pkttest.c` (a packet
driver client) end to end:

    VNET: virtio-net packet driver for DOS
    VNET: resident, image 4027 para, arena 124B 68K, packet driver at INT 0x60
    VNET: mac 52:54:00:12:34:56 link 1 int 0x60
    PKT: driver at int 0x60 = 0290:C8E8     /* signature scan                */
    PKT: version 1.9 class 1 type 00FF func 2
    PKT: handle 1
    PKT: mac 52:54:00:12:34:56              /* get_address                   */
    PKT: sent 42 byte ARP request for 10.0.2.2
    PKT: received 64 bytes, ARP op=2 from 10.0.2.2
    PKT: receiver calls 2                   /* both upcalls (AX=0, AX=1)     */
    PKTRESULT info=1 mac=1 send=1 rx=1
    E2E-DONE

Implemented: driver_info, access_type, release_type, send_pkt, terminate,
get_address, reset_interface, get_parameters, set/get_rcv_mode,
get_statistics; ethertype demultiplexing (up to 10 handles); receive by
polling the virtqueue from the BIOS user timer tick (INT 0x1C, chained, with
a re-entry guard), which needs no EOI handling and works on machines whose
firmware never programmed the PCI interrupt router.

Things that had to be got right (each one cost a debugging round):

* **the queue memory must be the driver's own**: DOS memory taken during
  CONFIG.SYS corrupts the kernel's path, and memory taken from a client's
  context is handed out *inside the caller's program block* - zeroing the
  rings there overwrites the caller.  A .SYS can keep memory past its image
  by returning a larger end address in its INIT response, so the 68K for the
  two queue regions is reserved that way and page-aligned slots are carved
  out of it (`&resident_end` recomputed at use, not cached in a static);
* the INT 0x60 handler must restore the caller's **DS** (otherwise the
  client's own stores silently land in the driver's segment);
* the "PKT DRVR" signature must be at offset 3, so the prologue is three
  bytes (`jmp short` + an explicit NOP);
* the receiver must not assume anything about DS (ours is CS-relative), and a
  .EXE client registers it with `seg_cs()`, not `seg_ds()`;
* the frame starts at `rxb[0]`: the 10-byte virtio_net_hdr has its own
  buffer, and `vnet_rx_poll()` already subtracts it from the length.

## The packet driver, original design notes (kept for reference)

Design, so it can be picked up without re-deriving it:

* character device (`VNET$`), `DEVICE=VNET.SYS` in CONFIG.SYS; the device
  entry points exist only so that DOS keeps the driver resident, the driver
  is installed by its init routine;
* `INT 0x60`: the Crynwr packet driver API, handler starting with
  `jmp short` + the ASCII signature `PKT DRVR`. Functions to provide:
  0x01 driver_info, 0x02 access_type, 0x03 release_type, 0x04 send_pkt,
  0x06 get_address, 0x07 reset_interface, 0x0D get_rcv_mode,
  0x0F set_receive_mode. Everything else: "bad command" (DH = 0x81).
* receive: hook the BIOS **user timer tick, `INT 0x1C`** - the BIOS timer
  handler calls it after sending the EOI, so polling from there needs no EOI
  handling and cannot nest inside the hardware interrupt. On each tick, poll
  the receive queue and, if a frame arrived, upcall the client with
  `DS:SI` = 4 byte receive header, `CX` = length, `DX` = handle, then re-arm
  the buffer. This is the part that needs a small assembly stub; the DOS
  driver already has the pattern in `dos/common/drvhdr.asm` (own stack,
  `__cdecl` C entry, registers saved in a block).
* the poll is ~18 Hz, which is fine for ARP/serialised tests but means the
  driver is not a high throughput NIC: a later revision should either
  register the PCI interrupt (works in QEMU; on some machines the firmware
  leaves the PIRQ router unprogrammed) or post several receive buffers at
  once so no frame is lost between ticks.

## Windows 9x

The 9x equivalent is an NDIS 4 miniport; the DDK's `ndis.h` and its NDIS
sample sources are unpacked in `~/ddk/win98ddk`. The 32-bit transport for it
(`win9x/common/virtio32.c`) already has the virtio-net attach/tx/rx code
sketched; it needs the same arena trick (`v32_set_arena`) that the DOS side
just got, because the NDIS miniport also gets its memory from the port
driver rather than from its own image.
