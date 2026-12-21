; ------------------------------------------------------------------------
; i13tst.asm - a minimal device driver that only hooks INT 13h.
;
; Used to test the chaining mechanism on its own, with no virtio, no disk
; and no driver state involved: every INT 13h call is counted, reported on
; COM1 and passed on to the handler that was installed before us.
; ------------------------------------------------------------------------
bits 16

group DGROUP _HEADER

extern _tst_request
extern _tst_i13

segment _HEADER use16 class=HEADER public align=2

global _tst_header
_tst_header:
        dd      0xFFFFFFFF
        dw      0xC000                  ; character device, IOCTL
        dw      _tst_strategy
        dw      _tst_interrupt
        db      'I13TEST$'

global _t_req_off
global _t_req_seg
global _t_old_ss
global _t_old_sp
global _t_i13_old
global _t_i13_count
_t_req_off:     dw 0
_t_req_seg:     dw 0
_t_old_ss:      dw 0
_t_old_sp:      dw 0
_t_i13_old:     dd 0
_t_i13_count:   dw 0
_t_stack:       times 1024 db 0
global _t_stack_top
_t_stack_top:

segment _TEXT use16 class=CODE public align=2

global _tst_strategy
_tst_strategy:
        pushf
        push    ax
        push    ds
        push    cs
        pop     ds
        mov     [_t_req_off], bx
        mov     [_t_req_seg], es
        pop     ds
        pop     ax
        popf
        retf

global _tst_interrupt
_tst_interrupt:
        pushf
        pusha
        push    ds
        push    es
        push    cs
        pop     ds
        mov     [_t_old_ss], ss
        mov     [_t_old_sp], sp
        push    cs
        pop     ss
        mov     sp, _t_stack_top
        call    _tst_request
        mov     ss, [_t_old_ss]
        mov     sp, [_t_old_sp]
        pop     es
        pop     ds
        popa
        popf
        retf

; ------------------------------------------------------------------------
global _t_last_ax
global _t_last_flags
_t_last_ax:     dw 0
_t_last_flags:  dw 0

global _t_i13_ss
global _t_i13_sp
_t_i13_ss:      dw 0
_t_i13_sp:      dw 0

global _t_entry_ss
global _t_entry_sp
_t_entry_ss:    dw 0
_t_entry_sp:    dw 0

global _t_int13_stub
_t_int13_stub:
        mov     [cs:_t_entry_ss], ss
        mov     [cs:_t_entry_sp], sp
        pushf
        pusha
        push    ds
        push    es
        push    cs
        pop     ds                      ; the caller's DS can be anything
        mov     [_t_i13_ss], ss
        mov     [_t_i13_sp], sp
        push    cs
        pop     ss
        mov     sp, _t_stack_top
        push    word [_t_i13_sp]
        push    word [_t_i13_ss]
        call    _tst_i13                ; int tst_i13(unsigned sseg, unsigned soff)
        add     sp, 4
        test    ax, ax
        jz      .t_chain
        mov     ss, [_t_i13_ss]
        mov     sp, [_t_i13_sp]
        pop     es
        pop     ds
        popa
        popf
        iret
.t_chain:
        ; point the vector at the previous handler for one real int 13h,
        ; and record what it returns before putting ourselves back
        push    es
        xor     ax, ax
        mov     es, ax
        mov     ax, word [cs:_t_i13_old]
        mov     es:[0x4c], ax
        mov     ax, word [cs:_t_i13_old+2]
        mov     es:[0x4e], ax
        pop     es
        mov     ss, [_t_i13_ss]
        mov     sp, [_t_i13_sp]
        pop     es
        pop     ds
        popa
        popf
        int     0x13
        push    cs
        pop     ds
        mov     [_t_last_ax], ax
        pushf
        pop     ax
        mov     [_t_last_flags], ax
        push    es
        xor     ax, ax
        mov     es, ax
        mov     ax, cs:_t_int13_stub
        mov     es:[0x4c], ax
        mov     ax, cs
        mov     es:[0x4e], ax
        pop     es
        iret

segment _TEXT ends

segment _TAIL use16 class=ZZZ public align=2
global _t_resident_end
_t_resident_end: db 0
