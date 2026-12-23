/* SPDX-License-Identifier: BSD-3-Clause
 * CSSTAT: show OWLCS.SYS's sockets, cards, resources, clients and log.   CSSTAT [/LOG] */
#define INCL_DOSFILEMGR
#define INCL_DOSDEVICES
#include <os2.h>
#include <stdio.h>
#include <string.h>

#define MAXSOCK 4
#define MAXCLI  8
#define NWIN    4

#pragma pack(1)
typedef struct {
    UCHAR vmaj, vmin, nsock, ctlid;
    ULONG memphys[MAXSOCK];
    struct {
        UCHAR state, status, power, intctl, addrwin;
        USHORT manf, prod;
        ULONG cfgbase;
        UCHAR funcid, cfgown, cfgindex, inttype, irq, irqown;
        USHORT io[2]; UCHAR ion[2], ioown;
        struct { UCHAR own, attr; ULONG base, size, cardoff; } win[NWIN];
    } s[MAXSOCK];
    struct { UCHAR used; USHORT attr, mask; USHORT cboff, cbsel; } c[MAXCLI];
    USHORT loghead;
    char log[4096];
} Stat;
#pragma pack()

static Stat t;

static const char *state(UCHAR s)
{
    static const char *const n[] = { "-", "empty", "card seen", "powering up", "waiting for ready", "card up" };
    return s < 6 ? n[s] : "?";
}

static const char *func(UCHAR f)
{
    static const char *const n[] = { "multi-function", "memory", "serial/modem", "parallel", "disk", "video",
                                     "network", "AIMS", "SCSI" };
    return f < 9 ? n[f] : f == 0xFF ? "no function ID" : "other";
}

int main(int argc, char **argv)
{
    HFILE h;
    USHORT act, i, w;
    int showlog = argc > 1 && !stricmp(argv[1], "/LOG");
    if (DosOpen("PCMCIA$", &h, &act, 0, 0, 1, 0x0042, 0)) { printf("no PC Card driver loaded (PCMCIA$)\n"); return 1; }
    if (DosDevIOCtl(&t, 0, 1, 0x92, h)) { printf("PCMCIA$ is not OWLCS.SYS (IBM's PCMCIA.SYS?)\n"); DosClose(h); return 1; }
    DosClose(h);
    printf("OWLCS %d.%d  controller ID %02X, %u socket%s\n", t.vmaj, t.vmin, t.ctlid, t.nsock, t.nsock == 1 ? "" : "s");
    for (i = 0; i < t.nsock; i++) {
        printf("socket %u: %s", i, state(t.s[i].state));
        if (t.s[i].state == 5) printf(", card %04X/%04X %s", t.s[i].manf, t.s[i].prod, func(t.s[i].funcid));
        printf("  [status %02X power %02X control %02X windows %02X, CIS window %lXh]\n", t.s[i].status, t.s[i].power,
               t.s[i].intctl, t.s[i].addrwin, t.memphys[i]);
        if (t.s[i].ioown) {
            printf("   I/O %Xh (%u)", t.s[i].io[0], t.s[i].ion[0]);
            if (t.s[i].ion[1]) printf(" + %Xh (%u)", t.s[i].io[1], t.s[i].ion[1]);
            printf(" for client %u\n", t.s[i].ioown);
        }
        if (t.s[i].irqown) printf("   IRQ %u for client %u\n", t.s[i].irq, t.s[i].irqown);
        if (t.s[i].cfgown) printf("   configured: index %02X at %lXh, %s, client %u\n", t.s[i].cfgindex, t.s[i].cfgbase,
                                  t.s[i].inttype == 2 ? "I/O" : "memory", t.s[i].cfgown);
        for (w = 0; w < NWIN; w++) if (t.s[i].win[w].own)
            printf("   window %u: %lXh, %lu KB -> card %lXh %s%s, client %u\n", w, t.s[i].win[w].base, t.s[i].win[w].size >> 10,
                   t.s[i].win[w].cardoff, t.s[i].win[w].attr & 2 ? "attribute" : "common", t.s[i].win[w].attr & 4 ? "" : " (off)",
                   t.s[i].win[w].own);
    }
    for (i = 0; i < MAXCLI; i++) if (t.c[i].used)
        printf("client %u: handle %04X, attributes %04X, events %04X, callback %04X:%04X\n", i + 1, 0x5300 | (i + 1),
               t.c[i].attr, t.c[i].mask, t.c[i].cbsel, t.c[i].cboff);
    if (showlog) {
        printf("--- log\n");
        for (i = 0; i < sizeof(t.log); i++) {
            char ch = t.log[(t.loghead + i) & (sizeof(t.log) - 1)];
            if (ch) putchar(ch);
        }
    }
    return 0;
}
