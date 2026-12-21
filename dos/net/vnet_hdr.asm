; ------------------------------------------------------------------------
; vnet_hdr.asm - the machine level half of VNET.SYS (virtio-net packet driver)
;
; This is the counterpart of dos/common/drvhdr.asm for the network driver:
; the device header at offset 0 (a character device, "VNET$", so DOS keeps
; the driver resident), the strategy/interrupt pair, the INT 0x60 packet
; driver entry point and the INT 0x1C timer hook that polls the card.
;
; The packet driver entry point has to start with three bytes of code
; followed by the ASCII signature "PKT DRVR" (NUL terminated) - that is how
; clients find the driver: they scan the vectors 0x60..0x80 for a handler
; whose first bytes look like "jmp short; nop; PKT DRVR".  `jmp short .code`
; assembles to EB 0A at offset 0 (2 byte instruction, displacement counted
; from offset 2), the NOP at 2 makes it three bytes, and the signature fills
; 3..11, so the code starts at 12.
;
; All three entry points save the caller's registers into frames that the C
; side reads and writes, switch to a stack of our own (DOS hands drivers a
; tiny one, and an INT 1Ch handler cannot assume anything about the caller's
; stack either) and put the results back before returning.
; ------------------------------------------------------------------------

bits 16

group DGROUP _HEADER

extern _net_dos_request          ; void net_dos_request(void)
extern _pkt_dispatch            ; void pkt_dispatch(void)
extern _pkt_tick                ; void pkt_tick(void)

; ------------------------------------------------------------------------
; data: register frames, stacks, saved vectors
; ------------------------------------------------------------------------
segment _DATA use16 class=DATA public 'DATA'

global _pkt_regs
global _pkt_caller_ds
global _i1c_old_off
global _i1c_old_seg
global _net_req_off
global _net_req_seg

; caller's register set for the packet driver calls: ax,bx,cx,dx,si,di,es,flags
_pkt_regs:
_pkt_ax:        dw 0
_pkt_bx:        dw 0
_pkt_cx:        dw 0
_pkt_dx:        dw 0
_pkt_si:        dw 0
_pkt_di:        dw 0
_pkt_es:        dw 0
_pkt_flags:     dw 0

_pkt_caller_ds: dw 0
_pkt_ss:        dw 0
_pkt_sp:        dw 0

_tick_ss:       dw 0
_tick_sp:       dw 0
_tick_busy:     db 0

_i1c_old_off:   dw 0
_i1c_old_seg:   dw 0

_net_req_off:   dw 0
_net_req_seg:   dw 0
_net_old_ss:    dw 0
_net_old_sp:    dw 0

; scratch for the far call into a client's receiver
_up_target:     dw 0
_up_target_seg: dw 0
_up_res_es:     dw 0
_up_res_di:     dw 0

_drv_stack:     times 4096 db 0
_drv_stack_top:

_tick_stack:    times 4096 db 0
_tick_stack_top:

segment _DATA ends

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
        db      'VNET$   '

segment _HEADER ends

; ------------------------------------------------------------------------
segment _TEXT use16 class=CODE public align=2

; ---- the DOS device driver entry points ---------------------------------
global _dev_strategy
_dev_strategy:
        push    ax
        push    ds
        push    cs
        pop     ds
        mov     [_net_req_off], bx
        mov     [_net_req_seg], es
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
        mov     [_net_old_ss], ss
        mov     [_net_old_sp], sp
        push    cs
        pop     ss
        mov     sp, _drv_stack_top
        call    _net_dos_request
        mov     ss, [_net_old_ss]
        mov     sp, [_net_old_sp]
        pop     es
        pop     ds
        popa
        popf
        retf

; ---- INT 0x60: the packet driver API ------------------------------------
; The three bytes of code + "PKT DRVR" signature have to stay at the very
; start of this routine; clients key off them.
global _pkt_int60_entry
_pkt_int60_entry:
        jmp     short .code
        db      0x90                    ; the spec wants three bytes of code
        db      'PKT DRVR',0
