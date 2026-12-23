/* SPDX-License-Identifier: BSD-3-Clause
 * OWLCS.SYS: PC Card Services and Socket Services for OS/2, for Intel 82365SL-type socket controllers
 * (ThinkPad 7xx and the like). Takes the place of IBM's PCMCIA.SYS + IBM2SS01.SYS: same device name
 * (PCMCIA$), same IDC calling convention, so existing clients (AIROWL, PCM2ATA, AUTODRV2, 3Com ELPC3...)
 * work unchanged.
 *
 * Design:
 *  - cards are powered and reset by us at insertion and stay powered while in the socket (IBM's powers a
 *    card only once it is configured, and again on every configure/release);
 *  - card detection is polled from a timer (no status-change IRQ needed); power-up runs as a small state
 *    machine across ticks, so nothing waits inside the timer;
 *  - events go to clients from the timer, in order; a callback may call Card Services again;
 *  - GetTupleData returns the tuple's code and link bytes first (TupleOffset counts from the code byte),
 *    as IBM's does: clients written for IBM's Card Services rely on it.
 *
 * CONFIG.SYS:  BASEDEV=OWLCS.SYS [/V] [/IO:100-3FF] [/IRQ:15,10,11,9,5,3] [/MEM:D000-DFFF]
 *         or   DEVICE=C:\OWLCS.SYS ...   (BASEDEV is needed for PCM2ATA.ADD, which loads as a BASEDEV) */
#include <stdarg.h>
#include <i86.h>
#include "../src/plat.h"

#define VER_MAJOR 0
#define VER_MINOR 4

#define MAXSOCK 4
#define MAXCLI  8
#define NWIN    4                       /* memory windows 0-3 for clients; window 4 is ours (CIS, config registers) */

/* Card Services status codes */
#define CS_SUCCESS          0x00
#define CS_BAD_ATTRIBUTE    0x02
#define CS_BAD_BASE         0x03
#define CS_BAD_IRQ          0x06
#define CS_BAD_OFFSET       0x07
#define CS_BAD_SIZE         0x0A
#define CS_BAD_SOCKET       0x0B
#define CS_BAD_TYPE         0x0D
#define CS_BAD_VCC          0x0E
#define CS_BAD_WINDOW       0x11
#define CS_NO_CARD          0x14
#define CS_UNSUPPORTED      0x15
#define CS_BAD_ARG_LENGTH   0x1B
#define CS_BAD_ARGS         0x1C
#define CS_CONFIG_LOCKED    0x1D
#define CS_IN_USE           0x1E
#define CS_NO_MORE_ITEMS    0x1F
#define CS_OUT_OF_RESOURCE  0x20
#define CS_BAD_HANDLE       0x21

/* events */
#define EV_CARD_REMOVAL     0x05
#define EV_PM_RESUME        0x0B
#define EV_PM_SUSPEND       0x0C
#define EV_EXCLUSIVE_DONE   0x0D
#define EV_CARD_RESET       0x11
#define EV_CARD_INSERTION   0x40
#define EV_RESET_COMPLETE   0x80
#define EV_REG_COMPLETE     0x82

/* 82365 registers */
#define R_IDENT   0x00
#define R_STATUS  0x01
#define R_POWER   0x02
#define R_INTCTL  0x03
#define R_CSCINT  0x05
#define R_ADDRWIN 0x06
#define R_IOCTL   0x07
#define R_IO(n)   (0x08 + 4 * (n))
#define R_MEM(n)  (0x10 + 8 * (n))
#define ST_DETECT  0x0C
#define ST_WP      0x10
#define ST_READY   0x20
#define ST_POWERON 0x40
#define IC_RESET   0x40                 /* 0 = reset asserted */
#define IC_IOCARD  0x20

/* socket states */
enum { S_NONE, S_EMPTY, S_DEBOUNCE, S_POWER, S_RESET, S_UP };

typedef struct {
    u8  state, tick, resuming;
    u8  addrwin;                        /* shadow of the window enable register */
    u16 manf, prod;                     /* from the CIS */
    u32 cfgbase;
    u8  cfgpresent, funcid, devtype;
    /* configuration */
    u8  cfgown, cfgattr, inttype, cfgindex, cfgstatus, cfgpin, cfgcopy, cfgpres;
    u8  irq, irqown, irqinfo;
    u16 io[2]; u8 ion[2], ioattr[2], ioown, iolines;
    struct { u8 own, attr; u32 base, size, cardoff; } win[NWIN];
    u16 sockmask[MAXCLI];
    /* our own window (4): host page and what it shows now */
    u32 phys;
    u16 sel;
    u8  gdtok;
    u8 __far *uv;                       /* ring-3 view during INIT */
    u16 curpage; u8 curcommon, curvalid;
    u8  diag[23];                       /* IBM's resource record (VendorSpecific 0,2): what the last requests got */
} Sock;

typedef struct {
    u8  used;
    u16 attr, mask;
    u16 cdata[4];
    u16 cboff, cbsel;
    /* clients registered through the IOCtl (PC Card Director): events go to a ring and an event semaphore */
    u8  ioc, pend, rh, rt;
    u32 sem;
    u8  ring[16][2];
} Client;

static Sock sk[MAXSOCK];
static Client cl[MAXCLI];
static u8 nsock;
static u16 pcic = 0x3E0;
static u8 verbose, initmode = 1, intimer;
static u8 ctlid;
extern u16 ret_dx;
extern char devhdr[];

/* resource pools */
static u16 iopool[4][2] = { { 0x100, 0x3FF } }; static u8 niopool = 1;
static u8 irqpool[16] = { 15, 10, 11, 9, 5, 3 }; static u8 nirqpool = 6;
static u16 memlo = 0xD000, memhi = 0xDFFF;          /* segments */
static const u16 ioexcl[][2] = {
    { 0x170, 0x177 }, { 0x1F0, 0x1F7 }, { 0x200, 0x20F }, { 0x278, 0x27F }, { 0x2F8, 0x2FF }, { 0x376, 0x377 },
    { 0x378, 0x37F }, { 0x3B0, 0x3DF }, { 0x3E0, 0x3E7 }, { 0x3F0, 0x3F7 }, { 0x3F8, 0x3FF } };

/* ---------------------------------------------------------------- kernel interface */
void __far *DevHlp;
extern void __cdecl __far timer_entry(void);
extern u16 __cdecl cb_call(u16 off, u16 sel, u16 ev, u16 sock, u16 info, u16 di, u16 ds, u16 si, u16 bx, u16 es);
extern u32 __cdecl dh_ctxalloc(void);
extern void __cdecl dh_ctxarm(u32 hook);
extern int __cdecl dh_sem(u16 fn, u32 sem);
#define SEM_OPEN  0x67
#define SEM_CLOSE 0x68
#define SEM_POST  0x69
static u32 ctxhook, reg_sem;
static int dh_verifyaccess(void __far *p, u16 len, u16 write);
static u8 settings[12]; static u16 settings_dx;     /* VendorSpecific 1,4 / 1,5 (PC Card Director's options) */

static void CLI(void);
#pragma aux CLI = "cli"
static void STI(void);
#pragma aux STI = "sti"
static u16 pushf_cli(void);
#pragma aux pushf_cli = "pushf" "pop ax" "cli" __value [__ax]
static void popf(u16 f) { if (f & 0x200) STI(); }

