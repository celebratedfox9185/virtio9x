; ------------------------------------------------------------------------
; flat16.asm - reaching memory above 1 MB from 16-bit real mode, and the
; MMIO accessors the virtio 1.0 (modern) transport needs.
;
; Why this file exists: DOS runs in real mode, where a buffer is a segment
; plus a 16-bit offset, and conventional memory ends at 1 MB.  A virtio 1.0
; device has no I/O BAR at all: its common configuration, notify, ISR and
; device-configuration windows live in a *memory* BAR, which the firmware
; places far above 1 MB (BAR4 at 0xFE000000 in the QEMU rig).  virtio-input
; and virtio-fs are modern-only devices, so without a way into that window
; neither can be driven from DOS at all.
;
; The way in is the classic "unreal mode" / big-real-mode window:
;
;   1. the CPU is switched to protected mode *without* a far jump, so the
;      cached real-mode CS keeps describing the code being executed (base =
;      cs<<4, 16-bit, 64K limit - this driver is one 64K segment, so nothing
;      crosses that limit and no near reference goes wrong);
;   2. ES is loaded with a flat descriptor (base 0, limit 4 GB).  The
;      descriptor stays cached when the CPU goes back to real mode, and
;      32-bit addressing (a 32-bit offset register) is what makes addresses
;      above 1 MB reachable: the offset is not truncated to 16 bits.
;
; Every accessor opens and closes the window itself and restores DS, ES and
; the interrupt flag, so from the C code's point of view these are ordinary
; functions - and it also means they are safe to call from an interrupt
; handler, which is what a DOS mouse driver does (INT 33h).
;
; The one thing that is measured rather than assumed is what a real-mode
; segment *base* is worth after such a switch: the limit demonstrably
; survives, and the base is either the flat one out of the descriptor (0) or
; the real-mode value the selector would give (0x10 << 4).  flat_init() finds
; out by reading a dword of its own code through the window and comparing it
; with the constant it knows, so the drivers never have to care.  The accessors
; subtract flat_base, whatever it came out as.
;
; The one place this cannot be used is a V86 task - DOS under EMM386, or any
; DPMI host - where the CPU is already in protected mode and `mov cr0` is a
; privilege violation.  flat_init() detects that from EFLAGS.VM and refuses,
; and the caller reports it instead of taking the machine down.
;
; Compiled with: nasm -f obj -o flat16.obj flat16.asm
; Calling convention: __cdecl like the rest of the DOS core (32-bit results
; come back in DX:AX; AX/BX/CX/DX/ES may be clobbered, everything else is
; preserved).
; ------------------------------------------------------------------------

bits 16

segment _TEXT use16 class=CODE public align=2

; ------------------------------------------------------------------------
; the GDT used for the window.  Its base (a linear address) is patched in by
; flat_init(), because in real mode a segment:offset pair has to be turned
; into a linear address by hand.
; ------------------------------------------------------------------------
align 8
_flat_gdt:
        dd 0, 0                                 ; 0x00: the null descriptor
        ; 0x08: 32-bit code, base 0, limit 4 GB.  Not actually used - the
        ; window runs on the cached real-mode CS - but kept valid so a
        ; selector that asks for code has something to point at.
        dw 0xFFFF, 0x0000
        db 0x00, 0x9A, 0xCF, 0x00
        ; 0x10: data, base 0, limit 4 GB  <- the one ES gets
        dw 0xFFFF, 0x0000
        db 0x00, 0x92, 0xCF, 0x00
_flat_gdt_end:

_flat_gdt_ptr:
        dw _flat_gdt_end - _flat_gdt - 1
        dd 0                                    ; patched by flat_init()

