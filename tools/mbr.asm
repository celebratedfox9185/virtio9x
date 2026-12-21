; ------------------------------------------------------------------------
; mbr.asm - the boot code our test images were missing.
;
; The images are partitioned on the host (the installer then only has to copy
; files), but a partition table alone is not a bootable disk: FDISK would have
; written this little loader.  It finds the active partition, reads its first
; sector with the INT 13h LBA extensions and jumps to it.
;
; The first 446 bytes are code; the partition table at 0x1BE and the 0xAA55
; signature are left untouched (the image builder writes those).
; ------------------------------------------------------------------------
        bits 16
        org     0x7C00

start:
        cli
        xor     ax,ax
        mov     ss,ax
        mov     sp,0x7C00
        sti
        mov     ds,ax
        mov     es,ax

        mov     si,0x7C00+0x1BE        ; partition table
        mov     cx,4
.scan:
        cmp     byte [si],0x80          ; active?
        je      .found
        add     si,16
        loop    .scan
        jmp     .fail

.found:
        mov     eax,[si+8]              ; start LBA of that partition
        mov     [dap_lba],eax
        mov     si,dap
        mov     ah,0x42                 ; extended read
        mov     dl,0x80
        int     0x13
        jc      .fail
        cmp     word [0x7DFE],0xAA55    ; boot sector signature
        jne     .fail
        jmp     0x0000:0x7C00

.fail:
        mov     si,msg
.next:
        lodsb
        or      al,al
        jz      .halt
        mov     ah,0x0E
        mov     bx,0x0007
        int     0x10
        jmp     .next
.halt:
        hlt
        jmp     .halt

msg:    db      'No active partition',13,10,0

dap:    db      16,0
        dw      1                       ; one sector
        dw      0x7C00,0                ; buffer
dap_lba:
        dq      0                       ; patched with the partition's LBA

        times   446-($-$$) db 0         ; partition table follows in the image
