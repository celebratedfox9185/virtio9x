; ------------------------------------------------------------------------
; drvcall.asm - the two call helpers the SCSI test tools need and a C program
; cannot express.
;
; A DOS device driver is entered with ES:BX pointing at a request header
; (the strategy routine first, the interrupt routine second), which is how
; CDTEST.EXE drives VCDROM.SYS exactly the way MSCDEX.EXE does.  No C
; compiler will set ES and BX for an arbitrary address, so the call lives
; here.
;
; The second helper is for ASPI.  A client calls the manager's entry point
; with the SRB address placed the way its own compiler does it, and the two
; word orders of a C far call's argument both occur in the wild.  VASPI.SYS's
; entry point accepts either one (it checks each candidate against what an SRB
; has to look like); this helper lets the test *drive* both, so that
; tolerance is tested instead of asserted.
;
; The segment directive is not decoration: an assembly file without one lands
; in a segment of its own that the linker places *somewhere else* in the image
; - and then `push cs; push .ret` (the far-call return frame below) pushes the
; code segment of the caller with an offset that belongs to the helper's
; segment, so the callee's `retf` returns into nothing.  That is what happened
; to the first version of this file: the tools printed one line, the driver
; ran the command, and the program died on the way back.  `class=CODE` puts
; this code in the same segment as the C code that calls it, which is the only
; arrangement in which a near call or this return frame means anything.
; ------------------------------------------------------------------------

bits 16

segment _TEXT use16 class=CODE public align=2

; ------------------------------------------------------------------------
; void __cdecl call_far_esbx(u16 off, u16 seg, u16 es, u16 bx)
;
; A DOS driver call: far call the entry point at seg:off with ES:BX set to the
; request header.  The callee returns with a retf, and DS is left as the
; driver found it (every driver in this pack saves and restores it).
; ------------------------------------------------------------------------
global _call_far_esbx
_call_far_esbx:
        push    bp
        mov     bp, sp
        push    ds
        mov     bx, [bp+10]             ; bx
        mov     es, [bp+8]              ; es
        mov     ax, [bp+6]              ; seg
        mov     dx, [bp+4]              ; off
        push    cs
        push    .ret
        push    ax
        push    dx
        retf
.ret:
        pop     ds
        pop     bp
        ret

; ------------------------------------------------------------------------
; u16 __cdecl aspi_send(u16 entry_off, u16 entry_seg,
;                       u16 srb_off, u16 srb_seg, u16 style)
;
; Call the ASPI entry point with the SRB's far pointer as the one argument.
; style 0 pushes the segment first (so the offset is the lower of the two
; words - what a Microsoft C or Watcom far call produces), style 1 the other
; way round.  Returns the entry point's AX.
; ------------------------------------------------------------------------
global _aspi_send
_aspi_send:
        push    bp
        mov     bp, sp
        mov     ax, [bp+12]             ; style
        test    ax, ax
        jnz     .seg_first
        push    word [bp+10]
        push    word [bp+8]
        jmp     .go
.seg_first:
        push    word [bp+8]
        push    word [bp+10]
.go:
        push    cs
        push    .ret
        push    word [bp+6]
        push    word [bp+4]
        retf
.ret:
        mov     sp, bp
        pop     bp
        ret

segment _TEXT ends
