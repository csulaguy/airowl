/* SPDX-License-Identifier: BSD-3-Clause
 * Cisco/Aironet 340/350 card access (I/O mode). Sequences follow the Linux airo driver
 * (Benjamin Reed et al., dual BSD/GPL). */
#include "airo.h"

#define IN(a, r)     inw((a)->io + (r))
#define OUT(a, r, v) outw((a)->io + (r), (v))

static int waitbusy(AIRO *a)
{
    u16 n;
    for (n = 0; n < 10000; n++) {
        if (!(IN(a, A_COMMAND) & COMMAND_BUSY)) return 1;
        delay_us(10);
        if ((n % 20) == 19) OUT(a, A_EVACK, EV_CLEARCOMMANDBUSY);
    }
    return 0;
}

/* returns 0 ok, -1 timeout, else the status word when its error bits are set */
int airo_cmd(AIRO *a, u16 cmd, u16 p0, u16 p1, u16 p2, u16 *rsp0)
{
    u32 tries = 600000UL;
    u16 st;
    if (IN(a, A_EVSTAT) & EV_CMD) OUT(a, A_EVACK, EV_CMD);
    OUT(a, A_PARAM0, p0);
    OUT(a, A_PARAM1, p1);
    OUT(a, A_PARAM2, p2);
    OUT(a, A_COMMAND, cmd);
    while (tries && !(IN(a, A_EVSTAT) & EV_CMD)) {
        if (IN(a, A_COMMAND) == cmd) OUT(a, A_COMMAND, cmd);   /* card missed it */
        tries--;
    }
    if (!tries) {
        if (IN(a, A_COMMAND) & COMMAND_BUSY) OUT(a, A_EVACK, EV_CLEARCOMMANDBUSY);
        a->lasterr = 0xFFFF;
        return -1;
    }
    st = IN(a, A_STATUS);
    if (rsp0) *rsp0 = IN(a, A_RESP0);
    if (IN(a, A_COMMAND) & COMMAND_BUSY) OUT(a, A_EVACK, EV_CLEARCOMMANDBUSY);
    OUT(a, A_EVACK, EV_CMD);
    a->lasterr = st;
    if ((st & 0x7F00) && cmd != CMD_SOFTRESET) return st;
    return 0;
}

static int bap_setup(AIRO *a, u16 rid, u16 off, int bap)
{
    int timeout = 50, retries = 3;
    OUT(a, A_SELECT0 + bap, rid);
    OUT(a, A_OFFSET0 + bap, off);
    for (;;) {
        u16 st = IN(a, A_OFFSET0 + bap);
        if (st & BAP_BUSY) {
            if (timeout--) continue;
        } else if (st & BAP_ERR) {
            return -1;
        } else if (st & BAP_DONE) {
            return 0;
        }
        if (!retries--) return -1;
        OUT(a, A_SELECT0 + bap, rid);
        OUT(a, A_OFFSET0 + bap, off);
        timeout = 50;
    }
}

static void bap_read(AIRO *a, void __far *buf, u16 n, int bap)
{
    insw_far(a->io + A_DATA0 + bap, buf, (n + 1) >> 1);
}

static void bap_write(AIRO *a, const void __far *buf, u16 n, int bap)
{
    outsw_far(a->io + A_DATA0 + bap, buf, (n + 1) >> 1);
}

int airo_readrid(AIRO *a, u16 rid, void __far *buf, u16 len)
{
    u16 l;
    int rc = airo_cmd(a, CMD_ACCESS, rid, 0, 0, 0);
    if (rc) return rc;
    if (bap_setup(a, rid, 0, BAP1)) return -2;
    bap_read(a, buf, 2, BAP1);
    l = *(u16 __far *)buf;
    if (l > len) l = len;
    if (l <= 4) return -3;
    bap_read(a, (u8 __far *)buf + 2, l - 2, BAP1);
    return 0;
}

int airo_writerid(AIRO *a, u16 rid, void __far *buf, u16 len)
{
    int rc;
    *(u16 __far *)buf = len;
    rc = airo_cmd(a, CMD_ACCESS, rid, 0, 0, 0);
    if (rc) return rc;
    if (bap_setup(a, rid, 0, BAP1)) return -2;
    bap_write(a, buf, len, BAP1);
    return airo_cmd(a, 0x100 | CMD_ACCESS, rid, 0, 0, 0);
}

