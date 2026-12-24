; ------------------------------------------------------------------------
; asm16.asm - hardware/DOS/BIOS primitives for the virtio DOS drivers
;
; Compiled with:  nasm -f obj -o asm16.obj asm16.asm
; and linked together with Open Watcom C objects.  All entry points use the
; __cdecl convention on purpose: arguments are pushed right to left and the
; caller pops them, which is trivial to implement by hand and completely
; documented (Watcom 16-bit cdecl: symbols get a leading underscore, 32-bit
; results come back in DX:AX, and AX/BX/CX/DX/ES may be clobbered; SI, DI,
; BP, DS, SS must be preserved -> we save everything we touch).
;
; The memory model used everywhere in these drivers is the *linear* one:
; a real-mode buffer is described by its physical address (seg*16+off), and
; every access goes through a helper that splits that address back into a
; segment and an offset.  That way a buffer that straddles a 64K segment
; boundary can never be addressed incorrectly, and the same address can be
; handed straight to the virtio device.
; ------------------------------------------------------------------------

bits 16

segment _TEXT use16 class=CODE public align=2

; ------------------------------------------------------------------------
; unsigned seg_ds(void) / seg_cs(void)   - so C code can work out the
; physical address of its own data
; ------------------------------------------------------------------------
global _seg_ds
_seg_ds:
        mov     ax,ds
        ret

global _seg_cs
_seg_cs:
        mov     ax,cs
        ret

; ------------------------------------------------------------------------
; unsigned io_inb(unsigned port) / io_outb(port, val)
; ------------------------------------------------------------------------
global _io_inb
_io_inb:
        push    bp
        mov     bp,sp
        mov     dx,[bp+4]
        in      al,dx
        mov     ah,0
        pop     bp
        ret

global _io_outb
_io_outb:
        push    bp
        mov     bp,sp
        mov     dx,[bp+4]
        mov     al,[bp+6]
        out     dx,al
        pop     bp
        ret

global _io_inw
_io_inw:
        push    bp
        mov     bp,sp
        mov     dx,[bp+4]
        in      ax,dx
        pop     bp
        ret

global _io_outw
_io_outw:
        push    bp
        mov     bp,sp
        mov     dx,[bp+4]
        mov     ax,[bp+6]
        out     dx,ax
        pop     bp
        ret

; unsigned long io_ind(unsigned port)
global _io_ind
_io_ind:
        push    bp
        mov     bp,sp
        mov     dx,[bp+4]
        in      eax,dx
        mov     bx,ax           ; low word
        shr     eax,16
        mov     dx,ax           ; high word
        mov     ax,bx           ; DX:AX = value
        pop     bp
        ret

; void io_outd(unsigned port, unsigned long val)   val = [bp+6](lo) [bp+8](hi)
global _io_outd
_io_outd:
        push    bp
        mov     bp,sp
        mov     dx,[bp+4]
        mov     eax,[bp+6]
        out     dx,eax
        pop     bp
        ret

; ------------------------------------------------------------------------
; unsigned char lin_getb(unsigned long lin)   lin = [bp+4](lo) [bp+6](hi)
; ------------------------------------------------------------------------
global _lin_getb
_lin_getb:
        push    bp
        mov     bp,sp
        mov     ax,[bp+4]
        mov     dx,[bp+6]
        mov     bx,ax
        shr     bx,4
        mov     cx,dx
        shl     cx,12
        or      bx,cx           ; bx = segment
        and     ax,15           ; ax = offset
        mov     es,bx
        mov     bx,ax
        mov     al,es:[bx]
        mov     ah,0
        pop     bp
        ret

global _lin_getw
_lin_getw:
        push    bp
        mov     bp,sp
        mov     ax,[bp+4]
        mov     dx,[bp+6]
        mov     bx,ax
        shr     bx,4
        mov     cx,dx
        shl     cx,12
        or      bx,cx
        and     ax,15
        mov     es,bx
        mov     bx,ax
        mov     ax,es:[bx]
        pop     bp
        ret

