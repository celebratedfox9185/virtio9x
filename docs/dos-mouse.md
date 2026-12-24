# virtio-input for DOS: the 1.0 transport, and a mouse on INT 33h

Status date: 2026-12-24.  What exists, what was measured, and what is left.

virtio-input is the first device in this pack that **has no legacy interface
at all**.  QEMU's `virtio-mouse-pci` (1af4:1052) reports `disable-legacy = on`:
BAR1 is memory, BAR4 is 64-bit prefetchable memory, and the four virtio-pci
windows are named by the capability list.  Everything the pack did until now
started with the 0.9.5 I/O window in BAR0, so this device needed two new
pieces under the drivers:

* **a way into memory above 1 MB from 16-bit real mode** - the windows sit at
  0xFE000000 in the rig, and a real-mode offset is 16 bits wide;
* **the virtio 1.0 transport itself** - capability walk, `VIRTIO_F_VERSION_1`,
  `FEATURES_OK`, three ring addresses per queue, and a queue size the driver
  is allowed to shrink.

Both are now in the tree (`dos/common/flat16.asm`, `dos/common/virtio1.c`) and
both are shared: virtio-fs is modern-only as well, so the same two files are
what a virtio-fs driver will sit on.

## 1. Reaching MMIO above 1 MB (dos/common/flat16.asm)

The classic "unreal mode" window: switch the CPU to protected mode *without* a
far jump (so the cached real-mode CS keeps describing the code being executed),
load a flat descriptor into ES, switch back.  The descriptor cache keeps the
4 GB limit across the switch, and 32-bit addressing is what reaches the
windows.

The one thing that cannot be assumed is what the segment *base* is worth after
that switch - the descriptor's base (0) or the real-mode value of the selector
(0x10 << 4).  `flat_init()` decides it by reading a dword of its own code
through the window, and every accessor subtracts the answer.  Measured on
QEMU `-M pc` (Pentium, SeaBIOS): **base 0, the descriptor's**.

`dos/tools/flatest.c` (FLATEST.EXE) is that measurement as a test:

```
FLATEST: flat_init=0 base=00000000
FLATEST: bda mem size kb real=639 window=639
FLATEST: widths b8=5A w16=BEEF mid-dword=F0
FLATRESULT ok=1 phys=1 rw=1
```

The cross-check matters: the BIOS data area's memory-size word is read both
in real mode and through the window, and the two agree - so the window's
addresses are the physical ones, which is what a device BAR needs.  The
64K-segment arithmetic of the project's own `lin_get*/lin_put*` helpers stops
at 1 MB (they build a segment as `high*4096 | low>>4` in a 16-bit register);
they were written for DOS buffers, which never live above 1 MB, and the plan
pattern in the test therefore uses the window for both directions.

**The limit**: a V86 task - DOS under EMM386, or any DPMI host - cannot switch
to protected mode, and `flat_init()` detects that from `EFLAGS.VM` and refuses
rather than crashing.  A driver that needs MMIO then reports "no window" and
gives up.  Using DPMI to map the window instead is the honest next step for
those machines; the rig here boots FreeDOS in real mode.

## 2. The virtio 1.0 transport (dos/common/virtio1.c)

Capability walk (`vdev1_caps`), features (`vdev1_setup`), the queue setup with
three addresses and a size the driver writes back, the doorbell
(`notify_base + notify_off * notify_off_multiplier`), the ISR byte, and the
device-specific configuration window - the same shape as the legacy calls, so a
front end picks a transport with one `if`.

It is compiled in per build (`-DWITH_MODERN`): the code and the ring arena cost
a few KB, and **VBLK.SYS is within 1.4 KB of the 64K ceiling**, so the legacy
drivers stay without it.  `dos/common/vdev.c` and `dos/common/v9p.c` have both
variants; `tools/build_dos.sh` rebuilds them for the builds that need the
modern side (`build_modern_shared`).

Measured bring-up of the mouse on the real device:

