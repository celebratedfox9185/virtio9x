; ------------------------------------------------------------------------
; vgpu_int.asm - the INT 10h (and INT 1Ch) entry points of VGPU.EXE, the
; resident VBE provider in dos/gpu/vgpu_tsr.c.
;
; Two vectors, two very different jobs:
;
;   INT 10h   the caller is *anybody* - the BIOS's own console output, a game,
;             a VBE-aware program - so everything that is not ours has to be
;             handed to the previous handler with the caller's registers
;             intact.  The chain is a far `jmp` (not a call): the IRET frame
;             the INT instruction pushed is still on the stack, so the old
;             handler returns straight to the caller and the register file is
;             exactly what it would have been without us.  Only AH = 4Fh (and
;             our private 4FFxh calls) is entered, and even then the C handler
;             may answer "not mine" (4F04/4F09 belong to the VGA BIOS), which
;             is why the stub keeps a clean copy of the flags and only trusts
;             the register block when the handler says it handled the call.
;
;   INT 08h   the timer tick, and the *only* reason it is here: a program that
;             draws into the framebuffer without telling us (VBE has no
;             "present" call: SET DISPLAY START is the closest thing) still
;             wants its picture to appear.  With SYNC=<ticks> the C handler
;             flushes the dirty rectangle from the tick; without it this stub
;             does nothing but chain.  It is an ISR, so it saves everything it
;             touches.
;
;             It hooks INT 08h (the hardware timer) rather than the usual INT
;             1Ch: a DOS TSR normally hooks 1Ch because the BIOS is supposed to
;             call it from the end of its own 08h handler - and SeaBIOS, which
;             is what QEMU boots, does not.  The first version hooked 1Ch, and
;             the tick never ran: the picture stayed black while the counters
;             said the driver was fine.
;
;             The other half of that lesson: this stub must NOT call the
;             previous 08h handler as a subroutine.  Doing its own work *first*
;             and tail-jumping the untouched interrupt frame to that handler is
;             what works on FreeDOS, whose vector at install time is the
;             kernel's IRQ entry (0070:000F in the rig) rather than a stub that
;             returns to its caller.  Measured: with `pushf`/`call far` the
;             guest ended up taking a #DB it could not dispatch - the frame the
;             handler returned through was not the one it was handed - and
;             reset.  The stub below is the version that works.
;
; The register block and the switch to our own DS/stack follow
; dos/input/vmouse_int.asm, including the three things that file learned the
; hard way:
;
;   * the block lives in DGROUP and the `group DGROUP _DATA` declaration below
;     is not decoration: without it nasm resolves `[_v_r_ax]` inside this
;     file's own segment while the C compiler treats the same symbol as a
;     DGROUP offset, and the two then read and write different memory;
;   * the handler's private stack is in the *data* segment, addressed with
;     SS = DS, because `mov sp, _v_stack_top` is an immediate: with SS = CS
;     the "stack" would be a window in the middle of our own code;
;   * the caller's SS:SP is saved before anything of ours is written, so a
;     nested call cannot destroy the outer one's frame.
;
; One thing the .EXE model forces here: `vbe_put()` writes through the
; *caller's* ES (the VBE controller-info and mode-info blocks are ES:DI), so
; the C handler needs the caller's ES - the stub loads it back before calling
; the handler, and the helper only uses CS/DS/SS for its own bookkeeping.
; ------------------------------------------------------------------------

bits 16

group DGROUP _DATA

; the C side (dos/gpu/vgpu_tsr.c)
extern _vbe_hook
extern _vbe_tick

; ------------------------------------------------------------------------
; code segment: everything that has to be reachable before DS is ours
; ------------------------------------------------------------------------
segment _TEXT use16 class=CODE public align=2

global _v_dseg
global _v_ready
global _v_sync
global _v_depth
global _v_ax_park
global _v_flags_park
global _v_ss
global _v_sp
global _v_program_cs
global _v_old10_off
global _v_old10_seg
global _v_old08_off
global _v_old08_seg

