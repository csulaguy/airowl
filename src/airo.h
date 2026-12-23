/* SPDX-License-Identifier: BSD-3-Clause
 * Cisco/Aironet 340/350 (PC4500/PC4800) card access, I/O mode.
 * Register map, commands and RID layouts follow the Linux airo driver (dual BSD/GPL), which in turn
 * follows Aironet's PC4500 Developer's Reference Manual. */
#ifndef AIRO_H
#define AIRO_H
#include "plat.h"

/* registers (offsets from the 64-byte I/O base) */
#define A_COMMAND   0x00
#define A_PARAM0    0x02
#define A_PARAM1    0x04
#define A_PARAM2    0x06
#define A_STATUS    0x08
#define A_RESP0     0x0a
#define A_RESP1     0x0c
#define A_RESP2     0x0e
#define A_LINKSTAT  0x10
#define A_SELECT0   0x18
#define A_OFFSET0   0x1c
#define A_RXFID     0x20
#define A_TXALLOCFID 0x22
#define A_TXCOMPLFID 0x24
#define A_SWS0      0x28
#define A_EVSTAT    0x30
#define A_EVINTEN   0x32
#define A_EVACK     0x34
#define A_DATA0     0x36
#define BAP0 0      /* receive */
#define BAP1 2      /* transmit and RIDs */

#define CMD_NOP         0x0010
#define CMD_MAC_ENABLE  0x0001
#define CMD_MAC_DISABLE 0x0002
#define CMD_SOFTRESET   0x0004
#define CMD_ALLOCATETX  0x000a
#define CMD_TRANSMIT    0x000b
#define CMD_ACCESS      0x0021
#define COMMAND_BUSY    0x8000
#define BAP_BUSY 0x8000
#define BAP_ERR  0x4000
#define BAP_DONE 0x2000

#define EV_RX    0x0001
#define EV_TX    0x0002
#define EV_TXEXC 0x0004
#define EV_ALLOC 0x0008
#define EV_CMD   0x0010
#define EV_LINK  0x0080
#define EV_AWAKE 0x0100
#define EV_TXCPY 0x0400
#define EV_MIC   0x1000
#define EV_CLEARCOMMANDBUSY 0x4000
#define STATUS_INTS (EV_AWAKE|EV_LINK|EV_TXEXC|EV_TX|EV_TXCPY|EV_RX|EV_MIC)

#define RID_CAPABILITIES 0xFF00
#define RID_CONFIG       0xFF10
#define RID_SSID         0xFF11
#define RID_WEP_TEMP     0xFF15
#define RID_WEP_PERM     0xFF16
#define RID_ACTUALCONFIG 0xFF20
#define RID_STATUS       0xFF50
#define RID_RSSI         0xFF04

#define TXCTL_TXOK      (1<<1)
#define TXCTL_TXEX      (1<<2)
#define TXCTL_NORELEASE (1<<5)

#define LINK_ASSOC   0x0400
#define LINK_REASSOC 0x0600

#define AIRO_MTU 2312
#define NTXFID 3

#pragma pack(push, 1)
typedef struct {
    u16 len, opmode, rmode, fragThresh, rtsThres;
    u8  macAddr[6], rates[8];
    u16 shortRetryLimit, longRetryLimit, txLifetime, rxLifetime, stationary, ordering,
        deviceType, cfpRate, cfpDuration, rsv1[3];
    u16 scanMode, probeDelay, probeEnergyTimeout, probeResponseTimeout, beaconListenTimeout,
        joinNetTimeout, authTimeout, authType, associationTimeout, specifiedApTimeout,
        offlineScanInterval, offlineScanDuration, linkLossDelay, maxBeaconLostTime,
        refreshInterval, rsv1a[1];
    u16 powerSaveMode, sleepForDtims, listenInterval, fastListenInterval, listenDecay,
        fastListenDelay, rsv2[2];
    u16 beaconPeriod, atimDuration, hopPeriod, channelSet, channel, dtimPeriod,
        bridgeDistance, radioID;
    u16 radioType;
    u8  rxDiversity, txDiversity;
    u16 txPower, rssiThreshold, modulation, preamble, homeProduct, radioSpecific;
    u8  nodeName[16];
    u16 arlThreshold, arlDecay, arlDelay, rsv4[1];
    u8  magicAction, magicControl;
    u16 autoWake;
} ConfigRid;

typedef struct {
    u16 len;
    struct { u16 len; u8 ssid[32]; } ssids[3];
} SsidRid;

typedef struct {
    u16 len, kindex;
    u8  mac[6];
    u16 klen;
    u8  key[16];
} WepKeyRid;

