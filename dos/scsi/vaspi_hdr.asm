; ------------------------------------------------------------------------
; vaspi_hdr.asm - the machine level half of VASPI.SYS, the ASPI manager.
;
; ASPI ("Advanced SCSI Programming Interface", Adaptec 1990) is how a DOS
; program talks to a SCSI device it has no driver for - a scanner, a tape
; drive, a CD writer, a low level disk tool.  Under MS-DOS the manager is a
; device driver, and a client connects to it in two steps (Adaptec's own
; documentation, and The Programmer's Guide to SCSI, listing 7-4):
;
;       mov  dx, name           ; the manager's device name
;       mov  ax, 3D00h          ; DOS open
;       int  21h
;       mov  bx, handle
;       mov  cx, 4              ; four bytes back: the entry point
;       mov  dx, buffer
;       mov  ax, 4402h          ; "IOCTL read": DOS sends the driver command 3
;       int  21h                ; with these four bytes as the transfer buffer
;       mov  ax, 3E00h          ; close
;       int  21h
;
; The four bytes are the address of the entry point, and a client then calls
; it with the address of an SRB (SCSI Request Block).  So this header is a
; character device (bit 15), IOCTL capable (bit 14), and its C half answers
; exactly that one IOCTL - everything else happens through the entry point.
;
; The device name is fixed rather than taken from the command line: a client
; looks for a name, and a manager whose name the client does not know is a
; manager the client cannot find.  "SCSIMGR$" is the name the reference
; documentation uses, and it is what this driver registers.
;
; ------------------------------------------------------------------------
; _aspi_entry - the entry point itself.
;
; A client calls it with the address of an SRB; where that address is put is a
; property of the client's compiler.  The documented example is C -
; `SendASPICommand(void far *pSrb)` - so the far pointer arrives on the stack
; as a four byte argument, two words above the return address.  Which of the
; two words is the offset and which is the segment depends on the compiler
; that built the client (both orders exist in the wild), so both are checked
; against what an SRB has to look like: a command code in 0..8, a host adapter
; number below 16, and a status byte that is one of the ASPI status values.
; The first candidate that fits is used; a candidate that is not an SRB fails
; the test, which is what makes reading the "wrong" word pair harmless.
;
; The command then runs on this driver's own stack: a SCSI request walks a
; virtqueue, and the client's stack is not ours to fill.
;
; The result is returned in AX (DX:AX for the WORD-returning prototype), and
; SI, DI, DS, ES and SS:SP are left exactly as the client had them.
; ------------------------------------------------------------------------

bits 16

group DGROUP _HEADER

extern _aspi_dos_request
extern _aspi_run

segment _HEADER use16 class=HEADER public align=2

global _aspi_header
_aspi_header:
        dd      0xFFFFFFFF              ; next device: DOS replaces this
        dw      0x8000 | 0x4000 | 0x0800 ; character device, IOCTL,
                                        ; OPEN/CLOSE/removable supported
        dw      _dev_strategy
        dw      _dev_interrupt
        db      'SCSIMGR$'
        dw      0                       ; reserved
        db      0, 0                    ; drive letter / units (unused)

segment _HEADER ends

; ------------------------------------------------------------------------
segment _DATA use16 class=DATA public 'DATA'

global _aspi_req_off
global _aspi_req_seg
global _aspi_old_ss
global _aspi_old_sp
global _aspi_stack
global _aspi_stack_top
global _aspi_srboff
global _aspi_srbseg
global _aspi_sv_ss
global _aspi_sv_sp

_aspi_req_off:  dw 0
_aspi_req_seg:  dw 0
_aspi_old_ss:   dw 0
_aspi_old_sp:   dw 0
_aspi_srboff:   dw 0
_aspi_srbseg:   dw 0
_aspi_sv_ss:    dw 0
_aspi_sv_sp:    dw 0

; The entry point runs on this stack, not the client's: 4K, the same size the
; block driver gives its own request path.
_aspi_stack:    times 4096 db 0
_aspi_stack_top:

segment _DATA ends

; ------------------------------------------------------------------------
segment _TEXT use16 class=CODE public align=2

global _dev_strategy
_dev_strategy:
        push    ax
        push    ds
        push    cs
        pop     ds
        mov     [_aspi_req_off], bx
        mov     [_aspi_req_seg], es
        pop     ds
        pop     ax
        retf

global _dev_interrupt
_dev_interrupt:
        push    ax
        push    bx
        push    cx
        push    dx
        push    si
        push    di
        push    bp
        push    ds
        push    es
        pushf
        push    cs
        pop     ds
        mov     [_aspi_old_ss], ss
        mov     [_aspi_old_sp], sp
        push    cs
        pop     ss
        mov     sp, _aspi_stack_top
        call    _aspi_dos_request
        mov     ss, [_aspi_old_ss]
        mov     sp, [_aspi_old_sp]
        popf
        pop     es
        pop     ds
        pop     bp
        pop     di
        pop     si
        pop     dx
        pop     cx
        pop     bx
        pop     ax
        retf

; ---- the SRB test: does es:di point at something an SRB could be? --------
; in:  es:di
; out: CF = 1 (looks like an SRB), CF = 0 (does not)
; clobbers: AL, flags.  DS and DI are untouched.
aspi_chk:
        mov     al, [es:di]             ; SRB_Cmd
        cmp     al, 8
        ja      .no
        ; SRB_HaId is deliberately *not* checked: a client asking for a host
        ; adapter that does not exist is entitled to SS_INVALID_HA, and a
        ; heuristic that threw its SRB away would answer nothing at all.
        mov     al, [es:di+1]           ; SRB_Status
        test    al, al
        jz      .yes                    ; 0 = SS_PENDING, the usual entry state
        cmp     al, 4
        jbe     .yes                    ; SS_COMP..SS_ERR
        cmp     al, 0x80
        jb      .no
        cmp     al, 0x87
        jbe     .yes                    ; the SS_INVALID_* / SS_NO_DEVICE group
        cmp     al, 0xE0
        jb      .no
        cmp     al, 0xEA
        jbe     .yes                    ; the SS_INVALID_SRB.. group
.no:
        clc
        ret
.yes:
        stc
        ret

; ------------------------------------------------------------------------
global _aspi_entry
_aspi_entry:
        push    bp
        mov     bp, sp
        push    di
        push    es
        push    ds
        ; A C far call leaves the argument two words above the return address,
        ; so with this frame: [bp+0] old bp, [bp+2] retIP, [bp+4] retCS,
        ; [bp+6] the argument's first word, [bp+8] its second.
        ; (DS is still the client's here: everything of ours below is read and
        ; written through [cs:...] until the C half sets it to our segment.)
        mov     di, [bp+6]
        mov     es, [bp+8]
        call    aspi_chk
        jc      .found
        mov     di, [bp+8]              ; the same two words, other way round
        mov     es, [bp+6]
        call    aspi_chk
        jc      .found
        xor     ax, ax                  ; nothing that could be an SRB: refuse
        xor     dx, dx
        pop     ds
        pop     es
        pop     di
        pop     bp
        retf

.found:
        mov     [cs:_aspi_srboff], di
        push    es
        pop     ax
        mov     [cs:_aspi_srbseg], ax

        mov     [cs:_aspi_sv_ss], ss    ; our own stack for the command
        mov     [cs:_aspi_sv_sp], sp
        push    cs
        pop     ss
        mov     sp, _aspi_stack_top
        push    cs
        pop     ds
        call    _aspi_run               ; AX = the ASPI status
        mov     dx, ax

        mov     cx, [cs:_aspi_sv_ss]    ; back to the client's stack first
        mov     ss, cx
        mov     sp, [cs:_aspi_sv_sp]
        pop     ds
        pop     es
        pop     di
        pop     bp
        retf

segment _TEXT ends

segment _TAIL use16 class=ZZZ public align=2
global _resident_end
_resident_end:  db 0