static int alloc_tx(AIRO *a, int i)
{
    u16 loop = 3000, ctl;
    if (airo_cmd(a, CMD_ALLOCATETX, AIRO_MTU, 0, 0, 0)) return -1;
    while (!(IN(a, A_EVSTAT) & EV_ALLOC) && --loop) delay_us(10);
    if (!loop) return -2;
    a->fid[i] = IN(a, A_TXALLOCFID);
    OUT(a, A_EVACK, EV_ALLOC);
    ctl = TXCTL_TXOK | TXCTL_TXEX | TXCTL_NORELEASE;          /* 802.3, ethertype payload */
    if (bap_setup(a, a->fid[i], 8, BAP1)) return -3;
    bap_write(a, &ctl, 2, BAP1);
    a->fidbusy[i] = 0;
    return 0;
}

ConfigRid airo_cfg;         /* big: keep them off the (kernel) stack */
CapabilityRid airo_cap;
u8 airo_rssi[256][2];
static u8 rssibuf[2 + 512];
static SsidRid ssid;
static WepKeyRid wk;
#define cfg airo_cfg
#define cap airo_cap
#define V if (a->verbose) dlog

static void hex6(char *o, const u8 __far *m)
{
    static const char h[] = "0123456789ABCDEF";
    int i;
    for (i = 0; i < 6; i++) { *o++ = h[m[i] >> 4]; *o++ = h[m[i] & 15]; if (i < 5) *o++ = ':'; }
    *o = 0;
}

static void cpy(char *d, const char __far *s, int n)
{
    int i;
    for (i = 0; i < n && s[i]; i++) d[i] = s[i];
    d[i] = 0;
    while (i > 0 && d[i - 1] == ' ') d[--i] = 0;
}

/* a NOP with a short timeout: tells whether a card is decoding this I/O window */
/* "1 2 5.5 11 " from rates in 500 kb/s units (bit 7 = basic rate) */
static void ratestr(char *r, const u8 __far *rt)
{
    int i, n = 0;
    for (i = 0; i < 8 && rt[i]; i++) {
        u8 x = rt[i] & 0x7F;
        if (x / 2 >= 10) r[n++] = '0' + x / 20;
        r[n++] = '0' + (x / 2) % 10;
        if (x & 1) { r[n++] = '.'; r[n++] = '5'; }
        r[n++] = ' ';
    }
    r[n] = 0;
}

/* the firmware takes a while to start after power-up/reset: keep asking for up to 'ms' */
int airo_probe_wait(AIRO *a, u16 ms)
{
    int r = -2;
    u16 t;
    for (t = 0; t <= ms; t += 100) {
        if ((r = airo_probe(a)) == 0) return 0;
        delay_ms(100);
    }
    return r;
}
int airo_probe(AIRO *a)
{
    u16 n, st;
    if (inw(a->io + A_EVSTAT) == 0xFFFF && inw(a->io + A_COMMAND) == 0xFFFF) return -1;
    if (inw(a->io + A_EVSTAT) & EV_CMD) outw(a->io + A_EVACK, EV_CMD);
    outw(a->io + A_COMMAND, CMD_NOP);
    for (n = 0; n < 2000; n++) {
        if (inw(a->io + A_EVSTAT) & EV_CMD) {
            st = inw(a->io + A_STATUS);
            outw(a->io + A_EVACK, EV_CMD);
            return (st & 0xFF) == CMD_NOP ? 0 : -3;
        }
        delay_us(50);
    }
    return -2;
}

