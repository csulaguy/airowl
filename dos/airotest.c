/* SPDX-License-Identifier: BSD-3-Clause
 * AIROTEST: bring up a Cisco Aironet 340/350 PC Card on an 82365-type socket without Card Services,
 * associate, and show the link and received traffic. Same card and socket code as the OS/2 driver.
 *   AIROTEST [/IO=140] [/IRQ=0] [/SOCK=n] [/MEM=D000] [/SSID=name] [/WEP=hexkey] [/SHARED] [/TIME=20]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <dos.h>
#include <i86.h>
#include "../src/airo.h"
#include "../src/pcic.h"

void dlog(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    printf("  ");
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
}

static AIRO a;
static PCIC p;
static StatusRid st;
static u8 frame[1600];

static int hexkey(const char *s, u8 *out)
{
    int n = 0;
    while (s[0] && s[1] && n < 13) {
        unsigned v;
        if (sscanf(s, "%2x", &v) != 1) return -1;
        out[n++] = (u8)v;
        s += 2;
    }
    return (n == 5 || n == 13) ? n : -1;
}

static const char *linkname(u16 s)
{
    if (s == LINK_ASSOC) return "associated";
    if (s == LINK_REASSOC) return "reassociated";
    if ((s & 0xFF00) == 0x8000) return "lost sync";
    if ((s & 0xFF00) == 0x8100) return "deauthenticated";
    if ((s & 0xFF00) == 0x8200) return "disassociated";
    if ((s & 0xFF00) == 0x8400) return "association failed";
    if ((s & 0xFF00) == 0x0300) return "authentication failed";
    return "searching";
}

static int parseip(const char *s, u8 *ip)
{
    int i;
    for (i = 0; i < 4; i++) {
        char *e;
        unsigned long v = strtoul(s, &e, 10);
        if (e == s || v > 255 || (i < 3 && *e != '.')) return -1;
        ip[i] = (u8)v;
        s = e + 1;
    }
    return 0;
}

static u8 myip[4], arpip[4], doarp;
static u8 txf[60];

/* who-has arpip tell myip, broadcast */
static void send_arp(void)
{
    int idx, k;
    memset(txf, 0, sizeof(txf));
    memset(txf, 0xFF, 6);
    memcpy(txf + 6, a.mac, 6);
    txf[12] = 0x08; txf[13] = 0x06;
    txf[14] = 0; txf[15] = 1; txf[16] = 8; txf[17] = 0; txf[18] = 6; txf[19] = 4; txf[20] = 0; txf[21] = 1;
    memcpy(txf + 22, a.mac, 6);
    memcpy(txf + 28, myip, 4);
    memcpy(txf + 38, arpip, 4);
    for (k = 0; k < 1000 && (idx = airo_tx_begin(&a, 60)) == -1; k++) {
        u16 ev = airo_events(&a);
        if (ev & (EV_TX | EV_TXEXC | EV_TXCPY)) (void)airo_txdone(&a, ev);
        delay_us(100);
    }
    if (idx < 0) { printf("tx: no free transmit buffer (%d)\n", idx); return; }
    airo_tx_put(&a, txf, 60);
    if (airo_tx_end(&a, idx)) printf("tx: transmit command failed, status %04X\n", a.lasterr);
    else printf("tx: ARP who-has %u.%u.%u.%u sent\n", arpip[0], arpip[1], arpip[2], arpip[3]);
}

static unsigned long ticks(void) { return *(volatile unsigned long __far *)MK_FP(0x40, 0x6C); }

