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
%define SVC_PageAllocate        83      ; VMM_Service _PageAllocate
%define SVC_PageFree            85      ; VMM_Service _PageFree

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