int airo_init(AIRO *a)
{
    int i, rc;
    u16 n;

    OUT(a, A_EVINTEN, 0);
    waitbusy(a);
    OUT(a, A_COMMAND, CMD_SOFTRESET);
    delay_ms(200);
    waitbusy(a);
    delay_ms(200);
    if ((rc = airo_cmd(a, CMD_NOP, 0, 0, 0, 0)) != 0) { dlog("NOP failed %x", rc); return -1; }
    airo_cmd(a, CMD_MAC_DISABLE, 0, 0, 0, 0);

    fmemset(&cap, 0, sizeof(cap));
    if (airo_readrid(a, RID_CAPABILITIES, &cap, sizeof(cap)) == 0) {
        fmemcpy(a->prodname, cap.prodName, 16);
        a->prodname[16] = 0;
        a->softver = cap.softVer;
        a->softsub = cap.softSubVer;
        dlog("card: %s firmware %x.%x", a->prodname, cap.softVer, cap.softSubVer);
        if (a->verbose) {
            char m[33], v[9], f[18], r[40];
            cpy(m, cap.manName, 32); cpy(v, cap.prodVer, 8); hex6(f, cap.factoryAddr);
            ratestr(r, cap.supportedRates);
            dlog("  maker \"%s\", product version \"%s\", product %x", m, v, cap.prodNum);
            dlog("  factory MAC %s, radio type %x, country %x, rates %sMb/s", f, cap.radioType, cap.country, r);
            dlog("  hardware %x caps %x, boot block %x, interface %x, software caps %x/%x", cap.hardVer, cap.hardCap,
                 cap.bootBlockVer, cap.interfaceVer, cap.softCap, cap.extSoftCap);
        }
    }

    fmemset(&cfg, 0, sizeof(cfg));
    if ((rc = airo_readrid(a, RID_ACTUALCONFIG, &cfg, sizeof(cfg))) != 0) {
        dlog("read config failed %x", rc);
        return -2;
    }
    n = cfg.len < sizeof(cfg) ? cfg.len : sizeof(cfg);
    fmemcpy(a->factmac, cfg.macAddr, 6);
    if (a->havesetmac) fmemcpy(cfg.macAddr, a->setmac, 6);
    fmemcpy(a->mac, cfg.macAddr, 6);
    if (a->verbose) {
        char mac[18], nn[17];
        hex6(mac, cfg.macAddr); cpy(nn, (char __far *)cfg.nodeName, 16);
        dlog("card config (%u bytes): MAC %s, mode %x, auth %x, channel %u, tx power %u, power save %u, name \"%s\"",
             cfg.len, mac, cfg.opmode, cfg.authType, cfg.channel, cfg.txPower, cfg.powerSaveMode, nn);
        fmemset(&ssid, 0, sizeof(ssid));
        if (airo_readrid(a, RID_SSID, &ssid, sizeof(ssid)) == 0) {
            char s1[33];
            int k;
            for (k = 0; k < 3; k++) {
                u16 l = ssid.ssids[k].len > 32 ? 32 : ssid.ssids[k].len;
                if (!l) continue;
                fmemcpy(s1, ssid.ssids[k].ssid, l); s1[l] = 0;
                dlog("  SSID %d stored on the card: \"%s\"", k + 1, s1);
            }
        }
    }
    cfg.opmode = a->adhoc ? MODE_STA_IBSS : MODE_STA_ESS;     /* 802.3 conversion on rx and tx */
    cfg.rmode = 0;                                            /* broadcast + multicast */
    a->hasrssi = 0;
    if (airo_readrid(a, RID_RSSI, rssibuf, sizeof(rssibuf)) == 0 && *(u16 *)rssibuf >= sizeof(rssibuf)) {
        fmemcpy(airo_rssi, rssibuf + 2, 512);
        a->hasrssi = 1;
    } else if (cap.softCap & 8) cfg.rmode |= 0x200;           /* firmware reports signal as a percentage */
    V("signal scale: %s", a->hasrssi ? (char *)"card's lookup table" : (cap.softCap & 8) ? (char *)"normalized" : (char *)"unknown");
    {
        char lv[48];
        int i, n = 0, ok = 0;
        for (i = 0; i < 8 && cap.txPowerLevels[i]; i++) {
            u16 x = cap.txPowerLevels[i];
            if (x == a->txpower) ok = 1;
            if (x >= 100) lv[n++] = '0' + x / 100;
            if (x >= 10) lv[n++] = '0' + (x / 10) % 10;
            lv[n++] = '0' + x % 10;
            lv[n++] = ' ';
        }
        lv[n] = 0;
        if (a->txpower && !ok) { dlog("TXPOWER %u mW not offered by this card (it offers %smW), left at %u", a->txpower, lv, cfg.txPower); a->txpower = 0; }
        else dlog("tx power %u mW (card offers %smW)", a->txpower ? a->txpower : cfg.txPower, lv);
    }
    {
        char was[40], now[40];
        ratestr(was, cfg.rates);
        if (a->rates[0]) fmemcpy(cfg.rates, a->rates, 8);
        else fmemcpy(cfg.rates, cap.supportedRates, 8);          /* everything the card can do, as Linux airo */
        ratestr(now, cfg.rates);
        dlog("rates %sMb/s (stored on the card: %sMb/s)", now, was[0] ? was : (char *)"none ");
    }
    {
        static const char *ant[4] = { "card default", "right", "left", "both (diversity)" };
        u8 want = a->antenna == 1 ? 1 : a->antenna == 2 ? 2 : 3;
        dlog("antennas: receive %s, transmit %s (stored on the card); now %s", ant[cfg.rxDiversity & 3],
             ant[cfg.txDiversity & 3], ant[want]);
        cfg.rxDiversity = cfg.txDiversity = want;
    }
    cfg.powerSaveMode = 0;                                    /* constantly awake */
    if (a->channel) cfg.channel = a->channel;
    if (a->txpower) cfg.txPower = a->txpower;
    if (a->weplen[a->wepidx & 3])
        cfg.authType = a->wepshared ? AUTH_SHAREDKEY : AUTH_ENCRYPT;
    else
        cfg.authType = AUTH_OPEN;
    if ((rc = airo_writerid(a, RID_CONFIG, &cfg, n)) != 0) { dlog("write config failed %x", rc); return -3; }
    V("config written: %s, auth %x%s", a->adhoc ? (char *)"ad-hoc" : (char *)"infrastructure", cfg.authType,
      a->channel ? (char *)", channel set" : (char *)"");

    if (a->ssid[0]) {
        u16 l = 0;
        fmemset(&ssid, 0, sizeof(ssid));
        while (a->ssid[l] && l < 32) { ssid.ssids[0].ssid[l] = a->ssid[l]; l++; }
        ssid.ssids[0].len = l;
        if ((rc = airo_writerid(a, RID_SSID, &ssid, sizeof(ssid))) != 0) { dlog("write SSID failed %x", rc); return -4; }
    }

    for (i = 0; i < 4; i++) {
        if (!a->weplen[i]) continue;
        fmemset(&wk, 0, sizeof(wk));
        wk.kindex = i;
        wk.klen = a->weplen[i];
        fmemcpy(wk.key, a->wepkey[i], a->weplen[i]);
        wk.mac[0] = 1;
        if ((rc = airo_writerid(a, RID_WEP_TEMP, &wk, sizeof(wk))) != 0) dlog("WEP key %d failed %x", i, rc);
        else V("WEP key %d: %u bits%s", i + 1, a->weplen[i] == 5 ? 40 : 104, a->wepperm ? (char *)", saved in flash" : (char *)"");
        if (a->wepperm) airo_writerid(a, RID_WEP_PERM, &wk, sizeof(wk));
    }
    if (a->weplen[a->wepidx & 3]) {
        fmemset(&wk, 0, sizeof(wk));
        wk.kindex = 0xFFFF;                 /* "which key transmits" record */
        wk.mac[0] = a->wepidx & 3;
        airo_writerid(a, RID_WEP_TEMP, &wk, sizeof(wk));
        if (a->wepperm) airo_writerid(a, RID_WEP_PERM, &wk, sizeof(wk));
    }

    if ((rc = airo_cmd(a, CMD_MAC_ENABLE, 0, 0, 0, 0)) != 0) { dlog("MAC enable failed %x", rc); return -5; }
    for (i = 0; i < NTXFID; i++)
        if ((rc = alloc_tx(a, i)) != 0) { dlog("TX buffer %d failed %d", i, rc); return -6; }
    V("MAC enabled, %d transmit buffers %x %x %x", NTXFID, a->fid[0], a->fid[1], a->fid[2]);
    a->linkstat = IN(a, A_LINKSTAT);
    return 0;
}

