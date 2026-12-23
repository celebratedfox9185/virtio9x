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
%define SVC_Get_Cur_VM_Handle   1       ; VMM_Service Get_Cur_VM_Handle
%define SVC_Set_Global_Time_Out 60      ; VMM_Service Set_Global_Time_Out
%define SVC_Cancel_Time_Out     62      ; VMM_Service Cancel_Time_Out
%define SVC_PageAllocate        83      ; VMM_Service _PageAllocate
%define SVC_PageFree            85      ; VMM_Service _PageFree
; (the numbers are the position of the service in the DDK's own VMM service
; table, INC_WIN98_VMM.INC - `Begin_Service_Table VMM` counts from 0, and
; PageAllocate/PageFree landing on 83/85 is what confirms the count)

[bits 32]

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

        mov     eax, [esp + 20]         ; nPages   (4 returns + 4 args)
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

; ULONG vxd_set_time_out(ULONG hVM, PVOID callback, ULONG microSeconds, ULONG refdata)
;   VMM calls the callback when the time is up; it is a one-shot, so the
;   callback re-arms it (that is the 9x way of polling periodically - NDIS 4.0
;   has its own timer, a plain VxD has this one).  Returns 0 on failure, and
;   otherwise the handle Cancel_Time_Out wants.
global _vxd_set_time_out@16
_vxd_set_time_out@16:
        push    ebx
        push    esi
        push    edi
        push    ebp

        mov     eax, [esp + 20]         ; hVM
        mov     ecx, [esp + 24]         ; callback
        mov     edx, [esp + 28]         ; microSeconds
        mov     ebx, [esp + 32]         ; refdata
        xor     esi, esi
        xor     edi, edi
        xor     ebp, ebp
        int     20h
        dd      SVC_Set_Global_Time_Out
        dd      VMM_DEVICE_ID

        pop     ebp
        pop     edi
        pop     esi
        pop     ebx
        ret     16

; void vxd_cancel_time_out(ULONG handle)
global _vxd_cancel_time_out@4
_vxd_cancel_time_out@4:
        push    ebx
        push    esi
        push    edi
        push    ebp

        mov     eax, [esp + 20]         ; handle
        xor     ebx, ebx
        xor     ecx, ecx
        xor     edx, edx
        xor     esi, esi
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

; ULONG vxd_cur_vm_handle(void)
;   the system VM, which is what Set_Global_Time_Out is called for from a
;   device init: "run this callback after N microseconds, in every VM"
global _vxd_cur_vm_handle@0
_vxd_cur_vm_handle@0:
        push    ebx
        push    esi
        push    edi
        push    ebp

        xor     eax, eax
        xor     ebx, ebx
        xor     ecx, ecx
        xor     edx, edx
        xor     esi, esi
        xor     edi, edi
        xor     ebp, ebp
        int     20h
        dd      SVC_Get_Cur_VM_Handle
        dd      VMM_DEVICE_ID

        pop     ebp
        pop     edi
        pop     esi
        pop     ebx
        ret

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