; what a real-mode segment load of selector 0x10 turned out to be worth:
; 0 (the descriptor's base) or 0x100 (the real-mode selector*16).  Measured.
_flat_base:     dd 0

; the dword flat_init() proves the window with: its value is written here at
; assembly time, so whoever can read it back through ES knows the window
; worked and which base convention is the right one.
_flat_own:      dd 0x900DFACE
_flat_probe:    dd 0                        ; the linear address of _flat_own

; ------------------------------------------------------------------------
; unsigned long __cdecl flat_base(void)  - the measured base, for the tools
; and for the log
; ------------------------------------------------------------------------
global _flat_base_get
_flat_base_get:
        mov     eax, [_flat_base]
        mov     ebx, eax
        shr     ebx, 16
        mov     dx, bx
        ret

; ------------------------------------------------------------------------
; int __cdecl flat_init(void)
;   0 when the window works, -1 when it cannot be used here (a V86 task).
; ------------------------------------------------------------------------
global _flat_init
_flat_init:
        push    bp
        mov     bp, sp
        push    ebx
        push    ds
        push    es
        ; (AX is the cdecl return value, so it is NOT saved here)

        ; ---- a V86 task cannot switch to protected mode at all: DOS itself
        ; runs as one under EMM386 or a DPMI host, and `mov cr0` would be a
        ; privilege violation.  Say so instead of taking the machine down.
        pushfd
        pop     eax
        test    eax, 1 << 17                    ; EFLAGS.VM
        jnz     .no

        push    cs
        pop     ds                              ; our own segment: the GDT,
                                                ; the base and the probe dword
                                                ; all live in _TEXT

        ; ---- the GDT's linear address: cs*16 + the offset of _flat_gdt
        xor     eax, eax
        mov     ax, cs
        shl     eax, 4
        mov     ebx, _flat_gdt
        add     eax, ebx
        mov     [ds:_flat_gdt_ptr + 2], eax

        ; ---- the address the probe reads: our own dword, in our own code
        ; segment, whose linear address we can work out exactly
        xor     eax, eax
        mov     ax, cs
        shl     eax, 4
        mov     ebx, _flat_own
        add     eax, ebx
        mov     [_flat_probe], eax              ; keep the linear address

        ; ---- candidate 1: the base is the descriptor's (0), so the offset
        ; through ES is the physical address itself
        mov     dword [_flat_base], 0
        call    _flat_probe_read
        cmp     eax, 0x900DFACE
        je      .ok0

        ; ---- candidate 2: the base is what a real-mode segment load would
        ; have made of the selector, 0x10 << 4
        mov     dword [_flat_base], 0x100
        call    _flat_probe_read
        cmp     eax, 0x900DFACE
        je      .ok
        jmp     .no

.ok0:
        xor     eax, eax
        jmp     .out
.ok:
        xor     eax, eax
        jmp     .out
.no:
        mov     eax, -1
.out:
        pop     es
        pop     ds
        pop     ebx
        pop     bp
        ret

; read the dword at [_flat_probe] through the window, with _flat_base already
; set to the candidate.  Returns it in EAX.
_flat_probe_read:
        push    ds
        push    es
        pushf
        push    ebx
        call    _flat_enter
        mov     ax, 0x10
        mov     es, ax
        mov     eax, [_flat_probe]
        sub     eax, [_flat_base]
        mov     eax, [es:eax]
        mov     ebx, eax
        call    _flat_leave
        mov     eax, ebx
        pop     ebx
        popf
        pop     es
        pop     ds
        ret

; ------------------------------------------------------------------------
; internal: open/close the window.
;
; No far jump happens: after setting CR0.PE the CPU keeps using the *cached*
; CS descriptor from real mode (base = cs<<4, 16-bit code, 64K limit) -
; correct for the code being executed, because this driver is one 64K
; segment and no instruction of it crosses that boundary.  Interrupts are off
; for the duration (a real-mode IVT is not a valid IDT), and DS is pointed at
; CS so [ds:_flat_gdt_ptr] resolves to the right linear address even in a
; .EXE, where CS and DS are two different segments.
; ------------------------------------------------------------------------
_flat_enter:
        cli
        push    cs
        pop     ds
        lgdt    [ds:_flat_gdt_ptr]
        mov     eax, cr0
        or      eax, 1
        mov     cr0, eax                        ; PE = 1
        ret                                     ; still 16-bit, same segment

_flat_leave:
        mov     eax, cr0
        and     eax, 0xFFFFFFFE
        mov     cr0, eax                        ; PE = 0; the descriptor caches
        ret                                     ; stay - that is the whole point

; ------------------------------------------------------------------------
; the accessors.  Each one saves what it touches, opens the window, does the
; access through ES with a 32-bit address, closes the window and restores.
;
;   unsigned char  mm_rd8 (unsigned long phys)
;   unsigned       mm_rd16(unsigned long phys)
;   unsigned long  mm_rd32(unsigned long phys)
;   void           mm_wr8 (unsigned long phys, unsigned val)
;   void           mm_wr16(unsigned long phys, unsigned val)
;   void           mm_wr32(unsigned long phys, unsigned long val)
; ------------------------------------------------------------------------
global _mm_rd8
_mm_rd8:
        push    bp
        mov     bp, sp
        push    ds
        push    es
        pushf
        push    ebx
        call    _flat_enter
        mov     ax, 0x10
        mov     es, ax
        mov     eax, [bp+4]
        sub     eax, [_flat_base]
        movzx   eax, byte [es:eax]
        mov     ebx, eax
        call    _flat_leave
        mov     eax, ebx
        pop     ebx
        popf
        pop     es
        pop     ds
        pop     bp
        ret

global _mm_rd16
_mm_rd16:
        push    bp
        mov     bp, sp
        push    ds
        push    es
        pushf
        push    ebx
        call    _flat_enter
        mov     ax, 0x10
        mov     es, ax
        mov     eax, [bp+4]
        sub     eax, [_flat_base]
        movzx   eax, word [es:eax]
        mov     ebx, eax
        call    _flat_leave
        mov     eax, ebx
        pop     ebx
        popf
        pop     es
        pop     ds
        pop     bp
        ret

global _mm_rd32
_mm_rd32:
        push    bp
        mov     bp, sp
        push    ds
        push    es
        pushf
        push    ebx
        call    _flat_enter
        mov     ax, 0x10
        mov     es, ax
        mov     eax, [bp+4]
        sub     eax, [_flat_base]
        mov     eax, [es:eax]
        mov     ebx, eax
        call    _flat_leave
        mov     eax, ebx
        ; DX:AX for a 32-bit cdecl result
        mov     ebx, eax
        shr     ebx, 16
        mov     dx, bx
        pop     ebx
        popf
        pop     es
        pop     ds
        pop     bp
        ret

global _mm_wr8
_mm_wr8:
        push    bp
        mov     bp, sp
        push    ds
        push    es
        pushf
        push    ebx
        call    _flat_enter
        mov     ax, 0x10
        mov     es, ax
        mov     eax, [bp+4]
        sub     eax, [_flat_base]
        mov     bx, [bp+8]
        mov     [es:eax], bl
        call    _flat_leave
        pop     ebx
        popf
        pop     es
        pop     ds
        pop     bp
        ret

global _mm_wr16
_mm_wr16:
        push    bp
        mov     bp, sp
        push    ds
        push    es
        pushf
        push    ebx
        call    _flat_enter
        mov     ax, 0x10
        mov     es, ax
        mov     eax, [bp+4]
        sub     eax, [_flat_base]
        mov     bx, [bp+8]
        mov     [es:eax], bx
        call    _flat_leave
        pop     ebx
        popf
        pop     es
        pop     ds
        pop     bp
        ret

global _mm_wr32
_mm_wr32:
        push    bp
        mov     bp, sp
        push    ds
        push    es
        pushf
        push    ebx
        call    _flat_enter
        mov     ax, 0x10
        mov     es, ax
        mov     eax, [bp+4]
        sub     eax, [_flat_base]
        mov     ebx, [bp+8]                     ; the 32-bit value: lo, hi
        mov     [es:eax], ebx
        call    _flat_leave
        pop     ebx
        popf
        pop     es
        pop     ds
        pop     bp
        ret

; ------------------------------------------------------------------------
; Bulk copies at 32-bit linear addresses.
;
; The accessors above move one register's worth of data; a *framebuffer* is
; megabytes, and (before virtio-gpu) nothing in the pack had to move a buffer
; to or from memory above 1 MB.  Both of these do exactly that, and both work
; on memory below 1 MB as well, so a caller that has one shadow buffer and
; one window in conventional memory uses one function for both directions.
;
; The trick is the same window, used from two sides: DS *and* ES are loaded
; with the flat data selector inside the window, so `rep movsd` addresses
; both sides with a 32-bit index register and no segment arithmetic at all.
; DS is restored before the window closes (a real-mode `pop ds` gives the
; 64K-limited segment back; ES keeps its 4 GB limit, which is the point), and
; interrupts are off for the duration because a real-mode IVT is not an IDT -
; the caller's copy is a chunk of memory (64 KB for the pack's VBE window),
; which is a few tens of microseconds, not a lost tick.
;
;   void flat_copy(unsigned long dst, unsigned long src, unsigned long len)
;   void flat_fill(unsigned long dst, unsigned val, unsigned long len)
; ------------------------------------------------------------------------
global _flat_copy
_flat_copy:
        push    bp
        mov     bp, sp
        push    ds
        push    es
        push    ebx
        push    esi
        push    edi
        pushf

        ; the arguments are read *before* the window opens and with SS:
        ; spelled out, because inside the window DS is the flat selector and
        ; SS is not: in a .SYS, CS = DS = SS and a plain [bp+4] happens to
        ; work (the accessors above rely on that), but this function is also
        ; called from .EXE tools, where the stack is in DGROUP and DS is
        ; about to become 0-based.  SS: is right in both.
        mov     ecx, ss:[bp+12]
        mov     esi, ss:[bp+8]
        mov     edi, ss:[bp+4]
        call    _flat_enter
        mov     ax, 0x10
        mov     es, ax
        ; the base is subtracted while DS is still CS (that is where
        ; _flat_base lives), *then* DS goes flat for the copy
        mov     ebx, [_flat_base]
        sub     esi, ebx
        sub     edi, ebx
        mov     ds, ax

        ; dword moves when both sides are aligned (a VBE window and a
        ; scanline both are), bytes otherwise: the difference is 4x on the
        ; CPUs this code runs on, and it runs on every window move
        mov     eax, esi
        or      eax, edi
        test    eax, 3
        jnz     .fc_bytes
        ; a32 is not decoration: a string instruction's *index* width follows
        ; the address-size attribute, which in a 16-bit section is DI/SI - so a
        ; plain `rep movsd` here would silently use only the low half of EDI
        ; and write a megabyte of zeros over the interrupt vector table at
        ; 0x0000 (FLATEST found that one).  The operand size (66h) makes it
        ; dwords, the address size (67h) makes the index 32 bits.
        mov     ebx, ecx
        shr     ecx, 2
        a32     rep movsd
        mov     ecx, ebx
        and     ecx, 3
