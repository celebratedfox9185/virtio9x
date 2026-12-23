; vxdctl.asm - the entry VMM actually calls: a VxD *procedure*.
;
; A VxD's system control messages do not arrive as a C function call.  VMM
; calls DDB_Control_Proc as a VxD procedure, which means
;
;      ebx = VM handle, eax = message, esi = reference data, edi = parameter
;
; with the result in eax and the *carry flag* as the success/failure answer
; (clc = success, stc = failure) - and, crucially, no arguments on the stack
; and a plain `ret`, not a `ret n`: the DDK's own dispatcher ends with
; `clc / ret` (INC_WIN98_VMM.INC, End_Control_Dispatch).  A C function
; compiled with the 9x build's __stdcall convention is the wrong shape for
; that: it reads arguments from a stack VMM never wrote and returns with
; `ret 16`, which pops VMM's own frame away - which is what a VxD that loads
; but never says anything on COM1 looks like.
;
; So the control procedure is this stub: it passes the registers on as
; ordinary stack arguments to the C handler (which carries the "_*" name
; template in its own file, so its symbol here is undecorated while its
; calling convention is still the build's __stdcall - it pops its arguments),
; keeps the registers a VxD procedure is expected to preserve, and returns the
; handler's value with the carry clear.
;
; Every VxD in this tree links this file and names its own handler
; Vxd_Control_Handler (see win9x/inc/vxd9x.h).
; 32-bit *code* in the same LE object as the rest of the driver's code: nasm's
; default segment for -f obj is a 16-bit `__NASMDEFSEG`, and a VxD with an
; object type 9x does not know is refused before any of this ever runs - see
; the note in win9x/common/io32.asm.
[bits 32]
section _TEXT class=CODE use32

extern  _Vxd_Control_Handler          ; the handler, in the VxD's C file

; The C side refers to `extern UCHAR Vxd_Control_Entry[]`, and Watcom's OMF
; names carry the C underscore (the same as io32.asm's _x_inb@4).
global  _Vxd_Control_Entry
_Vxd_Control_Entry:
        push    ebx
        push    esi
        push    edi
        push    ebp

        push    edi                     ; param
        push    esi                     ; reference data
        push    eax                     ; the system control message
        push    ebx                     ; VM handle
        call    _Vxd_Control_Handler    ; stdcall: the callee pops its args

        pop     ebp
        pop     edi
        pop     esi
        pop     ebx

        clc                             ; "handled, and it succeeded"
        ret
