/* SPDX-License-Identifier: BSD-3-Clause
 * AIROWL.OS2 - NDIS 2.0.1 MAC driver for the Cisco Aironet 340/350 PC Card, OS/2 2.x-4.x.
 * With IBM's Card Services (PCMCIA.SYS) loaded it is a Card Services client, like any PC Card driver;
 * without it, it brings the socket up itself (82365-compatible controller). Interrupt or polled
 * operation; in interrupt mode the system timer also catches lost interrupts. */
#define INCL_DOSFILEMGR
#define INCL_DOSDEVICES
#define INCL_DOSDEVIOCTL
#include <os2.h>
#include <i86.h>
#include <stdarg.h>
#include "../src/airo.h"
#include "../src/pcic.h"
#include "ndis.h"

#define DRV_MAJOR 0
#define DRV_MINOR 24
#define DEVNAME "AIROWL$"

/* ---------------------------------------------------------------- kernel interface */
extern char devhdr[];
extern void __cdecl __far irq_entry(void);
extern void __cdecl __far timer_entry(void);
void __far *DevHlp;

static int dh_setirq(u16 off, u16 irq)
{
    int r;
    _asm {
        mov ax, off
        mov bx, irq
        mov dh, 0
        mov dl, 1Bh
        call dword ptr DevHlp
        sbb ax, ax
        mov r, ax
    }
    return r;
}

static void dh_eoi(u16 irq)
{
    _asm {
        mov ax, irq
        mov dl, 31h
        call dword ptr DevHlp
    }
}

static int dh_attachdd(const char __far *name, u16 __far *tab)
{
    int r;
    u16 n = FP_OFF(name), t = FP_OFF(tab);       /* both in DGROUP */
    _asm {
        push di
        mov bx, n
        mov di, t
        mov dl, 2Ah
        call dword ptr DevHlp
        sbb ax, ax
        mov r, ax
        pop di
    }
    return r;
}

/* ProcBlock / ProcRun, task time only (Block) */
static int dh_block(u32 id, u32 ms)
{
    int r;
    u16 ih = (u16)(id >> 16), il = (u16)id, mh = (u16)(ms >> 16), ml = (u16)ms;
    _asm {
        push di
        mov ax, ih
        mov bx, il
        mov di, mh
        mov cx, ml
        mov dh, 0
        mov dl, 4
        call dword ptr DevHlp
        sbb ax, ax
        mov r, ax
        pop di
    }
    return r;
}

static void dh_run(u32 id)
{
    u16 ih = (u16)(id >> 16), il = (u16)id;
    _asm {
        mov ax, ih
        mov bx, il
        mov dl, 5
        call dword ptr DevHlp
    }
}

static int dh_settimer(u16 off)
{
    int r;
    _asm {
        mov ax, off
        mov dl, 1Dh
        call dword ptr DevHlp
        sbb ax, ax
        mov r, ax
    }
    return r;
}

/* ResetTimer: a driver that fails INIT is unloaded, and a timer left registered then calls freed code */
static void dh_resettimer(u16 off)
{
    _asm {
        mov ax, off
        mov dl, 1Eh
        call dword ptr DevHlp
    }
}

static int dh_allocgdt(u16 __far *sels, u16 n)
{
    int r;
    _asm {
        push es
        push di
        les di, sels
        mov cx, n
        mov dl, 2Dh
        call dword ptr DevHlp
        sbb ax, ax
        mov r, ax
        pop di
        pop es
    }
    return r;
}

static int dh_phys2gdt(u32 phys, u16 len, u16 sel)
{
    int r;
    u16 hi = (u16)(phys >> 16), lo = (u16)phys;
    _asm {
        push si
        mov ax, hi
        mov bx, lo
        mov cx, len
        mov si, sel
        mov dl, 2Eh
        call dword ptr DevHlp
        sbb ax, ax
        mov r, ax
        pop si
    }
    return r;
}

/* INIT runs at ring 3: GDT selectors from PhysToGDTSelector are ring 0 and fault there.
   PhysToUVirt gives a ring-3 LDT selector for the init process instead. */
static void __far *dh_phys2uvirt(u32 phys, u16 len)
{
    u16 hi = (u16)(phys >> 16), lo = (u16)phys, sel = 0, off = 0;
    _asm {
        push es
        mov ax, hi
        mov bx, lo
        mov cx, len
        mov dh, 1
        mov dl, 17h
        call dword ptr DevHlp
        jc fail
        mov sel, es
        mov off, bx
    fail:
        pop es
    }
    return sel ? MK_FP(sel, off) : 0;
}

static void dh_freeuvirt(void __far *v)
{
    u16 sel = FP_SEG(v);
    if (!sel) return;
    _asm {
        mov ax, sel
        mov dh, 2
        mov dl, 17h
        call dword ptr DevHlp
    }
}

static int dh_verifyaccess(void __far *p, u16 len, u16 write)
{
    int r;
    u16 sel = FP_SEG(p), off = FP_OFF(p), type = write ? 1 : 0;
    _asm {
        push di
        mov ax, sel
        mov di, off
        mov cx, len
        mov dh, byte ptr type
        mov dl, 27h
        call dword ptr DevHlp
        sbb ax, ax
        mov r, ax
        pop di
    }
    return r;
}

static u16 getds(void)
{
    u16 v;
    _asm {
        mov ax, ds
        mov v, ax
    }
    return v;
}

#define CLI() _disable()
#define STI() _enable()
static u16 pushf_cli(void)
{
    u16 f;
    _asm {
        pushf
        pop ax
        mov f, ax
        cli
    }
    return f;
}
static void popf(u16 f)
{
    if (f & 0x200) STI();
}

/* ---------------------------------------------------------------- state */
static AIRO a;
static PCIC p;
static u8 initmode = 1;
static u8 cardok;                       /* card configured and safe to touch */
static u8 csmode;                       /* socket handled by Card Services */
static u8 nocs, csreg, csregdone, cs_have, cs_inbind;
static void cs_register(void);
static volatile u8 inint;          /* inside service(): interrupt or timer context */
static u16 irq;                     /* 0 = polled */
static u16 sel_attr, sel_tx, sel_td;
static volatile u8 busy, irqseen;
static u8 bound, opened, indoff, indicated;
static u16 cur_rxlen;
static u8 rxbuf[1536], txbuf[1536];
static u8 indicate;
static u8 wepsave;

static CommChar __far *protcc;
static ProtLwrDisp __far *lwr;
static u16 protds;

static struct {
    u32 rx, rxbytes, rxdrop, tx, txbytes, txfail, lostirq, ints, polls, txexc, rxfilt, txstat;
} cnt;
static u8 ntrace_rx, ntrace_tx;

/* the first few frames each way go into the log: who, what type, how long */
static void trace(const char *dir, const u8 *f, u16 len)
{
    static const char hx[] = "0123456789ABCDEF";
    char h[3 * 32 + 1];
    u16 i, n = len > 46 ? 32 : len - 14;
    dlog("%s %02X%02X%02X%02X%02X%02X <- %02X%02X%02X%02X%02X%02X type %02X%02X len %u", dir,
         f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9], f[10], f[11], f[12], f[13], len);
    for (i = 0; i < n; i++) { h[3 * i] = hx[f[14 + i] >> 4]; h[3 * i + 1] = hx[f[14 + i] & 15]; h[3 * i + 2] = ' '; }
    h[3 * n] = 0;
    dlog("   %s", h);
}

static void txdone(u16 ev)
{
    u16 st = airo_txdone(&a, ev);
    if (!st) return;
    cnt.txexc++;
    cnt.txstat = st;
    if (cnt.txexc <= 6) dlog("card: transmit failed, status %04X%s%s%s%s", st, st & 2 ? (char *)" retries" : (char *)"",
                            st & 4 ? (char *)" lifetime" : (char *)"", st & 0x10 ? (char *)" AID" : (char *)"",
                            st & 0x20 ? (char *)" not-associated" : (char *)"");
}

/* ---------------------------------------------------------------- log */
static char logbuf[8192];
static u16 loghead;

static void logc(char c)
{
    logbuf[loghead] = c;
    loghead = (loghead + 1) & (sizeof(logbuf) - 1);
}

static char *fmtnum(char *e, u32 v, int base, int width, char pad)
{
    static const char dig[] = "0123456789ABCDEF";
    char *s = e;
    do { *--s = dig[v % base]; v /= base; width--; } while (v);
    while (width-- > 0) *--s = pad;
    return s;
}

