; ------------------------------------------------------------------------
; vbeint.asm - the INT 10h calls VGPUTEST.EXE makes, and the helpers it needs
; to write into somebody else's segment.
;
; Two things a C compiler will not do for us here:
;
;   1. `int 10h` with values in specific registers, one of them ES:DI (the VBE
;      blocks are handed out as ES:DI).  vbe_call() takes every register as an
;      argument, sets ES and DI from the caller's own data segment, issues the
;      interrupt and gives back AX, plus BX/CX/DX and nothing else: the VBE
;      interface is register based, so this is the whole ABI.
;
;   2. write into the *window* the driver allocated, which is a different
;      segment from this program's data.  vpoke32/vfill32/vpeek8 are the three
;      operations the test's pattern needs; a far pointer crafted in C would do
;      the same thing but its layout is compiler trivia, and this file is where
;      the pack keeps that sort of trivia.
;
; All entry points are __cdecl like the rest of the DOS core (AX/BX/CX/DX/ES
; may be clobbered, SI/DI/BP/DS/SS are preserved; a 32-bit argument is four
; bytes on the stack).
; ------------------------------------------------------------------------

bits 16

segment _TEXT use16 class=CODE public align=2

; ------------------------------------------------------------------------
; unsigned vbe_call(unsigned ax, unsigned bx, unsigned cx, unsigned dx,
;                   unsigned si, unsigned di, unsigned es,
;                   unsigned *out_bx, unsigned *out_cx, unsigned *out_dx)
;
;   SI is part of the interface (4FF2 takes a rectangle in CX/DX/SI/DI),
;   and so are the three words that come back in BX/CX/DX: the VBE interface
;   is register based, so this is the whole ABI.
; ------------------------------------------------------------------------
global _vbe_call
_vbe_call:
        push    bp
        mov     bp, sp
        push    si
        push    di
        push    es
        push    ds

        mov     ax, [bp+4]
        mov     bx, [bp+6]
        mov     cx, [bp+8]
        mov     dx, [bp+10]
        mov     si, [bp+12]
        mov     di, [bp+14]
        mov     es, [bp+16]
        int     10h

        mov     si, [bp+18]
        mov     [si], bx
        mov     si, [bp+20]
        mov     [si], cx
        mov     si, [bp+22]
        mov     [si], dx

        pop     ds
        pop     es
        pop     di
        pop     si
        pop     bp
        ret                             ; AX is already the return value

; ------------------------------------------------------------------------
; void vpoke32(unsigned seg, unsigned off, unsigned long val)
; ------------------------------------------------------------------------
global _vpoke32
_vpoke32:
        push    bp
        mov     bp, sp
        push    es
        mov     es, [bp+4]
        mov     bx, [bp+6]
        mov     eax, [bp+8]
        mov     [es:bx], eax
        pop     es
        pop     bp
        ret

; ------------------------------------------------------------------------
; unsigned long vpeek32(unsigned seg, unsigned off)
; ------------------------------------------------------------------------
global _vpeek32
_vpeek32:
        push    bp
        mov     bp, sp
        push    es
        mov     es, [bp+4]
        mov     bx, [bp+6]
        mov     eax, [es:bx]
        mov     ebx, eax
        shr     ebx, 16
        mov     dx, bx
        pop     es
        pop     bp
        ret

; ------------------------------------------------------------------------
; void vfill32(unsigned seg, unsigned off, unsigned long val,
;              unsigned long count)      count = dwords
; ------------------------------------------------------------------------
global _vfill32
_vfill32:
        push    bp
        mov     bp, sp
        push    es
        push    edi
        mov     es, [bp+4]
        mov     di, [bp+6]
        mov     eax, [bp+8]
        mov     ecx, [bp+12]
        cld
        rep     stosd
        pop     edi
        pop     es
        pop     bp
        ret

segment _TEXT ends
