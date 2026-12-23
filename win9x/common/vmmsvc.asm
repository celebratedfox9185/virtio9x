; vmmsvc.asm - calling VMM services from our own 32-bit VxD code.
;
; A VxD calls another VxD's service with
;
;       int 20h
;       dd (<device id> SHL 16) OR <service number>
;
; ONE dword, not two: the DDK's own VxDCall macro (INC_WIN98_VMM.INC) emits
; `GenDD` after the `int 20h`, and GenDD is `dd @@&P` where
; `@@&Procedure = (Device_ID SHL 16) + Num_Services`.  Writing the service
; number and the device id as two separate dwords - what this file did until
; the first VxD actually ran - makes VMM read the service number as a
; (device 0, service n) pair, and it answers with its own diagnostic:
;
;   Invalid VxD dynamic link call from VINPUT9X(01) + 00001BA8 to device
;   "VINPUT9X", service 53.
;
; (device 0 = the caller itself, and 0x53 is _PageAllocate).  The arguments go
; in registers (eax, ecx, edx, ebx, esi, edi, ebp, in that order) and the
; result comes back in eax, with the carry set on failure.
;
; VMM's own device id is 1 and its service numbers are fixed by the SDK, so
; this needs no import library at all - which is the whole reason the entropy
; device can be a plain LE VxD while the storage miniport cannot (SCSIPORT's
; services are only reachable through the DDK's import library).  The numbers
; below come from the DDK's VMM.INC service table (Begin_Service_Table VMM...,
; counted in order).
%define VMM_DEVICE_ID           1
%define DL_Jmp_Mask             0x8000  ; VxDJmp: tail-call a CDecl service
%define SVC_Set_Global_Time_Out 60      ; VMM_Service Set_Global_Time_Out
%define SVC_Cancel_Time_Out     62      ; VMM_Service Cancel_Time_Out
%define SVC_PageAllocate        83      ; VMM_Service _PageAllocate
%define SVC_PageFree            85      ; VMM_Service _PageFree
%define SVC_MapPhysToLinear     108     ; VMM_Service _MapPhysToLinear
; (the numbers are the position of the service in the DDK's own VMM service
; table, INC_WIN98_VMM.INC - `Begin_Service_Table VMM` counts from 0, and
; PageAllocate/PageFree landing on 83/85 is what confirms the count)

; 32-bit *code*: `use32` and class CODE, so this lands in the same LE object
; as the rest of the driver's code.  nasm's default segment for -f obj is a
; 16-bit `__NASMDEFSEG` and 9x refuses a VxD with an object type it does not
; know - see the note in win9x/common/io32.asm.
[bits 32]
section _TEXT class=CODE use32