```
virtio1: caps common=FE000000 notify=FE003000/00000004 isr=FE001000 device=FE002000
virtio1: unreal-mode window open, base=00000000
virtio1: features host=30000000 guest=00000000
virtio1: queue 0 num=256 phys=00025B40 avail@1000 used@1240 notify@0000
virtio1: queue 1 num=256 phys=000275C0 avail@1000 used@1240 notify@0001
```

## 3. What the device actually does with the event queue

Two facts about QEMU's virtio-input had to be read out of its source
(`hw/input/virtio-input.c`, `hw/input/virtio-input-hid.c`), and both are the
kind of thing that a "reasonable assumption" gets wrong:

* **the device pops one queue element _per event_, not per report.** A mouse
  report is two events (the `EV_REL` and the `EV_SYN` the device adds), so a
  driver that posts a single buffer has its whole report dropped - QEMU pops an
  element for each queued event and un-pops all of them when any pop fails,
  which is the `virtio_input_queue_full` trace.  The front end posts sixteen
  descriptors, one event each, and re-posts each one as it is consumed.
* **`EV_BITS` is answered per event type through `subsel`**, and the *length*
  of the answer says whether that class exists at all.  Asking with
  `subsel = 0` (which is what a first implementation does) gets a zero-length
  answer, and the device looks like it cannot do `EV_REL` at all.  The other
  one that is easy to get wrong is the absolute-axis range, which is selector
  **0x12** - 0x02 is the serial number string.

**And that is what the 9x side has been missing.**  `tests/win9x_input.sh`
ended "the device came up, no events arrived", and the two facts above explain
it: `win9x/common/vinput32.c` posts **one** buffer of 8 bytes, so the first
report (EV_REL + EV_SYN = two events) needs two elements, the second pop fails,
and QEMU drops the whole report - the same `virtio_input_queue_full` trace.
The fix there is the same one: post several one-event buffers and re-post each
as the used ring reports it.  (This round did not re-run the Windows test: it
needs a full 98 SE boot, and the DOS side is where the change was made and
verified.  It is the first thing to do on the 9x side next.)

With those two right, the chain works end to end:
`tests/run_all.sh input` injects the events a mouse would produce, and the
guest decodes them:

```
VINPUT: device name "QEMU Virtio Mouse"
VINPUT: event classes 0005 rel=1 abs=0 relbits=00000103 absbits=00000000
VINPUT: polling
VINPUT EV_REL X value=5
VINPUT EV_SYN SYN_REPORT value=0
VINPUT EV_REL Y value=-3
VINPUT EV_SYN SYN_REPORT value=0
VINPUT EV_KEY BTN_LEFT value=1
VINPUT EV_KEY BTN_LEFT value=0
VINPUTRESULT dev=1 name=1 rel=1 abs=0 events=8 syn=4 btn=2
```

## 4. The INT 33h mouse driver (VMOUSE.EXE)

`dos/input/vmouse_tsr.c` + `dos/input/vmouse_int.asm` are a resident INT 33h
driver fed by that event queue: position, buttons, button press/release with
the position they happened at, ranges, motion counters in mickeys, sensitivity,
the user-handler slot, and the identity calls.  Movement is picked up by
polling **inside the INT 33h handler** - the same rule as every other driver
here, no interrupt installed - and a program that draws its own pointer gets
everything it asks for.  `MOUSTEST.EXE` (`dos/tools/mousetest.c`) is the client
half, and the test drives the API the way an application does:

```
VMOUSE: resident (INT 33h), 2444 paragraphs kept
MOUSTEST: driver AX=FFFF buttons=3
MOUSTEST: range x 0..639 y 0..199
MOUSTEST: starting at 100,100
MOUSTEST: moved to 105,100 buttons 0
MOUSTEST: mickeys 5,0
MOUSTEST: moved to 105,97 buttons 0
MOUSTEST: mickeys 0,-3
MOUSTEST: pressed button 0 at 105,97 (1 press)
MOUSTEST: released button 0 at 105,97 (1 release)
MOUSERESULT driver=1 range=1 moved=1 moved_x=1 moved_y=1 press=1 release=1 mickeys=1
```

