; ------------------------------------------------------------------------
; vrng_hdr.asm - the machine level half of VRNG.SYS (virtio-rng)
;
; The counterpart of dos/net/vnet_hdr.asm for the entropy device: a character
; device header at offset 0 ("VRNG$"), the strategy/interrupt pair DOS calls,
; and a stack of our own because DOS hands a device driver only a few dozen
; bytes of stack while our C code walks a virtqueue.
;
; The device itself has no interrupt and no timer hook: a read request is
; turned into one virtio-rng buffer on the spot and completed before the
; interrupt routine returns.
; ------------------------------------------------------------------------

bits 16

group DGROUP _HEADER

extern _rng_dos_request

; ------------------------------------------------------------------------
; the device header, at offset 0 of the image (character device)
; ------------------------------------------------------------------------
segment _HEADER use16 class=HEADER public align=2

global _dev_header
_dev_header:
        dd      0xFFFFFFFF              ; next device: DOS replaces this
        dw      0x8000 | 0x4000         ; character device, supports IOCTL
        dw      _dev_strategy
        dw      _dev_interrupt
        db      'VRNG$   '

segment _HEADER ends

; ------------------------------------------------------------------------
segment _DATA use16 class=DATA public 'DATA'

global _rng_req_off
global _rng_req_seg
global _rng_old_ss
global _rng_old_sp
global _drv_stack
global _drv_stack_top

_rng_req_off:   dw 0
_rng_req_seg:   dw 0
_rng_old_ss:    dw 0
_rng_old_sp:    dw 0

; 2K is plenty: the read path is shallow and holds one request header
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
        mov     [_rng_req_off], bx
        mov     [_rng_req_seg], es
        pop     ds
        pop     ax
        retf

global _dev_interrupt
_dev_interrupt:
        pushf
        pusha
        push    ds
        push    es
        push    cs
        pop     ds
        mov     [_rng_old_ss], ss
        mov     [_rng_old_sp], sp
        push    cs
        pop     ss
        mov     sp, _drv_stack_top
        call    _rng_dos_request
        mov     ss, [_rng_old_ss]
        mov     sp, [_rng_old_sp]
        pop     es
        pop     ds
        popa
        popf
        retf

segment _TEXT ends

; ------------------------------------------------------------------------
; nothing but the resident-size label, so the INIT response can tell DOS how
; much of this image to keep (see drvhdr.asm for the same trick)
segment _TAIL use16 class=ZZZ public align=2
global _resident_end
_resident_end:  db 0
segment _TAIL ends
