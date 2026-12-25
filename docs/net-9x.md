# virtio-net on Windows 9x: an NDIS 4.0 miniport

The 9x side of `dos/net/vnet_drv.c` (the DOS Crynwr packet driver).  This page
is the 9x-specific knowledge: what a NIC driver *is* on that system, where each
fact came from, and how the one in this tree is built, installed and tested.
The DOS side is in `docs/net-dos.md`.

Code: `win9x/net/vnet9x.c` (the driver), `win9x/net/vnet9x.inf` (the install),
`win9x/net/ndis9x.def` (the services it may import), `win9x/inc/ndis4x.h` (the
interface), `win9x/common/vnet32.c` (the virtio-net front end, shared with the
DOS core's twin), `tests/win9x_net.sh` + `tests/win9x_deploy.py --install-net`
(the headless rig).

## What a 9x NIC driver is

A **PE32 image**: machine i386, subsystem 1 (native), the entry point at
`AddressOfEntryPoint`, and its imports resolved **by name** from `NDIS.SYS`.
Not a VxD, and that is not a guess: every network driver on the Windows 98 SE
CD is this shape.  `tools/dumppe.py` on the CD's Intel and CNet drivers:

    == drivers/netlan/intm16b/m16b.sys (33280 bytes)
       machine 0x14c  subsystem 1  image base 0x10000  entry 0x4e00
       sections: _LTEXT .text .data PAGE INIT .rsrc .reloc
       exports :
       imports from HAL.dll:  READ_PORT_UCHAR, KeStallExecutionProcessor, ...
       imports from NDIS.SYS: NdisMRegisterMiniport, NdisInitializeWrapper,
                              NdisQueryBuffer, NdisMSendComplete,
                              EthFilterDprIndicateReceive, ...

(Their import tables are also how the two facts below were read off, and
`tools/peimport.py` is the tool that prints a chosen symbol's call sites.)

## The interface, and where each fact comes from

**The wrapper is initialised with `NdisInitializeWrapper`.**  The NT-style name
is `NdisMInitializeWrapper`, but on 9x the shipping drivers import
`NdisInitializeWrapper`, and the 9x DDK's own `ndis.h` declares it
(`NdisInitializeWrapper(OUT PNDIS_HANDLE, IN PVOID, IN PVOID, IN PVOID)`).
Both names exist inside `NDIS.VXD`; this driver uses the one the DDK documents
for 9x.

**The miniport registers with `NdisMRegisterMiniport` and an NDIS 4.0
`NDIS_MINIPORT_CHARACTERISTICS`.**  The structure is a version pair, a reserved
word, then the handler pointers in a fixed order - and the NDIS 4.0 additions
are at the end (`ReturnPacket`, `SendPackets`, `AllocateComplete`), which is
what `MajorNdisVersion = 4, MinorNdisVersion = 0` and the structure's length
declare.  That this is the shape 9x accepts is on the CD too: the Olicom
`oce5xnd4.sys` is an NDIS 4.0 miniport (`HKR,NDIS,MajorNdisVersion,1,04` in
`netoce54.inf`) and it loads on 98 SE.

**A received frame is indicated through the Ethernet filter helpers, not through
`NdisMIndicateReceivePacket`.**  This is the 9x-specific one, and it is the
reason a driver written for NT does not simply work here:

    EthFilterDprIndicateReceive(PVOID Filter, NDIS_HANDLE MacReceiveContext,
                                PCHAR Address, PVOID HeaderBuffer,
                                UINT HeaderBufferSize, PVOID LookaheadBuffer,
                                UINT LookaheadBufferSize, UINT PacketSize);
    EthFilterDprIndicateReceiveComplete(PVOID Filter);

`NdisMIndicateReceivePacket` is a *macro* in the NDIS header (it calls a
function pointer inside the wrapper's miniport block), and it is **not** one of
the names `NDIS.VXD` resolves: the string is simply not in that file, while
every `EthFilter*` name is.  The `Filter` argument is the Ethernet filter NDIS
created for this adapter - the `EthDB` field of its miniport block - and the
shipping drivers load it from a fixed offset that `tools/peimport.py` prints:

    tools/peimport.py m16b.sys --symbol IndicateReceive
       EthFilterDprIndicateReceive  IAT rva 0x283c
          call at 0x102a (_LTEXT), the 24 bytes before it:
            1e 05 00 00 83 e8 0e 50 50 52 8b 45 00 6a 0e 51 51 55 ff b0 d8 00 00 00
                                                                  ^^^^^^^^^^^^^^^^
                                                    push dword ptr [eax+0xD8]

Two vendors' drivers (Intel's and CNet's) both end their indication call with
`ff b0 d8 00 00 00`, so `NDIS9X_ETHDB_OFFSET` in `win9x/inc/ndis4x.h` is 0xD8:
that is the ABI a driver compiled with the NT-style header has baked in, and it
is what this driver compiles in as well.

**The import library had to be generated** - the 9x DDK ships none that a
Watcom link can read (its `libndis.lib` is an OMF library carrying the EthFilter
helpers as segmented objects, and `llvm-dlltool`'s or `lld-link /lib`'s output
is not read by wlink).  `tools/mkimplib.py` writes the library in the layout
MSVC's own `lib.exe` uses - the one the DDK's `scsiport.lib` is in and the one
wlink *does* read - and `tests/win9x_check.sh` proves the generator against
Microsoft's own library by rebuilding `SCSIPORT.SYS` from it and comparing the
import tables of the two resulting images.

**The service list is generated from the driver's objects**, not hand-written:
`tools/omfsyms.py` reports what the objects still need (subtracting what they
define), the build turns that into a DEF, and `mkimplib --allow
win9x/net/ndis9x.def` fails if anything outside the curated list is imported.  A
typo in a prototype therefore cannot produce an image that will not load, and
neither can a call to a service 9x's NDIS does not provide.  The list is the
19 services in `win9x/net/ndis9x.def`; every one of them appears in the import
tables of the shipping drivers and/or the name table of 9x's `NDIS.VXD`.

## How a 9x NIC is installed

From the in-box INFs (`netm16b.inf`, `netoce54.inf`, `netctpcc.inf`), a network
device node needs three groups of values:

    [HKEY_LOCAL_MACHINE\System\CurrentControlSet\Services\Class\Net\0000]
        DevLoader         = *ndis         ; the NDIS wrapper loads the driver
        DeviceVxDs        = VNET9X.SYS    ; ... this file
        [NDIS] MajorNdisVersion = 04      ; the miniport's NDIS level
        [NDIS] MinorNdisVersion = 00
        [NDIS] LogDriverName    = "VNET9X"
        [Ndi]  DeviceID         = "PCI\VEN_1AF4&DEV_1000&SUBSYS_00011AF4"
        [Ndi\Interfaces] LowerRange = "ethernet", UpperRange = "ndis3,ndis4"

and the file itself goes into `WINDOWS\SYSTEM` (DirID 11), next to `NDIS.VXD`.
`win9x/net/vnet9x.inf` is that file written out, claiming only the legacy
(transitional) device `1af4:1000` with the subsystem id `1af4:0001`: the
modern-only `1af4:1041` has capability-list BARs instead of the 0.9.5 register
window this driver drives.

`tests/win9x_deploy.py --install-net` does the same thing without a wizard: the
`.SYS` into `WINDOWS/SYSTEM`, the class node and the device's `Enum` entry as a
`.REG` (the rig's storage driver needed the same treatment - see
`docs/win9x-plan.md`: on this machine CONFIGMG does not turn a detected PCI
function into a bound node by itself), and a `.BAT` in the StartUp folder that
imports it on the next boot.  Everything the driver says comes back on COM1.

## The driver

* **Polled, no interrupt.**  Nothing registers an interrupt, every send
  completes inside its handler (`NdisMSendComplete` for the packet-array path),
  and receive is a loop over the used ring from an NDIS timer
  (`NdisMInitializeTimer` + `NdisSetTimer`, re-armed from its own callback -
  `NdisMSetPeriodicTimer` is NDIS 5 and not on 9x).  This is the pack's rule
  and it means the driver works on a machine whose PCI interrupt router was
  never programmed.
* **Eight receive buffers stay posted**, each with its own descriptor slots, so
  a frame that arrives between two ticks is not lost; the used entry's
  descriptor index says which buffer came back (`v32_submit_at` /
  `v32_poll_used` in `win9x/common/virtio32.c` exist for that).
* **The frame is copied before it is indicated** (into a single "current frame"
  buffer), because a protocol that asked for less lookahead than the frame is
  long calls `MiniportTransferData` afterwards for the rest - which is served
  from that copy.  Every pointer the indication carries is the copy: this was
  wrong until 2026-12-25, when `indicate_frame()` copied the frame and then
  passed the *original* `frame` pointer (the device's receive buffer, which
  `poll_receive()` releases the moment the call returns) as the address, the
  header and the lookahead.  A protocol was therefore shown memory the device
  owned again - and re-uses on the next frame of the same poll loop - while the
  copy it had just made went unused.
* **The single-packet send does not complete its own packet.**  `Vnet9xSend()`
  returns a final status and leaves the completion to the protocol; the
  packet-array path (`Vnet9xSendPackets`) calls `NdisMSendComplete` for every
  packet, because a `SendPackets` handler returns no status at all.  That
  asymmetry is correct for 9x and the evidence is Microsoft's own NDIS 3.1+
  protocol sample, in the 98 DDK's `NET_DDK.CAB`
  (`SRC/NET/NDIS3/PACKET/VXD/WRITE.C`): after `NdisSend` it calls *its own*
  completion handler whenever the send did not pend, so a miniport that
  completed the same packet would complete it twice.
* 128K of page-locked memory (`NdisMAllocateSharedMemory`, uncached) carries
  the two 1024-descriptor rings, the staging areas and the buffers; the driver
  logs both addresses and whether they are identical (on 9x they are).
* The registry reads are the device node's own: `IoBaseAddress` and
  `PlatformType` (1 = Chicago) are logged, `NetworkAddress` overrides the MAC
  the device reports, exactly as an in-box driver lets it.
* The OID set an Ethernet stack asks for is answered; statistics return the
  driver's own counters.

## Test

    tools/build_win9x.sh net          # no DDK needed at all
    tests/win9x_net.sh                # two boots: import the registry, then load

The first boot runs the Startup `.BAT` (its COM1 lines say the import happened),
the second boot is when `NDIS.VXD` reads `DevLoader=*ndis` / `DeviceVxDs` and
loads the driver, which is its first chance to print.  The card is attached with
`--virtio-net` (QEMU's user-mode network, option ROM disabled), so a driver that
comes up far enough reports the MAC and link state the device gives it.

## What has been observed on the machine (2026-12-23 18:34)

`tests/win9x_net.sh` PASSes.  Two boots: the first runs the StartUp .BAT that
imports the `.REG` (Net class node `Services\Class\Net\0000` with
`DevLoader=*ndis`, `DeviceVxDs=VNET9X.SYS`, the `NDIS\MajorNdisVersion`/`Minor`
values and the `Ndi` tree, plus an `Enum\PCI\VEN_1AF4&DEV_1000&...\0000`
instance whose `Driver` is `Net\0000`); on the second `NDIS.VXD` loads the
driver and it prints

    VNET9X: DriverEntry
    VNET9X: NdisMRegisterMiniport -> 00000000
    VNET9X: virtio-net NDIS 4.0 miniport for Windows 9x

i.e. the wrapper accepted the NDIS 4.0 `NDIS_MINIPORT_CHARACTERISTICS` and the
by-name imports from `NDIS.SYS` resolved.  Not yet seen: the adapter
initialisation after registration (MiniportInitialize: the PCI function, the
MAC read from the configuration window, the timer) and any packet traffic.