int main(int argc, char **argv)
{
    int i, s, found = -1, secs = 20;
    u16 mem = 0xD000;
    unsigned long t0, rx = 0, rxb = 0, bc = 0;
    u16 last = 0xFFFF;
    int arpsent = 0, arpok = 0;
    unsigned long lastarp = 0, txok = 0;

    p.port = 0x3E0;
    p.iobase = 0x140;
    p.irq = 0;
    a.wepidx = 0;
    for (i = 1; i < argc; i++) {
        char *q = argv[i];
        if (*q == '/' || *q == '-') q++;
        if (!strnicmp(q, "IO=", 3)) p.iobase = (u16)strtoul(q + 3, 0, 16);
        else if (!strnicmp(q, "IRQ=", 4)) p.irq = (u8)atoi(q + 4);
        else if (!strnicmp(q, "SOCK=", 5)) found = atoi(q + 5);
        else if (!strnicmp(q, "MEM=", 4)) mem = (u16)strtoul(q + 4, 0, 16);
        else if (!strnicmp(q, "SSID=", 5)) { strncpy(a.ssid, q + 5, 32); a.ssid[32] = 0; }
        else if (!strnicmp(q, "WEP=", 4)) {
            int n = hexkey(q + 4, a.wepkey[0]);
            if (n < 0) { printf("WEP key must be 10 or 26 hex digits\n"); return 1; }
            a.weplen[0] = (u8)n;
        }
        else if (!strnicmp(q, "SHARED", 6)) a.wepshared = 1;
        else if (!strnicmp(q, "TIME=", 5)) secs = atoi(q + 5);
        else if (!strnicmp(q, "MYIP=", 5)) { if (parseip(q + 5, myip)) { printf("bad /MYIP\n"); return 1; } }
        else if (!strnicmp(q, "ARP=", 4)) { if (parseip(q + 4, arpip)) { printf("bad /ARP\n"); return 1; } doarp = 1; }
        else { printf("AIROTEST [/IO=140] [/IRQ=0] [/SOCK=n] [/MEM=D000] [/SSID=name] [/WEP=hex] [/SHARED] [/TIME=20] [/ARP=ip /MYIP=ip]\n"); return 1; }
    }
    p.memwin = (u32)mem << 4;
    p.attr = MK_FP(mem, 0);

    printf("AIROTEST 0.5 - Aironet 340/350 bring-up without Card Services\n");
    p.sock = 0;
    p.verbose = a.verbose = 1;
    if (pcic_detect(&p)) { printf("no 82365-type controller at 3E0h (ID %02X)\n", p.rev); return 2; }
    printf("controller ID %02X\n", p.rev);
    for (s = 0; s < 4; s++) {
        p.sock = (u8)s;
        if (pcic_detect(&p)) continue;
        printf("socket %d: %s, status %02X power %02X intctl %02X windows %02X\n", s,
               pcic_card_present(&p) ? "card" : "empty", pcic_rd(&p, 1), pcic_rd(&p, 2),
               pcic_rd(&p, 3), pcic_rd(&p, 6));
        if (found < 0 && pcic_card_present(&p)) found = s;
    }
    if (found < 0) { printf("no card\n"); return 2; }
    p.sock = (u8)found;

    if (pcic_adopt(&p) == 0) {
        printf("socket %d already configured: I/O %Xh IRQ %d (using it as is)\n", found, p.iobase, p.irq);
    } else {
        printf("socket %d: powering up\n", found);
        if (pcic_power_up(&p)) { printf("card never became ready (status %02X)\n", pcic_rd(&p, 1)); return 3; }
        pcic_map_attr(&p, 1);
        i = pcic_read_cis(&p);
        printf("CIS: manufacturer %04X card %04X, COR at %Xh, config index %d%s\n",
               p.manf, p.card, p.cor, p.cfgidx, i ? " (no CONFIG tuple!)" : "");
        pcic_map_attr(&p, 0);
        if (p.manf != 0x015F) printf("warning: not an Aironet/Cisco card\n");
        pcic_configure(&p);
        printf("I/O %Xh-%Xh, IRQ %d%s\n", p.iobase, p.iobase + 63, p.irq, p.irq ? "" : " (polled)");
    }

    a.io = p.iobase;
    if (inw(a.io + A_EVSTAT) == 0xFFFF && inw(a.io + A_COMMAND) == 0xFFFF) {
        printf("nothing answers at %Xh: I/O window not working\n", a.io);
        return 4;
    }
    printf("initializing card\n");
    if ((i = airo_init(&a)) != 0) { printf("card init failed (%d, last status %04X)\n", i, a.lasterr); return 5; }
    printf("MAC %02X:%02X:%02X:%02X:%02X:%02X, SSID \"%s\", %s\n", a.mac[0], a.mac[1], a.mac[2],
           a.mac[3], a.mac[4], a.mac[5], a.ssid[0] ? a.ssid : "(card default)",
           a.weplen[0] ? (a.weplen[0] == 5 ? "WEP 40" : "WEP 104") : "no encryption");

    if (doarp && !myip[0]) { printf("/ARP needs /MYIP= (a free address on that LAN)\n"); return 1; }
    printf("listening %d s (ESC stops)\n", secs);
    t0 = ticks();
    while ((ticks() - t0) < (unsigned long)secs * 182UL / 10UL) {
        u16 ev = airo_events(&a);
        if (a.linkstat != last) {
            last = a.linkstat;
            printf("link %04X %s\n", last, linkname(last));
            if (last == LINK_ASSOC || last == LINK_REASSOC) {
                if (airo_status(&a, &st) == 0)
                    printf("  SSID \"%.*s\" AP \"%.16s\" BSSID %02X:%02X:%02X:%02X:%02X:%02X channel %u signal %u\n",
                           st.SSIDlen > 32 ? 32 : st.SSIDlen, st.SSID, st.apName,
                           st.bssid[0][0], st.bssid[0][1], st.bssid[0][2], st.bssid[0][3], st.bssid[0][4],
                           st.bssid[0][5], st.channel, st.normalizedSignalStrength);
            }
        }
        if (doarp && (last == LINK_ASSOC || last == LINK_REASSOC) && arpsent < 5 &&
            ticks() - lastarp >= 36) { lastarp = ticks(); arpsent++; send_arp(); }
        if (ev & EV_RX) {
            u16 len = airo_rx_len(&a);
            if (len && len <= sizeof(frame)) {
                airo_rx_read(&a, frame, len);
                rx++; rxb += len;
                if (frame[0] == 0xFF) bc++;
                if (doarp && frame[12] == 8 && frame[13] == 6 && frame[21] == 2 && !memcmp(frame + 28, arpip, 4)) {
                    arpok++;
                    printf("rx: ARP REPLY %u.%u.%u.%u is at %02X:%02X:%02X:%02X:%02X:%02X  <-- transmit and receive work\n",
                           arpip[0], arpip[1], arpip[2], arpip[3], frame[22], frame[23], frame[24], frame[25], frame[26], frame[27]);
                }
                if (rx <= 5) printf("rx %u bytes from %02X:%02X:%02X:%02X:%02X:%02X type %02X%02X\n", len,
                                    frame[6], frame[7], frame[8], frame[9], frame[10], frame[11], frame[12], frame[13]);
            }
            airo_rx_done(&a);
        }
        if (ev & (EV_TX | EV_TXEXC | EV_TXCPY)) {
            u16 ts = airo_txdone(&a, ev);
            if (ev & EV_TX) txok++;
            if (ts) printf("tx: card says transmit FAILED, status %04X\n", ts);
        }
        if (kbhit() && getch() == 27) break;
    }
    printf("received %lu frames (%lu broadcast), %lu bytes\n", rx, bc, rxb);
    if (doarp) printf("ARP: %d sent, %lu confirmed sent by the card, %d replies\n", arpsent, txok, arpok);
    return 0;
}
