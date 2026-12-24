; ------------------------------------------------------------------------
; mouseint.asm - the INT 33h call MOUSTEST.EXE makes.
;
; A C compiler cannot be asked to put four values in AX/BX/CX/DX and issue an
; interrupt, and the mouse API hands its answers back in the same registers,
; so the call lives here:
;
;   unsigned mouse_int33(ax, bx, cx, dx, u16 *out_bx, u16 *out_cx,
;                        u16 *out_dx)
;
; The arguments come in on the stack (__cdecl), the three results the caller
; asked for are written through the pointers (they live in the caller's data
; segment, which is DS when this runs), and AX is the function's return
; value.  DS/ES/SI/DI/BP are preserved the way a caller expects.
; ------------------------------------------------------------------------

bits 16

segment _TEXT use16 class=CODE public align=2

global _mouse_int33
_mouse_int33:
        push    bp
        mov     bp, sp
        push    si
        push    di
        push    es
        push    ds

        mov     ax, [bp+4]              ; the function and its arguments
        mov     bx, [bp+6]
        mov     cx, [bp+8]
        mov     dx, [bp+10]
        int     0x33

        mov     si, [bp+12]             ; out_bx
        mov     [si], bx
        mov     si, [bp+14]             ; out_cx
        mov     [si], cx
        mov     si, [bp+16]             ; out_dx
        mov     [si], dx

        pop     ds
        pop     es
        pop     di
        pop     si
        pop     bp
        ret                             ; AX is already the return value

segment _TEXT ends
