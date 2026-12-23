/* SPDX-License-Identifier: BSD-3-Clause */
#include "plat.h"

void fmemcpy(void __far *d, const void __far *s, u16 n)
{
    u8 __far *dd = d;
    const u8 __far *ss = s;
    while (n--) *dd++ = *ss++;
}

void fmemset(void __far *d, u8 v, u16 n)
{
    u8 __far *dd = d;
    while (n--) *dd++ = v;
}

int fmemcmp(const void __far *a, const void __far *b, u16 n)
{
    const u8 __far *x = a, __far *y = b;
    for (; n; n--, x++, y++) if (*x != *y) return *x - *y;
    return 0;
}

/* PIT channel 0 counts down at 1.193182 MHz. In mode 3 (DOS) it steps by 2 per clock, in mode 2 by 1:
   treating every step as half a clock can only make delays longer, never shorter. A wrap counts as
   reaching zero only, which also only lengthens the delay. Works whatever reload value the OS uses. */
/* latch + two reads must not be split by an interrupt whose handler (the kernel's clock) also reads the PIT:
   that leaves the counter's byte flip-flop out of step for both sides */
static u16 pit_read(void)
{
    u16 lo, hi, f;
    _asm {
        pushf
        pop ax
        mov f, ax
        cli
    }
    outb(0x43, 0x00);
    lo = inb(0x40);
    hi = inb(0x40);
    if (f & 0x200) { _asm { sti } }
    return lo | (hi << 8);
}

void delay_us(u32 us)
{
    u32 need = us * 2UL + us / 5UL;     /* 2.39 steps per us in mode 3 */
    u32 got = 0;
    u16 last = pit_read(), now;
    while (got < need) {
        now = pit_read();
        if (now <= last) got += last - now;
        else got += last;               /* wrapped */
        last = now;
    }
}
