/* SPDX-License-Identifier: BSD-3-Clause
 * Platform glue shared by the DOS test program and the OS/2 driver (Open Watcom, 16-bit, 386 code). */
#ifndef PLAT_H
#define PLAT_H

typedef unsigned char  u8;
typedef unsigned short u16;
typedef unsigned long  u32;

#include <conio.h>      /* inp/outp/inpw/outpw (intrinsics with -oi) */

#define inb(p)      ((u8)inp(p))
#define outb(p, v)  outp((p), (v))
#define inw(p)      ((u16)inpw(p))
#define outw(p, v)  outpw((p), (v))

/* rep insw / rep outsw to and from a far buffer */
void insw_far(u16 port, void __far *buf, u16 words);
#pragma aux insw_far = \
    "push di" "mov di, ax" "rep insw" "pop di" \
    __parm [__dx] [__es __ax] [__cx] __modify [__cx]
void outsw_far(u16 port, const void __far *buf, u16 words);
#pragma aux outsw_far = \
    "push ds" "push si" "mov si, ax" "mov ds, bx" "rep outsw" "pop si" "pop ds" \
    __parm [__dx] [__bx __ax] [__cx] __modify [__cx]

void fmemcpy(void __far *d, const void __far *s, u16 n);
void fmemset(void __far *d, u8 v, u16 n);
int  fmemcmp(const void __far *a, const void __far *b, u16 n);

/* time: PIT channel 0 based, works before and after the OS takes over the timer */
void delay_us(u32 us);
#define delay_ms(ms) delay_us((u32)(ms) * 1000UL)

/* debug log (DOS: printf; OS/2: ring buffer + init-time screen) */
void dlog(const char *fmt, ...);

#endif
