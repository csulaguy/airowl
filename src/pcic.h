/* SPDX-License-Identifier: BSD-3-Clause
 * Intel 82365SL-compatible PC Card socket controller: just enough to bring up one I/O card
 * without Card Services. */
#ifndef PCIC_H
#define PCIC_H
#include "plat.h"

typedef struct {
    u16 port;           /* index port, 3E0h */
    u8  sock;           /* 0..3 */
    u16 iobase;         /* card I/O window (64 bytes) */
    u8  irq;            /* 0 = none (polled) */
    u32 memwin;         /* physical address of a free 4 KB hole for attribute memory, e.g. D0000h */
    u8 __far *attr;     /* that window, mapped by the caller */
    u16 manf, card;     /* from the CIS */
    u16 cor;            /* configuration option register offset */
    u8  cfgidx;         /* configuration index written to the COR */
    u8  rev;            /* controller ID/revision register */
    u8  adopted;        /* card was already configured by someone else */
    u8  verbose;
} PCIC;

u8   pcic_rd(PCIC *p, u8 reg);
void pcic_wr(PCIC *p, u8 reg, u8 v);
int  pcic_detect(PCIC *p);              /* 0 if an 82365-type controller answers */
int  pcic_card_present(PCIC *p);
int  pcic_adopt(PCIC *p);               /* card already powered with an I/O window: take it as is */
int  pcic_power_up(PCIC *p);            /* power, reset, wait for ready */
int  pcic_map_attr(PCIC *p, int on);    /* attribute memory window at memwin */
int  pcic_read_cis(PCIC *p);            /* manf/card id, COR address, first config index */
int  pcic_configure(PCIC *p);           /* I/O window, IRQ steering, COR */
void pcic_irq(PCIC *p, u8 irq);         /* change the steered IRQ (0 = off) */
void pcic_iowin(PCIC *p, int on);       /* I/O window 0 on/off */

#endif