; unsigned long lin_getl(unsigned long lin)
global _lin_getl
_lin_getl:
        push    bp
        mov     bp,sp
        mov     ax,[bp+4]
        mov     dx,[bp+6]
        mov     bx,ax
        shr     bx,4
        mov     cx,dx
        shl     cx,12
        or      bx,cx
        and     ax,15
        mov     es,bx
        mov     bx,ax
        mov     eax,es:[bx+0]
        mov     bx,ax
        shr     eax,16
        mov     dx,ax
        mov     ax,bx
        pop     bp
        ret

; void lin_putb(unsigned long lin, unsigned val)
;        lin = [bp+4](lo),[bp+6](hi)   val = [bp+8]
global _lin_putb
_lin_putb:
        push    bp
        mov     bp,sp
        mov     ax,[bp+4]
        mov     dx,[bp+6]
        mov     bx,ax
        shr     bx,4
        mov     cx,dx
        shl     cx,12
        or      bx,cx
        and     ax,15
        mov     es,bx
        mov     bx,ax
        mov     al,[bp+8]
        mov     es:[bx],al
        pop     bp
        ret

global _lin_putw
_lin_putw:
        push    bp
        mov     bp,sp
        mov     ax,[bp+4]
        mov     dx,[bp+6]
        mov     bx,ax
        shr     bx,4
        mov     cx,dx
        shl     cx,12
        or      bx,cx
        and     ax,15
        mov     es,bx
        mov     bx,ax
        mov     ax,[bp+8]
        mov     es:[bx],ax
        pop     bp
        ret

; void lin_putl(unsigned long lin, unsigned long val)
;        lin = [bp+4](lo),[bp+6](hi)  val = [bp+8](lo),[bp+10](hi)
global _lin_putl
_lin_putl:
        push    bp
        mov     bp,sp
        mov     ax,[bp+4]
        mov     dx,[bp+6]
        mov     bx,ax
        shr     bx,4
        mov     cx,dx
        shl     cx,12
        or      bx,cx
        and     ax,15
        mov     es,bx
        mov     bx,ax
        mov     eax,[bp+8]
        mov     es:[bx+0],eax
        pop     bp
        ret

; ------------------------------------------------------------------------
; void lin_copy(unsigned long dst, unsigned long src, unsigned len)
;   dst = [bp+4](lo),[bp+6](hi)
;   src = [bp+8](lo),[bp+10](hi)
;   len = [bp+12]
; Never crosses a 64K segment boundary inside one rep movsb.
; ------------------------------------------------------------------------
global _lin_copy
_lin_copy:
        push    bp
        mov     bp,sp
        push    ds
        push    si
        push    di
        ; ES:DI = destination
        mov     ax,[bp+4]
        mov     dx,[bp+6]
        mov     di,ax
        and     di,15
        shr     ax,4
        shl     dx,12
        or      ax,dx
        mov     es,ax
        ; DS:SI = source
        mov     ax,[bp+8]
        mov     dx,[bp+10]
        mov     si,ax
        and     si,15
        shr     ax,4
        shl     dx,12
        or      ax,dx
        mov     ds,ax
        mov     cx,[bp+12]
.lc_loop:
        test    cx,cx
        jz      .lc_done
        ; room = min(0xFFFF - di if di else 0xFFFF, 0xFFFF - si if si else 0xFFFF, cx)
        mov     bx,di
        neg     bx
        jnz     .lc_r1
        mov     bx,0xffff
.lc_r1:
        mov     dx,si
        neg     dx
        jnz     .lc_r2
        mov     dx,0xffff
.lc_r2:
        cmp     bx,cx
        jbe     .lc_r3
        mov     bx,cx
.lc_r3:
        cmp     dx,bx
        jbe     .lc_r4
        mov     dx,bx
.lc_r4:
        mov     bx,dx           ; bx = chunk
        push    cx
        mov     cx,bx
        rep     movsb
        pop     cx
        sub     cx,bx
        jmp     .lc_loop