void airo_irq_enable(AIRO *a, int on)
{
    OUT(a, A_EVINTEN, on ? STATUS_INTS : 0);
}

u16 airo_events(AIRO *a)
{
    u16 ev = IN(a, A_EVSTAT);
    if (ev == 0xFFFF) return 0;             /* card gone */
    if (ev & EV_LINK) {
        a->linkstat = IN(a, A_LINKSTAT);
        OUT(a, A_EVACK, EV_LINK);
    }
    if (ev & (EV_AWAKE | EV_MIC)) OUT(a, A_EVACK, ev & (EV_AWAKE | EV_MIC));
    return ev & STATUS_INTS;
}

u16 airo_txdone(AIRO *a, u16 ev)
{
    int i;
    u16 st = 0;
    if (ev & (EV_TX | EV_TXEXC)) {
        u16 fid = IN(a, A_TXCOMPLFID);
        if ((ev & EV_TXEXC) && bap_setup(a, fid, 4, BAP0) == 0) {
            bap_read(a, &st, 2, BAP0);
            if (!st) st = 0x8000;
        }
        for (i = 0; i < NTXFID; i++)
            if (a->fid[i] == fid) a->fidbusy[i] = 0;
    }
    OUT(a, A_EVACK, ev & (EV_TX | EV_TXEXC | EV_TXCPY));
    return st;
}

