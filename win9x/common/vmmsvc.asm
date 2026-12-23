; vmmsvc.asm - calling VMM services from our own 32-bit VxD code.
;
; A VxD calls another VxD's service with
;
;       int 20h
;       dd <service number>
;       dd <device id>
;
; the VMM's int 20h handler pops the return address, reads the service number
; and the device id that follow it, and dispatches; the arguments go in
; registers (eax, ecx, edx, ebx, esi, edi, ebp, in that order) and the result
; comes back in eax, with the carry set on failure.
;
; VMM's own device id is 1 and its service numbers are fixed by the SDK, so
; this needs no import library at all - which is the whole reason the entropy
; device can be a plain LE VxD while the storage miniport cannot (SCSIPORT's
; services are only reachable through the DDK's import library).  The numbers
; below come from the DDK's VMM.INC service table (Begin_Service_Table VMM...,
; counted in order).
%define VMM_DEVICE_ID           1
%define SVC_Set_Global_Time_Out 60      ; VMM_Service Set_Global_Time_Out
%define SVC_Cancel_Time_Out     62      ; VMM_Service Cancel_Time_Out
%define SVC_PageAllocate        83      ; VMM_Service _PageAllocate
%define SVC_PageFree            85      ; VMM_Service _PageFree
; (the numbers are the position of the service in the DDK's own VMM service
; table, INC_WIN98_VMM.INC - `Begin_Service_Table VMM` counts from 0, and
; PageAllocate/PageFree landing on 83/85 is what confirms the count)

; 32-bit *code*: `use32` and class CODE, so this lands in the same LE object
; as the rest of the driver's code.  nasm's default segment for -f obj is a
; 16-bit `__NASMDEFSEG` and 9x refuses a VxD with an object type it does not
; know - see the note in win9x/common/io32.asm.
[bits 32]
section _TEXT class=CODE use32

; PVOID vxd_page_alloc(ULONG nPages, ULONG type, ULONG *physOut)
;   type: PageContig (1) | PageFixed (0x10) -> physically contiguous, fixed
;   pages; the linear and the physical address both come back (the linear one
;   as the return value, the physical one through physOut).
global _vxd_page_alloc@12
_vxd_page_alloc@12:
        push    ebx
        push    esi
        push    edi
        push    ebp

        mov     eax, [esp + 20]         ; nPages   (4 saved regs + return)
        mov     ecx, [esp + 24]         ; type
        mov     ebp, [esp + 28]         ; &phys
        xor     edx, edx                ; pData
        xor     ebx, ebx                ; VaHint
        xor     esi, esi                ; pOwner (0 = system)
        xor     edi, edi                ; alignment
        int     20h
        dd      SVC_PageAllocate
        dd      VMM_DEVICE_ID

        pop     ebp
        pop     edi
        pop     esi
        pop     ebx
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
        dd      SVC_Set_Global_Time_Out
        dd      VMM_DEVICE_ID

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
        dd      SVC_Cancel_Time_Out
        dd      VMM_DEVICE_ID

        pop     ebp
        pop     edi
        pop     esi
        pop     ebx
        ret     4

; void vxd_page_free(ULONG linear, ULONG nPages, ULONG flags)
global _vxd_page_free@12
_vxd_page_free@12:
        push    ebx
        push    esi
        push    edi
        push    ebp

        mov     ecx, [esp + 24]         ; nPages
        mov     eax, [esp + 20]         ; linear
        mov     edx, [esp + 28]         ; flags
        xor     ebx, ebx
        xor     esi, esi
        xor     edi, edi
        xor     ebp, ebp
        int     20h
        dd      SVC_PageFree
        dd      VMM_DEVICE_ID

        pop     ebp
        pop     edi
        pop     esi
        pop     ebx
        ret     12
