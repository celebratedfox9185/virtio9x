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

## VNET.SYS (packet driver) - state

Built and tested; `dos/net/vnet_drv.c` + `dos/net/vnet_hdr.asm`, 64K image,
`DEVICE=A:\VNET.SYS [DEBUG [DEBUG2]]`.  Verified under FreeDOS in QEMU with
virtio-net on slirp, using `dos/tools/pkttest.c` as the client:

    VNET: virtio-net packet driver for DOS
    VNET: resident, packet driver at INT 0x60
    VNET: arena 3300 bytes 68K            <- two queues, from DOS, at first use
    VNET: mac 52:54:00:12:34:56 link 1 int 0x60
    PKT: driver at int 0x60 = 0290:C8EC   <- client found the signature
    PKT: version 1.9 class 1 type 00FF func 2
    PKT: handle 1
    PKT: mac 52:54:00:12:34:56
    PKT: sent 42 byte ARP request for 10.0.2.2
      rx 64                               <- the ARP reply arrived
      type 0806 h1=0806/2                 <- and matched the ARP handle

So driver_info / access_type / get_address / send_pkt / the ethertype
demultiplexing and the INT 0x1C receive poll all work.

**Remaining bug:** the client upcall (the two receiver() calls, AX=0 then
AX=1) kills the machine, and it is isolated precisely: the far call
`call far [cs:_up_target]` in `pkt_upcall` goes to the address the client
handed over, and a QEMU memory dump (`xp/16xb` at 417E:0484) confirms the
client's receiver bytes are there; a marker written at the receiver's very
first instruction still never runs, so the CPU faults on the transfer
itself.  Next step: run the guest under QEMU's gdb stub (`-s -S`) and look at
CS:EIP when the fault happens.  (The stack is our own `_tick_stack`, 4K,
and the same stack already services the polling path.)  It is the far call from `pkt_upcall` in
`dos/net/vnet_hdr.asm`; a marker written at the receiver's first instruction
never appears, so the transfer itself goes wrong (the target is a valid
segment:offset - the client's code segment and the offset of its receiver -
so the next thing to look at is the far call itself and the `int 20h`
style of indirect call, or running the upcall on the client's stack instead
of the timer's).

Lessons already paid for (they cost most of the debugging time):
* an INT handler must preserve the caller's DS - ours did not, and the
  client's own stores silently went into the driver's segment;
* the "PKT DRVR" signature has to sit at offset 3, so the prologue must be
  three bytes (`jmp short` + an explicit NOP), not two;
* DOS memory taken during CONFIG.SYS processing is not safe to write rings
  into (see vq.c), and memory taken *later* (from a client's context) is
  worse - DOS hands out a block inside the client's own program block, so the
  rings landed on the caller.  The address of the two queue regions is now
  part of the driver's own resident block: the INIT response's end address
  points past the image, which is how a DOS driver keeps extra memory;
* a client's receiver lives in its *code* segment, so a .EXE has to pass
  `seg_cs()`, not `seg_ds()`, when it registers the receiver.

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