.lc_done:
        pop     di
        pop     si
        pop     ds
        pop     bp
        ret

; void lin_fill(unsigned long dst, unsigned val, unsigned len)
;   dst = [bp+4](lo),[bp+6](hi)  val = [bp+8]  len = [bp+10]
global _lin_fill
_lin_fill:
        push    bp
        mov     bp,sp
        push    di
        push    es
        mov     ax,[bp+4]
        mov     dx,[bp+6]
        mov     di,ax
        and     di,15
        shr     ax,4
        shl     dx,12
        or      ax,dx
        mov     es,ax
        mov     cx,[bp+10]
        mov     bx,[bp+8]       ; value
.lf_loop:
        test    cx,cx
        jz      .lf_done
        mov     ax,di
        neg     ax
        jnz     .lf_r1
        mov     ax,0xffff
.lf_r1:
        cmp     ax,cx
        jbe     .lf_r2
        mov     ax,cx
.lf_r2:
        mov     dx,ax           ; chunk size, kept in DX: rep stosb needs AL
        push    cx
        mov     cx,dx
        mov     al,bl
        rep     stosb
        pop     cx
        sub     cx,dx
        jmp     .lf_loop
.lf_done:
        pop     es
        pop     di
        pop     bp
        ret

; ------------------------------------------------------------------------
; unsigned long phys_of(unsigned seg, unsigned off)
; ------------------------------------------------------------------------
global _phys_of
_phys_of:
        push    bp
        mov     bp,sp
        mov     ax,[bp+4]       ; seg
        mov     dx,ax
        mov     cl,12
        shr     dx,cl           ; dx = seg >> 12: the bits that leave the
                                ; 16-bit window when the segment is shifted
                                ; left by 4
        mov     cl,4
        shl     ax,cl           ; ax = (seg << 4) & 0xffff
        mov     bx,[bp+6]       ; + off
        add     ax,bx
        adc     dx,0
        pop     bp
        ret

; ------------------------------------------------------------------------
; DOS services
; ------------------------------------------------------------------------
; unsigned dos_alloc(unsigned paras) -> segment, 0 on failure
global _dos_alloc
_dos_alloc:
        push    bp
        mov     bp,sp
        mov     bx,[bp+4]
        mov     ah,0x48
        int     0x21
        jnc     .da_ok
        xor     ax,ax
.da_ok:
        pop     bp
        ret

; unsigned dos_free(unsigned seg) -> 0 ok, else DOS error code
global _dos_free
_dos_free:
        push    bp
        mov     bp,sp
        push    es
        mov     ax,[bp+4]
        mov     es,ax
        mov     ah,0x49
        int     0x21
        sbb     ax,ax           ; 0 on success, 0xFFFF on failure
        pop     es
        pop     bp
        ret

; void dos_setvect(unsigned vec, unsigned seg, unsigned off)
global _dos_setvect
_dos_setvect:
        push    bp
        mov     bp,sp
        push    ds
        mov     al,[bp+4]
        mov     ds,[bp+6]
        mov     dx,[bp+8]
        mov     ah,0x25
        int     0x21
        pop     ds
        pop     bp
        ret

; void dos_getvect(unsigned vec, unsigned *pseg, unsigned *poff)
global _dos_getvect
_dos_getvect:
        push    bp
        mov     bp,sp
        push    es
        push    si
        push    di
        mov     al,[bp+4]
        mov     ah,0x35
        int     0x21
        mov     si,[bp+6]
        mov     di,[bp+8]
        mov     [di],bx
        mov     ax,es
        mov     [si],ax
        pop     di
        pop     si
        pop     es
        pop     bp
        ret

; void dos_getlol(unsigned *pseg, unsigned *poff)   - INT 21h AH=52h
global _dos_getlol
_dos_getlol:
        push    bp
        mov     bp,sp
        push    si
        push    di
        mov     ah,0x52
        int     0x21
        mov     si,[bp+4]
        mov     di,[bp+6]
        mov     [si],es
        mov     [di],bx
        pop     di
        pop     si
        pop     bp
        ret