.fc_bytes:
        a32     rep movsb

        call    _flat_leave
        popf
        pop     edi
        pop     esi
        pop     ebx
        pop     es
        pop     ds                              ; a real-mode load, so DS goes
                                                ; back to the caller's 64K
                                                ; segment
        pop     bp
        ret

global _flat_fill
_flat_fill:
        push    bp
        mov     bp, sp
        push    es
        push    edi
        push    ds                      ; _flat_enter sets DS := CS, and in a
        pushf                           ; .EXE that is *not* the caller's data
                                        ; segment: without this every access the
                                        ; caller makes afterwards reads through
                                        ; the code segment (the same reason the
                                        ; accessors above push/pop DS)
        mov     ecx, ss:[bp+10]
        mov     edi, ss:[bp+4]
        movzx   ebx, byte ss:[bp+8]     ; the byte, parked in EBX because
                                        ; _flat_enter uses EAX for CR0 (a
                                        ; value built in EAX before the call is
                                        ; a value the window switch eats: the
                                        ; first version filled the buffer with
                                        ; the CR0 word instead)
        call    _flat_enter
        mov     dx, 0x10
        mov     es, dx
        sub     edi, [_flat_base]
        mov     eax, ebx
        mov     ebx, eax
        shl     ebx, 8
        or      eax, ebx
        mov     ebx, eax
        shl     ebx, 16
        or      eax, ebx                        ; the byte, four times
        mov     edx, ecx
        shr     ecx, 2
        a32     rep stosd                 ; 32-bit index, see the note in
        mov     ecx, edx                  ; flat_copy above
        and     ecx, 3
        a32     rep stosb
        call    _flat_leave
        popf
        pop     ds
        pop     edi
        pop     es
        pop     bp
        ret

segment _TEXT ends
