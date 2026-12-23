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
; The section has to say it is code and 32-bit, and it has to be named the
; way the C compiler's code segment is: nasm's own default segment for the OMF
; format is a 16-bit `__NASMDEFSEG`, `[bits 32]` does not change the segment's
; attribute on disk, and Windows 9x refuses to load a VxD that owns an object
; of a type it does not know (16-bit, non-executable, writable - which is what
; the default segment turns into).  With `use32` + class CODE this file's text
; is merged into the same LE object as the rest of the driver's code, which is
; also what an in-box VxD looks like (tools/vxdpatch.py --list).
[bits 32]
section _TEXT class=CODE use32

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