; unsigned dos_getpsp(void)
global _dos_getpsp
_dos_getpsp:
        push    bp
        mov     bp,sp
        mov     ah,0x51
        int     0x21
        mov     ax,bx
        pop     bp
        ret

; void dos_exit(unsigned code)
global _dos_exit
_dos_exit:
        push    bp
        mov     bp,sp
        mov     al,[bp+4]
        mov     ah,0x4c
        int     0x21
        pop     bp
        ret

; unsigned dos_version(void)
global _dos_version
_dos_version:
        push    bp
        mov     bp,sp
        mov     ah,0x30
        int     0x21
        pop     bp
        ret

; ------------------------------------------------------------------------
; BIOS disk services.  All of them return AH (BIOS status) in the high byte
; and the carry flag in bit 0, so one 16-bit value carries everything.
; ------------------------------------------------------------------------
; unsigned i13_reset(unsigned dl)
global _i13_reset
_i13_reset:
        push    bp
        mov     bp,sp
        mov     dx,[bp+4]
        mov     ah,0
        int     0x13
        sbb     cx,cx
        and     cx,1
        mov     al,cl
        pop     bp
        ret

; unsigned i13_params(unsigned dl, unsigned *pcx, unsigned *pdx)
;   AH=08h: CX = maxcyl/sectors, DX = maxhead/drives
global _i13_params
_i13_params:
        push    bp
        mov     bp,sp
        push    si
        mov     dx,[bp+4]
        mov     ah,0x08
        int     0x13
        sbb     al,al           ; al = 0xFF/0x00, ah (status) untouched
        and     al,1
        mov     si,[bp+6]
        mov     [si],cx
        mov     si,[bp+8]
        mov     [si],dx
        pop     si
        pop     bp
        ret

; unsigned i13_chs(unsigned ah_op, unsigned dl, unsigned cx,
;                  unsigned dx, unsigned al, unsigned bufseg, unsigned bufoff)
global _i13_chs
_i13_chs:
        push    bp
        mov     bp,sp
        push    es
        push    bx
        push    si
        mov     si,[bp+8]       ; cylinder
        mov     cx,si
        and     cx,0x00ff       ; ch = cylinder low byte
        mov     ax,si
        shr     ax,8
        and     al,3
        shl     al,6
        mov     bl,[bp+12]      ; sector
        and     bl,0x3f
        or      al,bl
        mov     cl,al           ; cl = sector | (cylinder>>8)<<6
        mov     dh,[bp+10]      ; head
        mov     dl,[bp+6]       ; drive
        mov     ah,[bp+4]       ; operation
        mov     al,[bp+14]      ; count
        mov     bx,[bp+18]      ; buffer offset
        mov     es,[bp+16]      ; buffer segment
        int     0x13
        sbb     al,al
        and     al,1
        pop     si
        pop     bx
        pop     es
        pop     bp
        ret

; unsigned i13_ext(unsigned ah_op, unsigned dl, unsigned dapoff)
;   DS:SI = disk address packet inside our own data segment
;
; ES and DI are saved and restored: this is a C call, and the compiler is
; allowed to keep the caller's live values in them (the version of this that
; set ES := DS and zeroed DI "for AH=41/48" made the tool that called it die
; silently right after the read - the driver's own BIOS probe would have hit
; the same thing on a machine whose firmware does know the disk).
global _i13_ext
_i13_ext:
        push    bp
        mov     bp,sp
        push    es
        push    si
        push    di
        mov     si,[bp+8]       ; dap offset (our DS)
        mov     dl,[bp+6]       ; drive
        mov     ax,[bp+4]       ; operation
        mov     ah,al
        int     0x13
        sbb     al,al
        and     al,1
        pop     di
        pop     si
        pop     es
        pop     bp
        ret