### Three bugs, all in the same place: a .EXE has two segments

A DOS driver is one segment (CS = DS = ES), and every asm file in this pack
until now could assume that.  A resident *program* (`VMOUSE.EXE`) is a .EXE:
the code and the C globals live in different segments, and the INT 33h entry
point is entered with somebody else's DS.  Each of the three cost a boot to
find:

1. **DS must be the data segment, not CS.**  The C handler addresses every
   global and buffer through DS; with DS = CS it read and wrote mouse state at
   the wrong offsets and the machine went down right after "installed".
   `dos/input/vmouse_int.asm` now switches DS to the segment `seg_ds()`
   returned at install time, and the words that have to be read *before* that
   (`_m_dseg`, the depth counter) live in the code segment and are addressed
   with `cs:`.
2. **The register block must be in DGROUP.**  An `extern u16 m_r_ax;` in C
   resolves to a DGROUP offset, while nasm, without a `group` declaration,
   resolves `[_m_r_ax]` to the offset inside *its own* segment and emits no
   fixup.  The two then read and write different memory and nothing in the
   link complains: every INT 33h call answered 0 while the driver's own log
   said it had just stored 0xFFFF.  `group DGROUP _DATA` - the same idiom
   drvhdr.asm uses for the device header - is the fix.
3. **The handler's stack must be in the data segment too.**  `mov sp,
   _m_stack_top` is an immediate (the label's offset), so `SS` decides which
   segment that offset means.  With SS = CS the "stack" was a window in the
   middle of the *code* segment, and the deeper calls of the poll path
   (the MMIO accessors go through a protected-mode window built out of a GDT
   that lives in that segment) overwrote the code being executed - the machine
   died with an "Invalid Opcode" about a second after the first mouse event
   arrived.  SS = DS, and the stack lives in `_DATA`.

There is a fourth, in the same family and also fixed: the stub saved the
caller's SS:SP *before* checking its re-entry depth, so a nested INT 33h
overwrote the outer call's saved stack pointer.  With that, the outer call
returned through our own stack and the machine jumped into the middle of
nowhere.

## 5. What is not done

* **Cursor drawing.**  A full DOS mouse driver hooks INT 10h and paints a
  cursor block in whatever video mode is current.  This one reports position,
  buttons and mickeys, which is what a program that draws its own pointer
  needs; the games that expect the driver to draw want the INT 10h half.
* **Polling from the timer.**  Motion is picked up when the program calls INT
  33h, which any mouse-aware program does several times a frame; a program that
  never calls it (and expects the driver to move the cursor by itself) needs
  the INT 1Ch poll.  The re-entry guard and the private stack are already in
  place for it.
* **The absolute device.**  `--role input=tablet` works as far as the front end
  (the axis range is read from selector 0x12 and the position is scaled into
  the virtual screen), and the test for it is a two-line follow-up; the mouse
  is what the tests and the driver were developed against.
* **EMM386 / DPMI.**  See the limit in section 1: on a machine whose DOS runs
  as a V86 task, this driver refuses to install rather than crashing.

## 6. Running it

```sh
tools/build_dos.sh input      # VINPUT.EXE  - everything the event queue delivered
tools/build_dos.sh vmouse     # VMOUSE.EXE + MOUSTEST.EXE
tests/run_all.sh input        # the device, with the host injecting the events
tests/run_all.sh mouse        # the INT 33h driver + a program using the API
tests/run_all.sh flat         # the unreal-mode window on this machine
```

The rig is `tests/dos_harness.py --role input=mouse|tablet|keyboard` plus
`--inject-input SPEC` (`rel:x=5`, `abs:x=800`, `btn:left=1`, `key:a=1`); the
events are sent over QMP **once the guest's driver says it is listening**
(`--inject-marker`), because an event that arrives before a buffer is posted is
dropped by the device - which is exactly why the earlier 9x input test read as
"device came up, no events arrived".