typedef struct {
    u16 len;
    u8  mac[6];
    u16 mode, errorCode, sigQuality, SSIDlen;
    char SSID[32];
    char apName[16];
    u8  bssid[4][6];
    u16 beaconPeriod, dimPeriod, atimDuration, hopPeriod, channelSet, channel,
        hopsToBackbone, apTotalLoad, generatedLoad, accumulatedArl, signalQuality,
        currentXmitRate, apDevExtensions, normalizedSignalStrength, shortPreamble;
    u8  apIP[4];
    u8  noisePercent, noisedBm, noiseAvePercent, noiseAvedBm, noiseMaxPercent, noiseMaxdBm;
    u16 load;
    u8  carrier[4];
    u16 assocStatus;
} StatusRid;

typedef struct {
    u16 len;
    char oui[3], zero;
    u16 prodNum;
    char manName[32], prodName[16], prodVer[8];
    u8  factoryAddr[6], aironetAddr[6];
    u16 radioType, country;
    u8  callid[6];
    u8  supportedRates[8];
    u8  rxDiversity, txDiversity;
    u16 txPowerLevels[8];
    u16 hardVer, hardCap, tempRange, softVer, softSubVer, interfaceVer, softCap,
        bootBlockVer, requiredHard, extSoftCap;
} CapabilityRid;
#pragma pack(pop)

#define MODE_STA_IBSS 0
#define MODE_STA_ESS  1
#define AUTH_OPEN      0x0001
#define AUTH_ENCRYPT   0x0101
#define AUTH_SHAREDKEY 0x0102

typedef struct {
    u16 io;
    u16 fid[NTXFID];
    u8  fidbusy[NTXFID];
    u8  mac[6];
    u16 linkstat;
    u16 lasterr;            /* last command status, for the log */
    /* settings (from PROTOCOL.INI or the command line) */
    char ssid[33];
    u8  adhoc, channel;
    u8  wepkey[4][13];      /* 0 length = unused */
    u8  weplen[4];
    u8  wepidx;             /* transmit key 0-3 */
    u8  wepshared;          /* shared-key authentication */
    u8  wepperm;            /* also store the keys in the card's flash */
    u16 txpower;            /* 0 = card default */
    u8  rates[8];           /* 500 kb/s units; rates[0] == 0: every rate the card supports */
    u8  antenna;            /* 0 = both (diversity), 1 = right, 2 = left */
    u8  setmac[6], havesetmac;  /* NETADDRESS: the card uses this address instead of its own */
    u8  factmac[6];         /* the card's own address */
    u16 softver, softsub;
    char prodname[17];
    u8  verbose;
    u8  hasrssi;            /* card has a signal lookup table (airo_rssi) */
} AIRO;

extern u8 airo_rssi[256][2];      /* [raw signal] = { percent, -dBm } */

extern CapabilityRid airo_cap;
extern ConfigRid airo_cfg;

int  airo_cmd(AIRO *a, u16 cmd, u16 p0, u16 p1, u16 p2, u16 *rsp0);
int  airo_readrid(AIRO *a, u16 rid, void __far *buf, u16 len);
int  airo_writerid(AIRO *a, u16 rid, void __far *buf, u16 len);
int  airo_probe(AIRO *a);               /* 0 if a card answers commands at a->io */
int  airo_init(AIRO *a);                /* reset, configure, enable MAC, allocate TX fids */
int  airo_tx(AIRO *a, const u8 __far *hdr12, u16 len, const u8 __far *payload); /* payload = type + data */
int  airo_tx_begin(AIRO *a, u16 total);  /* returns fid index or -1; total = whole frame length */
void airo_tx_put(AIRO *a, const void __far *p, u16 n);   /* append (call with even n except last) */
int  airo_tx_end(AIRO *a, int idx);
int  airo_probe_wait(AIRO *a, u16 ms);
u16  airo_events(AIRO *a);              /* EVSTAT & STATUS_INTS */
u16  airo_txdone(AIRO *a, u16 ev);       /* returns the card's status word for a failed frame, else 0 */
u16  airo_rx_len(AIRO *a);               /* start reading the pending RX frame: whole frame length, 0 = bad */
void airo_rx_read(AIRO *a, void __far *buf, u16 n);
void airo_rx_done(AIRO *a);
void airo_irq_enable(AIRO *a, int on);
int  airo_status(AIRO *a, StatusRid __far *st);
int  airo_actualconfig(AIRO *a, ConfigRid __far *c);
void airo_signal(AIRO *a, const StatusRid __far *st, u16 *pct, u16 *dbm);   /* dbm: magnitude, 0 = unknown */

#endif