_v_dseg:        dw 0            ; our data segment, filled in at install
_v_ready:       dw 0            ; 1 once the vector is ours
_v_sync:        dw 0            ; ticks between automatic presents (0 = off)
_v_depth:       dw 0            ; 1 while the C handler runs
_v_ax_park:     dw 0
_v_flags_park:  dw 0
_v_ss:          dw 0            ; the caller's SS ...
_v_sp:          dw 0            ; ... and SP
_v_program_cs:  dw 0            ; the .EXE's code segment (for the stack top
                                ; and for working out what to keep resident)
; the two previous handlers, as far pointers: offset first, then the
; segment (which is the layout a `jmp far [cs:...]` reads, so the pairs below
; must stay in this order)
_v_old10_off:   dw 0
_v_old10_seg:   dw 0
_v_old08_off:   dw 0
_v_old08_seg:   dw 0

; void v_set_dseg(void) - remember the segment the C globals live in
global _v_set_dseg
_v_set_dseg:
        mov     [cs:_v_dseg], ds
        ret

; void v_set_flags(unsigned ready, unsigned sync)
;   The two words the stub itself looks at are in this (code) segment, and
;   that is deliberate: the checks happen with DS still being the *caller's*.
;   A C compiler cannot address them, then - its data references are
;   DGROUP-relative, so `v_ready = 1` in C would write two segments away and
;   the stub would keep seeing zero (the first version of this did exactly
;   that, and every call was chained to the BIOS).  So they are set through
;   this function instead of being exported as variables.
global _v_set_flags
_v_set_flags:
        push    bp
        mov     bp, sp
        mov     ax, [bp+4]
        mov     [cs:_v_ready], ax
        mov     ax, [bp+6]
        mov     [cs:_v_sync], ax
        pop     bp
        ret

; void v_set_cs(void) - remember our code segment
global _v_set_cs
_v_set_cs:
        mov     [cs:_v_program_cs], cs
        ret

; void v_set_old(unsigned off10, unsigned seg10, unsigned off08, unsigned seg08)
;   the previous handlers, from dos_getvect at install time
global _v_set_old
_v_set_old:
        push    bp
        mov     bp, sp
        mov     ax, [bp+4]
        mov     [cs:_v_old10_off], ax
        mov     ax, [bp+6]
        mov     [cs:_v_old10_seg], ax
        mov     ax, [bp+8]
        mov     [cs:_v_old08_off], ax
        mov     ax, [bp+10]
        mov     [cs:_v_old08_seg], ax
        pop     bp
        ret

; unsigned long v_ss_sp_lin(void) - the linear address of the stack pointer
; right now, which is where this program's own memory ends (the TSR keeps
; everything below it and hands the rest back to DOS)
global _v_ss_sp_lin
_v_ss_sp_lin:
        xor     eax, eax
        mov     ax, ss
        shl     eax, 4
        mov     bx, sp
        add     eax, ebx
        mov     ebx, eax
        shr     ebx, 16
        mov     dx, bx
        ret

; ------------------------------------------------------------------------
; void vbe_put(unsigned off, unsigned len, const void __near *src)
;   ES:off <- our DS:src.  ES is the *caller's* (the stub loads it back from
;   the block before every call), which is what makes the VBE blocks and the
;   EDID work: the VBE interface hands out buffers as ES:DI.
; ------------------------------------------------------------------------
global _vbe_put
_vbe_put:
        push    bp
        mov     bp, sp
        push    ds
        push    si
        push    di
        push    cx
        push    es
        ; ES is the *caller's*, and it is loaded here rather than trusted to
        ; have survived: the C handler between the stub and this call runs
        ; compiler-generated string operations (zero_bytes/copy_bytes come out
        ; as rep stosb / rep movsb at -os) which use ES:DI and leave ES
        ; pointing at our own data segment.  The caller's ES is the one the
        ; stub saved in the register block, and a VBE block is handed to the
        ; caller through exactly that ES:DI.  (The first version loaded ES
        ; once in the stub and the tool got a buffer full of zeros.)
        mov     es, [_v_r_es]
        mov     di, ss:[bp+4]
        mov     cx, ss:[bp+6]
        mov     si, ss:[bp+8]
        cld
        rep     movsb
        pop     es
        pop     cx
        pop     di
        pop     si
        pop     ds
        pop     bp
        ret

