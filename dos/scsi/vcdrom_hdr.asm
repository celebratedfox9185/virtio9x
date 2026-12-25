; ------------------------------------------------------------------------
; vcdrom_hdr.asm - the machine level half of VCDROM.SYS (a virtio-scsi CD-ROM
; as a DOS CD-ROM device driver).
;
; A DOS CD-ROM is not a block device.  DOS reads a CD through MSCDEX.EXE, an
; installable file system that speaks to a *character* device driver: it opens
; the driver by name, asks it (IOCTL) where its device header is, and from
; then on calls the driver's strategy/interrupt pair directly with CD specific
; commands (READ LONG, the IOCTL group, the audio/tray commands).  So the
; header below is a character device header - and the extended form the
; MSCDEX specification defines for one, whose last two bytes are the drive
; letter MSCDEX writes and the number of units the driver supports:
;
;       +0  dword  next device header (DOS fills this in)
;       +4  word   attributes (char | IOCTL | open/close/removable)
;       +6  word   strategy entry point
;       +8  word   interrupt entry point
;       +10 8 bytes device name ("VCDROM1 " until INIT overwrites it from /D:)
;       +18 word   reserved (must be zero)
;       +20 byte   drive letter  (MSCDEX writes it; the driver must not)
;       +21 byte   number of units supported (the driver sets it at INIT)
;
; The name matters: MSCDEX matches its /D:xxxx argument against this field, so
; INIT copies the argument out of the CONFIG.SYS line into it.  The default
; here is only what a driver with no argument reports.
;
; The rest is the shape every driver in this pack uses: the strategy routine
; records the request header address, the interrupt routine switches to a
; stack of our own (DOS hands a device driver only a few dozen bytes, and the
; C code walks a virtqueue) and calls into it.
; ------------------------------------------------------------------------

bits 16

group DGROUP _HEADER

extern _cd_dos_request

segment _HEADER use16 class=HEADER public align=2

global _cd_header
_cd_header:
        dd      0xFFFFFFFF              ; next device: DOS replaces this
        dw      0x8000 | 0x4000 | 0x0800 ; character device, IOCTL,
                                        ; OPEN/CLOSE/removable supported
        dw      _dev_strategy
        dw      _dev_interrupt
global _cd_name
_cd_name:
        db      'VCDROM1 '              ; the /D: argument is copied here
        dw      0                       ; reserved, must be zero
global _cd_letter
_cd_letter:
        db      0                       ; drive letter: MSCDEX writes this
global _cd_units
_cd_units:
        db      0                       ; number of units: we set this

segment _HEADER ends

; ------------------------------------------------------------------------
segment _DATA use16 class=DATA public 'DATA'

global _cd_req_off
global _cd_req_seg
global _cd_old_ss
global _cd_old_sp
global _cd_stack
global _cd_stack_top

_cd_req_off:    dw 0
_cd_req_seg:    dw 0
_cd_old_ss:     dw 0
_cd_old_sp:     dw 0

; 2K is enough for the request paths (one CDB, one request header, no deep
; recursion), and the CD buffer itself is a static one in the C file.
_cd_stack:      times 2048 db 0
_cd_stack_top:

segment _DATA ends

; ------------------------------------------------------------------------
segment _TEXT use16 class=CODE public align=2

global _dev_strategy
_dev_strategy:
        push    ax
        push    ds
        push    cs
        pop     ds
        mov     [_cd_req_off], bx
        mov     [_cd_req_seg], es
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
        mov     [_cd_old_ss], ss
        mov     [_cd_old_sp], sp
        push    cs
        pop     ss
        mov     sp, _cd_stack_top
        call    _cd_dos_request
        mov     ss, [_cd_old_ss]
        mov     sp, [_cd_old_sp]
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

segment _TEXT ends

segment _TAIL use16 class=ZZZ public align=2
global _resident_end
_resident_end:  db 0