static void vfmt(char *out, u16 max, const char *f, va_list ap)
{
    char tmp[16], *o = out, *s;
    while (*f && o < out + max - 1) {
        int width = 0, lng = 0;
        char pad = ' ';
        if (*f != '%') { *o++ = *f++; continue; }
        f++;
        if (*f == '0') { pad = '0'; f++; }
        while (*f >= '0' && *f <= '9') width = width * 10 + *f++ - '0';
        if (*f == 'l') { lng = 1; f++; }
        switch (*f) {
        case 's':
            for (s = va_arg(ap, char *); *s && o < out + max - 1;) *o++ = *s++;
            break;
        case 'c': *o++ = (char)va_arg(ap, int); break;
        case 'd': {
            long v = lng ? va_arg(ap, long) : va_arg(ap, int);
            if (v < 0) { *o++ = '-'; v = -v; }
            for (s = fmtnum(tmp + sizeof(tmp), (u32)v, 10, width, pad); s < tmp + sizeof(tmp) && o < out + max - 1;) *o++ = *s++;
            break;
        }
        case 'u': case 'x': case 'X': {
            u32 v = lng ? va_arg(ap, u32) : (u32)va_arg(ap, unsigned);
            for (s = fmtnum(tmp + sizeof(tmp), v, *f == 'u' ? 10 : 16, width, pad); s < tmp + sizeof(tmp) && o < out + max - 1;) *o++ = *s++;
            break;
        }
        default: *o++ = *f; break;
        }
        f++;
    }
    *o = 0;
}

static void say(const char *s)
{
    USHORT w;
    u16 n = 0;
    while (s[n]) n++;
    DosWrite(1, (PVOID)s, n, &w);
}

void dlog(const char *fmt, ...)
{
    char line[120], *s;
    va_list ap;
    va_start(ap, fmt);
    vfmt(line, sizeof(line), fmt, ap);
    va_end(ap);
    for (s = line; *s; s++) logc(*s);
    logc('\n');
    if (initmode && !inint) {           /* the screen only from the INIT thread, never from an interrupt */
        say("  ");
        say(line);
        say("\r\n");
    }
}

/* ---------------------------------------------------------------- NDIS tables */
static u16 NDIS_PASCAL __loadds SysReq(u32 p1, u32 p2, u16 p3, u16 op, u16 ds);
static u16 NDIS_PASCAL __loadds GenReq(u16 protid, u16 handle, u16 p1, u32 p2, u16 op, u16 ds);
static u16 NDIS_PASCAL __loadds TxChain(u16 protid, u16 handle, void __far *txd, u16 ds);
static u16 NDIS_PASCAL __loadds TxData(u16 __far *copied, u16 off, void __far *tdd, u16 ds);
static u16 NDIS_PASCAL __loadds RxRelease(u16 handle, u16 ds);
static u16 NDIS_PASCAL __loadds IndOn(u16 ds);
static u16 NDIS_PASCAL __loadds IndOff(u16 ds);

static MCastBuf mcbuf = { 16, 0 };
static char adapdesc[] = "Cisco Aironet 340/350 PC Card (AIROWL)";
static MacSpecChar msc;
static MacSpecStat mss;
static MacUprDisp udp;
static CommChar cc;

static void tables_init(void)
{
    cc.CcSize = sizeof(CommChar);
    cc.CcLvl = 0x0102;
    cc.CcSpLvl = 0;
    cc.CcMjrVer = DRV_MAJOR;
    cc.CcMnrVer = DRV_MINOR;
    cc.CcBindFnc = 1;
    cc.CcUPLevel = 1;
    cc.CcUIType = 1;
    cc.CcLPLevel = 0;
    cc.CcLIType = 1;
    cc.CcDataSeg = getds();
    cc.CcSysReq = SysReq;
    cc.CcSCp = &msc;
    cc.CcSSp = &mss;
    cc.CcUDp = &udp;
    cc.CcLDp = 0;

    udp.BackPtr = &cc;
    udp.GenReq = GenReq;
    udp.TxChain = TxChain;
    udp.TxData = TxData;
    udp.RxRelease = RxRelease;
    udp.IndOn = IndOn;
    udp.IndOff = IndOff;

    msc.MscSize = sizeof(MacSpecChar);
    fmemcpy(msc.MscType, "DIX+802.3", 10);
    msc.MscStnAdrSz = 6;
    msc.MscMCp = &mcbuf;
    msc.MscLinkSpd = 11000000UL;
    msc.MscService = 0x0000C823UL;     /* bcast, mcast, stats current, open/close, GDT ptrs, multi TransferData */
    msc.MscMaxFrame = 1514;
    msc.MscTBufCap = 1514UL * NTXFID;
    msc.MscTBlkSz = 1514;
    msc.MscRBufCap = 1514;
    msc.MscRBlkSz = 1514;
    msc.MscVenCode[0] = 0x00; msc.MscVenCode[1] = 0x40; msc.MscVenCode[2] = 0x96;
    msc.MscVenAdaptDesc = adapdesc;
    msc.MscTxQDepth = 1;
    msc.MscMaxNumDataBlks = 8;

    fmemset(&mss, 0xFF, sizeof(mss));   /* unsupported counters read FFFFFFFF */
    mss.MssSize = sizeof(MacSpecStat);
    mss.MssStatus = 0x07;               /* hardware operating normally */
    mss.MssFilter = 0;                  /* NDIS: nothing is indicated until the protocol sets a packet filter.
                                           0.4-0.23 started at directed+broadcast, so with the card up at boot
                                           frames reached TCP/IP before MPTSTART had configured it, and its
                                           ReceiveLookahead trapped (TRAP 000E, CR2 = our selector + 7) */
    mss.MssM8Sp = 0;
    mss.MssFR = mss.MssFRByt = mss.MssFRMC = mss.MssFRBC = mss.MssRFHW = 0;
    mss.MssFS = mss.MssFSByt = mss.MssFSMC = mss.MssFSBC = mss.MssSFHW = 0;
}

/* ---------------------------------------------------------------- receive path */
static int wanted(const u8 *f)
{
    u16 flt = mss.MssFilter;
    if (flt & 4) return 1;                                  /* promiscuous */
    if (f[0] & 1) {
        if (f[0] == 0xFF && f[1] == 0xFF && f[2] == 0xFF && f[3] == 0xFF && f[4] == 0xFF && f[5] == 0xFF)
            return (flt & 2) != 0;
        return (flt & 1) != 0;                              /* multicast: pass all, the stack filters */
    }
    return (flt & 1) && fmemcmp(f, a.mac, 6) == 0;
}

static void rx_one(void)
{
    u16 len = airo_rx_len(&a);
    if (len == 0 || len > sizeof(rxbuf)) {
        airo_rx_done(&a);
        cnt.rxdrop++;
        mss.MssRFHW++;
        return;
    }
    airo_rx_read(&a, rxbuf, len);
    airo_rx_done(&a);
    cnt.rx++;
    cnt.rxbytes += len;
    /* trace what matters: frames to us, ARP, and DHCP/BOOTP (UDP port 67/68) */
    if (ntrace_rx < 12 && len >= 14 && (fmemcmp(rxbuf, a.mac, 6) == 0 || (rxbuf[12] == 8 && rxbuf[13] == 6) ||
        (len > 37 && rxbuf[12] == 8 && rxbuf[13] == 0 && rxbuf[23] == 17 && rxbuf[37] == 68))) { ntrace_rx++; trace("rx", rxbuf, len); }
    if (!bound || !opened || !wanted(rxbuf)) { cnt.rxfilt++; return; }
    mss.MssFR++;
    mss.MssFRByt += len;
    if (rxbuf[0] & 1) {
        if (rxbuf[0] == 0xFF) mss.MssFRBC++; else mss.MssFRMC++;
    }
    cur_rxlen = len;
    indicate = 0xFF;
    STI();
    lwr->RxLookahead(cc.CcModuleID, len, len, rxbuf, &indicate, protds);
    CLI();
    cur_rxlen = 0;
    indicated = 1;
    if (indicate == 0) indoff++;
}

static void service(void)
{
    u16 n, ev, f;
    inint = 1;
    for (n = 0; n < 32; n++) {
        f = pushf_cli();
        ev = airo_events(&a);
        if (ev & (EV_TX | EV_TXEXC | EV_TXCPY)) txdone(ev);
        if (!(ev & EV_RX) || indoff) { popf(f); break; }
        rx_one();
        popf(f);
    }
    if (indicated && bound && !indoff) {
        indicated = 0;
        STI();
        lwr->IndComplete(cc.CcModuleID, protds);
    }
    inint = 0;
}

static volatile u8 irqtest;
static volatile u16 irqhits;