; ------------------------------------------------------------------------
; the INT 10h entry point
; ------------------------------------------------------------------------
global _vbe_stub
_vbe_stub:
        ; the caller's flags first, before any of our instructions can
        ; change them (a chained call has to see what the caller had)
        pushf
        pop     word [cs:_v_flags_park]

        cmp     ah, 4Fh
        jne     .chain
        cmp     word [cs:_v_ready], 0
        je      .chain
        cmp     word [cs:_v_depth], 0
        jne     .chain                  ; re-entered: the BIOS can have it

        inc     word [cs:_v_depth]
        mov     [cs:_v_ss], ss
        mov     [cs:_v_sp], sp

        push    ds                      ; the caller's DS, on the caller's
        mov     ds, [cs:_v_dseg]        ; ... and now ours

        mov     [_v_r_ax], ax
        mov     [_v_r_bx], bx
        mov     [_v_r_cx], cx
        mov     [_v_r_dx], dx
        mov     [_v_r_si], si
        mov     [_v_r_di], di
        mov     [_v_r_bp], bp
        mov     [_v_r_es], es
        pop     ax                      ; the caller's DS
        mov     [_v_r_ds], ax
        mov     ax, [cs:_v_flags_park]
        mov     [_v_r_flags], ax

        ; the handler may need the caller's ES (the VBE blocks) - and BX/BP
        ; are in the block already, so ES can be loaded from it
        mov     es, [_v_r_es]

        ; our own stack, in our own data segment (see the note at the top)
        mov     bx, ds
        mov     ss, bx
        mov     sp, _v_stack_top
        sti                             ; the machine keeps ticking
        call    _vbe_hook               ; int vbe_hook(void)
        cli
        mov     bx, ax
        dec     word [cs:_v_depth]

        ; SS:SP back to the caller's before anything else: both paths below
        ; return through its frame
        mov     ss, [cs:_v_ss]
        mov     sp, [cs:_v_sp]

        test    bx, bx
        jz      .not_ours

        ; ---- handled: the answer is whatever the handler left in the block
        mov     bx, [_v_r_ax]
        mov     [cs:_v_ax_park], bx
        mov     bx, [_v_r_bx]
        mov     cx, [_v_r_cx]
        mov     dx, [_v_r_dx]
        mov     si, [_v_r_si]
        mov     di, [_v_r_di]
        mov     bp, [_v_r_bp]
        mov     es, [_v_r_es]
        mov     ds, [_v_r_ds]
        mov     ax, [cs:_v_ax_park]
        iret

        ; ---- not ours after all: the caller's registers go back and the
        ; previous handler gets the call with its own frame untouched.  The
        ; contract with the C side is that it decides *before* it writes: this
        ; path restores from the same block the handler was given.
.not_ours:
        mov     ax, [_v_r_ax]
        mov     [cs:_v_ax_park], ax
        mov     ax, [_v_r_flags]
        mov     [cs:_v_flags_park], ax
        mov     bx, [_v_r_bx]
        mov     cx, [_v_r_cx]
        mov     dx, [_v_r_dx]
        mov     si, [_v_r_si]
        mov     di, [_v_r_di]
        mov     bp, [_v_r_bp]
        mov     es, [_v_r_es]
        mov     bx, [_v_r_ds]           ; the caller's DS, loaded last
        mov     ds, bx
        mov     ax, [cs:_v_ax_park]
        push    word [cs:_v_flags_park]
        popf
        jmp     far [cs:_v_old10_off]

.chain:
        jmp     far [cs:_v_old10_off]

