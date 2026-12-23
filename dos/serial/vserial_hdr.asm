; ------------------------------------------------------------------------
; vserial_hdr.asm - the machine level half of VIRTCON.SYS (virtio-console)
;
; The same shape as dos/rng/vrng_hdr.asm: a character device header at offset 0
; ("VIRTCON$"), the strategy/interrupt pair DOS calls, and a stack of our own,
; because DOS hands a device driver only a few dozen bytes of stack while the C
; code walks a virtqueue.
;
; Unlike the entropy device this one is used in both directions - DOS writes to
; it (COPY FILE VIRTCON$, ECHO ... > VIRTCON$) and reads from it (TYPE
; VIRTCON$) - so the interrupt routine takes requests of both kinds, and
; nothing happens in the background: every byte is moved while the request is
; being served.
; ------------------------------------------------------------------------

bits 16

group DGROUP _HEADER

extern _vs_dos_request

segment _HEADER use16 class=HEADER public align=2

global _dev_header
_dev_header:
        dd      0xFFFFFFFF              ; next device: DOS replaces this
        dw      0x8000 | 0x4000         ; character device, supports IOCTL
        dw      _dev_strategy
        dw      _dev_interrupt
        db      'VIRTCON$'

segment _HEADER ends

; ------------------------------------------------------------------------
segment _DATA use16 class=DATA public 'DATA'

global _vs_req_off
global _vs_req_seg
global _vs_old_ss
global _vs_old_sp
global _drv_stack
global _drv_stack_top

_vs_req_off:    dw 0
_vs_req_seg:    dw 0
_vs_old_ss:     dw 0
_vs_old_sp:     dw 0

; 2K is plenty: the request paths are shallow and hold one request header
_drv_stack:     times 2048 db 0
_drv_stack_top:

segment _DATA ends

; ------------------------------------------------------------------------
segment _TEXT use16 class=CODE public align=2

global _dev_strategy
_dev_strategy:
        push    ax
        push    ds
        push    cs
        pop     ds
        mov     [_vs_req_off], bx
        mov     [_vs_req_seg], es
        pop     ds
        pop     ax
        retf

global _dev_interrupt
_dev_interrupt:
        push    ax
        push    bx
        push    cx
        push    dx
        push    si
        push    di
        push    bp
        push    ds
        push    es
        pushf
        push    cs
        pop     ds
        mov     [_vs_old_ss], ss
        mov     [_vs_old_sp], sp
        push    cs
        pop     ss
        mov     sp, _drv_stack_top
        call    _vs_dos_request
        mov     ss, [_vs_old_ss]
        mov     sp, [_vs_old_sp]
        popf
        pop     es
        pop     ds
        pop     bp
        pop     di
        pop     si
        pop     dx
        pop     cx
        pop     bx
        pop     ax
        retf

segment _TEXT ends

segment _TAIL use16 class=ZZZ public align=2
global _resident_end
_resident_end:  db 0