void __cdecl irq_c(void)
{
    if (irqtest) {                      /* init: proving the card's interrupt reaches us */
        irqhits++;
        outw(a.io + A_EVINTEN, 0);
        dh_eoi(irq);
        return;
    }
    if (initmode) {                     /* stray event during startup: stay quiet until init is done */
        outw(a.io + A_EVINTEN, 0);
        dh_eoi(irq);
        return;
    }
    if (!cardok) { dh_eoi(irq); return; }   /* card removed or suspended */
    cnt.ints++;
    irqseen = 1;
    airo_irq_enable(&a, 0);             /* card drops its request line */
    dh_eoi(irq);
    if (busy) return;                   /* the timer path is servicing: it unmasks the card when done */
    busy = 1;
    service();
    CLI();
    busy = 0;
    airo_irq_enable(&a, 1);             /* anything still pending raises a new edge */
}

void __cdecl timer_c(void)
{
    if (busy || initmode || !cardok) return;
    if (irq) {
        /* interrupt mode: if events are waiting and no interrupt came in a whole tick, it was lost */
        if (!irqseen && (inw(a.io + A_EVSTAT) & STATUS_INTS)) {
            cnt.lostirq++;
            busy = 1;
            airo_irq_enable(&a, 0);
            service();
            CLI();
            busy = 0;
            airo_irq_enable(&a, 1);
        }
        irqseen = 0;
        return;
    }
    cnt.polls++;
    busy = 1;
    service();
    CLI();
    busy = 0;
}

/* ---------------------------------------------------------------- NDIS entry points */
static u16 NDIS_PASCAL __loadds SysReq(u32 p1, u32 p2, u16 p3, u16 op, u16 ds)
{
    (void)p3; (void)ds;
    if (op == 2) {                      /* Bind */
        if (csmode && !csreg) cs_register();
        protcc = (CommChar __far *)p1;
        lwr = (ProtLwrDisp __far *)protcc->CcLDp;
        protds = protcc->CcDataSeg;
        *(CommChar __far * __far *)p2 = &cc;
        bound = 1;
        opened = 1;                     /* open from the start: not every protocol sends OpenAdapter */
        mss.MssStatus |= 0x18;
        {
            char nm[17];
            fmemcpy(nm, protcc->CcName, 16); nm[16] = 0;
            dlog("bound to %s", nm);
        }
        return NDIS_SUCCESS;
    }
    if (op == 5) {                      /* Unbind */
        bound = 0;
        mss.MssStatus &= ~0x18UL;
        return NDIS_SUCCESS;
    }
    return NDIS_INVALID_FUNC;
}

static u16 NDIS_PASCAL __loadds GenReq(u16 protid, u16 handle, u16 p1, u32 p2, u16 op, u16 ds)
{
    u8 __far *ad = (u8 __far *)p2;
    u16 i;
    (void)protid; (void)handle; (void)ds;
    switch (op) {
    case GR_OPEN:
        dlog("protocol: open adapter");
        opened = 1;
        mss.MssStatus |= 0x10;
        return NDIS_SUCCESS;
    case GR_CLOSE:
        dlog("protocol: close adapter");
        opened = 0;
        mss.MssStatus &= ~0x10UL;
        return NDIS_SUCCESS;
    case GR_FILTER:
        dlog("protocol: packet filter %x", p1);
        mss.MssFilter = p1;
        return NDIS_SUCCESS;
    case GR_SETADDR:
        return fmemcmp(ad, a.mac, 6) ? NDIS_NOT_SUPPORTED : NDIS_SUCCESS;
    case GR_ADDMC:
        for (i = 0; i < mcbuf.CurrMC; i++) if (!fmemcmp(mcbuf.MAddr[i], ad, 6)) return NDIS_SUCCESS;
        if (mcbuf.CurrMC >= mcbuf.MaxMC) return NDIS_OUT_OF_RESOURCE;
        fmemset(mcbuf.MAddr[mcbuf.CurrMC], 0, 16);
        fmemcpy(mcbuf.MAddr[mcbuf.CurrMC++], ad, 6);
        return NDIS_SUCCESS;
    case GR_DELMC:
        for (i = 0; i < mcbuf.CurrMC; i++)
            if (!fmemcmp(mcbuf.MAddr[i], ad, 6)) {
                mcbuf.CurrMC--;
                if (i != mcbuf.CurrMC) fmemcpy(mcbuf.MAddr[i], mcbuf.MAddr[mcbuf.CurrMC], 16);
                return NDIS_SUCCESS;
            }
        return NDIS_INVALID_PARAM;
    case GR_STATS:
        return NDIS_SUCCESS;
    case GR_CLRSTATS:
        mss.MssFR = mss.MssFRByt = mss.MssFRMC = mss.MssFRBC = mss.MssRFHW = 0;
        mss.MssFS = mss.MssFSByt = mss.MssFSMC = mss.MssFSBC = mss.MssSFHW = 0;
        return NDIS_SUCCESS;
    case GR_LOOKAHEAD:
    case GR_RESET:
        return NDIS_SUCCESS;
    }
    return NDIS_NOT_SUPPORTED;
}

static void __far *blkptr(DataBlk __far *b, u16 sel)
{
    if (b->ptrtype != 0) return b->ptr;            /* as IBM's CISCOPCM: 0 = physical, anything else = virtual */
    if (dh_phys2gdt((u32)b->ptr, b->len, sel)) return 0;
    return MK_FP(sel, 0);
}

static u16 NDIS_PASCAL __loadds TxChain(u16 protid, u16 handle, void __far *txd, u16 ds)
{
    TxBufDesc __far *t = (TxBufDesc __far *)txd;
    u16 total = t->immedlen, i, n, f, spin;
    int idx;
    (void)protid; (void)handle; (void)ds;
    for (i = 0; i < t->count && i < 8; i++) total += t->blk[i].len;
    if (total < 14 || total > 1514) { cnt.txfail++; return NDIS_INVALID_PARAM; }
    if (!cardok) { cnt.txfail++; return NDIS_GENERAL_FAILURE; }     /* no card in the socket */

    f = pushf_cli();
    if (t->immedlen) fmemcpy(txbuf, t->immedptr, t->immedlen);
    n = t->immedlen;
    for (i = 0; i < t->count && i < 8; i++) {
        void __far *src = blkptr(&t->blk[i], sel_tx);
        if (!src) { popf(f); cnt.txfail++; return NDIS_GENERAL_FAILURE; }
        fmemcpy(txbuf + n, src, t->blk[i].len);
        n += t->blk[i].len;
    }
    for (spin = 0; (idx = airo_tx_begin(&a, total)) == -1 && spin < 20000; spin++) {
        u16 ev = inw(a.io + A_EVSTAT);
        if (ev & (EV_TX | EV_TXEXC | EV_TXCPY)) txdone(ev);
    }
    if (idx < 0 || (airo_tx_put(&a, txbuf, total), airo_tx_end(&a, idx))) {
        popf(f);
        cnt.txfail++;
        mss.MssSFHW++;
        return NDIS_OUT_OF_RESOURCE;
    }
    popf(f);
    if (ntrace_tx < 12) {
        ntrace_tx++;
        dlog("tx desc: immed %u, %u blocks, types %u %u %u, lens %u %u %u", t->immedlen, t->count,
             t->blk[0].ptrtype, t->count > 1 ? t->blk[1].ptrtype : 0, t->count > 2 ? t->blk[2].ptrtype : 0,
             t->blk[0].len, t->count > 1 ? t->blk[1].len : 0, t->count > 2 ? t->blk[2].len : 0);
        trace("tx", txbuf, total);
    }
    cnt.tx++;
    cnt.txbytes += total;
    mss.MssFS++;
    mss.MssFSByt += total;
    if (txbuf[0] & 1) {
        if (txbuf[0] == 0xFF) mss.MssFSBC++; else mss.MssFSMC++;
    }
    return NDIS_SUCCESS;
}

static u16 NDIS_PASCAL __loadds TxData(u16 __far *copied, u16 off, void __far *tdd, u16 ds)
{
    TDBufDesc __far *t = (TDBufDesc __far *)tdd;
    u16 i, n = 0, len;
    (void)ds;
    *copied = 0;
    if (!cur_rxlen || off > cur_rxlen) return NDIS_GENERAL_FAILURE;
    for (i = 0; i < t->count && i < 8 && off < cur_rxlen; i++) {
        void __far *dst = blkptr(&t->blk[i], sel_td);
        len = t->blk[i].len;
        if (len > cur_rxlen - off) len = cur_rxlen - off;
        if (!dst) return NDIS_GENERAL_FAILURE;
        fmemcpy(dst, rxbuf + off, len);
        off += len;
        n += len;
    }
    *copied = n;
    return NDIS_SUCCESS;
}

static u16 NDIS_PASCAL __loadds RxRelease(u16 handle, u16 ds)
{
    (void)handle; (void)ds;
    return NDIS_SUCCESS;
}

