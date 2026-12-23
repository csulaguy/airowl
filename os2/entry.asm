; SPDX-License-Identifier: BSD-3-Clause
; AIROWL.OS2: device header (must be the first thing in the first data segment) and the far entry
; points the kernel calls: strategy, interrupt, timer.

.386p

DGROUP  group _DATA, CONST, CONST2, _BSS

_DATA   segment word public use16 'DATA'
        public  _devhdr
_devhdr dd      -1                      ; next driver
        dw      8880h                   ; character device, open/close, OS/2 (level 1)
        dw      offset _TEXT:strat_entry
        dw      0                       ; no IDC
        db      'AIROWL$ '
        dw      0, 0, 0, 0
        public  _cs_entry, _cs_dx, _cs_cf
_cs_entry dd    0                       ; PCMCIA$ protect-mode IDC entry
_cs_dx  dw      0
_cs_cf  dw      0
_cs_ax  dw      0
_DATA   ends
CONST   segment word public use16 'DATA'
CONST   ends
CONST2  segment word public use16 'DATA'
CONST2  ends
_BSS    segment word public use16 'BSS'
_BSS    ends

_TEXT   segment word public use16 'CODE'
        assume  cs:_TEXT, ds:DGROUP

        extrn   _strat_c:near
        extrn   _irq_c:near
        extrn   _timer_c:near
        extrn   _cscb_c:near
        public  _irq_entry, _timer_entry, _cs_call_raw, _cs_cb_entry

; ES:BX = request packet
strat_entry proc far
        push    ds
        push    es
        push    fs
        push    gs
        pushad
        mov     ax, DGROUP
        mov     ds, ax
        push    es
        push    bx
        call    _strat_c
        add     sp, 4
        popad
        pop     gs
        pop     fs
        pop     es
        pop     ds
        retf
strat_entry endp

; returns CF clear: interrupt was ours
_irq_entry proc far
        push    ds
        push    es
        push    fs
        push    gs
        pushad
        mov     ax, DGROUP
        mov     ds, ax
        call    _irq_c
        popad
        pop     gs
        pop     fs
        pop     es
        pop     ds
        clc
        retf
_irq_entry endp

_timer_entry proc far
        push    ds
        push    es
        push    fs
        push    gs
        pushad
        mov     ax, DGROUP
        mov     ds, ax
        call    _timer_c
        popad
        pop     gs
        pop     fs
        pop     es
        pop     ds
        retf
_timer_entry endp

; u16 cs_call(u16 ax, u16 handle, void far *arg, u16 len)   (cdecl, near)
; Card Services through PCMCIA$'s IDC entry, PC Card register binding: AH=AFh AL=function, DX=handle,
; ES:BX=arguments, CX=their length, DI:SI=our callback (RegisterClient). Carry = error, AX = status.
; As 3Com's ELPC3 does it: our own DS on the call; the callee loads its own.
_cs_call_raw proc near
        push    bp
        mov     bp, sp
        push    ds
        push    es
        push    fs
        push    gs
        pushad                          ; IBM's PCMCIA.SYS uses 32-bit registers: keep every one of ours
        mov     si, offset _TEXT:_cs_cb_entry
        mov     di, cs
        les     bx, [bp+8]
        mov     cx, [bp+12]
        mov     dx, [bp+6]
        mov     ax, [bp+4]
        sti
        call    dword ptr ds:_cs_entry
        mov     bx, DGROUP
        mov     ds, bx
        mov     _cs_dx, dx
        sbb     cx, cx
        mov     _cs_cf, cx
        mov     _cs_ax, ax
        popad
        pop     gs
        pop     fs
        pop     es
        pop     ds
        mov     ax, _cs_ax
        pop     bp
        ret
_cs_call_raw endp

; Card Services event callback: AL = event, CX = socket, DX = info
_cs_cb_entry proc far
        push    ds
        push    es
        push    fs
        push    gs
        pushad
        push    es
        push    bx
        mov     bx, DGROUP
        mov     ds, bx
        xor     ah, ah
        push    dx
        push    cx
        push    ax
        call    _cscb_c
        add     sp, 10
        popad
        pop     gs
        pop     fs
        pop     es
        pop     ds
        xor     ax, ax
        clc
        retf
_cs_cb_entry endp

_TEXT   ends
        end