.code:
        ; the caller's DS has to come back untouched: everything below runs
        ; with DS = our segment, and an interrupt handler that returns with a
        ; different DS silently breaks its caller (the client's own stores
        ; then land in *our* segment).
        push    ds
        ; remember everything the caller had
        mov     [cs:_pkt_ax], ax
        mov     [cs:_pkt_bx], bx
        mov     [cs:_pkt_cx], cx
        mov     [cs:_pkt_dx], dx
        mov     [cs:_pkt_si], si
        mov     [cs:_pkt_di], di
        mov     [cs:_pkt_es], es
        mov     [cs:_pkt_caller_ds], ds
        pushf
        pop     word [cs:_pkt_flags]
        mov     [cs:_pkt_ss], ss
        mov     [cs:_pkt_sp], sp

        push    cs
        pop     ss
        push    cs
        pop     ds
        mov     sp, _drv_stack_top
        call    _pkt_dispatch

        ; hand the results back: ax,bx,cx,dx,si,di,es and the carry
        mov     ax, [_pkt_ax]
        mov     bx, [_pkt_bx]
        mov     cx, [_pkt_cx]
        mov     dx, [_pkt_dx]
        mov     si, [_pkt_si]
        mov     di, [_pkt_di]
        mov     es, [_pkt_es]
        push    word [_pkt_flags]
        popf
        mov     ss, [_pkt_ss]
        mov     sp, [_pkt_sp]
        pop     ds
        iret

; ---- INT 0x1C: poll for received frames once per timer tick -------------
global _tick_int1c_entry
_tick_int1c_entry:
        pushf
        pusha
        push    ds
        push    es
        push    cs
        pop     ds
        cmp     byte [_tick_busy], 0
        jne     .chain
        mov     byte [_tick_busy], 1
        mov     [_tick_ss], ss
        mov     [_tick_sp], sp
        push    cs
        pop     ss
        mov     sp, _tick_stack_top
        call    _pkt_tick
        mov     ss, [_tick_ss]
        mov     sp, [_tick_sp]
        mov     byte [_tick_busy], 0
.chain:
        pop     es
        pop     ds
        popa
        popf
        jmp     far [cs:_i1c_old_off]

; ---- void pkt_upcall(rseg, roff, handle, flag, len, bseg, boff,
;                     u16 *out_es, u16 *out_di)
; A far call into a client's receiver(): BX = handle, AX = flag, CX = len,
; DS:SI = buffer (for flag == 1).  The receiver answers in ES:DI.
; ------------------------------------------------------------------------
global _pkt_upcall
_pkt_upcall:
        push    bp
        mov     bp,sp
        push    ds
        push    es
        push    si
        push    di
        push    bx

        mov     bx,[bp+8]               ; handle
        mov     ax,[bp+10]              ; flag
        mov     cx,[bp+12]              ; length
        mov     dx,[bp+16]              ; buffer offset
        mov     si,dx
        mov     dx,[bp+14]              ; buffer segment
        mov     ds,dx
        mov     es,dx

        mov     dx,[bp+6]               ; receiver offset (2nd arg)
        mov     [cs:_up_target], dx
        mov     dx,[bp+4]               ; receiver segment (1st arg)
        mov     [cs:_up_target_seg], dx
        call    far [cs:_up_target]

        mov     [cs:_up_res_es], es
        mov     [cs:_up_res_di], di

        pop     bx
        pop     di
        pop     si
        pop     es
        pop     ds
        mov     bx,[bp+18]
        mov     ax,[cs:_up_res_es]
        mov     [bx],ax
        mov     bx,[bp+20]
        mov     ax,[cs:_up_res_di]
        mov     [bx],ax
        pop     bp
        ret

segment _TEXT ends

; ---- the resident end marker (see drvhdr.asm for the ordering note) -----
segment _TAIL use16 class=ZZZ public align=2
global _resident_end
_resident_end:  db 0
segment _TAIL ends