; ------------------------------------------------------------------------
; the INT 08h entry point (the automatic present)
;
; Called by the hardware every 18.2 times a second.  The previous 08h handler
; runs *first* - it is the one that advances the BIOS clock in the data area
; and sends the EOI to the PIC - and its IRET comes back here.  Then, if SYNC
; asked for it, the C half checks whether anything is dirty and presents it.
; ------------------------------------------------------------------------
global _vtick_stub
_vtick_stub:
        cmp     word [cs:_v_ready], 0
        je      .chain
        cmp     word [cs:_v_sync], 0
        je      .chain
        cmp     word [cs:_v_depth], 0
        jne     .chain                  ; our own work is in progress

        ; Our work runs *first*, and the previous handler runs *after* it, on
        ; the frame the CPU pushed.  That order is the whole point, and it was
        ; measured rather than chosen: a handler that calls the previous timer
        ; handler as a subroutine (`pushf` + `call far`, the usual DOS TSR
        ; idiom) does not work here.  On FreeDOS the vector at install time is
        ; the kernel's own IRQ entry (0070:000F on this rig), which is written
        ; to be *entered by the hardware* - it switches to a stack of its own
        ; and returns to the interrupted code itself, so a call into it never
        ; comes back: the machine ended up with a corrupted interrupt frame, a
        ; debug exception (#DB) it could not dispatch, and a reset.  A `jmp`
        ; instead of a `call` needs nothing of the previous handler: it sees
        ; IP, CS and the interrupted flags exactly as the CPU left them, and
        ; sends its EOI and IRETs whoever it likes.
        ;
        ; The cost of working first is that the EOI is sent after our copy -
        ; which is why the work is bounded (one window, one rectangle) and why
        ; SYNC= is a divider rather than "every tick".
        inc     word [cs:_v_depth]

        ; Everything our C half may touch goes onto the *interrupted* stack:
        ; the handler we tail-jump to below runs after our work, and the code
        ; we interrupted has to find its registers where it left them.
        push    ax
        push    bx
        push    cx
        push    dx
        push    si
        push    di
        push    bp
        push    es
        push    ds

        ; the frame pointer, taken after those pushes, so the pops below
        ; describe the same stack
        mov     [cs:_vt_ss], ss
        mov     [cs:_vt_sp], sp

        ; our own DS and stack; interrupts stay off (the CPU cleared IF on
        ; entry and nothing below sets it), so nothing can re-enter us and the
        ; C half runs in exactly the state the INT 10h path runs it in
        mov     ds, [cs:_v_dseg]
        mov     bx, ds
        mov     ss, bx
        mov     sp, _v_stack_top
        call    _vbe_tick               ; void vbe_tick(void)
        mov     ss, [cs:_vt_ss]
        mov     sp, [cs:_vt_sp]

        pop     ds
        pop     es
        pop     bp
        pop     di
        pop     si
        pop     dx
        pop     cx
        pop     bx
        pop     ax
        dec     word [cs:_v_depth]

        ; and now hand the untouched interrupt frame to the previous handler
        ; (the kernel's, whose own chain reaches the BIOS): it does the clock,
        ; the EOI and the return to whatever we interrupted
        jmp     far [cs:_v_old08_off]

.chain:
        jmp     far [cs:_v_old08_off]

global _vt_ss
global _vt_sp
_vt_ss:         dw 0
_vt_sp:         dw 0

segment _TEXT ends

; ------------------------------------------------------------------------
; data segment: the register block the C handler works on, and the stack it
; runs on (both in DGROUP, which is what the C code addresses everything
; through)
; ------------------------------------------------------------------------
segment _DATA use16 class=DATA public align=2

global _v_r_ax
global _v_r_bx
global _v_r_cx
global _v_r_dx
global _v_r_si
global _v_r_di
global _v_r_bp
global _v_r_ds
global _v_r_es
global _v_r_flags

_v_r_ax:        dw 0
_v_r_bx:        dw 0
_v_r_cx:        dw 0
_v_r_dx:        dw 0
_v_r_si:        dw 0
_v_r_di:        dw 0
_v_r_bp:        dw 0
_v_r_ds:        dw 0
_v_r_es:        dw 0
_v_r_flags:     dw 0

global _v_stack
global _v_stack_top
_v_stack:       times 512 db 0
_v_stack_top:

segment _DATA ends
