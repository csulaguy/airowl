/* SPDX-License-Identifier: BSD-3-Clause
 * AIROWL.OS2 - NDIS 2.0.1 MAC driver for the Cisco Aironet 340/350 PC Card, OS/2 2.x-4.x.
 * Brings the socket up itself (82365-compatible controller), no Card Services needed. Interrupt
 * or polled operation; in interrupt mode the system timer also catches lost interrupts. */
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
#define DRV_MINOR 1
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
    u32 rx, rxbytes, rxdrop, tx, txbytes, txfail, lostirq, ints, polls;
} cnt;

/* ---------------------------------------------------------------- log */
static char logbuf[2048];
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
    if (initmode) {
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
    mss.MssFilter = 0;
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
    if (!bound || !opened || !wanted(rxbuf)) return;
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
    for (n = 0; n < 32; n++) {
        f = pushf_cli();
        ev = airo_events(&a);
        if (ev & (EV_TX | EV_TXEXC | EV_TXCPY)) airo_txdone(&a, ev);
        if (!(ev & EV_RX) || indoff) { popf(f); break; }
        rx_one();
        popf(f);
    }
    if (indicated && bound && !indoff) {
        indicated = 0;
        STI();
        lwr->IndComplete(cc.CcModuleID, protds);
    }
}

void __cdecl irq_c(void)
{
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
    if (busy || initmode) return;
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
        protcc = (CommChar __far *)p1;
        lwr = (ProtLwrDisp __far *)protcc->CcLDp;
        protds = protcc->CcDataSeg;
        *(CommChar __far * __far *)p2 = &cc;
        bound = 1;
        mss.MssStatus |= 0x08;
        dlog("bound to %s", (char *)"protocol");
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
        opened = 1;
        mss.MssStatus |= 0x10;
        return NDIS_SUCCESS;
    case GR_CLOSE:
        opened = 0;
        mss.MssStatus &= ~0x10UL;
        return NDIS_SUCCESS;
    case GR_FILTER:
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
    if (b->ptrtype == 1) return b->ptr;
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
        if (ev & (EV_TX | EV_TXEXC | EV_TXCPY)) airo_txdone(&a, ev);
    }
    if (idx < 0 || (airo_tx_put(&a, txbuf, total), airo_tx_end(&a, idx))) {
        popf(f);
        cnt.txfail++;
        mss.MssSFHW++;
        return NDIS_OUT_OF_RESOURCE;
    }
    popf(f);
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
    u32 rx, rxbytes, rxdrop, tx, txbytes, txfail, lostirq, ints, polls;
    StatusRid st;
    u16 loghead;
    char log[2048];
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
    fmemcpy(&stat.rx, &cnt, sizeof(cnt));
    f = pushf_cli();
    if (!busy) airo_status(&a, &stat.st);
    popf(f);
    stat.loghead = loghead;
    fmemcpy(stat.log, logbuf, sizeof(logbuf));
    fmemcpy(data, &stat, sizeof(stat));
    return 0x0100;
}

/* ---------------------------------------------------------------- PROTOCOL.INI */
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
                strieq(k->p[0].v.str, DEVNAME))
                return m;
    }
    return 0;
}