; ------------------------------------------------------------------------
; unsigned e820_next_n(unsigned long *cont, void *buf, unsigned buflen)
;
;   The same call, with the buffer length the caller wants to advertise
;   (24 is the modern size; some BIOSes and memory managers only know 20).
;   Returns 0 when an entry was produced, 1 when the firmware set carry, 2
;   when it answered with something other than 'SMAP' - the difference is
;   what tells "there is no more memory" from "this firmware does not do
;   E820 at all", and it is worth printing.
; ------------------------------------------------------------------------
global _e820_next_n
_e820_next_n:
        push    bp
        mov     bp, sp
        push    ds
        push    es
        push    ebx
        push    ecx
        push    edx
        push    edi
        push    esi
        xor     edi, edi
        mov     di, [bp+6]              ; the buffer (a near pointer)
        xor     ebx, ebx
        mov     bx, [bp+4]              ; the continuation value
        mov     edx, 0x534D4150         ; 'SMAP'
        movzx   ecx, word [bp+8]        ; how much room the caller has
        mov     eax, 0xE820
        push    ds
        pop     es
        int     15h
        mov     [cs:_e8_ebx], ebx       ; the continuation the BIOS gave back
        jnc     .e820n_clear
        mov     eax, 1                  ; carry: end of list (or no E820)
        jmp     .e820n_out
.e820n_clear:
        cmp     eax, 0x534D4150
        je      .e820n_ok
        mov     eax, 2                  ; answered, but not with 'SMAP'
        jmp     .e820n_out
.e820n_ok:
        mov     si, [bp+4]
        mov     ebx, [cs:_e8_ebx]
        mov     [si], ebx
        xor     eax, eax
.e820n_out:
        pop     esi
        pop     edi
        pop     edx
        pop     ecx
        pop     ebx
        pop     es
        pop     ds
        pop     bp
        ret