static u16 NDIS_PASCAL __loadds IndOn(u16 ds)
{
    (void)ds;
    if (indoff) indoff--;
    return NDIS_SUCCESS;
}

static u16 NDIS_PASCAL __loadds IndOff(u16 ds)
{
    (void)ds;
    indoff++;
    return NDIS_SUCCESS;
}

/* ---------------------------------------------------------------- status ioctl (AIROSTAT) */
#pragma pack(push, 1)
typedef struct {
    u16 ver;
    u8  mac[6];
    u16 io, irq, sock, linkstat, softver, softsub;
    u8  bound, opened, indoff, rsv;
    u32 rx, rxbytes, rxdrop, tx, txbytes, txfail, lostirq, ints, polls, txexc, rxfilt, txstat;
    StatusRid st;
    u16 channel, txpower, txlevels[8], sigpct, sigdbm, noisedbm;
    u8  rates[8];
    u16 loghead;
    char log[8192];
} AiroStat;
#pragma pack(pop)

static AiroStat stat;

static u16 do_ioctl(u8 __far *rp)
{
    u8 cat = rp[13], fn = rp[14];
    void __far *data = *(void __far * __far *)(rp + 19);
    u16 f;
    if (cat != 0x91 || fn != 1) return 0x8103;
    if (dh_verifyaccess(data, sizeof(stat), 1)) return 0x8113;
    stat.ver = (DRV_MAJOR << 8) | DRV_MINOR;
    fmemcpy(stat.mac, a.mac, 6);
    stat.io = a.io; stat.irq = irq; stat.sock = p.sock;
    stat.linkstat = a.linkstat; stat.softver = a.softver; stat.softsub = a.softsub;
    stat.bound = bound; stat.opened = opened; stat.indoff = indoff;
    stat.rsv = (u8)(csmode | (cardok << 1));
    fmemcpy(&stat.rx, &cnt, sizeof(cnt));
    f = pushf_cli();
    if (!busy && cardok) {
        airo_status(&a, &stat.st);
        if (airo_actualconfig(&a, &airo_cfg) == 0) { stat.channel = stat.st.channel <= 14 ? stat.st.channel : 0; stat.txpower = airo_cfg.txPower; fmemcpy(stat.rates, airo_cfg.rates, 8); }
        airo_signal(&a, &stat.st, &stat.sigpct, &stat.sigdbm);
        stat.noisedbm = stat.st.len >= 124 ? stat.st.noisedBm : 0;
    }
    popf(f);
    fmemcpy(stat.txlevels, airo_cap.txPowerLevels, sizeof(stat.txlevels));
    stat.loghead = loghead;
    fmemcpy(stat.log, logbuf, sizeof(logbuf));
    fmemcpy(data, &stat, sizeof(stat));
    return 0x0100;
}

/* ---------------------------------------------------------------- PROTOCOL.INI */
#ifndef VERBOSE_DEFAULT
#define VERBOSE_DEFAULT 0
#endif
static u8 verbose = VERBOSE_DEFAULT;
static u16 linkwait = VERBOSE_DEFAULT ? 6 : 0;
#define VL if (verbose) dlog

/* candidates, tried in order */
static u16 io_list[10] = { 0x140 }, n_io = 1;
static u16 irq_list[10] = { 0 }, n_irq = 1;
static u32 mem_list[8] = { 0xD0000UL }, n_mem = 1;
static const u16 io_auto[] = { 0x140, 0x240, 0x280, 0x2C0, 0x340, 0x180, 0x300, 0x100 };
static const u16 irq_auto[] = { 15, 9, 11, 3, 4, 7, 5, 10, 0 };
static const u32 mem_auto[] = { 0xD0000UL, 0xD4000UL, 0xD8000UL, 0xDC000UL, 0xC8000UL, 0xCC000UL, 0xE0000UL };

static int kwmatch(const char __far *k, const char *s)
{
    while (*s) {
        char c = *k++;
        if (c >= 'a' && c <= 'z') c -= 32;
        if (c != *s++) return 0;
    }
    return *k == 0;
}

static int strieq(const char __far *x, const char *y)
{
    return kwmatch(x, y);
}

static int hexkey(const char __far *s, u8 *out)
{
    int n = 0;
    while (s[0] && s[1] && n < 13) {
        int i, v = 0;
        for (i = 0; i < 2; i++) {
            char c = s[i];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= c - '0';
            else if ((c | 32) >= 'a' && (c | 32) <= 'f') v |= (c | 32) - 'a' + 10;
            else return -1;
        }
        out[n++] = (u8)v;
        s += 2;
    }
    return (n == 5 || n == 13) ? n : -1;
}

static ModCfg __far *find_module(ModCfg __far *m)
{
    for (; m; m = m->next) {
        KeyEntry __far *k;
        for (k = m->keys; k; k = k->next)
            if (kwmatch(k->keyword, "DRIVERNAME") && k->nparams && k->p[0].type == 1 &&
                (strieq(k->p[0].v.str, DEVNAME) || strieq(k->p[0].v.str, "AIROWL")))   /* with or without the $ */
                return m;
    }
    return 0;
}

static IniParam __far *nextparam(IniParam __far *q)
{
    return (IniParam __far *)((u8 __far *)q + 4 + q->len);
}

/* "KEY = 1, 2, 3" or "KEY = AUTO": fills list, returns count (0 = keep the default) */
static u16 numlist(KeyEntry __far *k, u32 *list, u16 max, const u32 *autol, u16 nauto, u16 para)
{
    IniParam __far *q = &k->p[0];
    u16 i, n = 0;
    for (i = 0; i < k->nparams && n < max; i++, q = nextparam(q)) {
        if (q->type == 1 && strieq(q->v.str, "AUTO")) {
            u16 j;
            for (j = 0; j < nauto && n < max; j++) list[n++] = autol[j];
        } else if (q->type == 1) {              /* "3, 15, 0" or "0x140 0x240" as one quoted string */
            const char __far *c = q->v.str;
            while (*c && n < max) {
                u32 v = 0;
                int base = 10, any = 0;
                while (*c == ' ' || *c == ',' || *c == '\t') c++;
                if (!*c) break;
                if (c[0] == '0' && (c[1] | 32) == 'x') { base = 16; c += 2; }
                for (;; c++) {
                    char d = *c;
                    int x = d >= '0' && d <= '9' ? d - '0' : (d | 32) >= 'a' && (d | 32) <= 'f' && base == 16 ? (d | 32) - 'a' + 10 : -1;
                    if (x < 0) break;
                    v = v * base + x; any = 1;
                }
                if (!any) break;
                if (para && v < 0x10000UL) v <<= 4;
                list[n++] = v;
            }
        } else if (q->type == 0) {
            u32 v = (u32)q->v.num;
            if (para && v < 0x10000UL) v <<= 4;     /* MEMWINDOW given as a paragraph */
            list[n++] = v;
        }
    }
    return n;
}

