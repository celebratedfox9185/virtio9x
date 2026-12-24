; ------------------------------------------------------------------------
; vmouse_int.asm - the INT 33h entry point of VMOUSE.EXE, the resident mouse
; driver in dos/input/vmouse_tsr.c, plus the couple of helpers that have to be
; assembly.
;
; The driver *is* the INT 33h handler, so unlike the INT 13h hook in
; drvhdr.asm there is nothing to chain to: this stub has to return to the
; caller itself.  What it does:
;
;   1. remembers the caller's SS:SP (its IRET frame lives there and must not
;      be disturbed) and saves the caller's DS on that stack.
;   2. switches DS to *our* data segment.  This is the one thing that is easy
;      to get wrong in a .EXE: the code and the C code's globals are two
;      different segments, the C handler addresses everything through DS, and
;      whoever calls INT 33h has an arbitrary DS of their own.  With DS = CS
;      instead, the C handler reads and writes the mouse state at the wrong
;      offsets and the machine goes down - the first version of this driver
;      hung right after "installed" for exactly that reason.  The words that
;      have to be read *before* DS is ours (our data segment, and the
;      re-entry guard) therefore live in the code segment, addressed with cs:.
;   3. copies the caller's registers into the block in our data segment,
;      switches to a stack of our own, and calls the C handler, which patches
;      the block.
;   4. switches back to the caller's stack, loads the (possibly patched)
;      registers, and iret's through the frame that was never touched.  DS is
;      restored last, which is why the answer is parked in the code segment
;      on the way out.
;
; Interrupts are left enabled while the C handler runs (a mouse driver that
; blocks the timer for the length of a virtio round trip would wreck timing on
; the machine): the re-entry guard above protects the state, and the accessors
; in flat16.asm turn interrupts off only for the protected-mode window itself.
; ------------------------------------------------------------------------

bits 16

; The data segment below belongs to DGROUP, and saying so here is not
; decoration: without the group declaration nasm resolves `[_m_r_ax]` to the
; offset inside *this* file's segment (0x0016) and emits no fixup, while the C
; compiler addresses the same symbol as a DGROUP offset (0x0726).  The two
; then read and write different memory and nothing in the link complains - the
; symptom is a driver that answers every INT 33h call with 0 while its own log
; says it just stored 0xFFFF.  drvhdr.asm uses the same
; `group DGROUP _HEADER` idiom for the same reason.
group DGROUP _DATA

; the C side (dos/input/vmouse_tsr.c): it reads and patches the register block
; in the data segment and does the polling
extern _mouse_hook

; ------------------------------------------------------------------------
; the code segment: the stub, the helpers, and the words that have to be
; reachable before DS belongs to us
; ------------------------------------------------------------------------
segment _TEXT use16 class=CODE public align=2

global _m_dseg
global _m_ax_park
global _m_ss
global _m_sp
global _m_depth

_m_dseg:        dw 0            ; our data segment, filled in at install
_m_ax_park:     dw 0            ; the answer, parked while DS is restored
_m_ss:          dw 0            ; the caller's SS ...
_m_sp:          dw 0            ; ... and SP (its IRET frame is there)
_m_depth:       dw 0            ; 1 while the C hook is running

; void m_set_dseg(void) - remember the segment the C globals live in, so the
; entry stub can switch DS to it
global _m_set_dseg
_m_set_dseg:
        mov     [cs:_m_dseg], ds
        ret