static int cur_tx = -1;

int airo_tx_begin(AIRO *a, u16 total)
{
    int i;
    u16 plen;
    for (i = 0; i < NTXFID; i++) if (!a->fidbusy[i]) break;
    if (i == NTXFID) return -1;
    if (total <= 12) return -2;
    if (bap_setup(a, a->fid[i], 0x36, BAP1)) return -3;
    plen = total - 12;                      /* length field counts everything after the addresses */
    bap_write(a, &plen, 2, BAP1);
    cur_tx = i;
    return i;
}

/* odd lengths only on the final piece: the data port moves 16 bits at a time */
void airo_tx_put(AIRO *a, const void __far *p, u16 n)
{
    bap_write(a, p, n, BAP1);
}

int airo_tx_end(AIRO *a, int i)
{
    a->fidbusy[i] = 1;
    if (airo_cmd(a, CMD_TRANSMIT, a->fid[i], 0, 0, 0)) {
        a->fidbusy[i] = 0;
        return -1;
    }
    return 0;
}

static u16 rxfid;

/* whole frame length (addresses + type + data), 0 if the frame is to be dropped */
u16 airo_rx_len(AIRO *a)
{
    u16 len;
    rxfid = IN(a, A_RXFID);
    if (bap_setup(a, rxfid, 0x36, BAP0)) return 0;
    bap_read(a, &len, 2, BAP0);
    if (len == 0 || len > 1500 + 2) return 0;
    return len + 12;
}

/* reads the next n bytes of the frame (n even except the last call) */
void airo_rx_read(AIRO *a, void __far *buf, u16 n)
{
    bap_read(a, buf, n, BAP0);
}

void airo_rx_done(AIRO *a)
{
    OUT(a, A_EVACK, EV_RX);
}

int airo_actualconfig(AIRO *a, ConfigRid __far *c)
{
    fmemset(c, 0, sizeof(ConfigRid));
    return airo_readrid(a, RID_ACTUALCONFIG, c, sizeof(ConfigRid));
}

void airo_signal(AIRO *a, const StatusRid __far *st, u16 *pct, u16 *dbm)
{
    if (a->hasrssi) {
        u8 r = (u8)st->sigQuality;
        *pct = airo_rssi[r][0];
        *dbm = airo_rssi[r][1];
    } else {
        *pct = st->normalizedSignalStrength > 100 ? 100 : st->normalizedSignalStrength;
        *dbm = 0;
    }
}

int airo_status(AIRO *a, StatusRid __far *st)
{
    fmemset(st, 0, sizeof(StatusRid));
    return airo_readrid(a, RID_STATUS, st, sizeof(StatusRid));
}
