; io32.asm - the 32-bit port I/O helpers for the Windows 9x drivers.
;
; The DOS side has the same six functions in dos/common/asm16.asm, and this
; file exists for two reasons:
;
;  * the C compiler's #pragma aux versions (in virtio32.c) are expanded *at the
;    call site* and no external symbol is emitted, so a second translation unit
;    that uses them - vscsi9x.c does, in its COM1 logging - would not link;
;  * the 9x build compiles with the DDK's calling convention, which is
;    Microsoft's __stdcall (the DDK's own makefiles pass cl -Gz, see the
;    RDC IDENT 9x build), so the names carry the "@size" suffix and the callee
;    pops the arguments: "ret 4" / "ret 8", not a plain "ret".
;
; The helpers are what the DOS ones are: in/out with the port in DX, which is
; also what the 16-bit Watcom compiler cannot express and why they are
; assembly here too.
[bits 32]

global _x_inb@4, _x_inw@4, _x_inl@4
global _x_outb@8, _x_outw@8, _x_outl@8

_x_inb@4:
        mov     dx, [esp+4]
        in      al, dx
        ret     4

_x_inw@4:
        mov     dx, [esp+4]
        in      ax, dx
        ret     4

_x_inl@4:
        mov     dx, [esp+4]
        in      eax, dx
        ret     4

_x_outb@8:
        mov     dx, [esp+4]
        mov     al, [esp+8]
        out     dx, al
        ret     8

_x_outw@8:
        mov     dx, [esp+4]
        mov     ax, [esp+8]
        out     dx, ax
        ret     8

_x_outl@8:
        mov     dx, [esp+4]
        mov     eax, [esp+8]
        out     dx, eax
        ret     8