; unsigned long ss_sp_lin(void) - the linear address of the stack pointer
; right now, which is where this program's own memory ends.  A DOS .EXE gets
; the whole free block and puts its stack at the top of it; a TSR has to give
; the rest back, and this is how it works out how much it is using
; (vmouse_tsr.c's resident_paras()).
global _ss_sp_lin
_ss_sp_lin:
        xor     eax, eax
        mov     ax, ss
        shl     eax, 4
        mov     bx, sp
        add     eax, ebx
        mov     ebx, eax
        shr     ebx, 16
        mov     dx, bx                  ; DX:AX = the linear address
        ret

global _mouse_stub
_mouse_stub:
        ; The two ways of not being able to run are checked *before* anything of
        ; ours is written, because a re-entrant call must leave the outer one's
        ; saved state alone: the first version saved SS:SP first and only then
        ; noticed the depth, so a nested call overwrote the outer call's saved
        ; stack pointer - the outer one then returned through *our* stack, and
        ; the machine died with an "Invalid Opcode" somewhere in the middle of
        ; nowhere (which is what that looked like on screen).

        ; not fully installed yet (no data segment recorded): say "no mouse"
        ; rather than switching DS to 0
        cmp     word [cs:_m_dseg], 0
        je      .not_ours

        ; a re-entry (somebody else's handler calling INT 33h while we are
        ; running) is answered without touching the block: there is one block,
        ; one stack and one poll in flight
        cmp     word [cs:_m_depth], 0
        jne     .busy
        inc     word [cs:_m_depth]

        mov     [cs:_m_ss], ss
        mov     [cs:_m_sp], sp

        push    ds                      ; the caller's DS, on the caller's stack
        mov     ds, [cs:_m_dseg]        ; ... and now ours

        mov     [_m_r_ax], ax
        mov     [_m_r_bx], bx
        mov     [_m_r_cx], cx
        mov     [_m_r_dx], dx
        mov     [_m_r_si], si
        mov     [_m_r_di], di
        mov     [_m_r_bp], bp
        mov     [_m_r_es], es
        pop     ax                      ; the caller's DS (SS:SP is still its
        mov     [_m_r_ds], ax           ; own stack at this point)
        pushf
        pop     ax
        mov     [_m_r_flags], ax

        ; ---- run the C handler on a stack of our own, *inside our data
        ; segment*.  `mov sp, _m_stack_top` is an immediate (the label's
        ; offset), so what SS is set to decides which segment that offset means:
        ; with SS = CS the "stack" would be a window in the middle of our own
        ; code, and the deeper calls of the poll path (the MMIO accessors go
        ; through a protected-mode window built out of a GDT that lives in this
        ; segment) would quietly overwrite the code they are running - the
        ; machine then dies with an "Invalid Opcode" a second after the first
        ; mouse event arrives, which is exactly what happened here.
        mov     bx, ds                  ; (BX is already saved, so it can carry
        mov     ss, bx                  ;  the segment for a moment)
        mov     sp, _m_stack_top
        sti                             ; let the machine keep ticking
        call    _mouse_hook             ; the C handler: void mouse_hook(void)
        cli
        dec     word [cs:_m_depth]

        ; ---- back to the caller.  Its IRET frame was never touched, so the
        ; return address and the flags (IF included) come back as they were.
        ; AX has to be loaded last, after DS is the caller's again, so it is
        ; parked in the code segment (cs:) on the way.
        mov     bx, [_m_r_ax]
        mov     [cs:_m_ax_park], bx
        mov     ss, [cs:_m_ss]
        mov     sp, [cs:_m_sp]
        mov     bx, [_m_r_bx]
        mov     cx, [_m_r_cx]
        mov     dx, [_m_r_dx]
        mov     si, [_m_r_si]
        mov     di, [_m_r_di]
        mov     bp, [_m_r_bp]
        mov     es, [_m_r_es]
        mov     ds, [_m_r_ds]
        mov     ax, [cs:_m_ax_park]
        iret


.busy:
        ; already inside: answer "no mouse" touch nothing
        xor     ax, ax
        iret

.not_ours:
        xor     ax, ax
        iret

segment _TEXT ends

; ------------------------------------------------------------------------
; the data segment (DGROUP in a .EXE; the same segment as the code in the
; .SYS drivers): the register block the C handler works on - the same idea as
; drvhdr.asm's INT 13h block, so a reader of one recognises the other - and
; the stack the handler runs on.
; ------------------------------------------------------------------------
segment _DATA use16 class=DATA public align=2

global _m_r_ax
global _m_r_bx
global _m_r_cx
global _m_r_dx
global _m_r_si
global _m_r_di
global _m_r_bp
global _m_r_ds
global _m_r_es
global _m_r_flags
global _m_installed

_m_r_ax:        dw 0
_m_r_bx:        dw 0
_m_r_cx:        dw 0
_m_r_dx:        dw 0
_m_r_si:        dw 0
_m_r_di:        dw 0
_m_r_bp:        dw 0
_m_r_ds:        dw 0
_m_r_es:        dw 0
_m_r_flags:     dw 0
_m_installed:   dw 0            ; the vector is ours

; the stack the handler runs on.  It must not be the caller's: the hook is
; entered from arbitrary application stacks, and the C code below it can be
; deep (a virtio poll plus the event decode).  It is addressed as SS:SP with
; SS = this segment, and it is in the *data* segment on purpose - see the note
; at the switch in _mouse_stub.
global _m_stack
global _m_stack_top
_m_stack:       times 1024 db 0
_m_stack_top:

segment _DATA ends