static void parse_ini(ModCfg __far *m)
{
    KeyEntry __far *k;
    u32 tmp[10], al[10];
    u16 n, i;
    for (k = m->keys; k; k = k->next) {
        IniParam __far *q = &k->p[0];
        long v = q->type == 0 ? q->v.num : 0;
        if (!k->nparams) continue;
        if (kwmatch(k->keyword, "IOBASE")) {
            for (i = 0; i < 8; i++) al[i] = io_auto[i];
            if ((n = numlist(k, tmp, 10, al, 8, 0)) != 0) { n_io = n; for (i = 0; i < n; i++) io_list[i] = (u16)tmp[i]; }
        } else if (kwmatch(k->keyword, "INTERRUPT")) {
            for (i = 0; i < 9; i++) al[i] = irq_auto[i];
            if ((n = numlist(k, tmp, 10, al, 9, 0)) != 0) { n_irq = n; for (i = 0; i < n; i++) irq_list[i] = (u16)tmp[i]; }
        } else if (kwmatch(k->keyword, "MEMWINDOW")) {
            if ((n = numlist(k, tmp, 8, mem_auto, 7, 1)) != 0) { n_mem = n; for (i = 0; i < n; i++) mem_list[i] = tmp[i]; }
        }
        else if (kwmatch(k->keyword, "SOCKET")) p.sock = (u8)(v + 0x80);   /* marks "given" */
        else if (kwmatch(k->keyword, "CHANNEL")) a.channel = (u8)v;
        else if (kwmatch(k->keyword, "TXPOWER")) a.txpower = (u16)v;
        else if (kwmatch(k->keyword, "CARDSERVICES") && q->type == 1) nocs = strieq(q->v.str, "NO");
        else if (kwmatch(k->keyword, "NETADDRESS") && q->type == 1) {
            const char __far *s = q->v.str;
            u8 mac[6];
            int j, ok = 1;
            for (j = 0; j < 12 && ok; j++) {
                char ch = s[j];
                int d = ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : -1;
                if (d < 0) ok = 0;
                else if (j & 1) mac[j / 2] = (u8)(mac[j / 2] | d); else mac[j / 2] = (u8)(d << 4);
            }
            if (ok && s[12] == 0 && !(mac[0] & 1)) { fmemcpy(a.setmac, mac, 6); a.havesetmac = 1; }
            else dlog("NETADDRESS \"%s\": not 12 hex digits for a unicast address, ignored", s);
        }
        else if (kwmatch(k->keyword, "ANTENNA") && q->type == 1)
            a.antenna = strieq(q->v.str, "RIGHT") ? 1 : strieq(q->v.str, "LEFT") ? 2 : 0;
        else if (kwmatch(k->keyword, "RATES")) {
            /* Mb/s: RATES = 11, or RATES = "1,2,5.5,11" */
            fmemset(a.rates, 0, 8);
            if (q->type == 0) a.rates[0] = (u8)(v * 2);
            else {
                const char __far *c = q->v.str;
                u16 r = 0, any = 0;
                n = 0;
                for (;; c++) {
                    if (*c >= '0' && *c <= '9') { r = r * 10 + (*c - '0'); any = 1; }
                    else if (*c == '.' && c[1] == '5') { r = r * 2 + 1; c++; any = 2; }
                    else {
                        if (any && n < 8) a.rates[n++] = (u8)(any == 2 ? r : r * 2);
                        r = 0; any = 0;
                        if (!*c) break;
                    }
                }
            }
        }
        else if (kwmatch(k->keyword, "TXKEY")) a.wepidx = (u8)((v - 1) & 3);
        else if (kwmatch(k->keyword, "LINKWAIT")) linkwait = (u16)v;
        else if (kwmatch(k->keyword, "VERBOSE"))
            verbose = q->type == 0 ? (u8)v : strieq(q->v.str, "YES") ? 1 : strieq(q->v.str, "PAUSE") ? 2 : 0;
        else if (kwmatch(k->keyword, "SSID") && q->type == 1) {
            for (i = 0; i < 32 && q->v.str[i]; i++) a.ssid[i] = q->v.str[i];
            a.ssid[i] = 0;
        }
        else if (q->type == 1 && (kwmatch(k->keyword, "WEPKEY1") || kwmatch(k->keyword, "WEPKEY2") ||
                                  kwmatch(k->keyword, "WEPKEY3") || kwmatch(k->keyword, "WEPKEY4"))) {
            int j = k->keyword[6] - '1', r = hexkey(q->v.str, a.wepkey[j]);
            if (r < 0) dlog("WEPKEY%d must be 10 or 26 hex digits", j + 1);
            else a.weplen[j] = (u8)r;
        }
        else if (kwmatch(k->keyword, "AUTH") && q->type == 1) a.wepshared = strieq(q->v.str, "SHARED");
        else if (kwmatch(k->keyword, "ADHOC") && q->type == 1) a.adhoc = strieq(q->v.str, "YES");
        else if (kwmatch(k->keyword, "WEPSAVE") && q->type == 1) a.wepperm = strieq(q->v.str, "YES");
    }
}

static int pm_call(HFILE h, u16 op, void __far *p1, void __far *p2, PMReq *rq)
{
    rq->opcode = op;
    rq->status = 0;
    rq->ptr1 = p1;
    rq->ptr2 = p2;
    rq->word1 = 0;
    if (DosDevIOCtl(0, rq, 0x58, 0x81, h)) return -1;
    return rq->status;
}

/* ---------------------------------------------------------------- resource search */
static int dh_unsetirq(u16 n)
{
    int r;
    _asm {
        mov bx, n
        mov dl, 1Ch
        call dword ptr DevHlp
        sbb ax, ax
        mov r, ax
    }
    return r;
}

/* something else is already pulsing this (masked) interrupt line */
static int line_busy(u16 n)
{
    u16 port = n < 8 ? 0x20 : 0xA0, k;
    u8 bit = (u8)(1 << (n & 7));
    if (!(inb(port + 1) & bit)) return 0;       /* unmasked: an OS/2 driver owns it, SetIRQ will say so */
    for (k = 0; k < 20; k++) {
        u8 irr;
        outb(port, 0x0A);
        irr = inb(port);
        if (irr & bit) return 1;
        delay_ms(1);
    }
    return 0;
}

static int try_irq(u16 n)
{
    if (n == 2 || n == 0 || n > 15) return -1;
    if (line_busy(n)) { VL("IRQ %d: line already active (another device), skipped", n); return -1; }
    if (dh_setirq(FP_OFF(irq_entry), n)) { VL("IRQ %d: in use by another driver", n); return -1; }
    irq = n;
    if (!csmode) pcic_irq(&p, (u8)n);
    irqhits = 0;
    irqtest = 1;
    outw(a.io + A_EVINTEN, EV_CMD);
    airo_cmd(&a, CMD_NOP, 0, 0, 0, 0);
    delay_ms(30);
    outw(a.io + A_EVINTEN, 0);
    irqtest = 0;
    if (!irqhits) {
        VL("IRQ %d: the card's interrupt never arrived, skipped", n);
        if (!csmode) pcic_irq(&p, 0);
        dh_unsetirq(n);
        irq = 0;
        return -1;
    }
    VL("IRQ %d: works (%u interrupt%s in the test)", n, irqhits, irqhits == 1 ? (char *)"" : (char *)"s");
    return 0;
}

static int ports_free(u16 base)
{
    u16 i;
    for (i = 0; i < 64; i += 2) if (inw(base + i) != 0xFFFF) return 0;
    return 1;
}

static u8 __far *initwin;               /* ring-3 view of the attribute window, INIT only */

static int mem_free(u32 phys)
{
    u8 __far *w = dh_phys2uvirt(phys, 4096);
    u16 i;
    if (!w) { VL("memory window %lXh: can't map it", phys); return 0; }
    for (i = 0; i < 4096; i += 16) if (w[i] != 0xFF) { dh_freeuvirt(w); return 0; }
    initwin = w;
    return 1;
}

/* ---------------------------------------------------------------- init */
static int hw_init(void)
{
    int s, given = p.sock & 0x80;
    u16 i;

    p.port = 0x3E0;
    p.verbose = verbose;
    a.verbose = verbose;
    p.sock = given ? (p.sock & 3) : 0;
    if (pcic_detect(&p)) { dlog("no 82365-type socket controller at 3E0h (reads %02X)", p.rev); return -1; }
    VL("socket controller at 3E0h, ID %02X", p.rev);
    for (s = 0; s < 4; s++) {
        PCIC t = p;
        t.sock = (u8)s;
        if (pcic_detect(&t)) continue;
        VL("  socket %d: %s, status %02X power %02X control %02X windows %02X I/O %02X%02X-%02X%02X", s,
           pcic_card_present(&t) ? (char *)"card" : (char *)"empty", pcic_rd(&t, 1), pcic_rd(&t, 2), pcic_rd(&t, 3),
           pcic_rd(&t, 6), pcic_rd(&t, 9), pcic_rd(&t, 8), pcic_rd(&t, 11), pcic_rd(&t, 10));
    }
    if (!given) {
        for (s = 0; s < 4; s++) {
            p.sock = (u8)s;
            if (!pcic_detect(&p) && pcic_card_present(&p)) break;
        }
        if (s == 4) { dlog("no PC Card found"); return -1; }
    } else if (!pcic_card_present(&p)) {
        dlog("socket %d is empty", p.sock);
        return -1;
    }

    if (pcic_adopt(&p) == 0) {
        dlog("socket %d already set up by someone else: I/O %Xh, IRQ %d (kept)", p.sock, p.iobase, p.irq);
        a.io = p.iobase;
        if (p.irq) { irq_list[0] = p.irq; irq_list[1] = 0; n_irq = 2; }
    } else {
        for (i = 0; i < n_mem; i++) {
            if (mem_free(mem_list[i])) break;
            VL("memory window %lXh: in use, skipped", mem_list[i]);
        }
        if (i == n_mem) { dlog("no free 4 KB memory window (MEMWINDOW)"); return -1; }
        p.memwin = mem_list[i];
        p.attr = initwin;
        VL("memory window %lXh for the card's attribute memory", p.memwin);
        if (pcic_power_up(&p)) { dlog("card in socket %d never became ready (status %02X)", p.sock, pcic_rd(&p, 1)); return -1; }
        VL("socket %d: powered at 5 V, card ready", p.sock);
        pcic_map_attr(&p, 1);
        pcic_read_cis(&p);
        pcic_map_attr(&p, 0);
        dlog("socket %d: card %04X/%04X, COR %Xh, config %d", p.sock, p.manf, p.card, p.cor, p.cfgidx);
        if (p.manf != 0x015F) { dlog("not a Cisco/Aironet card"); return -1; }
        p.irq = 0;
        for (i = 0; i < n_io; i++) {
            u16 b = io_list[i];
            int r;
            if (b < 0x100 || (b & 0x3F)) { VL("I/O %Xh: not a 64-byte boundary, skipped", b); continue; }
            pcic_iowin(&p, 0);
            if (!ports_free(b)) { VL("I/O %Xh-%Xh: something answers there, skipped", b, b + 63); continue; }
            p.iobase = b;
            pcic_configure(&p);
            a.io = b;
            if ((r = airo_probe_wait(&a, 2500)) == 0) { VL("I/O %Xh-%Xh: card answers", b, b + 63); break; }
            VL("I/O %Xh: card does not answer there (%d), skipped", b, r);
            pcic_iowin(&p, 0);
        }
        if (i == n_io) { dlog("no usable I/O window (IOBASE)"); return -1; }
    }
    if (initwin) { dh_freeuvirt(initwin); initwin = 0; p.attr = 0; }
    if (airo_init(&a)) { dlog("card initialization failed (status %04X)", a.lasterr); return -1; }
    return 0;
}