; ------------------------------------------------------------------------
; unsigned e801(unsigned *kb_1_16, unsigned *kb_above_16)
;
;   INT 15h AX=E801h: the older memory map - two numbers instead of a list,
;   and implemented by almost everything that has ever had a BIOS.  The answer
;   is AX = KB between 1 and 16 MB, BX = KB above 16 MB, and some BIOSes
;   (E881's convention) put the same pair in CX/DX.  0 on success, 1 when the
;   call is not there at all.
; ------------------------------------------------------------------------
global _e801
_e801:
        push    bp
        mov     bp, sp
        push    es
        push    ebx
        push    ecx
        push    edx
        push    esi
        push    edi
        mov     ax, 0xE801
        int     15h
        jc      .e801_no
        test    cx, cx                  ; CX/DX carry the answer too?
        jnz     .e801_cxdx
        test    dx, dx
        jz      .e801_axbx
.e801_cxdx:
        mov     ax, cx
        mov     bx, dx
.e801_axbx:
        mov     si, [bp+4]
        movzx   ecx, ax
        mov     [si], ecx
        mov     si, [bp+6]
        movzx   ecx, bx
        mov     [si], ecx
        xor     eax, eax
        jmp     .e801_out
.e801_no:
        mov     eax, 1
.e801_out:
        pop     edi
        pop     esi
        pop     edx
        pop     ecx
        pop     ebx
        pop     es
        pop     bp
        ret

; ------------------------------------------------------------------------
; unsigned e820_next(unsigned long *cont, void *buf)
;
;   One INT 15h AX=E820h call, which is how a DOS driver asks the firmware
;   where RAM is.  `buf` is 24 bytes (base, length, type, attributes) inside
;   *our own* data segment - DS is ours when this is called, from a .SYS or
;   from a .EXE whose DS is DGROUP - and `*cont` carries the continuation
;   value the BIOS wants to see on the next call; 0 means "that was the last
;   entry".  Returns 0 when an entry was produced and 1 when there are no more
;   (or the firmware does not implement the call at all, which is the case
;   the caller has to treat as "I cannot find memory on my own").
;
;   EDX = 'SMAP' and EAX = E820h are both checked on the way out: a BIOS
;   without the call is documented to leave them alone rather than fail, and
;   believing a zeroed entry would hand out memory that belongs to somebody.
; ------------------------------------------------------------------------
global _e820_next
_e820_next:
        ; the ordinary entry point: the same call with the 24-byte entry, which
        ; is what a modern BIOS expects.  The length is the only difference, so
        ; it goes to e820_next_n rather than being a second copy of the body.
        push    bp
        mov     bp, sp
        push    word 24                 ; buflen   (cdecl: right to left)
        push    word [bp+6]             ; buf
        push    word [bp+4]             ; cont
        call    _e820_next_n
        add     sp, 6                   ; the callee does not pop: it is cdecl
        pop     bp
        ret

; the BIOS's continuation value, parked between the call and the write-back
_e8_ebx:        dd 0

; ------------------------------------------------------------------------
; void dos_int21(unsigned *frame)
;   frame: ax, bx, cx, dx, si, di, es, flags   (near pointer, our DS)
; DS is left alone on purpose: the frame and any string pointers passed to
; DOS live in the caller's own data segment.
; ------------------------------------------------------------------------
global _dos_int21
_dos_int21:
        ; void dos_int21(frame *f)  with frame = {ax,bx,cx,dx,si,di,es,flags}
        ;                                            +0 +2 +4 +6 +8 +10 +12 +14
        ; Everything is kept on the stack: no data of our own, so this works
        ; both in a DGROUP based .EXE and in the single-segment .SYS.
        push    bp
        mov     bp,sp
        push    si
        push    di
        push    es
        push    ds
        ; the frame pointer stays at [bp+4] (SS relative) for the whole run:
        ; nothing below pops the caller's argument
        mov     bx,[bp+4]
        mov     ax,[bx+0]
        mov     cx,[bx+4]
        mov     dx,[bx+6]
        mov     si,[bx+8]
        mov     di,[bx+10]
        mov     es,[bx+12]
        mov     bx,[bx+2]
        int     0x21
        pushf
        push    ax
        push    bx
        push    cx
        push    dx
        mov     bx,[bp+4]               ; frame
        pop     dx
        mov     [bx+6],dx
        pop     cx
        mov     [bx+4],cx
        pop     ax                      ; returned bx
        mov     [bx+2],ax
        pop     ax                      ; returned ax
        mov     [bx+0],ax
        pop     ax                      ; flags
        mov     [bx+14],ax
        mov     [bx+8],si
        mov     [bx+10],di
        mov     ax,es
        mov     [bx+12],ax
        pop     ds
        pop     es
        pop     di
        pop     si
        mov     sp,bp
        pop     bp
        ret

global _dos_int60
_dos_int60:
        ; void dos_int60(frame *f)  with frame = {ax,bx,cx,dx,si,di,es,flags}
        ;                                            +0 +2 +4 +6 +8 +10 +12 +14
        ; Everything is kept on the stack: no data of our own, so this works
        ; both in a DGROUP based .EXE and in the single-segment .SYS.
        push    bp
        mov     bp,sp
        push    si
        push    di
        push    es
        push    ds
        ; the frame pointer stays at [bp+4] (SS relative) for the whole run:
        ; nothing below pops the caller's argument
        mov     bx,[bp+4]
        mov     ax,[bx+0]
        mov     cx,[bx+4]
        mov     dx,[bx+6]
        mov     si,[bx+8]
        mov     di,[bx+10]
        mov     es,[bx+12]
        mov     bx,[bx+2]
        int     0x60
        pushf
        push    ax
        push    bx
        push    cx
        push    dx
        mov     bx,[bp+4]               ; frame
        pop     dx
        mov     [bx+6],dx
        pop     cx
        mov     [bx+4],cx
        pop     ax                      ; returned bx
        mov     [bx+2],ax
        pop     ax                      ; returned ax
        mov     [bx+0],ax
        pop     ax                      ; flags
        mov     [bx+14],ax
        mov     [bx+8],si
        mov     [bx+10],di
        mov     ax,es
        mov     [bx+12],ax
        pop     ds
        pop     es
        pop     di
        pop     si
        mov     sp,bp
        pop     bp
        ret

; ------------------------------------------------------------------------
; void *memcpy_near(void *d, const void *s, unsigned n)  (near, DS based)
; ------------------------------------------------------------------------
; ------------------------------------------------------------------------
; The 32-bit helpers the Watcom compiler calls when it cannot use a shift.
;
; A 16-bit Watcom build keeps a 32-bit value in a register *pair* (DX:AX, or
; CX:BX for the second one), and for a multiplication or a division it calls
; into its support library with those pairs as arguments.  The drivers here
; link no C library on purpose (-zl), so the two that the FAT synthesis and
; the queue arithmetic actually reach are implemented here - on a 386 the
; hardware does the work, so each one is a few instructions.
;
; The convention is Watcom's own (16-bit registers, 32-bit operands):
;   __U4M  DX:AX * CX:BX -> DX:AX              (unsigned multiply)
;   __U4D  DX:AX / CX:BX -> DX:AX, CX:BX (rem) (unsigned divide)
;   __I4M  the same, signed
;   __I4D  the same, signed
; ------------------------------------------------------------------------
global __U4M
__U4M:
        push    dx
        push    ax
        pop     eax                     ; the first operand (DX:AX)
        push    cx
        push    bx
        pop     ebx                     ; the second (CX:BX)
        mul     ebx
        mov     edx, eax
        shr     edx, 16                 ; the answer is the low 32 bits
        ret

global __I4M
__I4M:
        push    dx
        push    ax
        pop     eax
        push    cx
        push    bx
        pop     ebx
        imul    ebx
        mov     edx, eax
        shr     edx, 16
        ret

global __U4D
__U4D:
        push    dx
        push    ax
        pop     eax                     ; the dividend
        push    cx
        push    bx
        pop     ebx                     ; the divisor
        xor     edx, edx
        div     ebx                     ; EAX quotient, EDX remainder
        mov     ebx, edx
        mov     edx, eax
        shr     edx, 16                 ; DX:AX = the quotient
        mov     ecx, ebx
        shr     ecx, 16                 ; CX:BX = the remainder
        ret

global __I4D
__I4D:
        push    dx
        push    ax
        pop     eax
        push    cx
        push    bx
        pop     ebx
        cdq                             ; sign-extend the dividend into EDX
        idiv    ebx
        mov     ebx, edx
        mov     edx, eax
        sar     edx, 16
        mov     ecx, ebx
        sar     ecx, 16
        ret


global _memcpy_near
_memcpy_near:
        push    bp
        mov     bp,sp
        push    si
        push    di
        push    ds
        pop     es
        mov     di,[bp+4]
        mov     si,[bp+6]
        mov     cx,[bp+8]
        rep     movsb
        mov     ax,[bp+4]
        pop     di
        pop     si
        pop     bp
        ret

global _memset_near
_memset_near:
        push    bp
        mov     bp,sp
        push    di
        push    ds
        pop     es
        mov     di,[bp+4]
        mov     al,[bp+6]
        mov     cx,[bp+8]
        rep     stosb
        mov     ax,[bp+4]
        pop     di
        pop     bp
        ret

; ------------------------------------------------------------------------
; void delay_io(unsigned loops)   - short calibrated-ish busy wait
; ------------------------------------------------------------------------
global _delay_io
_delay_io:
        push    bp
        mov     bp,sp
        push    cx
        mov     cx,[bp+4]
.dl_loop:
        test    cx,cx
        jz      .dl_done
        in      al,0x80         ; ~1us on a classic PC
        dec     cx
        jmp     .dl_loop
.dl_done:
        pop     cx
        pop     bp
        ret

segment _TEXT ends

; scratch for the register-frame INT 21h helper: these must be in the data
; group (DS relative), not in the code segment

