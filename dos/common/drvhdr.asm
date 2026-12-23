; ------------------------------------------------------------------------
; drvhdr.asm - the part of a DOS device driver image that has to be first.
;
; A .SYS file is loaded by DOS as one raw image at one segment, and DOS
; starts by reading a device header from offset 0:
;
;       +0  dword  next device header (DOS fills this in)
;       +4  word   attributes (bit 15 = char device, bit 14 = IOCTL)
;       +6  word   offset of the strategy routine
;       +8  word   offset of the interrupt routine
;       +10 8 bytes device name, or for a block device: the unit count
;
; The whole image is linked into a single flat 64K space (class HEADER at
; offset 0, then CODE, DATA, BSS, and finally the ZZZ class holding nothing
; but the "resident end" label), so every near reference the C compiler
; makes is an offset inside that space - which is exactly what DOS gives
; the driver when it loads it: CS = DS = ES = the load segment.
;
; The header segment is declared to be *part of DGROUP* on purpose.  The C
; compiler addresses its data relative to the group, and DOS hands the
; driver a load segment with CS = DS = ES, so the group has to start exactly
; where the image starts - at the device header.  With the header in DGROUP
; and the class order below (HEADER first), that is what happens: DGROUP's
; base is offset 0, so every group-relative reference the compiler emitted
; is already the right offset inside the loaded image.
;
; The strategy routine only records the request header address.  The
; interrupt routine switches to a stack of our own (DOS hands drivers a
; very small stack) and calls into the C code.
; ------------------------------------------------------------------------

bits 16

group DGROUP _HEADER          ; see the note below

extern _dev_request
extern _i13_hook

; ------------------------------------------------------------------------
; the device header, at offset 0 of the image
; ------------------------------------------------------------------------
segment _HEADER use16 class=HEADER public align=2

global _dev_header
_dev_header:
        dd      0xFFFFFFFF              ; next device: DOS replaces this
        dw      0x4000                  ; block device, supports IOCTL
        dw      _dev_strategy
        dw      _dev_interrupt
        db      0                       ; unit count (DOS fills in at init)
        times 7 db 0

; ---- state shared with the entry stubs (kept right here, in our segment) --
global _req_off
global _req_seg
global _old_ss
global _old_sp
global _i13_old
global _i13_installed
global _i13_saved_ss
global _i13_saved_sp
global _i13_depth
global _i13_regs
global _i13_r_ax
global _i13_r_bx
global _i13_r_cx
global _i13_r_dx
global _i13_r_si
global _i13_r_di
global _i13_r_bp
global _i13_r_es
global _i13_r_ds
global _i13_r_flags
global _i13_result
_req_off:       dw 0
_req_seg:       dw 0
_old_ss:        dw 0
_old_sp:        dw 0
_i13_saved_ss:  dw 0
_i13_saved_sp:  dw 0
; The INT 13h stub never pushes anything onto the caller's stack: the caller
; may be our own code (in which case its stack *is* ours) and its IRET frame
; has to stay exactly where it is for the chained handler's iret.  All of the
; caller's registers are copied into this block instead, and the C hook reads
; and updates them here.
_i13_regs:
_i13_r_ax:      dw 0
_i13_r_bx:      dw 0
_i13_r_cx:      dw 0
_i13_r_dx:      dw 0
_i13_r_si:      dw 0
_i13_r_di:      dw 0
_i13_r_bp:      dw 0
_i13_r_es:      dw 0
_i13_r_ds:      dw 0
_i13_r_flags:   dw 0
_i13_result:    db 0                    ; 0 chain, 1 handled, 2 handled+error
_i13_old:       dd 0                    ; previous INT 13h vector
_i13_installed: dw 0
_i13_depth:     dw 0                    ; 1 while the hook is running

; The hook gets a stack of its own, and it must NOT be _drv_stack: the hook
; is also entered from our own code (the BIOS fingerprinting during init calls
; INT 13h), which runs on _drv_stack - and then "reset SP to the top of the
; stack" would put the hook's frames right on top of the caller's frame and
; locals.  That is exactly the bug this comment is here for: it made the
; machine jump to CS=0x03F8 (the COM1 port) and hang.
global _i13_stack
global _i13_stack_top
_i13_stack:     times 1024 db 0
_i13_stack_top:

; ---- our own stack (the C code can be called from anywhere) --------------
; 4K: the request path is a deep call chain and the C code is allowed to
; keep sector sized locals around, so this must not be tight - DOS hands a
; device driver a stack of only a few dozen bytes.
global _drv_stack
global _drv_stack_top
_drv_stack:     times 4096 db 0
_drv_stack_top:

; ------------------------------------------------------------------------
segment _TEXT use16 class=CODE public align=2

; void dev_strategy(void)  - DOS far-calls this with ES:BX = request header
global _dev_strategy
_dev_strategy:
        pushf
        push    ax
        push    ds
        push    cs
        pop     ds
        mov     [_req_off], bx
        mov     [_req_seg], es
        pop     ds
        pop     ax
        popf
        retf

