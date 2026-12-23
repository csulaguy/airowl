; SPDX-License-Identifier: BSD-3-Clause
; OWLCS.SYS: device header (first thing in the first data segment) and the far entry points:
; strategy, the Card Services IDC entry (PCMCIA$), the timer, and the client callback trampoline.

.386p

DGROUP  group _DATA, CONST, CONST2, _BSS

_DATA   segment word public use16 'DATA'
        public  _devhdr, _ret_dx
_devhdr dd      -1                      ; next driver
        dw      0D880h                  ; character device, IDC, shared, open/close, OS/2 (level 1): as IBM's PCMCIA.SYS
        dw      offset _TEXT:strat_entry
        dw      offset _TEXT:idc_entry  ; protect-mode Card Services entry
        db      'PCMCIA$ '
        dw      0, 0, 0, 0
_ret_dx dw      0
_ret_ax dw      0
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
        extrn   _timer_c:near
        extrn   _cs_main:near
        public  _timer_entry, _cb_call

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

; Card Services: AH = AFh, AL = function, DX = handle, ES:BX = arguments, CX = their length,
; DI:SI = callback (RegisterClient). Returns AX = status (CF set if not 0), DX = handle where one comes back.
; Every other register, the 32-bit halves and FS/GS included, comes back as it went in.
idc_entry proc far
        push    ds
        push    es
        push    fs
        push    gs
        pushad
        push    es                      ; cs_main(si, di, ax, dx, cx, arg)
        push    bx
        push    cx
        push    dx
        push    ax
        push    di
        push    si
        mov     ax, DGROUP
        mov     ds, ax
        call    _cs_main
        add     sp, 14
        mov     _ret_ax, ax
        popad
        mov     ax, _ret_ax
        mov     dx, _ret_dx
        pop     gs
        pop     fs
        pop     es
        pop     ds
        or      ax, ax
        jz      idc_ok
        stc
        retf
idc_ok: clc
        retf
idc_entry endp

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

; cb_call(off, sel, event, socket, info, di, ds, si): call a client's callback the way IBM's Card Services
; does: AL = event, CX = socket, DX = info, DI/DS/SI = client data words 0/1/2, ES = our data, BX = 0
_cb_call proc near
        push    bp
        mov     bp, sp
        push    ds
        push    es
        push    fs
        push    gs
        pushad
        push    word ptr [bp+6]         ; callback selector
        push    word ptr [bp+4]         ; callback offset
        mov     ax, ds
        mov     es, ax
        mov     ax, [bp+8]
        mov     cx, [bp+10]
        mov     dx, [bp+12]
        mov     di, [bp+14]
        mov     si, [bp+18]
        xor     bx, bx
        mov     ds, [bp+16]
        mov     bp, sp
        call    dword ptr ss:[bp]
        add     sp, 4
        popad
        pop     gs
        pop     fs
        pop     es
        pop     ds
        pop     bp
        ret
_cb_call endp

_TEXT   ends
        end