/* ---------------------------------------------------------------- Card Services client
 * The layouts are the PC Card standard's (DOS/OS/2 register binding), as 3Com's ELPC3.OS2 uses them.
 * Registration happens from Bind (ring 0, task time: Block and SetIRQ are allowed there); INIT runs
 * at ring 3 and can't call another driver's IDC entry. Insertions during registration are only noted
 * and set up after it completes; later ones are set up from the callback. */
extern void __far *cs_entry;
extern u16 cs_dx, cs_cf;
extern u16 __cdecl cs_call_raw(u16 fn, u16 handle, void __far *arg, u16 len);
/* every Card Services call, logged with its result in verbose mode */
static u16 cs_call(u16 fn, u16 handle, void __far *arg, u16 len)
{
    static const u8 code[] = { 0x07, 0x0A, 0x0D, 0x10, 0x1B, 0x1C, 0x1E, 0x1F, 0x20, 0x30 };
    static const char *name[] = { "GetFirstTuple", "GetNextTuple", "GetTupleData", "RegisterClient", "ReleaseIO",
                                  "ReleaseIRQ", "ReleaseConfiguration", "RequestIO", "RequestIRQ", "RequestConfiguration" };
    u16 r = cs_call_raw(fn, handle, arg, len), i;
    if (verbose) {
        for (i = 0; i < sizeof(code) && code[i] != (u8)fn; i++) ;
        if (cs_cf) dlog("  CS %s failed: status %02X", i < sizeof(code) ? name[i] : (char *)"?", r);
        else if (fn == 0xAF1F) dlog("  CS RequestIO: %Xh, %u ports", ((u16 __far *)arg)[1], ((u8 __far *)arg)[4]);
        else if (fn == 0xAF20) dlog("  CS RequestIRQ: IRQ %u", ((u8 __far *)arg)[4]);
        else if (fn == 0xAF10) dlog("  CS RegisterClient: handle %04X", cs_dx);
        else if (fn != 0xAF0D) dlog("  CS %s ok", i < sizeof(code) ? name[i] : (char *)"?");
    }
    return r;
}
static u16 cs_tab[6];                   /* AttachDD: real off/cs/ds, protect off/cs/ds */
static u16 cs_handle, cs_sock, cs_pend = 0xFFFF;

#pragma pack(push, 1)
typedef struct { u16 sock, attr; u8 desired, offs; u16 flags; u32 linkoff, cisoff; u16 max, len; u8 data[64]; } CsTuple;
typedef struct { u16 sock, base1; u8 n1, a1; u16 base2; u8 n2, a2; u8 lines; } CsIo;
typedef struct { u16 sock, attr; u8 assigned, info1; u16 info2; } CsIrq;
typedef struct { u16 sock, attr; u8 vcc, vpp1, vpp2, inttype; u32 base; u8 status, pin, copy, index, present; } CsCfg;
typedef struct { u16 attr, mask; u16 cdata[4]; u16 ver; } CsReg;
#pragma pack(pop)
static CsTuple cs_t, cs_t2;
static CsIo cs_io;
static CsIrq cs_irqr;
static CsCfg cs_cfg;
static u8 cs_io_ok, cs_irq_ok, cs_cfg_ok;

#define CS_ID ((u32)(void __far *)&csregdone)

/* tuple 'code' (next = 1: the next one after cs_t2) into cs_t.data */
static int cs_tuple(u16 sock, u8 code, int next)
{
    if (!next) {
        fmemset(&cs_t2, 0, sizeof(cs_t2));
        cs_t2.sock = sock;
        cs_t2.desired = code;
        cs_call(0xAF07, cs_handle, &cs_t2, 0x12);         /* GetFirstTuple */
    } else {
        cs_t2.desired = code;
        cs_call(0xAF0A, cs_handle, &cs_t2, 0x12);         /* GetNextTuple */
    }
    if (cs_cf) return -1;
    fmemcpy(&cs_t, &cs_t2, 0x12);
    cs_t.offs = 0;
    cs_t.max = sizeof(cs_t.data);
    cs_call(0xAF0D, cs_handle, &cs_t, sizeof(cs_t));      /* GetTupleData */
    if (cs_cf) return -1;
    /* IBM's Card Services hands back the tuple with its code and link bytes in front; read it again
       from offset 2 then (3Com's ELPC3 does the same) */
    if (cs_t.len >= 2 && cs_t.data[0] == code) {
        fmemcpy(&cs_t, &cs_t2, 0x12);
        cs_t.offs = 2;
        cs_t.max = sizeof(cs_t.data);
        cs_call(0xAF0D, cs_handle, &cs_t, sizeof(cs_t));
        if (cs_cf) return -1;
    }
    return 0;
}

static void cs_release(void)
{
    if (cs_cfg_ok) { cs_call(0xAF1E, cs_handle, &cs_cfg, 4); cs_cfg_ok = 0; }      /* ReleaseConfiguration */
    if (cs_io_ok) { cs_call(0xAF1B, cs_handle, &cs_io, sizeof(cs_io)); cs_io_ok = 0; }
    if (cs_irq_ok) { cs_call(0xAF1C, cs_handle, &cs_irqr, sizeof(cs_irqr)); cs_irq_ok = 0; }
}