; void dev_interrupt(void) - the strategy routine has already run
global _dev_interrupt
_dev_interrupt:
        pushf
        pusha
        push    ds
        push    es
        push    cs
        pop     ds                      ; our segment first: everything below
                                        ; addresses our own data, and DOS does
                                        ; not promise anything about DS
        mov     [_old_ss], ss
        mov     [_old_sp], sp
        push    cs
        pop     ss
        mov     sp, _drv_stack_top
        ; poison the part of our stack that is not live, so the C code can
        ; report how deep it actually went
        mov     di, _drv_stack
        mov     cx, sp
        sub     cx, _drv_stack
        sub     cx, 64
        jbe     .no_poison
        push    es
        push    cs
        pop     es
        mov     al, 0AAh
        rep     stosb
        pop     es
.no_poison:
        call    _dev_request            ; void dev_request(void)
        mov     ss, [_old_ss]
        mov     sp, [_old_sp]
        pop     es
        pop     ds
        popa
        popf
        retf

; ------------------------------------------------------------------------
; INT 13h hook (installed by the driver itself once it has volumes).
;
; The frame the handler is entered with (after pushf/pusha/push ds/push es)
; is laid out from the saved SP upwards as:
;       +0 ES  +2 DS  +4 DI  +6 SI  +8 BP  +10 SP0  +12 BX  +14 DX
;       +16 CX +18 AX +20 FLAGS
; i13_hook() may patch AX (status in AH) and FLAGS (the carry) in place and
; returns 1 when it handled the call; on 0 the call goes on to whatever
; handler was installed before us, with the original register state.
; ------------------------------------------------------------------------
global _i13_stub
_i13_stub:
        ; Re-entry (an INT 13h that arrives while the hook is already running,
        ; e.g. from an interrupt handler): hand it straight to the previous
        ; handler with the caller's registers untouched.  Running the C hook
        ; again would need a register block and a stack per depth for no gain.
        cmp     word [cs:_i13_depth], 0
        jne     .chain_raw
        inc     word [cs:_i13_depth]

        ; Copy the caller's registers into our own block.  Nothing is pushed
        ; on the caller's stack, so its IRET frame - which the chained
        ; handler's iret has to pop - is never disturbed.
        mov     [cs:_i13_saved_ss], ss
        mov     [cs:_i13_saved_sp], sp
        mov     [cs:_i13_r_ax], ax
        mov     [cs:_i13_r_bx], bx
        mov     [cs:_i13_r_cx], cx
        mov     [cs:_i13_r_dx], dx
        mov     [cs:_i13_r_si], si
        mov     [cs:_i13_r_di], di
        mov     [cs:_i13_r_bp], bp
        mov     [cs:_i13_r_es], es
        mov     [cs:_i13_r_ds], ds
        pushf
        pop     word [cs:_i13_r_flags]
        mov     byte [cs:_i13_result], 0

        push    cs
        pop     ss                      ; run the hook on its own stack (not
        mov     sp, _i13_stack_top      ; _drv_stack: see the note up there)
        push    cs
        pop     ds
        call    _i13_hook               ; fills in the block, sets i13_result
        dec     word [_i13_depth]
        mov     al, [_i13_result]
        test    al, al
        jz      .chain

        ; ---- handled: return to the caller ourselves -------------------
        mov     ax, [_i13_r_ax]         ; the hook put the status there
        mov     ss, [_i13_saved_ss]
        mov     sp, [_i13_saved_sp]
        mov     bp, sp                  ; the caller's IRET frame is at bp
        and     word [bp+4], 0xFFFE     ; CF according to our status
        cmp     byte [cs:_i13_result], 2
        jne     .no_cf
        or      word [bp+4], 1
.no_cf:
        mov     bx, [cs:_i13_r_bx]
        mov     cx, [cs:_i13_r_cx]
        mov     dx, [cs:_i13_r_dx]
        mov     si, [cs:_i13_r_si]
        mov     di, [cs:_i13_r_di]
        mov     bp, [cs:_i13_r_bp]
        mov     es, [cs:_i13_r_es]
        mov     ds, [cs:_i13_r_ds]
        iret

.chain:
        ; ---- not ours: hand the call on -------------------------------
        ; restore the caller's registers and jump to the previous handler.
        ; Its iret pops the caller's own IRET frame, so the caller sees the
        ; register and flag state the BIOS returned, exactly as if the BIOS
        ; had been called directly.  The vector itself is left alone: the
        ; BIOS handler uses it internally.
        mov     ax, [cs:_i13_r_ax]
        mov     bx, [cs:_i13_r_bx]
        mov     cx, [cs:_i13_r_cx]
        mov     dx, [cs:_i13_r_dx]
        mov     si, [cs:_i13_r_si]
        mov     di, [cs:_i13_r_di]
        mov     bp, [cs:_i13_r_bp]
        mov     es, [cs:_i13_r_es]
        mov     ss, [cs:_i13_saved_ss]
        mov     sp, [cs:_i13_saved_sp]
        push    word [cs:_i13_old+2]
        push    word [cs:_i13_old]
        mov     ds, [cs:_i13_r_ds]
        retf

.chain_raw:
        ; the re-entry path: nothing of ours is live, so the caller's registers
        ; are simply passed through to the previous handler; its iret returns
        ; to the caller as usual
        push    word [cs:_i13_old+2]
        push    word [cs:_i13_old]
        retf

segment _TEXT ends

; ------------------------------------------------------------------------
; The end of the driver.  DOS is told to keep memory up to this offset and
; no further, so everything the driver needs resident has to live in a
; class that is ordered before ZZZ.
; ------------------------------------------------------------------------
segment _TAIL use16 class=ZZZ public align=2
global _resident_end
_resident_end:  db 0
