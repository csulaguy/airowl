/* SPDX-License-Identifier: BSD-3-Clause
 * Intel 82365SL-compatible socket controller (register names as in Linux's i82365.h). */
#include "pcic.h"

#define I365_IDENT      0x00
#define I365_STATUS     0x01    /* bits 2-3 card detect, bit 5 ready, bit 6 power on */
#define I365_POWER      0x02
#define I365_INTCTL     0x03
#define I365_CSC        0x04
#define I365_CSCINT     0x05
#define I365_ADDRWIN    0x06
#define I365_IOCTL      0x07
#define I365_IO0_START  0x08
#define I365_IO0_STOP   0x0a
#define I365_MEM0       0x10

#define I365_PWR_OUT    0x80
#define I365_PWR_NORESET 0x40
#define I365_PWR_AUTO   0x20
#define I365_VCC_5V     0x10
#define I365_VPP1_5V    0x01
#define I365_PC_RESET   0x40    /* 0 = card held in reset */
#define I365_PC_IOCARD  0x20
#define I365_ENA_IO0    0x40
#define I365_ENA_MEM0   0x01
#define I365_CS_DETECT  0x0C
#define I365_CS_READY   0x20
#define I365_CS_POWERON 0x40

u8 pcic_rd(PCIC *p, u8 reg)
{
    outb(p->port, (u8)(p->sock * 0x40 + reg));
    return inb(p->port + 1);
}

void pcic_wr(PCIC *p, u8 reg, u8 v)
{
    outb(p->port, (u8)(p->sock * 0x40 + reg));
    outb(p->port + 1, v);
}

int pcic_detect(PCIC *p)
{
    u8 id = pcic_rd(p, I365_IDENT);
    p->rev = id;
    /* 82365SL A/B/DF = 82h-84h, compatibles report the same (some set bit 4 in the low nibble) */
    if ((id & 0xC0) != 0x80) return -1;
    return 0;
}

int pcic_card_present(PCIC *p)
{
    return (pcic_rd(p, I365_STATUS) & I365_CS_DETECT) == I365_CS_DETECT;
}

int pcic_adopt(PCIC *p)
{
    u8 st = pcic_rd(p, I365_STATUS), ic = pcic_rd(p, I365_INTCTL), win = pcic_rd(p, I365_ADDRWIN);
    u16 start;
    if (!(st & I365_CS_POWERON) || !(ic & I365_PC_IOCARD) || !(ic & I365_PC_RESET) || !(win & I365_ENA_IO0))
        return -1;
    start = pcic_rd(p, I365_IO0_START) | (pcic_rd(p, I365_IO0_START + 1) << 8);
    if (start < 0x100) return -1;
    p->iobase = start;
    p->irq = ic & 0x0F;
    p->adopted = 1;
    return 0;
}

int pcic_power_up(PCIC *p)
{
    int i;
    pcic_wr(p, I365_CSCINT, 0);                 /* no status-change interrupts from us */
    pcic_wr(p, I365_ADDRWIN, 0);
    pcic_wr(p, I365_INTCTL, 0);                 /* memory card, reset asserted */
    pcic_wr(p, I365_POWER, 0);
    delay_ms(100);
    pcic_wr(p, I365_POWER, I365_VCC_5V | I365_VPP1_5V);
    delay_ms(20);
    pcic_wr(p, I365_POWER, I365_PWR_OUT | I365_VCC_5V | I365_VPP1_5V);
    delay_ms(300);                              /* power settle */
    pcic_wr(p, I365_INTCTL, 0);                 /* reset pulse */
    delay_ms(20);
    pcic_wr(p, I365_INTCTL, I365_PC_RESET);
    for (i = 0; i < 400; i++) {                 /* up to 4 s for READY */
        delay_ms(10);
        if (pcic_rd(p, I365_STATUS) & I365_CS_READY) return 0;
    }
    return -1;
}

static int map_attr_at(PCIC *p, int on, u16 cardpage)
{
    u16 s = (u16)(p->memwin >> 12), off;
    u8 w = pcic_rd(p, I365_ADDRWIN);
    if (!on) {
        pcic_wr(p, I365_ADDRWIN, w & ~I365_ENA_MEM0);
        return 0;
    }
    pcic_wr(p, I365_ADDRWIN, w & ~I365_ENA_MEM0);
    off = (u16)(cardpage - s) & 0x3FFF;             /* card address cardpage * 4 KB */
    pcic_wr(p, I365_MEM0 + 0, (u8)s);               /* start, 8-bit, no zero wait */
    pcic_wr(p, I365_MEM0 + 1, (u8)((s >> 8) & 0x0F));
    pcic_wr(p, I365_MEM0 + 2, (u8)s);               /* stop = same 4 KB page */
    pcic_wr(p, I365_MEM0 + 3, (u8)(((s >> 8) & 0x0F) | 0x40));    /* 1 wait state */
    pcic_wr(p, I365_MEM0 + 4, (u8)off);
    pcic_wr(p, I365_MEM0 + 5, (u8)(((off >> 8) & 0x3F) | 0x40));  /* REG: attribute memory */
    pcic_wr(p, I365_ADDRWIN, w | I365_ENA_MEM0);
    delay_ms(2);
    return 0;
}