static int cs_card_up(u16 sock)
{
    u16 manf, card, i, mask = 0, cfidx = 0, got;
    u32 base = 0;
    u8 present = 1, sz, rasz;

    if (cs_tuple(sock, 0x20, 0) || cs_t.len < 4) { VL("socket %u: no MANFID tuple", sock); return -1; }
    manf = cs_t.data[0] | (cs_t.data[1] << 8);
    card = cs_t.data[2] | (cs_t.data[3] << 8);
    if (manf != 0x015F) { VL("socket %u: card %04X/%04X is not an Aironet", sock, manf, card); return -1; }
    if (cs_tuple(sock, 0x1A, 0) || cs_t.len < 3) { dlog("socket %u: no CONFIG tuple", sock); return -1; }
    sz = cs_t.data[0];
    rasz = (sz & 3) + 1;
    for (i = 0; i < rasz; i++) base |= (u32)cs_t.data[2 + i] << (8 * i);
    if (cs_t.len > 2 + rasz) present = cs_t.data[2 + rasz];
    if (!present) present = 1;
    for (i = 0; i < 8; i++) {
        if (cs_tuple(sock, 0x1B, i != 0)) break;
        if ((cfidx = cs_t.data[0] & 0x3F) != 0) break;
    }
    if (!cfidx) cfidx = 1;
    dlog("socket %u: card %04X/%04X, COR %lXh, config %u (Card Services)", sock, manf, card, base, cfidx);

    /* IRQ first: the one already hooked, else the INTERRUPT list one at a time, in its order
       (given the whole list as a mask, IBM's Card Services takes the lowest) */
    for (i = 0; irq && i < 1 && !cs_irq_ok; i++) {     /* only the IRQ hooked at INIT */
        u16 n = irq;
        mask = 1 << n;
        fmemset(&cs_irqr, 0, sizeof(cs_irqr));
        cs_irqr.sock = sock; cs_irqr.info1 = 0x30; cs_irqr.info2 = mask;   /* mask given, level mode */
        cs_call(0xAF20, cs_handle, &cs_irqr, sizeof(cs_irqr));
        if (!cs_cf) cs_irq_ok = 1;
        else VL("Card Services: IRQ %u refused (%x)", n, cs_dx);
        if (irq) break;
    }
    if (!cs_irq_ok) VL("Card Services: no IRQ, running polled");

    /* I/O: the old window again after a reinsertion, then the IOBASE list, then wherever CS likes.
       As in direct mode, a window is kept only if the card answers commands there (on a 755C the card
       never answers at 140h, though nothing else seems to be there). */
    {
        u16 cand[12], nc = 0, ok = 0;
        if (a.io) cand[nc++] = a.io;
        for (i = 0; i < n_io && nc < 11; i++) if (io_list[i] != a.io) cand[nc++] = io_list[i];
        cand[nc++] = 0;
        for (i = 0; i < nc && !ok; i++) {
            u16 b = cand[i];
            if (b && (b < 0x100 || (b & 0x3F))) continue;
            fmemset(&cs_io, 0, sizeof(cs_io));
            cs_io.sock = sock; cs_io.base1 = b; cs_io.n1 = 64; cs_io.a1 = 0x08; cs_io.lines = 6;   /* 64 ports, 16-bit */
            cs_call(0xAF1F, cs_handle, &cs_io, sizeof(cs_io));
            if (cs_cf) { VL("Card Services: I/O %Xh refused (%x)", b, cs_dx); continue; }
            cs_io_ok = 1;
            fmemset(&cs_cfg, 0, sizeof(cs_cfg));
            cs_cfg.sock = sock; cs_cfg.attr = cs_irq_ok ? 2 : 0;
            cs_cfg.vcc = cs_cfg.vpp1 = cs_cfg.vpp2 = 50;
            cs_cfg.inttype = 2; cs_cfg.base = base; cs_cfg.index = (u8)(cfidx | 0x40); cs_cfg.present = present;
            cs_call(0xAF30, cs_handle, &cs_cfg, sizeof(cs_cfg));
            if (cs_cf) {
                dlog("Card Services refused the configuration at I/O %Xh (%x)", cs_io.base1, cs_dx);
                cs_call(0xAF1B, cs_handle, &cs_io, sizeof(cs_io)); cs_io_ok = 0;
                continue;
            }
            cs_cfg_ok = 1;
            a.io = cs_io.base1;
            {
                int r = airo_probe_wait(&a, 2500);   /* Card Services powers the card up here */
                if (r == 0) { ok = 1; break; }
                dlog("I/O %Xh: card does not answer there (%d, registers %04X %04X %04X), trying the next window", a.io, r,
                     inw(a.io + A_COMMAND), inw(a.io + A_STATUS), inw(a.io + A_EVSTAT));
            }
            cs_call(0xAF1E, cs_handle, &cs_cfg, 4); cs_cfg_ok = 0;
            cs_call(0xAF1B, cs_handle, &cs_io, sizeof(cs_io)); cs_io_ok = 0;
        }
        if (!ok) { dlog("no I/O window where the card answers"); cs_release(); return -1; }
    }
    if (airo_init(&a)) { dlog("card initialization failed (status %04X)", a.lasterr); cs_release(); return -1; }
    if (bound && !a.havesetmac) {
        static const u8 zero[6];
        if (!fmemcmp(msc.MscCurrStnAdr, zero, 6))
            dlog("the protocols bound before the card came and took 000000000000 as its address: add NETADDRESS = \"%02X%02X%02X%02X%02X%02X\" to PROTOCOL.INI",
                 a.mac[0], a.mac[1], a.mac[2], a.mac[3], a.mac[4], a.mac[5]);
    }
    fmemcpy(msc.MscPermStnAdr, a.factmac, 6);
    fmemcpy(msc.MscCurrStnAdr, a.mac, 6);

    /* the IRQ was hooked at INIT (SetIRQ after INIT, from Bind, made the kernel trap at the first interrupt) */
    if (cs_irq_ok && (got = cs_irqr.assigned & 0x0F) != irq) VL("Card Services steered IRQ %u, not %u: interrupts won't arrive, the timer services the card", got, irq);
    else if (irq && !cs_irq_ok) VL("Card Services won't steer IRQ %u: the timer services the card", irq);
    msc.MscInterrupt = irq;
    cs_sock = sock;
    cs_have = 1;
    cardok = 1;
    airo_irq_enable(&a, irq != 0);
    dlog("%s: socket %u, I/O %Xh, %s%u, MAC %02X%02X%02X%02X%02X%02X, firmware %x.%x (Card Services)", (char *)DEVNAME,
         sock, a.io, irq ? (char *)"IRQ " : (char *)"polled", irq, a.mac[0], a.mac[1], a.mac[2], a.mac[3], a.mac[4],
         a.mac[5], a.softver, a.softsub);
    return 0;
}

static void cs_card_down(void)
{
    u16 f = pushf_cli();
    cardok = 0;
    cs_have = 0;
    popf(f);
    cs_release();
    dlog("card removed from socket %u", cs_sock);
}

void __cdecl cscb_c(u16 ev, u16 sock, u16 info, u16 bx, u16 es)
{
    u16 want = (p.sock & 0x80) ? (p.sock & 3) : 0xFFFF;
    (void)info;
    if (ev == 0x14) {                   /* CLIENT_INFO: ES:BX = GetClientInfo's argument record */
        static const char nm[] = "AIROWL Aironet 340/350 NDIS driver", vs[] = "github.com/csulaguy/airowl";
        u8 __far *b = MK_FP(es, bx);
        u16 mx = *(u16 __far *)b, need = 20 + sizeof(nm) + sizeof(vs);
        if (!es || (*(u16 __far *)(b + 4) & 0xFF00) || mx < need) return;
        *(u16 __far *)(b + 2) = need; *(u16 __far *)(b + 4) = 0x000C;
        *(u16 __far *)(b + 6) = (DRV_MAJOR << 8) | DRV_MINOR; *(u16 __far *)(b + 8) = 0x0210;
        *(u16 __far *)(b + 10) = ((2026 - 1980) << 9) | (12 << 5) | 23;
        *(u16 __far *)(b + 12) = 20; *(u16 __far *)(b + 14) = sizeof(nm);
        *(u16 __far *)(b + 16) = 20 + sizeof(nm); *(u16 __far *)(b + 18) = sizeof(vs);
        fmemcpy(b + 20, nm, sizeof(nm)); fmemcpy(b + 20 + sizeof(nm), vs, sizeof(vs));
        return;
    }
    if (verbose) dlog("  CS event %02X, socket %u, info %04X%s", ev, sock, info,
                                ev == 0x40 ? (char *)" (insertion)" : ev == 0x05 ? (char *)" (removal)" :
                                ev == 0x82 ? (char *)" (registration complete)" : (char *)"");
    switch (ev) {
    case 0x40:                          /* CARD_INSERTION */
        if (cs_have || (want != 0xFFFF && sock != want)) break;
        if (!csregdone) { if (cs_pend == 0xFFFF) cs_pend = sock; break; }
        cs_card_up(sock);
        break;
    case 0x05:                          /* CARD_REMOVAL */
        if (cs_have && sock == cs_sock) cs_card_down();
        else if (sock == cs_pend) cs_pend = 0xFFFF;
        break;
    case 0x0C:                          /* PM_SUSPEND: hands off until resume */
        if (cs_have) cardok = 0;
        break;
    case 0x0B:                          /* PM_RESUME */
    case 0x11:                          /* CARD_RESET */
        if (cs_have && (ev == 0x0B || sock == cs_sock)) {
            if (airo_init(&a) == 0) { cardok = 1; airo_irq_enable(&a, irq != 0); dlog("card set up again (%s)", ev == 0x0B ? (char *)"resume" : (char *)"reset"); }
            else dlog("card did not come back after %s (status %04X)", ev == 0x0B ? (char *)"resume" : (char *)"reset", a.lasterr);
        }
        break;
    case 0x82:                          /* REGISTRATION_COMPLETE */
        csregdone = 1;
        dh_run(CS_ID);
        break;
    }
}

static void cs_register(void)
{
    static CsReg r;
    csreg = 1;
    cs_inbind = 1;
    r.attr = 0x000C;                    /* I/O client, insertion events for sharable cards */
    r.mask = 0x0180;                    /* card detect and power management changes */
    r.cdata[1] = getds();
    r.ver = 0x0201;
    cs_call(0xAF10, 0, &r, sizeof(r));
    if (cs_cf) { dlog("Card Services refused registration (%x)", cs_dx); cs_inbind = 0; return; }
    cs_handle = cs_dx;
    for (;;) {                          /* insertion events for cards already in, then REGISTRATION_COMPLETE */
        CLI();
        if (csregdone) break;
        if (dh_block(CS_ID, 10000)) break;
    }
    STI();
    if (!csregdone) dlog("Card Services: no registration complete after 10 s");
    csregdone = 1;
    if (cs_pend != 0xFFFF && !cs_have) cs_card_up(cs_pend);
    cs_pend = 0xFFFF;
    if (!cs_have) dlog("no Aironet card yet: it is set up as soon as it is inserted");
    cs_inbind = 0;
}

