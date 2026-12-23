/* SPDX-License-Identifier: BSD-3-Clause
 * AIROSTAT: show AIROWL.OS2's link state, counters and log.   AIROSTAT [/LOG] */
#define INCL_DOSFILEMGR
#define INCL_DOSDEVICES
#include <os2.h>
#include <stdio.h>
#include <string.h>

#pragma pack(1)
typedef struct {
    USHORT len; UCHAR mac[6]; USHORT mode, errorCode, sigQuality, SSIDlen;
    char SSID[32]; char apName[16]; UCHAR bssid[4][6];
    USHORT beaconPeriod, dimPeriod, atimDuration, hopPeriod, channelSet, channel, hopsToBackbone,
           apTotalLoad, generatedLoad, accumulatedArl, signalQuality, currentXmitRate,
           apDevExtensions, normalizedSignalStrength, shortPreamble;
    UCHAR apIP[4];
    UCHAR noisePercent, noisedBm, noiseAvePercent, noiseAvedBm, noiseMaxPercent, noiseMaxdBm;
    USHORT load;
    UCHAR carrier[4];
    USHORT assocStatus;
} StatusRid;
typedef struct {
    USHORT ver; UCHAR mac[6];
    USHORT io, irq, sock, linkstat, softver, softsub;
    UCHAR bound, opened, indoff, rsv;
    ULONG rx, rxbytes, rxdrop, tx, txbytes, txfail, lostirq, ints, polls, txexc, rxfilt, txstat;
    StatusRid st;
    USHORT channel, txpower, txlevels[8], sigpct, sigdbm, noisedbm;
    UCHAR rates[8];
    USHORT loghead;
    char log[8192];
} AiroStat;
#pragma pack()

static AiroStat s;

static const char *link(USHORT l)
{
    if (l == 0x0400) return "associated";
    if (l == 0x0600) return "reassociated";
    if ((l & 0xFF00) == 0x8000) return "lost sync";
    if ((l & 0xFF00) == 0x8100) return "deauthenticated";
    if ((l & 0xFF00) == 0x8200) return "disassociated";
    if ((l & 0xFF00) == 0x8400) return "association failed";
    if ((l & 0xFF00) == 0x0300) return "authentication failed (WEP key?)";
    return "searching";
}

int main(int argc, char **argv)
{
    HFILE h;
    USHORT act, i;
    int showlog = argc > 1 && !stricmp(argv[1], "/LOG");
    if (DosOpen("AIROWL$", &h, &act, 0, 0, 1, 0x0042, 0)) { printf("AIROWL.OS2 is not loaded\n"); return 1; }
    if (DosDevIOCtl(&s, 0, 1, 0x91, h)) { printf("status request failed\n"); DosClose(h); return 1; }
    DosClose(h);
    printf("AIROWL %d.%d  MAC %02X:%02X:%02X:%02X:%02X:%02X  I/O %Xh  %s %u  socket %u  firmware %X.%X\n",
           s.ver >> 8, s.ver & 0xFF, s.mac[0], s.mac[1], s.mac[2], s.mac[3], s.mac[4], s.mac[5], s.io,
           s.irq ? "IRQ" : "polled", s.irq, s.sock, s.softver, s.softsub);
    printf("link: %s (%04X)\n", link(s.linkstat), s.linkstat);
    printf("socket: %s%s\n", (s.rsv & 1) ? "through Card Services (PCMCIA.SYS)" : "set up directly (no Card Services)",
           (s.rsv & 2) ? "" : ", NO CARD (removed, suspended or not inserted yet)");
    if (s.st.len) {
        int n = s.st.SSIDlen > 32 ? 32 : s.st.SSIDlen;
        char chs[8];
        if (s.channel) sprintf(chs, "%u", s.channel); else strcpy(chs, "?");
        printf("SSID \"%.*s\"  AP \"%.16s\"  BSSID %02X:%02X:%02X:%02X:%02X:%02X  channel %s  rate %u%s Mb/s\n",
               n, s.st.SSID, s.st.apName, s.st.bssid[0][0], s.st.bssid[0][1], s.st.bssid[0][2],
               s.st.bssid[0][3], s.st.bssid[0][4], s.st.bssid[0][5], chs,
               s.st.currentXmitRate / 2, (s.st.currentXmitRate & 1) ? ".5" : "");
        printf("signal %u%%", s.sigpct);
        if (s.sigdbm) printf(" (-%u dBm)", s.sigdbm);
        if (s.noisedbm) printf("  noise -%u dBm", s.noisedbm);
        if (s.sigdbm && s.noisedbm > s.sigdbm) printf("  SNR %u dB", s.noisedbm - s.sigdbm);
        printf("\n");
    }
    printf("rates allowed:");
    for (i = 0; i < 8 && s.rates[i]; i++) printf(" %u%s", (s.rates[i] & 0x7F) / 2, (s.rates[i] & 1) ? ".5" : "");
    printf(" Mb/s\n");
    printf("tx power %u mW, card offers:", s.txpower);
    for (i = 0; i < 8 && s.txlevels[i]; i++) printf(" %u", s.txlevels[i]);
    printf(" mW\n");
    printf("protocol %s, adapter %s%s\n", s.bound ? "bound" : "not bound", s.opened ? "open" : "closed",
           s.indoff ? ", indications off" : "");
    printf("rx %lu frames %lu bytes, %lu bad, %lu not for us/filtered\n", s.rx, s.rxbytes, s.rxdrop, s.rxfilt);
    printf("tx %lu frames %lu bytes, %lu refused by driver, %lu failed on air", s.tx, s.txbytes, s.txfail, s.txexc);
    if (s.txexc) printf(" (last status %04lX)", s.txstat);
    printf("\n");
    printf("interrupts %lu, lost interrupts recovered %lu, polls %lu\n", s.ints, s.lostirq, s.polls);
    if (showlog) {
        printf("--- log\n");
        for (i = 0; i < sizeof(s.log); i++) {
            char c = s.log[(s.loghead + i) & (sizeof(s.log) - 1)];
            if (c) putchar(c);
        }
    }
    return 0;
}
