; ------------------------------------------------------------------------
; pkttest.asm - the client side of the packet driver test.
;
; A packet driver calls its client's receiver() with a register convention,
; not a C one:
;
;       AX = 0 : "where shall I put this frame?"  -> answer in ES:DI
;       AX = 1 : "the copy is done, buffer is DS:SI" (CX = length)
;       BX = handle, CX = length
;
; Nothing is promised about DS, so everything this file owns lives in the
; code segment and is addressed through CS (or through immediates, which do
; not involve a segment register at all).  The C side reads the results
; through the small accessor functions at the bottom instead of touching the
; data directly - in a .EXE its DS is DGROUP, which is a different segment
; from the code.
; ------------------------------------------------------------------------

bits 16

segment _TEXT use16 class=CODE public align=2

global _pkt_receiver
_pkt_receiver:
        inc     word [cs:_rx_calls]
        cmp     ax, 0
        jne     .have_frame

        ; flag 0: name the buffer the driver should copy the frame into
        push    cs
        pop     es
        mov     di, _rxbuf              ; immediate offset, CS relative
        retf

.have_frame:
        push    ds
        push    es
        push    si
        push    di
        push    cx
        push    cs
        pop     es
        mov     di, _rxbuf
        rep     movsb                   ; DS:SI (driver's frame) -> ES:DI
        pop     cx
        pop     di
        pop     si
        pop     es
        pop     ds
        mov     word [cs:_rx_len], cx
        mov     byte [cs:_rx_got], 1
        retf

; ---- accessors for the C side ------------------------------------------
global _rxbuf_got
_rxbuf_got:
        push    bp
        mov     bp,sp
        mov     al,[cs:_rx_got]
        mov     ah,0
        pop     bp
        ret

global _rxbuf_len
_rxbuf_len:
        push    bp
        mov     bp,sp
        mov     ax,[cs:_rx_len]
        pop     bp
        ret

global _rxbuf_calls
_rxbuf_calls:
        push    bp
        mov     bp,sp
        mov     ax,[cs:_rx_calls]
        pop     bp
        ret

; unsigned char rxbuf_byte(unsigned i)
global _rxbuf_byte
_rxbuf_byte:
        push    bp
        mov     bp,sp
        mov     bx,[bp+4]
        mov     al,[cs:_rxbuf + bx]
        mov     ah,0
        pop     bp
        ret

global _rxbuf_clear
_rxbuf_clear:
        mov     byte [cs:_rx_got], 0
        ret

_rxbuf:         times 1600 db 0
_rx_got:        db 0
_rx_len:        dw 0
_rx_calls:      dw 0

segment _TEXT ends
