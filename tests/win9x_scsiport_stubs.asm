; win9x_scsiport_stubs.asm - stand-ins for the ScsiPort services, for CI.
;
; Public CI has no 98/ME DDK (it is not redistributable), so the miniport cannot
; be linked against the real scsiport.lib there.  These stubs let the link run
; anyway, so that the parts that *are* ours - that the result really is a PE for
; a 9x miniport (subsystem native), that DriverEntry is exported and that the
; entry point and the layout are the ones the loader expects - are still
; checked on every push.  The names are the decorated ones the DDK's library
; defines (see win9x/common/io32.asm for why) and the stubs return failure, so
; a stub-linked driver would find no adapter rather than do damage.
;
; Used by tests/win9x_check.sh, never by the shipping build.  vscsi9x.c
; itself needs the DDK headers, so the stub link has no DriverEntry of its own:
; this one keeps the export and the entry point in place so that wlink's PE
; output can still be checked.
[bits 32]

global _DriverEntry

; ULONG DriverEntry(PVOID DriverObject, PVOID Argument2)
_DriverEntry:
        xor     eax, eax
        ret     8

global _ScsiPortInitialize@16
global _ScsiPortGetUncachedExtension@12
global _ScsiPortGetPhysicalAddress@16
global _ScsiPortNotification

; void v9x_log(const char *)
;
; Not a ScsiPort service: the COM1 logger every driver in the tree defines for
; itself (win9x/scsi/vscsi9x.c, .../blk/vblk9x.c, ...).  The 32-bit core
; (win9x/common/virtio32.c) calls it, and this link has no driver source of its
; own - so without this stub the no-DDK link fails with "_v9x_log@4 is an
; undefined reference" and the whole CI job goes red for a reason that has
; nothing to do with what it is checking.  A stub that writes nothing is the
; right answer here: nothing is ever run.
global _v9x_log@4
_v9x_log@4:
        ret     4

; ULONG ScsiPortInitialize(PVOID, PVOID, PHW_INITIALIZATION_DATA, PVOID)
_ScsiPortInitialize@16:
        mov     eax, 0xC0000001          ; SP_RETURN_NOT_FOUND
        ret     16

; PVOID ScsiPortGetUncachedExtension(PVOID, PPORT_CONFIGURATION_INFORMATION, ULONG)
_ScsiPortGetUncachedExtension@12:
        xor     eax, eax
        ret     12

; SCSI_PHYSICAL_ADDRESS ScsiPortGetPhysicalAddress(PVOID, PSCSI_REQUEST_BLOCK, PVOID, PULONG)
;   (a LARGE_INTEGER is returned in eax:edx)
_ScsiPortGetPhysicalAddress@16:
        xor     eax, eax
        xor     edx, edx
        ret     16

; VOID ScsiPortNotification(...)  (variadic: the caller pops)
_ScsiPortNotification:
        ret