int pcic_map_attr(PCIC *p, int on) { return map_attr_at(p, on, 0); }

/* attribute memory: tuple bytes live at even addresses */
#define A(o) (p->attr[(u16)(o) * 2])

int pcic_read_cis(PCIC *p)
{
    u16 o = 0;
    int n = 0, gotcfg = 0, gotent = 0;
    p->manf = p->card = 0;
    p->cor = 0;
    p->cfgidx = 1;
    while (o < 1000 && n++ < 64) {
        u8 code = A(o), link;
        if (code == 0xFF) break;                    /* end of chain */
        if (code == 0x00) { o++; continue; }        /* null tuple */
        link = A(o + 1);
        if (p->verbose) {
            static const char *const nm[] = { "device", "checksum", "long link", "config", "config entry",
                "version 1", "manufacturer", "function id", "function ext", "other" };
            int k = code == 0x01 ? 0 : code == 0x10 ? 1 : code == 0x11 || code == 0x12 ? 2 : code == 0x1A ? 3 :
                    code == 0x1B ? 4 : code == 0x15 ? 5 : code == 0x20 ? 6 : code == 0x21 ? 7 : code == 0x22 ? 8 : 9;
            if (code == 0x15 && link > 4) {
                char t[48];
                u16 j, q = 0;
                for (j = 4; j < link && q < sizeof(t) - 1; j++) { u8 c = A(o + 2 + j); if (c == 0xFF) break; t[q++] = c ? c : '/'; }
                t[q] = 0;
                dlog("  CIS %02x %s (%u bytes) \"%s\"", code, nm[k], link, t);
            } else dlog("  CIS %02x %s (%u bytes)", code, nm[k], link);
        }
        if (code == 0x20 && link >= 4) {            /* CISTPL_MANFID */
            p->manf = A(o + 2) | (A(o + 3) << 8);
            p->card = A(o + 4) | (A(o + 5) << 8);
        } else if (code == 0x1A && !gotcfg) {       /* CISTPL_CONFIG */
            u8 sz = A(o + 2), rasz = (sz & 3) + 1, i;
            u32 base = 0;
            for (i = 0; i < rasz && i < 4; i++) base |= (u32)A(o + 4 + i) << (8 * i);
            p->cor = (u16)base;
            gotcfg = 1;
        } else if (code == 0x1B && !gotent) {       /* CISTPL_CFTABLE_ENTRY: first non-zero index */
            u8 idx = A(o + 2) & 0x3F;
            if (idx) { p->cfgidx = idx; gotent = 1; }
        }
        if (link == 0xFF) break;
        o += 2 + link;
    }
    return gotcfg ? 0 : -1;
}

int pcic_configure(PCIC *p)
{
    u16 stop = p->iobase + 63;
    u8 w;
    pcic_wr(p, I365_IO0_START, (u8)p->iobase);
    pcic_wr(p, I365_IO0_START + 1, (u8)(p->iobase >> 8));
    pcic_wr(p, I365_IO0_STOP, (u8)stop);
    pcic_wr(p, I365_IO0_STOP + 1, (u8)(stop >> 8));
    pcic_wr(p, I365_IOCTL, (pcic_rd(p, I365_IOCTL) & 0xF0) | 0x03);  /* 16-bit, size from IOCS16 */
    /* COR: config index, level-mode interrupts */
    if (p->attr) {                                  /* the COR address is a byte address */
        map_attr_at(p, 1, p->cor >> 12);
        p->attr[p->cor & 0x0FFF] = (u8)(p->cfgidx | 0x40);
        delay_ms(5);
        map_attr_at(p, 0, 0);
    }
    delay_ms(5);
    w = pcic_rd(p, I365_ADDRWIN);
    pcic_wr(p, I365_ADDRWIN, w | I365_ENA_IO0);
    pcic_wr(p, I365_INTCTL, I365_PC_RESET | I365_PC_IOCARD | (p->irq & 0x0F));
    delay_ms(5);
    return 0;
}

void pcic_irq(PCIC *p, u8 irq)
{
    p->irq = irq;
    pcic_wr(p, I365_INTCTL, I365_PC_RESET | I365_PC_IOCARD | (irq & 0x0F));
}

void pcic_iowin(PCIC *p, int on)
{
    u8 w = pcic_rd(p, I365_ADDRWIN);
    pcic_wr(p, I365_ADDRWIN, on ? (w | I365_ENA_IO0) : (w & ~I365_ENA_IO0));
}