; PVOID vxd_page_alloc(ULONG nPages, ULONG flags, ULONG *physOut)
;   system pages (PG_SYS) with the flag word in arg8 (PageContig|PageFixed|
;   PageLocked|PageZeroInit - VMM.INC's values, see win9x/inc/vxd9x.h); the
;   linear address comes back in eax, the physical one through physOut.
;
;   _PageAllocate is one of the services whose DDK wrapper is `MakeCDecl`
;   (BASE/VXDWRAPS/VMM/VMM2BZ.ASM in the DDK): it is entered with the C
;   arguments **on the stack** ([esp+4] = arg1 ...), not in registers - the
;   wrapper is only `VxDJmp _PageAllocate`.  So the eight parameters are
;   pushed right-to-left and the caller drops them afterwards.
;   PVOID _PageAllocate(DWORD nPages, DWORD pType, HVM hvm, DWORD AlignMask,
;                       DWORD minPhys, DWORD maxPhys, PVOID *PhysAddr,
;                       DWORD flags)
;   The DDK's wrapper for it is `VxDJmp _PageAllocate`, i.e. the call has the
;   jump bit (0x8000) set in the service word: VMM drops the int-20h return
;   address and enters the service as a plain C function, so the stack at
;   entry is [return][arg1][arg2]...[arg8].  That is what the trampoline below
;   arranges: the service returns to `pa_tramp`, which drops the eight
;   arguments and returns to our C caller.
global _vxd_page_alloc@12
_vxd_page_alloc@12:
        push    ebp
        mov     ebp, esp
        push    ebx
        push    esi
        push    edi

        push    dword [ebp + 12]        ; arg8  flags (PageContig|PageFixed|...)
        push    dword [ebp + 16]        ; arg7  &phys
        push    dword -1                ; arg6  maxPhys (-1 = no limit)
        xor     eax, eax
        push    eax                     ; arg5  minPhys
        push    eax                     ; arg4  AlignMask
        push    eax                     ; arg3  hvm (0 = the system VM)
        push    dword 1                 ; arg2  pType = PG_SYS
        push    dword [ebp + 8]         ; arg1  nPages
        mov     eax, pa_tramp
        push    eax                     ; where the service returns
        int     20h
        dd      (VMM_DEVICE_ID << 16) | SVC_PageAllocate | DL_Jmp_Mask
pa_tramp:
        add     esp, 32

        pop     edi
        pop     esi
        pop     ebx
        pop     ebp
        ret     12

; ULONG vxd_set_time_out(PVOID callback, ULONG centiseconds, ULONG refdata)
;   VMM calls the callback when the time is up; it is a one-shot, so the
;   callback re-arms it (that is the 9x way of polling periodically - NDIS 4.0
;   has its own timer, which is what the network miniport uses).  Returns 0 on
;   failure, and otherwise the handle Cancel_Time_Out wants.
;
;   Every detail of this one comes from the DDK's own wrapper source
;   (BASE/VXDWRAPS/VMM/VMM15Z.ASM in the Windows 95 DDK):
;
;       mov  edx, [esp+16]   ; ulRefData      -> EDX
;       mov  eax, [esp+12]   ; cms            -> EAX   (centiseconds, not us!)
;       mov  esi, [esp+8]    ; pfnTimeout     -> ESI
;       VxDCall Set_Global_Time_Out
;       mov  eax, esi        ; the handle comes back in ESI
;
;   which is why this helper takes three arguments and reads the result from
;   ESI - and why the poll interval in the drivers is a number of centiseconds.
global _vxd_set_time_out@12
_vxd_set_time_out@12:
        push    ebx
        push    esi
        push    edi
        push    ebp

        mov     esi, [esp + 20]         ; callback
        mov     eax, [esp + 24]         ; centiseconds
        mov     edx, [esp + 28]         ; refdata
        xor     ecx, ecx
        xor     ebx, ebx
        xor     edi, edi
        xor     ebp, ebp
        int     20h
        dd      (VMM_DEVICE_ID << 16) | SVC_Set_Global_Time_Out

        mov     eax, esi                ; the handle is in ESI
        pop     ebp
        pop     edi
        pop     esi
        pop     ebx
        ret     12

; void vxd_cancel_time_out(ULONG handle)
;   one argument, and the DDK's wrapper (VMM16Z.ASM) puts it in ESI.
global _vxd_cancel_time_out@4
_vxd_cancel_time_out@4:
        push    ebx
        push    esi
        push    edi
        push    ebp

        mov     esi, [esp + 20]         ; handle
        xor     eax, eax
        xor     ebx, ebx
        xor     ecx, ecx
        xor     edx, edx
        xor     edi, edi
        xor     ebp, ebp
        int     20h
        dd      (VMM_DEVICE_ID << 16) | SVC_Cancel_Time_Out

        pop     ebp
        pop     edi
        pop     esi
        pop     ebx
        ret     4

; BOOL vxd_page_free(ULONG hMem, ULONG flags)
;   _PageFree is MakeCDecl as well (VMM2DZ.ASM), and the Win98 DDK header
;   declares it with two arguments: the handle _PageAllocate returned and the
;   flags.  Not used by the drivers yet; correct in case one frees its arena.
global _vxd_page_free@8
_vxd_page_free@8:
        push    ebp
        mov     ebp, esp
        push    ebx
        push    esi
        push    edi

        xor     eax, eax
        push    eax                     ; arg2  flags (0)
        push    dword [ebp + 8]         ; arg1  hMem
        mov     eax, pf_tramp
        push    eax
        int     20h
        dd      (VMM_DEVICE_ID << 16) | SVC_PageFree | DL_Jmp_Mask
pf_tramp:
        add     esp, 8

        pop     edi
        pop     esi
        pop     ebx
        pop     ebp
        ret     8

; PVOID vxd_map_phys(ULONG phys, ULONG nBytes, ULONG flags)
;   A ring-0 VxD does not get all of physical memory identity mapped: device
;   MMIO and ROM are reached through _MapPhysToLinear, which returns a linear
;   address for the physical range.  MakeCDecl in the DDK (VMM01Z.ASM), so the
;   same jump-bit trampoline as _PageAllocate; flags 0.
global _vxd_map_phys@12
_vxd_map_phys@12:
        push    ebp
        mov     ebp, esp
        push    ebx
        push    esi
        push    edi

        push    dword [ebp + 16]        ; arg3  flags (0)
        push    dword [ebp + 12]        ; arg2  nBytes
        push    dword [ebp + 8]         ; arg1  phys
        mov     eax, mp_tramp
        push    eax
        int     20h
        dd      (VMM_DEVICE_ID << 16) | SVC_MapPhysToLinear | DL_Jmp_Mask
mp_tramp:
        add     esp, 12

        pop     edi
        pop     esi
        pop     ebx
        pop     ebp
        ret     12