static void wait_link(void)
{
    static StatusRid st;
    u16 t;
    for (t = 0; t < linkwait * 10; t++) {
        airo_events(&a);
        if (a.linkstat == LINK_ASSOC || a.linkstat == LINK_REASSOC) break;
        delay_ms(100);
    }
    if (a.linkstat != LINK_ASSOC && a.linkstat != LINK_REASSOC) {
        dlog("not associated after %u s (link status %04X); the driver keeps trying", linkwait, a.linkstat);
        return;
    }
    if (airo_status(&a, &st) == 0) {
        char ss[33], ap[17], chs[16];
        u16 l = st.SSIDlen > 32 ? 32 : st.SSIDlen, ch = st.channel, pct, dbm;
        fmemcpy(ss, st.SSID, l); ss[l] = 0;
        fmemcpy(ap, st.apName, 16); ap[16] = 0;
        airo_signal(&a, &st, &pct, &dbm);
        /* the status channel is 0 on some firmware in infrastructure mode; the config's channelSet is only
           the ad-hoc channel (it said 1 against an AP on 11), so show the channel only when it's known */
        if (ch >= 1 && ch <= 14) { chs[0] = ','; chs[1] = ' '; fmemcpy(chs + 2, "channel ", 8); chs[10] = (char)(ch >= 10 ? '1' : '0' + ch); chs[11] = (char)(ch >= 10 ? '0' + ch - 10 : 0); chs[12] = 0; }
        else chs[0] = 0;
        dlog("associated after %u.%u s: SSID \"%s\", AP \"%s\" %02X:%02X:%02X:%02X:%02X:%02X%s, signal %u%% (-%u dBm), %u%s Mb/s",
             t / 10, t % 10, ss, ap, st.bssid[0][0], st.bssid[0][1], st.bssid[0][2], st.bssid[0][3], st.bssid[0][4],
             st.bssid[0][5], chs, pct, dbm, st.currentXmitRate / 2, (st.currentXmitRate & 1) ? (char *)".5" : (char *)"");
    }
}

static u16 init(u8 __far *rp)
{
    HFILE h;
    USHORT action;
    PMReq rq;
    ModCfg __far *m;
    u16 sels[3], i;

    DevHlp = *(void __far * __far *)(rp + 14);
    say(VERBOSE_DEFAULT ? "\r\nAIROWL 0.24 (verbose) - Cisco Aironet 340/350 NDIS driver\r\n"
                        : "\r\nAIROWL 0.24 - Cisco Aironet 340/350 NDIS driver\r\n");
    tables_init();

    if (dh_allocgdt(sels, 3)) { dlog("no GDT selectors"); return 0x810C; }
    sel_attr = sels[0]; sel_tx = sels[1]; sel_td = sels[2];
    {
        u16 myds = getds(), mycs;
        _asm { mov ax, cs
               mov mycs, ax }
        dlog("selectors: data %04X, code %04X, GDT %04X %04X %04X", myds, mycs, sel_attr, sel_tx, sel_td);
    }

    if (DosOpen("PROTMAN$", &h, &action, 0, 0, 1, 0x0042, 0)) { dlog("can't open PROTMAN$ (PROTMAN.OS2 must load first)"); return 0x810C; }
    if (pm_call(h, 1, 0, 0, &rq) != 0) { DosClose(h); dlog("PROTMAN: no configuration"); return 0x810C; }
    m = find_module((ModCfg __far *)rq.ptr1);
    if (!m) { DosClose(h); dlog("no PROTOCOL.INI section with DRIVERNAME = %s", DEVNAME); return 0x810C; }
    fmemcpy(cc.CcName, m->name, 16);
    parse_ini(m);
    if (verbose) {
        char nm[17];
        fmemcpy(nm, m->name, 16); nm[16] = 0;
        dlog("PROTOCOL.INI section [%s]", nm);
        for (i = 0; i < n_io; i++) dlog("  I/O candidate %Xh", io_list[i]);
        for (i = 0; i < n_irq; i++) dlog("  IRQ candidate %d%s", irq_list[i], irq_list[i] ? (char *)"" : (char *)" (polled)");
    }

    irq = 0;
    if (!nocs && dh_attachdd("PCMCIA$ ", cs_tab) == 0 && cs_tab[4]) {
        csmode = 1;
        cs_entry = MK_FP(cs_tab[4], cs_tab[3]);
        p.verbose = verbose;
        a.verbose = verbose;
        dlog("Card Services (PCMCIA.SYS) found: the card is set up through it when the protocol binds");
        /* the interrupt handler must be hooked here: SetIRQ later (Bind) left the kernel trapping on our selector */
        for (i = 0; i < n_irq; i++) {
            u16 n = irq_list[i];
            if (n == 0) { VL("using polled mode"); break; }
            if (n == 2 || n > 15) continue;
            if (line_busy(n)) { VL("IRQ %u: line already active (another device), skipped", n); continue; }
            if (dh_setirq(FP_OFF(irq_entry), n)) { VL("IRQ %u: in use by another driver", n); continue; }
            irq = n;
            VL("IRQ %u hooked; Card Services is asked to steer it to the card", n);
            break;
        }
        if (a.havesetmac) { fmemcpy(msc.MscPermStnAdr, a.setmac, 6); fmemcpy(msc.MscCurrStnAdr, a.setmac, 6); }
    } else {
        if (!nocs) VL("no Card Services (PCMCIA.SYS): setting the socket up directly");
        if (hw_init()) { DosClose(h); return 0x810C; }
        cardok = 1;
        fmemcpy(msc.MscPermStnAdr, a.factmac, 6);
        fmemcpy(msc.MscCurrStnAdr, a.mac, 6);
        for (i = 0; i < n_irq; i++) {
            if (irq_list[i] == 0) { VL("using polled mode"); break; }
            if (try_irq(irq_list[i]) == 0) break;
        }
        if (i == n_irq && !irq) dlog("no IRQ in the list works, running polled");
    }
    msc.MscInterrupt = irq;
    if (dh_settimer(FP_OFF(timer_entry))) dlog("warning: no timer");

    if (pm_call(h, 2, &cc, 0, &rq) != 0) {
        DosClose(h); dlog("PROTMAN refused registration (%x)", rq.status);
        dh_resettimer(FP_OFF(timer_entry));
        if (irq) dh_unsetirq(irq);
        return 0x810C;
    }
    DosClose(h);

    if (!csmode) {
        dlog("%s: socket %d, I/O %Xh, %s%d, MAC %02X%02X%02X%02X%02X%02X, firmware %x.%x", (char *)DEVNAME, p.sock, a.io,
             irq ? (char *)"IRQ " : (char *)"polled", irq, a.mac[0], a.mac[1], a.mac[2], a.mac[3], a.mac[4],
             a.mac[5], a.softver, a.softsub);
    }
    if (a.ssid[0]) dlog("SSID \"%s\"%s", a.ssid, a.weplen[a.wepidx] ? (char *)", WEP on" : (char *)"");
    if (linkwait && cardok) wait_link();
    if (verbose >= 2) { say("  (pausing 10 s)\r\n"); delay_ms(10000); }
    initmode = 0;
    if (cardok) airo_irq_enable(&a, irq != 0);      /* card interrupts only once startup is completely done */
    return 0x0100;
}

/* keep the whole of both segments: sizes from the selector limits */
static u16 seglimit(u16 sel)
{
    u16 v;
    _asm {
        mov ax, sel
        lsl ax, ax
        mov v, ax
    }
    return v;
}

static u16 getcs(void)
{
    u16 v;
    _asm {
        mov ax, cs
        mov v, ax
    }
    return v;
}

void __cdecl strat_c(u8 __far *rp)
{
    u16 st = 0x0100;
    switch (rp[2]) {
    case 0x00:
        st = init(rp);
        if (st != 0x0100) {
            *(u16 __far *)(rp + 14) = 0;
            *(u16 __far *)(rp + 16) = 0;
            say("  AIROWL not installed\r\n");
        } else {
            *(u16 __far *)(rp + 14) = seglimit(getcs()) + 1;  /* keep everything */
            *(u16 __far *)(rp + 16) = seglimit(getds()) + 1;
        }
        rp[13] = 0;
        break;
    case 0x0D: case 0x0E:               /* open/close */
        break;
    case 0x10:
        st = do_ioctl(rp);
        break;
    default:
        st = 0x8103;
    }
    *(u16 __far *)(rp + 3) = st;
}