static u16 cpl(void)
{
    u16 r;
    _asm {
        mov ax, cs
        and ax, 3
        mov r, ax
    }
    return r;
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

/* text on the boot screen: message 1178 is "%1", the usual way for a BASEDEV to say something */
static void say(const char *s)
{
    static struct { u16 id, n; const char __far *p; } m;
    m.id = 1178; m.n = 1; m.p = s;
    _asm {
        push si
        mov si, offset m
        xor bx, bx
        mov dl, 3Dh
        call dword ptr DevHlp
        pop si
    }
}

/* ---------------------------------------------------------------- log */
static char logbuf[4096];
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

/* lvl 0: always on the boot screen; 1: only with /V. Everything goes into the log. */
static void lg(int lvl, const char *fmt, ...)
{
    char line[120], *s;
    va_list ap;
    va_start(ap, fmt);
    vfmt(line + 2, sizeof(line) - 5, fmt, ap);
    va_end(ap);
    for (s = line + 2; *s; s++) logc(*s);
    logc('\n');
    if (initmode && (lvl == 0 || verbose)) {
        line[0] = line[1] = ' ';
        for (s = line; *s; s++) ;
        s[0] = '\r'; s[1] = '\n'; s[2] = 0;
        say(line);
    }
}
#define LOG(...)  lg(0, __VA_ARGS__)
#define VLOG(...) lg(1, __VA_ARGS__)

void dlog(const char *fmt, ...) { (void)fmt; }      /* util.c wants one */

/* ---------------------------------------------------------------- socket controller */
static u8 rd(u8 s, u8 reg)
{
    u16 f = pushf_cli();
    u8 v;
    outb(pcic, (u8)(s * 0x40 + reg));
    v = inb(pcic + 1);
    popf(f);
    return v;
}

static void wr(u8 s, u8 reg, u8 v)
{
    u16 f = pushf_cli();
    outb(pcic, (u8)(s * 0x40 + reg));
    outb(pcic + 1, v);
    popf(f);
}

static void setwin(u8 s, u8 bits, int on)
{
    if (on) sk[s].addrwin |= bits; else sk[s].addrwin &= ~bits;
    wr(s, R_ADDRWIN, sk[s].addrwin);
}

static int detected(u8 s) { return (rd(s, R_STATUS) & ST_DETECT) == ST_DETECT; }

/* our window 4 onto the card: attribute or common memory, 4 KB page */
static u8 __far *ourwin(u8 s)
{
    Sock *k = &sk[s];
    if (cpl() == 0) {
        if (!k->gdtok) { if (dh_phys2gdt(k->phys, 4096, k->sel)) return 0; k->gdtok = 1; }
        return MK_FP(k->sel, 0);
    }
    if (!k->uv) k->uv = dh_phys2uvirt(k->phys, 4096);
    return k->uv;
}

static void unmap_ring3(void)
{
    u8 s;
    for (s = 0; s < nsock; s++) if (sk[s].uv) { dh_freeuvirt(sk[s].uv); sk[s].uv = 0; }
}

static void mapwin(u8 s, u8 common, u16 page)
{
    Sock *k = &sk[s];
    u16 hp = (u16)(k->phys >> 12), off;
    if (k->curvalid && k->curpage == page && k->curcommon == common && (k->addrwin & 0x10)) return;
    setwin(s, 0x10, 0);
    off = (u16)(page - hp) & 0x3FFF;
    wr(s, R_MEM(4) + 0, (u8)hp);
    wr(s, R_MEM(4) + 1, (u8)((hp >> 8) & 0x0F));
    wr(s, R_MEM(4) + 2, (u8)hp);
    wr(s, R_MEM(4) + 3, (u8)(((hp >> 8) & 0x0F) | 0x40));     /* 1 wait state */
    wr(s, R_MEM(4) + 4, (u8)off);
    wr(s, R_MEM(4) + 5, (u8)(((off >> 8) & 0x3F) | (common ? 0 : 0x40)));
    setwin(s, 0x10, 1);
    k->curpage = page; k->curcommon = common; k->curvalid = 1;
}

/* a byte of card memory: attribute space by byte address, common space by byte address */
static u8 cardrd(u8 s, u8 common, u32 addr)
{
    u8 __far *w;
    mapwin(s, common, (u16)(addr >> 12));
    w = ourwin(s);
    return w ? w[(u16)addr & 0xFFF] : 0xFF;
}

static void cardwr(u8 s, u32 addr, u8 v)       /* attribute space */
{
    u8 __far *w;
    mapwin(s, 0, (u16)(addr >> 12));
    w = ourwin(s);
    if (w) w[(u16)addr & 0xFFF] = v;
}

/* a CIS byte: tuples sit at even attribute addresses, or at every common-memory address */
static u8 tb(u8 s, u8 common, u32 i) { return cardrd(s, common, common ? i : i * 2); }

static void power_on(u8 s)
{
    wr(s, R_CSCINT, 0);
    sk[s].addrwin = 0; sk[s].curvalid = 0;
    wr(s, R_ADDRWIN, 0);
    wr(s, R_INTCTL, 0);                         /* memory interface, reset asserted */
    wr(s, R_POWER, 0x10 | 0x01);                /* Vcc 5 V, Vpp1 = Vcc */
    wr(s, R_POWER, 0x80 | 0x10 | 0x01);         /* outputs on */
}

static void power_off(u8 s)
{
    sk[s].addrwin = 0; sk[s].curvalid = 0;
    wr(s, R_ADDRWIN, 0);
    wr(s, R_INTCTL, 0);
    wr(s, R_POWER, 0);
}

/* ---------------------------------------------------------------- CIS walking
 * The client's tuple structure: Socket(2) Attributes(2) DesiredTuple(1) TupleOffset(1) Flags(2)
 * LinkOffset(4) CISOffset(4) then TupleCode/TupleLink (GetFirst/Next) or DataMax(2) DataLen(2) Data.
 * Flags, LinkOffset and CISOffset are ours. */
#define TF_COMMON 0x01                  /* current tuple is in common memory */
#define TF_LINK   0x02                  /* a long link is pending */
#define TF_LINKC  0x04                  /* ... to common memory */
#define TF_NOLINK 0x08                  /* NO_LINK seen in this chain */
#define TF_SEENLL 0x10                  /* an explicit long link seen in this chain */
#define TF_IMPL   0x20                  /* the implied link to common memory 0 was taken */

#pragma pack(push, 1)
typedef struct { u16 sock, attr; u8 desired, offs; u16 flags; u32 linkoff, cisoff; u8 code, link; } Tup;
#pragma pack(pop)

static int linktarget_ok(u8 s, u8 common, u32 at)
{
    return tb(s, common, at) == 0x13 && tb(s, common, at + 1) >= 3 && tb(s, common, at + 2) == 'C' &&
           tb(s, common, at + 3) == 'I' && tb(s, common, at + 4) == 'S';
}

/* first: start of the chain, else the tuple after t->cisoff. Fills code/link/cisoff/flags. */
static u16 walk(u8 s, Tup __far *t, int first)
{
    u8 common, code, link;
    u16 fl, n;
    u32 cur;
    if (first) { fl = 0; cur = 0; t->linkoff = 0; }
    else {
        fl = t->flags; cur = t->cisoff; common = (u8)(fl & TF_COMMON);
        code = tb(s, common, cur);
        if (code == 0x00) cur++;
        else {
            link = tb(s, common, cur + 1);
            if (code == 0xFF || link == 0xFF) cur = 0xFFFFFFFFUL;      /* end of this chain */
            else cur += 2 + link;
        }
    }
    for (n = 0; n < 512; n++) {
        common = (u8)(fl & TF_COMMON);
        code = cur == 0xFFFFFFFFUL ? 0xFF : tb(s, common, cur);
        link = code == 0xFF ? 0xFF : tb(s, common, cur + 1);
        if (code == 0x00) { cur++; continue; }
        if (code == 0xFF || cur >= 0x8000UL) {                           /* end: follow a link, if any */
            if (!(fl & TF_LINK) && !common && !(fl & (TF_NOLINK | TF_SEENLL | TF_IMPL))) {
                fl |= TF_LINK | TF_LINKC | TF_IMPL; t->linkoff = 0;      /* the standard's implied LONGLINK_C to 0 */
            }
            if (!(fl & TF_LINK)) return CS_NO_MORE_ITEMS;
            common = (u8)((fl & TF_LINKC) != 0);
            cur = t->linkoff;
            fl = (fl & TF_IMPL) | (common ? TF_COMMON : 0);
            if (!linktarget_ok(s, common, cur)) return CS_NO_MORE_ITEMS;
            continue;                                                    /* the LINKTARGET is a tuple too */
        }
        if (code == 0x11 || code == 0x12) {                              /* LONGLINK_A / _C */
            t->linkoff = (u32)tb(s, common, cur + 2) | ((u32)tb(s, common, cur + 3) << 8) |
                         ((u32)tb(s, common, cur + 4) << 16) | ((u32)tb(s, common, cur + 5) << 24);
            fl = (fl & ~TF_LINKC) | TF_LINK | TF_SEENLL | (code == 0x12 ? TF_LINKC : 0);
        } else if (code == 0x14) fl |= TF_NOLINK;
        if ((t->desired == 0xFF || t->desired == code) &&
            ((t->attr & 1) || (code != 0x11 && code != 0x12 && code != 0x13 && code != 0x14))) {
            t->cisoff = cur; t->flags = fl; t->code = code; t->link = link;
            return CS_SUCCESS;
        }
        if (link == 0xFF) { cur = 0xFFFFFFFFUL; continue; }
        cur += 2 + link;
    }
    return CS_NO_MORE_ITEMS;
}

/* what we keep about a card: manufacturer, configuration registers, function */
static void card_info(u8 s)
{
    static Tup t;
    Sock *k = &sk[s];
    u16 i;
    k->manf = k->prod = 0; k->cfgbase = 0; k->cfgpresent = 0; k->funcid = 0xFF; k->devtype = 0;
    fmemset(&t, 0, sizeof(t));
    t.desired = 0xFF;
    for (i = 0; i < 64 && walk(s, &t, i == 0) == CS_SUCCESS; i++) {
        u32 o = t.cisoff;
        if (t.code == 0x20 && t.link >= 4) {
            k->manf = tb(s, t.flags & TF_COMMON, o + 2) | (tb(s, t.flags & TF_COMMON, o + 3) << 8);
            k->prod = tb(s, t.flags & TF_COMMON, o + 4) | (tb(s, t.flags & TF_COMMON, o + 5) << 8);
        } else if (t.code == 0x1A && t.link >= 4 && !k->cfgbase) {
            u8 sz = tb(s, 0, o + 2), rasz = (sz & 3) + 1, j;
            for (j = 0; j < rasz; j++) k->cfgbase |= (u32)tb(s, 0, o + 4 + j) << (8 * j);
            k->cfgpresent = tb(s, 0, o + 4 + rasz);
        } else if (t.code == 0x21 && t.link >= 1) k->funcid = tb(s, t.flags & TF_COMMON, o + 2);
        else if (t.code == 0x01 && t.link >= 1 && !k->devtype) k->devtype = tb(s, 0, o + 2) >> 4;
    }
}

static const char *funcname(u8 f)
{
    static const char *const n[] = { "multi-function", "memory", "serial/modem", "parallel", "disk", "video",
                                     "network", "AIMS", "SCSI" };
    return f < 9 ? n[f] : f == 0xFF ? "no function ID" : "other";
}

/* ---------------------------------------------------------------- events */
static struct { u8 cli, ev, sock; u16 info; } q[32];
static u8 qh, qt;

static void post(u8 c, u8 ev, u8 sock, u16 info)
{
    u16 f = pushf_cli();
    u8 n = (qt + 1) & 31;
    if (n != qh) { q[qt].cli = c; q[qt].ev = ev; q[qt].sock = sock; q[qt].info = info; qt = n; }
    popf(f);
}

static u16 evbit(u8 ev)
{
    switch (ev) {
    case EV_CARD_INSERTION: case EV_CARD_REMOVAL: return 0x0080;
    case EV_PM_RESUME: case EV_PM_SUSPEND: return 0x0100;
    case EV_CARD_RESET: return 0x0200;
    }
    return 0xFFFF;
}

static void broadcast(u8 ev, u8 sock)
{
    u8 c;
    for (c = 0; c < MAXCLI; c++)
        if (cl[c].used && ((cl[c].mask | sk[sock].sockmask[c]) & evbit(ev))) post(c, ev, sock, 0);
}

static void deliver(void)
{
    while (qh != qt) {
        u16 f = pushf_cli();
        u8 c = q[qh].cli, ev = q[qh].ev, so = q[qh].sock;
        u16 info = q[qh].info;
        qh = (qh + 1) & 31;
        popf(f);
        if (!cl[c].used) continue;
        if (cl[c].ioc) {
            u8 n = (cl[c].rt + 1) & 15;
            if (n != cl[c].rh) { cl[c].ring[cl[c].rt][0] = ev; cl[c].ring[cl[c].rt][1] = so; cl[c].rt = n; }
            cl[c].pend = 1;
            if (ctxhook) dh_ctxarm(ctxhook);
            continue;
        }
        cb_call(cl[c].cboff, cl[c].cbsel, ev, so, info, cl[c].cdata[0], cl[c].cdata[1], cl[c].cdata[2], 0, 0);
    }
}

void __cdecl ctx_c(void)
{
    u8 c;
    for (c = 0; c < MAXCLI; c++)
        if (cl[c].used && cl[c].ioc && cl[c].pend) { cl[c].pend = 0; if (cl[c].sem) dh_sem(SEM_POST, cl[c].sem); }
}

/* ---------------------------------------------------------------- configuration on the card */
static void cfg_regs(u8 s)
{
    Sock *k = &sk[s];
    if (k->cfgpres & 0x08) cardwr(s, k->cfgbase + 6, k->cfgcopy);
    if (k->cfgpres & 0x04) cardwr(s, k->cfgbase + 4, k->cfgpin);
    if (k->cfgpres & 0x02) cardwr(s, k->cfgbase + 2, k->cfgstatus);
    if (k->cfgpres & 0x01) cardwr(s, k->cfgbase, k->cfgindex);
}

static void apply_config(u8 s)
{
    Sock *k = &sk[s];
    u8 n, ctl = 0, bits = 0;
    for (n = 0; n < 2; n++) {
        u16 st = k->io[n], sp = st + k->ion[n] - 1;
        if (!k->ion[n] || k->ioown != k->cfgown) continue;
        wr(s, R_IO(n) + 0, (u8)st); wr(s, R_IO(n) + 1, (u8)(st >> 8));
        wr(s, R_IO(n) + 2, (u8)sp); wr(s, R_IO(n) + 3, (u8)(sp >> 8));
        if (k->ioattr[n] & 0x08) ctl |= (u8)(0x03 << (4 * n));            /* 16-bit, width from IOCS16 */
        bits |= 0x40 << n;
    }
    wr(s, R_IOCTL, ctl);
    wr(s, R_INTCTL, (u8)(IC_RESET | (k->inttype == 2 ? IC_IOCARD : 0) |
                         ((k->cfgattr & 2) && k->irq && k->irqown == k->cfgown ? k->irq : 0)));
    cfg_regs(s);
    setwin(s, 0xC0, 0);
    setwin(s, bits, 1);
}

static void restore_windows(u8 s)
{
    u8 w;
    for (w = 0; w < NWIN; w++) {
        Sock *k = &sk[s];
        u16 st, sp, off;
        if (!k->win[w].own) continue;
        st = (u16)(k->win[w].base >> 12); sp = (u16)((k->win[w].base + k->win[w].size - 1) >> 12);
        off = (u16)((k->win[w].cardoff >> 12) - st) & 0x3FFF;
        wr(s, R_MEM(w) + 0, (u8)st); wr(s, R_MEM(w) + 1, (u8)(((st >> 8) & 0x0F) | (k->win[w].attr & 0x08 ? 0x80 : 0)));
        wr(s, R_MEM(w) + 2, (u8)sp); wr(s, R_MEM(w) + 3, (u8)(((sp >> 8) & 0x0F) | 0x40));
        wr(s, R_MEM(w) + 4, (u8)off); wr(s, R_MEM(w) + 5, (u8)(((off >> 8) & 0x3F) | (k->win[w].attr & 0x02 ? 0x40 : 0)));
        setwin(s, (u8)(1 << w), (k->win[w].attr & 0x04) != 0);
    }
}

/* card powered, reset done: bring back what clients had set up (after a resume or a reset) */
static void restore(u8 s)
{
    restore_windows(s);
    if (sk[s].cfgown) apply_config(s);
}

/* ---------------------------------------------------------------- socket state machine (timer) */
static void card_up(u8 s)
{
    Sock *k = &sk[s];
    k->state = S_UP;
    card_info(s);
    if (k->resuming) {
        k->resuming = 0;
        restore(s);
        lg(1, "socket %u: card powered again after a suspend", s);
        broadcast(EV_PM_RESUME, s);
        return;
    }
    lg(1, "socket %u: card %04X/%04X inserted, %s", s, k->manf, k->prod, funcname(k->funcid));
    broadcast(EV_CARD_INSERTION, s);
}

static void card_gone(u8 s)
{
    Sock *k = &sk[s];
    u8 w;
    power_off(s);
    k->state = S_EMPTY; k->resuming = 0;
    fmemset(k->diag, 0, sizeof(k->diag));
    for (w = 0; w < NWIN; w++) k->win[w].attr &= ~0x04;
    lg(1, "socket %u: card removed", s);
    broadcast(EV_CARD_REMOVAL, s);
}

static void poll(u8 s)
{
    Sock *k = &sk[s];
    u8 st = rd(s, R_STATUS), cd = (st & ST_DETECT) == ST_DETECT;
    switch (k->state) {
    case S_EMPTY:
        if (cd) { k->state = S_DEBOUNCE; k->tick = 4; }
        break;
    case S_DEBOUNCE:
        if (!cd) k->state = S_EMPTY;
        else if (!--k->tick) { power_on(s); k->state = S_POWER; k->tick = 10; }     /* 300 ms to settle */
        break;
    case S_POWER:
        if (!cd) { power_off(s); k->state = S_EMPTY; break; }
        if (!--k->tick) { wr(s, R_INTCTL, IC_RESET); k->state = S_RESET; k->tick = 130; }   /* up to 4 s for READY */
        break;
    case S_RESET:
        if (!cd) { power_off(s); k->state = S_EMPTY; k->resuming = 0; break; }
        if ((st & ST_READY) || !--k->tick) {
            if (!(st & ST_READY)) lg(1, "socket %u: card never signalled ready", s);
            card_up(s);
        }
        break;
    case S_UP:
        if (!cd) card_gone(s);
        else if (!(st & ST_POWERON)) {          /* lost power behind our back: the machine was suspended */
            lg(1, "socket %u: power lost (suspend?), powering the card again", s);
            k->resuming = 1;
            power_on(s); k->state = S_POWER; k->tick = 10;
        }
        break;
    }
}

void __cdecl timer_c(void)
{
    u8 s;
    if (intimer || initmode) return;
    intimer = 1;
    for (s = 0; s < nsock; s++) poll(s);
    deliver();
    intimer = 0;
}

/* INIT: bring up a card that is already in, waiting here */
static void card_up_now(u8 s)
{
    u16 i;
    Sock *k = &sk[s];
    power_off(s);
    delay_ms(100);
    power_on(s);
    delay_ms(300);
    wr(s, R_INTCTL, IC_RESET);
    for (i = 0; i < 400 && !(rd(s, R_STATUS) & ST_READY); i++) delay_ms(10);
    if (!(rd(s, R_STATUS) & ST_READY)) LOG("socket %u: card never signalled ready", s);
    k->state = S_UP;
    card_info(s);
}

/* ---------------------------------------------------------------- resources */
static int io_overlap(u16 a, u16 n, u16 b, u16 m) { return n && m && a < b + m && b < a + n; }

static int io_ok(u8 s, u16 base, u16 n)
{
    u16 i;
    u8 t, j;
    if (base < 0x100 || (u32)base + n > 0x10000UL) return 0;
    for (i = 0; i < sizeof(ioexcl) / sizeof(ioexcl[0]); i++) if (io_overlap(base, n, ioexcl[i][0], ioexcl[i][1] - ioexcl[i][0] + 1)) return 0;
    if (base >= pcic && base < pcic + 8) return 0;
    for (t = 0; t < nsock; t++) for (j = 0; j < 2; j++) {
        if (sk[t].ioown && io_overlap(base, n, sk[t].io[j], sk[t].ion[j])) return 0;
    }
    for (i = 0; i < n; i++) if (inb(base + i) != 0xFF) return 0;      /* something answers there */
    (void)s;
    return 1;
}

static int in_iopool(u16 base, u16 n)
{
    u8 i;
    for (i = 0; i < niopool; i++) if (base >= iopool[i][0] && (u32)base + n - 1 <= iopool[i][1]) return 1;
    return 0;
}

static u16 io_find(u8 s, u16 n, u8 lines)
{
    u16 al = 1, b;
    u8 i;
    while (al < n) al <<= 1;
    if (lines && lines < 16 && (1u << lines) > al) al = 1u << lines;
    for (i = 0; i < niopool; i++)
        for (b = (iopool[i][0] + al - 1) & ~(al - 1); b && (u32)b + n - 1 <= iopool[i][1]; b += al)
            if (io_ok(s, b, n)) return b;
    return 0;
}

static int irq_busy(u8 n, int asked)
{
    u8 s;
    for (s = 0; s < nsock; s++) if (sk[s].irqown && sk[s].irq == n) return 1;
    if (asked) return 0;            /* asked for by number: the client may well have hooked it already */
    if (n < 8) { if (!(inb(0x21) & (1 << n))) return 1; }        /* unmasked: some driver has it */
    else if (!(inb(0xA1) & (1 << (n - 8)))) return 1;
    return 0;
}

static u8 irq_find(u16 mask)
{
    u8 i, n;
    for (n = 3; n < 16; n++)        /* one IRQ asked for by number (in the pool or not) */
        if (mask == (1u << n)) return n != 8 && n != 13 && n != 14 && !irq_busy(n, 1) ? n : 0;
    for (i = 0; i < nirqpool; i++) { n = irqpool[i]; if ((mask & (1 << n)) && !irq_busy(n, 0)) return n; }
    return 0;
}

static int mem_page_free(u32 phys)
{
    u8 s, w;
    for (s = 0; s < nsock; s++) {
        if (sk[s].phys == phys) return 0;
        for (w = 0; w < NWIN; w++)
            if (sk[s].win[w].own && phys >= sk[s].win[w].base && phys < sk[s].win[w].base + sk[s].win[w].size) return 0;
    }
    return 1;
}

static u32 mem_find(u32 size)
{
    u32 b, o;
    for (b = (u32)memlo << 4; b + size <= ((u32)memhi << 4) + 16; b += 4096) {
        for (o = 0; o < size && mem_page_free(b + o); o += 4096) ;
        if (o >= size) return b;
    }
    return 0;
}

/* ---------------------------------------------------------------- Card Services */
#define ARG8(o)   (a[o])
#define ARG16(o)  (*(u16 __far *)(a + (o)))
#define ARG32(o)  (*(u32 __far *)(a + (o)))
#define NEED(n)   if (len < (n)) return CS_BAD_ARG_LENGTH
#define SOCK()    if (ARG16(0) >= nsock) return CS_BAD_SOCKET; s = (u8)ARG16(0); k = &sk[s]
#define CARD()    if (k->state != S_UP) return CS_NO_CARD

static int client(u16 h) { return (h >> 8) == 0x53 && (h & 0xFF) >= 1 && (h & 0xFF) <= MAXCLI && cl[(h & 0xFF) - 1].used ? (h & 0xFF) : 0; }
#define CLIENT()  if (!(c = client(dx))) return CS_BAD_HANDLE

static void release_all(u8 c)
{
    u8 s, w;
    for (s = 0; s < nsock; s++) {
        Sock *k = &sk[s];
        if (k->cfgown == c) {
            setwin(s, 0xC0, 0);
            if (k->state == S_UP) { wr(s, R_INTCTL, IC_RESET); if (k->cfgpres & 1) cardwr(s, k->cfgbase, 0); }
            k->cfgown = 0;
        }
        if (k->ioown == c) { k->ioown = 0; k->ion[0] = k->ion[1] = 0; }
        if (k->irqown == c) { k->irqown = 0; k->irq = 0; }
        for (w = 0; w < NWIN; w++) if (k->win[w].own == c) { setwin(s, (u8)(1 << w), 0); k->win[w].own = 0; }
        k->sockmask[c - 1] = 0;
    }
}

static const char *fnname(u8 fn)
{
    switch (fn) {
    case 0x02: return "DeregisterClient"; case 0x04: return "GetConfigurationInfo"; case 0x07: return "GetFirstTuple";
    case 0x0A: return "GetNextTuple"; case 0x0B: return "GetCardServicesInfo"; case 0x0C: return "GetStatus";
    case 0x0D: return "GetTupleData"; case 0x10: return "RegisterClient"; case 0x11: return "ResetCard";
    case 0x14: return "MapMemPage"; case 0x17: return "ModifyWindow"; case 0x1B: return "ReleaseIO";
    case 0x1C: return "ReleaseIRQ"; case 0x1D: return "ReleaseWindow"; case 0x1E: return "ReleaseConfiguration";
    case 0x1F: return "RequestIO"; case 0x20: return "RequestIRQ"; case 0x21: return "RequestWindow";
    case 0x22: return "RequestSocketMask"; case 0x27: return "ModifyConfiguration"; case 0x2B: return "ValidateCIS";
    case 0x2C: return "RequestExclusive"; case 0x2D: return "ReleaseExclusive"; case 0x2E: return "GetEventMask";
    case 0x2F: return "ReleaseSocketMask"; case 0x30: return "RequestConfiguration"; case 0x31: return "SetEventMask";
    case 0x36: return "AccessConfigurationRegister"; case 0x03: return "GetClientInfo"; case 0x0E: return "GetFirstClient";
    case 0x2A: return "GetNextClient"; case 0x37: return "GetFirstWindow"; case 0x38: return "GetNextWindow";
    case 0x34: return "VendorSpecific";
    }
    return 0;
}

static u16 cs_fn(u8 fn, u16 dx, u16 cx, u8 __far *a, u16 si, u16 di)
{
    u16 len = cx, c, i;
    u8 s, w;
    Sock *k;
    switch (fn) {
    case 0x0B: {                                    /* GetCardServicesInfo */
        static const char vend[] = "AIROWL Card Services for 82365-type sockets";
        static u8 info[14 + sizeof(vend)];
        struct { u16 len; char sig[2]; u16 count, rev, level, voff, vlen; } __far *h = (void __far *)info;
        h->len = sizeof(info); h->sig[0] = 'C'; h->sig[1] = 'S'; h->count = nsock;
        h->rev = (VER_MAJOR << 8) | VER_MINOR; h->level = 0x0210; h->voff = 14; h->vlen = sizeof(vend);
        fmemcpy(info + 14, vend, sizeof(vend));
        fmemcpy(a, info, len < sizeof(info) ? len : sizeof(info));
        if (len >= 2) ARG16(0) = len < sizeof(info) ? len : sizeof(info);
        return CS_SUCCESS;
    }
    case 0x10: {                                    /* RegisterClient */
        NEED(14);
        for (c = 0; c < MAXCLI && cl[c].used; c++) ;
        if (c == MAXCLI) return CS_OUT_OF_RESOURCE;
        fmemset(&cl[c], 0, sizeof(cl[c]));
        cl[c].attr = ARG16(0); cl[c].mask = ARG16(2);
        for (i = 0; i < 4; i++) cl[c].cdata[i] = ARG16(4 + 2 * i);
        cl[c].cboff = si; cl[c].cbsel = di;
        if (!si && !di) { cl[c].ioc = 1; cl[c].sem = reg_sem; }   /* through the IOCtl: events to a ring */
        cl[c].used = 1;
        for (s = 0; s < nsock; s++) {
            sk[s].sockmask[c] = 0;
            if (sk[s].state == S_UP) post((u8)c, EV_CARD_INSERTION, s, 0);   /* cards already in */
        }
        post((u8)c, EV_REG_COMPLETE, 0, 0);
        ret_dx = 0x5300 | (c + 1);
        lg(1, "client %04X registered (attributes %04X, events %04X)", ret_dx, cl[c].attr, cl[c].mask);
        return CS_SUCCESS;
    }
    case 0x02:                                      /* DeregisterClient */
        CLIENT();
        release_all((u8)c);
        cl[c - 1].used = 0;
        return CS_SUCCESS;
    case 0x07: case 0x0A: {                         /* GetFirstTuple, GetNextTuple */
        NEED(18);
        SOCK(); CARD();
        return walk(s, (Tup __far *)a, fn == 0x07);
    }
    case 0x0D: {                                    /* GetTupleData */
        Tup __far *t = (Tup __far *)a;
        u16 mx, n, tl;
        u8 cm;
        NEED(20);
        SOCK(); CARD();
        cm = (u8)(t->flags & TF_COMMON);
        tl = 2 + tb(s, cm, t->cisoff + 1);
        mx = ARG16(16);
        if (mx > len - 20) mx = len - 20;
        n = t->offs < tl ? tl - t->offs : 0;
        if (n > mx) n = mx;
        for (i = 0; i < n; i++) a[20 + i] = tb(s, cm, t->cisoff + t->offs + i);
        ARG16(18) = n;
        return CS_SUCCESS;
    }
    case 0x2B: {                                    /* ValidateCIS */
        static Tup t;
        NEED(4);
        SOCK(); CARD();
        fmemset(&t, 0, sizeof(t)); t.desired = 0xFF;
        ARG16(2) = walk(s, &t, 1) == CS_SUCCESS ? 1 : 0;
        return CS_SUCCESS;
    }
    case 0x0C: {                                    /* GetStatus */
        u8 st;
        NEED(6);
        SOCK();
        st = rd(s, R_STATUS);
        ARG16(2) = 0; ARG16(4) = 0;
        if ((st & ST_DETECT) == ST_DETECT && k->state == S_UP) {
            ARG16(2) = 0x80 | ((st & ST_READY) ? 0x40 : 0) | ((st & ST_WP) ? 0x01 : 0);
            if (!(k->inttype == 2 && k->cfgown)) ARG16(2) |= ((st & 3) == 0 ? 0x10 : (st & 3) == 2 ? 0x20 : 0);   /* BVD on memory cards */
        }
        return CS_SUCCESS;
    }
    case 0x04: {                                    /* GetConfigurationInfo */
        NEED(37);
        SOCK(); CARD();
        fmemset(a + 2, 0, 35);
        ARG16(2) = k->cfgown ? (0x40 | (k->cfgattr & 2)) : 0;
        ARG8(4) = ARG8(5) = ARG8(6) = 50;
        ARG8(7) = k->cfgown ? k->inttype : 1;
        ARG32(8) = k->cfgbase;
        ARG8(12) = k->cfgstatus; ARG8(13) = k->cfgpin; ARG8(14) = k->cfgcopy; ARG8(15) = k->cfgindex;
        ARG8(16) = k->cfgpresent;
        ARG8(17) = k->devtype; ARG8(18) = k->funcid;
        ARG16(20) = k->manf; ARG16(22) = k->prod;
        ARG8(24) = k->cfgpresent & 0x0F;
        ARG8(25) = k->irqown ? k->irq : 0; ARG16(26) = k->irqown ? k->irqinfo : 0;
        if (k->ioown) {
            ARG16(28) = k->io[0]; ARG8(30) = k->ion[0]; ARG8(31) = k->ioattr[0];
            ARG16(32) = k->io[1]; ARG8(34) = k->ion[1]; ARG8(35) = k->ioattr[1]; ARG8(36) = k->iolines;
        }
        return CS_SUCCESS;
    }
    case 0x1F: {                                    /* RequestIO */
        u16 b1, b2;
        NEED(11);
        CLIENT();
        SOCK();
        if (k->ioown) return CS_IN_USE;
        if (k->cfgown) return CS_CONFIG_LOCKED;
        b1 = ARG16(2); b2 = ARG16(6);
        k->diag[2] = 1; *(u32 *)&k->diag[6] = b1; *(u32 *)&k->diag[10] = ARG8(4);
        if (ARG8(4)) {
            if (b1) { if (!io_ok(s, b1, ARG8(4))) return CS_IN_USE; }
            else if (!(b1 = io_find(s, ARG8(4), ARG8(10)))) return CS_OUT_OF_RESOURCE;
        }
        k->io[0] = b1; k->ion[0] = ARG8(4); k->ioattr[0] = ARG8(5); k->ioown = (u8)c;   /* held while finding range 2 */
        if (ARG8(8)) {
            if (b2) { if (!io_ok(s, b2, ARG8(8))) { k->ioown = 0; return CS_IN_USE; } }
            else if (!(b2 = io_find(s, ARG8(8), ARG8(10)))) { k->ioown = 0; return CS_OUT_OF_RESOURCE; }
        }
        k->io[1] = b2; k->ion[1] = ARG8(8); k->ioattr[1] = ARG8(9); k->iolines = ARG8(10);
        ARG16(2) = b1; ARG16(6) = b2;
        k->diag[2] = 2; *(u32 *)&k->diag[6] = 0; *(u32 *)&k->diag[10] = 0;
        lg(1, "socket %u: I/O %Xh (%u ports)%s to client %04X", s, b1, ARG8(4), in_iopool(b1, ARG8(4)) ? (char *)"" : (char *)" (outside the pool, asked for)", dx);
        return CS_SUCCESS;
    }
    case 0x1B:                                      /* ReleaseIO */
        NEED(2);
        CLIENT();
        SOCK();
        if (k->ioown != c) return CS_BAD_HANDLE;
        if (k->cfgown) return CS_CONFIG_LOCKED;
        k->ioown = 0; k->ion[0] = k->ion[1] = 0;
        return CS_SUCCESS;
    case 0x20: {                                    /* RequestIRQ */
        u16 mask;
        u8 n;
        NEED(8);
        CLIENT();
        SOCK();
        if (k->irqown) return CS_IN_USE;
        if (k->cfgown) return CS_CONFIG_LOCKED;
        mask = (ARG8(5) & 0x10) ? ARG16(6) : (1u << (ARG8(5) & 0x0F));
        if (!(n = irq_find(mask))) {
            for (n = 0; n < 16 && !(mask & (1u << n)); n++) ;
            k->diag[1] = 1; k->diag[5] = n;
            return CS_IN_USE;
        }
        k->diag[1] = 2; k->diag[5] = 0;
        k->irq = n; k->irqown = (u8)c; k->irqinfo = ARG8(5);
        ARG8(4) = n;
        lg(1, "socket %u: IRQ %u to client %04X", s, n, dx);
        return CS_SUCCESS;
    }
    case 0x1C:                                      /* ReleaseIRQ */
        NEED(2);
        CLIENT();
        SOCK();
        if (k->irqown != c) return CS_BAD_HANDLE;
        if (k->cfgown) return CS_CONFIG_LOCKED;
        k->irqown = 0; k->irq = 0;
        return CS_SUCCESS;
    case 0x30:                                      /* RequestConfiguration */
        NEED(17);
        CLIENT();
        SOCK(); CARD();
        if (k->cfgown) return CS_CONFIG_LOCKED;
        if (ARG8(4) && ARG8(4) != 50) return CS_BAD_VCC;      /* these sockets have 5 V only */
        if (ARG8(7) != 1 && ARG8(7) != 2) return CS_BAD_TYPE;
        k->cfgown = (u8)c; k->cfgattr = (u8)ARG16(2); k->inttype = ARG8(7);
        k->cfgbase = ARG32(8); k->cfgstatus = ARG8(12); k->cfgpin = ARG8(13); k->cfgcopy = ARG8(14);
        k->cfgindex = ARG8(15); k->cfgpres = ARG8(16);
        apply_config(s);
        lg(1, "socket %u: configured, index %02X at %lXh, %s, IRQ %u", s, k->cfgindex, k->cfgbase,
           k->inttype == 2 ? (char *)"I/O" : (char *)"memory", (k->cfgattr & 2) && k->irqown == c ? k->irq : 0);
        return CS_SUCCESS;
    case 0x27:                                      /* ModifyConfiguration: IRQ steering on/off */
        NEED(4);
        CLIENT();
        SOCK();
        if (k->cfgown != c) return CS_BAD_HANDLE;
        if (ARG16(2) & 0x04) { k->cfgattr = (u8)((k->cfgattr & ~2) | (ARG16(2) & 2)); if (k->state == S_UP) apply_config(s); }
        return CS_SUCCESS;
    case 0x1E:                                      /* ReleaseConfiguration */
        NEED(2);
        CLIENT();
        SOCK();
        if (k->cfgown != c) return CS_BAD_HANDLE;
        setwin(s, 0xC0, 0);
        if (k->state == S_UP) {
            wr(s, R_INTCTL, IC_RESET);              /* memory interface, no IRQ */
            if (k->cfgpres & 1) cardwr(s, k->cfgbase, 0);
        }
        k->cfgown = 0;
        return CS_SUCCESS;
    case 0x36: {                                    /* AccessConfigurationRegister */
        NEED(5);
        SOCK(); CARD();
        if (ARG8(2) == 1) cardwr(s, k->cfgbase + ARG8(3), ARG8(4));
        else ARG8(4) = cardrd(s, 0, k->cfgbase + ARG8(3));
        return CS_SUCCESS;
    }
    case 0x21: {                                    /* RequestWindow: DX = client in, window out */
        u32 base, size;
        NEED(13);
        CLIENT();
        SOCK();
        for (w = 0; w < NWIN && k->win[w].own; w++) ;
        if (w == NWIN) return CS_OUT_OF_RESOURCE;
        size = ARG32(8) ? (ARG32(8) + 4095) & ~4095UL : 4096;
        base = ARG32(4);
        k->diag[3] = 1; *(u32 *)&k->diag[14] = base; *(u32 *)&k->diag[18] = size;
        if (base) {
            u32 o;
            if (base & 4095) return CS_BAD_BASE;
            for (o = 0; o < size; o += 4096) if (!mem_page_free(base + o)) return CS_IN_USE;
        } else if (!(base = mem_find(size))) return CS_OUT_OF_RESOURCE;
        k->diag[3] = 2; *(u32 *)&k->diag[14] = 0; *(u32 *)&k->diag[18] = 0;
        k->win[w].own = (u8)c; k->win[w].attr = (u8)ARG16(2); k->win[w].base = base; k->win[w].size = size; k->win[w].cardoff = 0;
        setwin(s, (u8)(1 << w), 0);
        restore_windows(s);
        ARG32(4) = base; ARG32(8) = size;
        ret_dx = 0x5700 | (s << 4) | w;
        lg(1, "socket %u: window %u at %lXh, %lu KB, %s memory, client %04X", s, w, base, size >> 10,
           (k->win[w].attr & 2) ? (char *)"attribute" : (char *)"common", dx);
        return CS_SUCCESS;
    }
    case 0x14: case 0x17: case 0x1D: {              /* MapMemPage, ModifyWindow, ReleaseWindow: DX = window */
        if ((dx >> 8) != 0x57 || ((dx >> 4) & 0x0F) >= nsock || (dx & 0x0F) >= NWIN) return CS_BAD_WINDOW;
        s = (u8)((dx >> 4) & 0x0F); w = (u8)(dx & 0x0F); k = &sk[s];
        if (!k->win[w].own) return CS_BAD_WINDOW;
        if (fn == 0x1D) { setwin(s, (u8)(1 << w), 0); k->win[w].own = 0; return CS_SUCCESS; }
        if (fn == 0x14) { NEED(5); if (ARG8(4)) return CS_BAD_ARGS; k->win[w].cardoff = ARG32(0) & ~4095UL; }
        else { NEED(2); k->win[w].attr = (u8)((k->win[w].attr & ~0x0E) | (ARG16(0) & 0x0E)); }
        restore_windows(s);
        return CS_SUCCESS;
    }
    case 0x31: case 0x2E: {                         /* SetEventMask, GetEventMask */
        NEED(6);
        CLIENT();
        if (ARG16(0) & 1) {                         /* this socket */
            if (ARG16(4) >= nsock) return CS_BAD_SOCKET;
            if (fn == 0x31) sk[ARG16(4)].sockmask[c - 1] = ARG16(2); else ARG16(2) = sk[ARG16(4)].sockmask[c - 1];
        } else if (fn == 0x31) cl[c - 1].mask = ARG16(2); else ARG16(2) = cl[c - 1].mask;
        return CS_SUCCESS;
    }
    case 0x22: case 0x2F:                           /* RequestSocketMask, ReleaseSocketMask */
        NEED(2);
        CLIENT();
        SOCK();
        if (fn == 0x22) { NEED(4); k->sockmask[c - 1] = ARG16(2); } else k->sockmask[c - 1] = 0;
        return CS_SUCCESS;
    case 0x11:                                      /* ResetCard */
        NEED(2);
        CLIENT();
        SOCK(); CARD();
        wr(s, R_INTCTL, 0);
        delay_ms(20);
        wr(s, R_INTCTL, IC_RESET);
        for (i = 0; i < 200 && !(rd(s, R_STATUS) & ST_READY); i++) delay_ms(10);
        k->curvalid = 0;
        restore(s);
        post((u8)(c - 1), EV_RESET_COMPLETE, s, 0);
        broadcast(EV_CARD_RESET, s);
        return CS_SUCCESS;
    case 0x2C:                                      /* RequestExclusive: granted at once */
        NEED(2);
        CLIENT();
        SOCK(); CARD();
        post((u8)(c - 1), EV_EXCLUSIVE_DONE, s, 0);
        post((u8)(c - 1), EV_CARD_INSERTION, s, 0);
        return CS_SUCCESS;
    case 0x2D:                                      /* ReleaseExclusive */
        CLIENT();
        return CS_SUCCESS;
    case 0x0E: case 0x2A: {                         /* GetFirstClient, GetNextClient: handle in DX */
        NEED(4);
        SOCK();
        if (fn == 0x0E) i = 0;
        else { CLIENT(); i = c; }
        for (; i < MAXCLI; i++) {
            u8 n = (u8)(i + 1);
            if (!cl[i].used || cl[i].ioc) continue;
            if ((ARG16(2) & 1) && k->cfgown != n && k->ioown != n && k->irqown != n && !k->sockmask[i]
                && k->win[0].own != n && k->win[1].own != n && k->win[2].own != n && k->win[3].own != n) continue;
            ret_dx = 0x5300 | n;
            return CS_SUCCESS;
        }
        return CS_NO_MORE_ITEMS;
    }
    case 0x37: case 0x38: {                         /* GetFirstWindow, GetNextWindow: window handle in DX */
        NEED(13);
        if (fn == 0x37) { SOCK(); w = 0; }
        else {
            if ((dx >> 8) != 0x57 || ((dx >> 4) & 0x0F) >= nsock) return CS_BAD_HANDLE;
            s = (u8)((dx >> 4) & 0x0F); k = &sk[s]; w = (u8)((dx & 0x0F) + 1);
        }
        for (; w < NWIN; w++) {
            if (!k->win[w].own) continue;
            ARG16(0) = s; ARG16(2) = k->win[w].attr | 0x01;
            ARG32(4) = k->win[w].base; ARG32(8) = k->win[w].size; ARG8(12) = 0;
            ret_dx = 0x5700 | (s << 4) | w;
            return CS_SUCCESS;
        }
        return CS_NO_MORE_ITEMS;
    }
    case 0x03: {                                    /* GetClientInfo: the client answers (CLIENT_INFO event) */
        static const char gen[] = "Card Services client";
        u16 mx;
        NEED(6);
        CLIENT();
        if (ARG16(4) & 0xFF00) return CS_BAD_ARGS;  /* subfunction 0 only */
        mx = ARG16(0) < len ? ARG16(0) : len;
        ARG16(2) = 0;
        if (!cl[c - 1].ioc && cl[c - 1].cbsel)
            cb_call(cl[c - 1].cboff, cl[c - 1].cbsel, 0x14, 0, 0, cl[c - 1].cdata[0], cl[c - 1].cdata[1], cl[c - 1].cdata[2],
                    FP_OFF(a), FP_SEG(a));
        if (ARG16(2) < 20 || ARG16(2) > mx) {       /* it didn't: a plain entry */
            if (mx < 20 + sizeof(gen)) return CS_BAD_ARG_LENGTH;
            ARG16(2) = 20 + sizeof(gen); ARG16(4) = cl[c - 1].attr;
            ARG16(6) = 0x0100; ARG16(8) = 0x0210; ARG16(10) = 0;
            ARG16(12) = 20; ARG16(14) = sizeof(gen); ARG16(16) = 20 + sizeof(gen) - 1; ARG16(18) = 1;
            fmemcpy(a + 20, gen, sizeof(gen));
        }
        return CS_SUCCESS;
    }
    }
    return CS_UNSUPPORTED;
}

/* ---------------------------------------------------------------- IBM's VendorSpecific calls (PC Card Director) */
static u16 vendor(u16 dx, u16 len, u8 __far *a)
{
    u16 c, i;
    u8 s;
    Sock *k;
    NEED(4);
    if (ARG16(0) < len) len = ARG16(0);             /* the first word is the record's length */
    switch ((ARG8(2) << 8) | ARG8(3)) {
    case 0x0001: {                                  /* send an event to one client */
        NEED(15);
        if (!(c = client(ARG16(4)))) return CS_BAD_HANDLE;
        if (ARG16(7) >= nsock) return CS_BAD_SOCKET;
        s = (u8)ARG16(7);
        if (ARG16(13) != 0xFFFF && !((cl[c - 1].mask | sk[s].sockmask[c - 1]) & ARG16(13))) return CS_UNSUPPORTED;
        lg(1, "event %02X for socket %u sent to client %04X (PC Card Director)", ARG8(6), s, ARG16(4));
        if (cl[c - 1].ioc) { post((u8)(c - 1), ARG8(6), s, ARG16(9)); return CS_SUCCESS; }
        return cb_call(cl[c - 1].cboff, cl[c - 1].cbsel, ARG8(6), s, ARG16(9), cl[c - 1].cdata[0], cl[c - 1].cdata[1],
                       cl[c - 1].cdata[2], ARG16(11), 0);
    }
    case 0x0002:                                    /* the socket's resource record */
        NEED(0x1D);
        if (ARG16(4) >= nsock) return CS_BAD_SOCKET;
        fmemcpy(a + 6, sk[ARG16(4)].diag, 23);
        return CS_SUCCESS;
    case 0x0003: {                                  /* resource map: IRQs 0-15, 4 KB pages C0000h-FFFFFh */
        u32 p;
        NEED(0x54);
        for (i = 0; i < 16; i++) a[4 + i] = i == 2 || irq_busy((u8)i, 0) ? 0x80 : 0;
        for (i = 0, p = 0xC0000UL; i < 64; i++, p += 4096)
            a[20 + i] = p >= ((u32)memlo << 4) && p <= ((u32)memhi << 4) && mem_page_free(p) ? 0 : 0x80;
        return CS_SUCCESS;
    }
    case 0x0101:                                    /* socket flags */
        NEED(10);
        if (ARG16(4) >= nsock) return CS_BAD_SOCKET;
        if (ARG16(6)) return CS_BAD_ARGS;
        ARG16(8) = 0; ARG16(6) = 0x594D;
        return CS_SUCCESS;
    case 0x0104:                                    /* set the options */
        NEED(16);
        if (!client(dx)) return CS_BAD_HANDLE;
        if (ARG8(12) & 1) {
            if (!(ARG8(13) & 3)) return CS_BAD_ARGS;
            fmemcpy(settings, a + 4, 12); settings[8] &= 2; settings[10] &= 3; settings_dx = dx;
        }
        return CS_SUCCESS;
    case 0x0105:                                    /* read the options */
        NEED(16);
        fmemcpy(a + 4, settings, 12);
        ret_dx = settings_dx;
        return CS_SUCCESS;
    case 0x0201:                                    /* next event for an IOCtl client */
        NEED(13);
        if (!(c = client(ARG16(4))) || !cl[c - 1].ioc) return CS_BAD_HANDLE;
        {
            Client *t = &cl[c - 1];
            u16 f = pushf_cli();
            if (t->rh == t->rt) { popf(f); return 0x19; }
            ARG16(9) = 0; ARG16(11) = 0;
            ARG8(6) = t->ring[t->rh][0]; ARG16(7) = t->ring[t->rh][1];
            t->rh = (t->rh + 1) & 15;
            popf(f);
        }
        return CS_SUCCESS;
    case 0x0304:                                    /* socket counts: all, built in */
        NEED(6);
        ARG8(4) = nsock; ARG8(5) = nsock;
        return CS_SUCCESS;
    }
    (void)k;
    return CS_UNSUPPORTED;
}

/* ---------------------------------------------------------------- Card Services through the IOCtl (category 0Dh) */
static u16 ioctl_cs(u8 __far *rp)
{
    u8 __far *p = *(u8 __far * __far *)(rp + 15);
    u16 fn, h, len, r, c;
    u32 sem;
    if (rp[14] == 0x60 || rp[14] == 0x61) {         /* 60h: socket count, boot socket (none here) */
        u16 __far *d = *(u16 __far * __far *)(rp + 19);
        if (dh_verifyaccess(p, 6, 1) || dh_verifyaccess(d, 2, 1)) return 0x8103;
        if (*(u16 __far *)p != 6) r = 3;
        else if (rp[14] == 0x61) r = 7;
        else { ((u16 __far *)p)[1] = nsock; ((u16 __far *)p)[2] = 0xFFFF; r = 0; }
        *d = r;
        return r ? 0x8113 : 0x0100;
    }
    if (rp[14] != 0x4F) return 0x8103;
    if (dh_verifyaccess(p, 10, 1)) return 0x8103;
    fn = ((u16 __far *)p)[0]; h = ((u16 __far *)p)[1]; sem = *(u32 __far *)(p + 4); len = ((u16 __far *)p)[4];
    if (len > 0x400 || dh_verifyaccess(p, 10 + len, 1)) return 0x8103;
    ret_dx = h;
    switch (fn) {
    case 0x10:
        if (sem && dh_sem(SEM_OPEN, sem)) { r = CS_BAD_HANDLE; break; }
        reg_sem = sem;
        r = cs_fn(0x10, h, len, p + 10, 0, 0);
        reg_sem = 0;
        if (r && sem) dh_sem(SEM_CLOSE, sem);
        break;
    case 0x02:
        c = client(h);
        sem = c && cl[c - 1].ioc ? cl[c - 1].sem : 0;
        r = cs_fn(0x02, h, len, p + 10, 0, 0);
        if (!r && sem) dh_sem(SEM_CLOSE, sem);
        break;
    case 0x34:
        r = vendor(h, len, p + 10);
        break;
    case 0x04:
        r = cs_fn(0x04, h, len, p + 10, 0, 0);
        if (!r) { u8 s = (u8)*(u16 __far *)(p + 10); ret_dx = sk[s].cfgown ? 0x5300 | sk[s].cfgown : 0; }   /* IBM: owner in DX */
        break;
    case 0x0B: case 0x0C: case 0x07: case 0x0A: case 0x0D: case 0x0E: case 0x2A: case 0x03: case 0x37: case 0x38:
        r = cs_fn((u8)fn, h, len, p + 10, 0, 0);
        break;
    default:
        r = CS_UNSUPPORTED;
    }
    if (r && fn != 0x07 && fn != 0x0A && !(fn == 0x34 && r == 0x19)) {
        const char *nm = fnname((u8)fn);
        lg(1, "IOCtl %s %04X: status %02X", nm ? nm : "function", fn | 0xAF00, r);
    }
    ((u16 __far *)p)[0] = r; ((u16 __far *)p)[1] = ret_dx;
    return r ? 0x8113 : 0x0100;
}

u16 __cdecl cs_main(u16 si, u16 di, u16 ax, u16 dx, u16 cx, u8 __far *a)
{
    u16 r;
    u8 fn = (u8)ax;
    const char *nm;
    ret_dx = dx;
    if ((ax >> 8) != 0xAF) return CS_UNSUPPORTED;
    r = cs_fn(fn, dx, cx, a, si, di);
    if (cpl() == 3) unmap_ring3();
    nm = fnname(fn);
    if (r && fn != 0x0A && fn != 0x07)              /* "no more tuples" is the normal end of a search */
        lg(1, "%s %04X: %s%s status %02X", nm ? nm : "function", fn | 0xAF00, nm ? "" : "unsupported,", r == CS_UNSUPPORTED ? (char *)" (not supported)" : (char *)"", r);
    return r;
}

/* ---------------------------------------------------------------- status IOCtl (category 92h, function 1) */
#pragma pack(push, 1)
typedef struct {
    u8  vmaj, vmin, nsock, ctlid;
    u32 memphys[MAXSOCK];
    struct {
        u8  state, status, power, intctl, addrwin;
        u16 manf, prod;
        u32 cfgbase;
        u8  funcid, cfgown, cfgindex, inttype, irq, irqown;
        u16 io[2]; u8 ion[2], ioown;
        struct { u8 own, attr; u32 base, size, cardoff; } win[NWIN];
    } s[MAXSOCK];
    struct { u8 used; u16 attr, mask; u16 cboff, cbsel; } c[MAXCLI];
    u16 loghead;
    char log[4096];
} Stat;
#pragma pack(pop)

static void stat_fill(Stat __far *t)
{
    u8 s, w, c;
    fmemset(t, 0, sizeof(*t));
    t->vmaj = VER_MAJOR; t->vmin = VER_MINOR; t->nsock = nsock; t->ctlid = ctlid;
    for (s = 0; s < nsock; s++) {
        Sock *k = &sk[s];
        t->memphys[s] = k->phys;
        t->s[s].state = k->state; t->s[s].status = rd(s, R_STATUS); t->s[s].power = rd(s, R_POWER);
        t->s[s].intctl = rd(s, R_INTCTL); t->s[s].addrwin = rd(s, R_ADDRWIN);
        t->s[s].manf = k->manf; t->s[s].prod = k->prod; t->s[s].cfgbase = k->cfgbase; t->s[s].funcid = k->funcid;
        t->s[s].cfgown = k->cfgown; t->s[s].cfgindex = k->cfgindex; t->s[s].inttype = k->inttype;
        t->s[s].irq = k->irq; t->s[s].irqown = k->irqown;
        t->s[s].io[0] = k->io[0]; t->s[s].io[1] = k->io[1]; t->s[s].ion[0] = k->ion[0]; t->s[s].ion[1] = k->ion[1];
        t->s[s].ioown = k->ioown;
        for (w = 0; w < NWIN; w++) {
            t->s[s].win[w].own = k->win[w].own; t->s[s].win[w].attr = k->win[w].attr; t->s[s].win[w].base = k->win[w].base;
            t->s[s].win[w].size = k->win[w].size; t->s[s].win[w].cardoff = k->win[w].cardoff;
        }
    }
    for (c = 0; c < MAXCLI; c++) {
        t->c[c].used = cl[c].used; t->c[c].attr = cl[c].attr; t->c[c].mask = cl[c].mask;
        t->c[c].cboff = cl[c].cboff; t->c[c].cbsel = cl[c].cbsel;
    }
    t->loghead = loghead;
    fmemcpy(t->log, logbuf, sizeof(logbuf));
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

/* ---------------------------------------------------------------- INIT */
static u16 hexnum(const char __far **pp)
{
    const char __far *p = *pp;
    u16 v = 0;
    for (;; p++) {
        char ch = *p;
        if (ch >= '0' && ch <= '9') v = v * 16 + ch - '0';
        else if (ch >= 'a' && ch <= 'f') v = v * 16 + ch - 'a' + 10;
        else if (ch >= 'A' && ch <= 'F') v = v * 16 + ch - 'A' + 10;
        else break;
    }
    *pp = p;
    return v;
}

static u16 decnum(const char __far **pp)
{
    const char __far *p = *pp;
    u16 v = 0;
    while (*p >= '0' && *p <= '9') v = v * 10 + *p++ - '0';
    *pp = p;
    return v;
}

static int kw(const char __far *p, const char *k)
{
    for (; *k; p++, k++) { char ch = *p; if (ch >= 'a' && ch <= 'z') ch -= 32; if (ch != *k) return 0; }
    return 1;
}

static void parse(const char __far *p)
{
    while (*p && *p != ' ' && *p != '\t') p++;      /* our own file name */
    while (*p) {
        if (*p != '/' && *p != '-') { p++; continue; }
        p++;
        if (kw(p, "IO:") || kw(p, "IO=")) {
            p += 3; niopool = 0;
            while (niopool < 4) {
                u16 lo = hexnum(&p), hi = lo;
                if (*p == '-') { p++; hi = hexnum(&p); }
                if (lo && hi >= lo) { iopool[niopool][0] = lo; iopool[niopool][1] = hi; niopool++; }
                if (*p != ',') break;
                p++;
            }
            if (!niopool) { iopool[0][0] = 0x100; iopool[0][1] = 0x3FF; niopool = 1; }
        } else if (kw(p, "IRQ:") || kw(p, "IRQ=")) {
            p += 4; nirqpool = 0;
            while (nirqpool < 16) {
                u16 n = decnum(&p);
                if (n && n < 16 && n != 2) irqpool[nirqpool++] = (u8)n;
                if (*p != ',') break;
                p++;
            }
        } else if (kw(p, "MEM:") || kw(p, "MEM=")) {
            p += 4;
            memlo = hexnum(&p); memhi = memlo + 0xFF;
            if (*p == '-') { p++; memhi = hexnum(&p); }
            if (memlo < 0xA000 || memhi < memlo) { memlo = 0xD000; memhi = 0xDFFF; }
        } else if (kw(p, "V")) verbose = 1;
        while (*p && *p != ' ' && *p != '\t' && *p != '/') p++;
    }
}

/* a 4 KB page nobody answers in (all FFh with our window off) */
static int page_empty(u32 phys)
{
    u8 __far *w;
    u16 i, sel;
    int r = 1;
    if (cpl() == 0) {
        static u16 tsel;
        if (!tsel && dh_allocgdt(&tsel, 1)) return 0;
        sel = tsel;
        if (dh_phys2gdt(phys, 4096, sel)) return 0;
        w = MK_FP(sel, 0);
        for (i = 0; i < 4096 && r; i += 4) if (w[i] != 0xFF) r = 0;
    } else {
        if (!(w = dh_phys2uvirt(phys, 4096))) return 0;
        for (i = 0; i < 4096 && r; i += 4) if (w[i] != 0xFF) r = 0;
        dh_freeuvirt(w);
    }
    return r;
}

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

static u16 init(u8 __far *rp)
{
    u8 s, id;
    u16 sels[MAXSOCK], ds_, cs_;
    u32 b;

    DevHlp = *(void __far * __far *)(rp + 14);
    parse(*(const char __far * __far *)(rp + 18));
    say("\r\nOWLCS 0.4 - PC Card Services for 82365-type sockets (replaces PCMCIA.SYS + IBM2SS01.SYS)\r\n");

    id = rd(0, R_IDENT);
    ctlid = id;
    if ((id & 0xC0) != 0x80) { LOG("no 82365-type socket controller at %Xh (reads %02X): not loaded", pcic, id); return 0x810C; }
    for (s = 0; s < MAXSOCK; s++) {
        id = rd(s, R_IDENT);
        if ((id & 0xC0) != 0x80) break;
        sk[s].state = S_EMPTY;
    }
    nsock = s;
    VLOG("controller at %Xh, ID %02X, %u socket%s", pcic, ctlid, nsock, nsock == 1 ? (char *)"" : (char *)"s");

    for (s = 0; s < nsock; s++) { power_off(s); wr(s, R_CSCINT, 0); }   /* windows off before looking for free memory */

    /* our window per socket: the first empty pages of the memory range */
    for (s = 0, b = (u32)memlo << 4; s < nsock && b + 4096 <= ((u32)memhi << 4) + 16; b += 4096)
        if (page_empty(b)) sk[s++].phys = b;
        else VLOG("memory %lXh: in use, skipped", b);
    if (s < nsock) { LOG("no free memory for the CIS windows in %X0h-%XFh (/MEM:)", memlo, memhi); return 0x810C; }
    if (dh_allocgdt(sels, nsock)) { LOG("no GDT selectors"); return 0x810C; }
    for (s = 0; s < nsock; s++) sk[s].sel = sels[s];

    for (s = 0; s < nsock; s++) {
        if (!detected(s)) { LOG("socket %u: empty", s); continue; }
        card_up_now(s);
        LOG("socket %u: card %04X/%04X, %s%s", s, sk[s].manf, sk[s].prod, funcname(sk[s].funcid),
            sk[s].cfgbase ? (char *)"" : (char *)", no configuration registers");
    }
    VLOG("I/O pool %X-%Xh, IRQs %u %u %u %u..., memory %X0h-%XFh", iopool[0][0], iopool[0][1], irqpool[0], irqpool[1],
         irqpool[2], irqpool[3], memlo, memhi);
    unmap_ring3();
    if (dh_settimer(FP_OFF(timer_entry))) LOG("warning: no timer, insertions and removals won't be seen");
    if (!(ctxhook = dh_ctxalloc())) VLOG("no context hook: PC Card Director won't hear about insertions");
    initmode = 0;

    _asm { mov ax, cs
           mov cs_, ax
           mov ax, ds
           mov ds_, ax }
    *(u16 __far *)(rp + 14) = seglimit(cs_);
    *(u16 __far *)(rp + 16) = seglimit(ds_);
    return 0x0100;
}

void __cdecl strat_c(u8 __far *rp)
{
    u16 st = 0x0100;
    switch (rp[2]) {
    case 0x00: case 0x1B:                           /* INIT (DEVICE=), INIT (BASEDEV=) */
        st = init(rp);
        if (st != 0x0100) { *(u16 __far *)(rp + 14) = 0; *(u16 __far *)(rp + 16) = 0; }
        break;
    case 0x0D: case 0x0E: case 0x1F: break;         /* open, close, init complete */
    case 0x10: {                                    /* generic IOCtl */
        Stat __far *d = *(Stat __far * __far *)(rp + 19);
        if (rp[13] == 0x0D) { st = ioctl_cs(rp); break; }   /* Card Services for ring 3 (IBM's PC Card Director) */
        if (rp[13] != 0x92 || rp[14] != 1) { st = 0x8103; break; }
        if (dh_verifyaccess(d, sizeof(Stat), 1)) { st = 0x8103; break; }
        stat_fill(d);
        break;
    }
    default: st = 0x8103;
    }
    *(u16 __far *)(rp + 3) = st;
}
