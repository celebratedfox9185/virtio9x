; vscon9x_tick.asm - the VMM time-out callback the console VxD arms.
;
; Set_Global_Time_Out takes a callback and VMM calls it when the time is up.
; The callback is a VxD procedure like any other: it takes no *stack*
; arguments, and whatever registers VMM happens to hand over are not part of
; the interface this driver uses - there is one console device per machine, so
; the poll needs no context at all.  Keeping the trampoline free of register
; assumptions is deliberate: it is the one call in the driver whose convention
; cannot be read off a calling prototype.
; 32-bit *code* in the driver's LE code object (see win9x/common/io32.asm).
[bits 32]
section _TEXT class=CODE use32

extern  _VscOn9x_Poll                   ; void, stdcall: the driver's poll

global  _Vscon9x_Tick
_Vscon9x_Tick:
        push    ebx
        push    esi
        push    edi
        push    ebp

        call    _VscOn9x_Poll           ; no arguments, nothing to pop

        xor     eax, eax                ; a time-out callback returns the
                                        ; handle of a *new* time-out to be
                                        ; rescheduled, and this one re-arms
                                        ; itself, so "nothing" is the answer
        pop     ebp
        pop     edi
        pop     esi
        pop     ebx

        clc                             ; a VxD procedure returns success so
        ret                             ; VMM keeps the chain happy