static void parse_ini(ModCfg __far *m)
{
    KeyEntry __far *k;
    for (k = m->keys; k; k = k->next) {
        IniParam __far *q = &k->p[0];
        long v = q->type == 0 ? q->v.num : 0;
        if (!k->nparams) continue;
        if (kwmatch(k->keyword, "IOBASE")) p.iobase = (u16)v;
        else if (kwmatch(k->keyword, "INTERRUPT")) irq = (u16)v;
        else if (kwmatch(k->keyword, "SOCKET")) p.sock = (u8)(v + 0x80);   /* marks "given" */
        else if (kwmatch(k->keyword, "MEMWINDOW")) p.memwin = (u32)v < 0x10000UL ? (u32)v << 4 : (u32)v;
        else if (kwmatch(k->keyword, "CHANNEL")) a.channel = (u8)v;
        else if (kwmatch(k->keyword, "TXPOWER")) a.txpower = (u16)v;
        else if (kwmatch(k->keyword, "TXKEY")) a.wepidx = (u8)((v - 1) & 3);
        else if (kwmatch(k->keyword, "SSID") && q->type == 1) {
            u16 i;
            for (i = 0; i < 32 && q->v.str[i]; i++) a.ssid[i] = q->v.str[i];
            a.ssid[i] = 0;
        }
        else if (q->type == 1 && (kwmatch(k->keyword, "WEPKEY1") || kwmatch(k->keyword, "WEPKEY2") ||
                                  kwmatch(k->keyword, "WEPKEY3") || kwmatch(k->keyword, "WEPKEY4"))) {
            int i = k->keyword[6] - '1', n = hexkey(q->v.str, a.wepkey[i]);
            if (n < 0) dlog("WEPKEY%d must be 10 or 26 hex digits", i + 1);
            else a.weplen[i] = (u8)n;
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

/* ---------------------------------------------------------------- init */
static int hw_init(void)
{
    int s, given = p.sock & 0x80;
    u16 i;
    u8 __far *w;

    p.port = 0x3E0;
    p.sock = given ? (p.sock & 3) : 0;
    if (pcic_detect(&p)) { dlog("no 82365-type socket controller at 3E0h"); return -1; }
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
    p.irq = (u8)irq;

    if (pcic_adopt(&p) == 0) {
        dlog("socket %d already set up: I/O %Xh, IRQ %d (kept)", p.sock, p.iobase, p.irq);
        irq = p.irq;
    } else {
        if (dh_phys2gdt(p.memwin, 4096, sel_attr)) { dlog("can't map MEMWINDOW %lXh", p.memwin); return -1; }
        w = MK_FP(sel_attr, 0);
        for (i = 0; i < 64; i++) if (w[i] != 0xFF) break;
        if (i < 64) dlog("warning: MEMWINDOW %lXh is not empty", p.memwin);
        p.attr = w;
        if (pcic_power_up(&p)) { dlog("card in socket %d never became ready", p.sock); return -1; }
        pcic_map_attr(&p, 1);
        pcic_read_cis(&p);
        pcic_map_attr(&p, 0);
        dlog("socket %d: card %04X/%04X, COR %Xh, config %d", p.sock, p.manf, p.card, p.cor, p.cfgidx);
        if (p.manf != 0x015F) { dlog("not a Cisco/Aironet card"); return -1; }
        pcic_configure(&p);
    }
    a.io = p.iobase;
    if (inw(a.io + A_EVSTAT) == 0xFFFF && inw(a.io + A_COMMAND) == 0xFFFF) {
        dlog("no response at I/O %Xh", a.io);
        return -1;
    }
    if (airo_init(&a)) { dlog("card initialization failed (status %04X)", a.lasterr); return -1; }
    return 0;
}

static u16 init(u8 __far *rp)
{
    HFILE h;
    USHORT action;
    PMReq rq;
    ModCfg __far *m;
    u16 sels[3];

    DevHlp = *(void __far * __far *)(rp + 14);
    say("\r\nAIROWL 0.1 - Cisco Aironet 340/350 NDIS driver\r\n");
    tables_init();

    p.iobase = 0x140;
    p.memwin = 0xD0000UL;
    irq = 0;
    if (dh_allocgdt(sels, 3)) { dlog("no GDT selectors"); return 0x810C; }
    sel_attr = sels[0]; sel_tx = sels[1]; sel_td = sels[2];

    if (DosOpen("PROTMAN$", &h, &action, 0, 0, 1, 0x0042, 0)) { dlog("can't open PROTMAN$"); return 0x810C; }
    if (pm_call(h, 1, 0, 0, &rq) != 0) { DosClose(h); dlog("PROTMAN: no configuration"); return 0x810C; }
    m = find_module((ModCfg __far *)rq.ptr1);
    if (!m) { DosClose(h); dlog("no PROTOCOL.INI section with DRIVERNAME = %s", DEVNAME); return 0x810C; }
    fmemcpy(cc.CcName, m->name, 16);
    parse_ini(m);

    if (hw_init()) { DosClose(h); return 0x810C; }
    fmemcpy(msc.MscPermStnAdr, a.mac, 6);
    fmemcpy(msc.MscCurrStnAdr, a.mac, 6);
    msc.MscInterrupt = irq;

    if (irq) {
        pcic_irq(&p, (u8)irq);
        if (dh_setirq(FP_OFF(irq_entry), irq)) {
            dlog("IRQ %d is taken, running polled", irq);
            irq = 0;
            pcic_irq(&p, 0);
        }
    }
    if (dh_settimer(FP_OFF(timer_entry))) dlog("warning: no timer");
    airo_irq_enable(&a, irq != 0);

    if (pm_call(h, 2, &cc, 0, &rq) != 0) { DosClose(h); dlog("PROTMAN refused registration (%x)", rq.status); return 0x810C; }
    DosClose(h);

    dlog("%s: I/O %Xh, %s%d, MAC %02X%02X%02X%02X%02X%02X, firmware %x.%x", (char *)DEVNAME, a.io,
         irq ? (char *)"IRQ " : (char *)"polled", irq, a.mac[0], a.mac[1], a.mac[2], a.mac[3], a.mac[4],
         a.mac[5], a.softver, a.softsub);
    if (a.ssid[0]) dlog("SSID \"%s\"%s", a.ssid, a.weplen[a.wepidx] ? (char *)", WEP on" : (char *)"");
    initmode = 0;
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
