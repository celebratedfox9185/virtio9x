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
global _t_i13_depth
global _t_i13_stack
global _t_i13_stack_top
global _t_i13_result
global _t_i13_r_ax
global _t_i13_r_bx
global _t_i13_r_cx
global _t_i13_r_dx
global _t_i13_r_si
global _t_i13_r_di
global _t_i13_r_bp
global _t_i13_r_es
global _t_i13_r_ds
_t_req_off:     dw 0
_t_req_seg:     dw 0
_t_old_ss:      dw 0
_t_old_sp:      dw 0
_t_i13_old:     dd 0
_t_i13_count:   dw 0
_t_i13_depth:   dw 0
_t_stack:       times 1024 db 0
global _t_stack_top
_t_stack_top:

; the hook's own stack - deliberately *not* _t_stack: the hook is also entered
; from this driver's own code (which runs on _t_stack), and reusing that stack
; is what used to make the machine jump into the weeds
_t_i13_stack:   times 512 db 0
_t_i13_stack_top:

; the caller's registers, and where the hook leaves its verdict
_t_i13_result:  db 0
_t_i13_r_ax:    dw 0
_t_i13_r_bx:    dw 0
_t_i13_r_cx:    dw 0
_t_i13_r_dx:    dw 0
_t_i13_r_si:    dw 0
_t_i13_r_di:    dw 0
_t_i13_r_bp:    dw 0
_t_i13_r_es:    dw 0
_t_i13_r_ds:    dw 0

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
global _t_i13_ss
global _t_i13_sp
_t_i13_ss:      dw 0
_t_i13_sp:      dw 0

global _t_entry_ss
global _t_entry_sp
_t_entry_ss:    dw 0
_t_entry_sp:    dw 0

; The stub, deliberately the same structure as the one in drvhdr.asm (that
; is what a test driver is for): the caller's registers are copied into a
; block, the hook runs on a stack of its own, and the call is either answered
; here or handed to the previous handler with the caller's frame untouched.
global _t_int13_stub
_t_int13_stub:
        mov     [cs:_t_entry_ss], ss
        mov     [cs:_t_entry_sp], sp
        cmp     word [cs:_t_i13_depth], 0
        jne     .t_chain_raw
        inc     word [cs:_t_i13_depth]
        mov     [cs:_t_i13_ss], ss
        mov     [cs:_t_i13_sp], sp
        mov     [cs:_t_i13_r_ax], ax
        mov     [cs:_t_i13_r_bx], bx
        mov     [cs:_t_i13_r_cx], cx
        mov     [cs:_t_i13_r_dx], dx
        mov     [cs:_t_i13_r_si], si
        mov     [cs:_t_i13_r_di], di
        mov     [cs:_t_i13_r_bp], bp
        mov     [cs:_t_i13_r_es], es
        mov     [cs:_t_i13_r_ds], ds
        mov     byte [cs:_t_i13_result], 0
        push    cs
        pop     ss
        mov     sp, _t_i13_stack_top
        push    cs
        pop     ds
        push    word [_t_i13_sp]
        push    word [_t_i13_ss]
        call    _tst_i13                ; int tst_i13(unsigned sseg, unsigned soff)
        add     sp, 4
        dec     word [_t_i13_depth]
        test    ax, ax
        jz      .t_chain
        ; ---- handled by the hook: return to the caller -------------------
        mov     ss, [_t_i13_ss]
        mov     sp, [_t_i13_sp]
        mov     bx, [_t_i13_r_bx]
        mov     cx, [_t_i13_r_cx]
        mov     dx, [_t_i13_r_dx]
        mov     si, [_t_i13_r_si]
        mov     di, [_t_i13_r_di]
        mov     bp, [_t_i13_r_bp]
        mov     es, [_t_i13_r_es]
        mov     ds, [_t_i13_r_ds]
        iret
.t_chain:
        ; ---- not ours: jump to the previous handler ---------------------
        mov     ax, [_t_i13_r_ax]
        mov     bx, [_t_i13_r_bx]
        mov     cx, [_t_i13_r_cx]
        mov     dx, [_t_i13_r_dx]
        mov     si, [_t_i13_r_si]
        mov     di, [_t_i13_r_di]
        mov     bp, [_t_i13_r_bp]
        mov     es, [_t_i13_r_es]
        mov     ss, [_t_i13_ss]
        mov     sp, [_t_i13_sp]
        push    word [cs:_t_i13_old+2]
        push    word [cs:_t_i13_old]
        mov     ds, [_t_i13_r_ds]
        retf
.t_chain_raw:
        push    word [cs:_t_i13_old+2]
        push    word [cs:_t_i13_old]
        retf

segment _TEXT ends

segment _TAIL use16 class=ZZZ public align=2
global _t_resident_end
_t_resident_end: db 0
