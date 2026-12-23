/* SPDX-License-Identifier: BSD-3-Clause
 * NDIS 2.0.1 structures (OS/2 MPTS). Layouts checked against IBM's CISCOPCM.OS2 and Cisco's
 * CSCNDIS2.DOS. All dispatch routines are far pascal. */
#ifndef NDIS_H
#define NDIS_H
#include "../src/plat.h"

#define NDIS_PASCAL __far __pascal

#pragma pack(push, 1)
typedef struct CommChar {
    u16 CcSize, CcLvl, CcSpLvl;
    u8  CcMjrVer, CcMnrVer;
    u32 CcBindFnc;
    char CcName[16];
    u8  CcUPLevel, CcUIType, CcLPLevel, CcLIType;
    u16 CcModuleID, CcDataSeg;
    u16 (NDIS_PASCAL *CcSysReq)(u32 p1, u32 p2, u16 p3, u16 op, u16 ds);
    void __far *CcSCp;
    void __far *CcSSp;
    void __far *CcUDp;
    void __far *CcLDp;
    u32 CcRsv1, CcRsv2;
} CommChar;

typedef struct {
    u16 MaxMC, CurrMC;
    u8  MAddr[16][16];
} MCastBuf;

typedef struct {
    u16 MscSize;
    char MscType[16];
    u16 MscStnAdrSz;
    u8  MscPermStnAdr[16], MscCurrStnAdr[16];
    u32 MscCurrFncAdr;
    MCastBuf __far *MscMCp;
    u32 MscLinkSpd, MscService;
    u16 MscMaxFrame;
    u32 MscTBufCap;
    u16 MscTBlkSz;
    u32 MscRBufCap;
    u16 MscRBlkSz;
    u8  MscVenCode[3], MscVenAdapter;
    char __far *MscVenAdaptDesc;
    u16 MscInterrupt, MscTxQDepth, MscMaxNumDataBlks;
    u32 MscRsv;             /* CISCOPCM's table is 100 bytes */
} MacSpecChar;

typedef struct {
    u16 MssSize;
    u32 MssDiagDT, MssStatus;
    u16 MssFilter;
    void __far *MssM8Sp;
    u32 MssClearDT;
    u32 MssFR, MssRFCRC, MssFRByt, MssRFLack, MssFRMC, MssFRBC, MssRFErr, MssRFMax, MssRFMin,
        MssFRMCByt, MssFRBCByt, MssRFHW, MssFS, MssFSByt, MssFSMC, MssFSBC, MssFSBCByt,
        MssFSMCByt, MssSFTime, MssSFHW;
} MacSpecStat;

typedef struct {
    CommChar __far *BackPtr;
    u16 (NDIS_PASCAL *GenReq)(u16 protid, u16 handle, u16 p1, u32 p2, u16 op, u16 ds);
    u16 (NDIS_PASCAL *TxChain)(u16 protid, u16 handle, void __far *txd, u16 ds);
    u16 (NDIS_PASCAL *TxData)(u16 __far *copied, u16 off, void __far *tdd, u16 ds);
    u16 (NDIS_PASCAL *RxRelease)(u16 handle, u16 ds);
    u16 (NDIS_PASCAL *IndOn)(u16 ds);
    u16 (NDIS_PASCAL *IndOff)(u16 ds);
} MacUprDisp;

typedef struct {
    CommChar __far *BackPtr;
    u32 InterruptStatus;
    u16 (NDIS_PASCAL *GenReqConfirm)(u16 protid, u16 macid, u16 handle, u16 status, u16 req, u16 ds);
    u16 (NDIS_PASCAL *TxConfirm)(u16 protid, u16 macid, u16 handle, u16 status, u16 ds);
    u16 (NDIS_PASCAL *RxLookahead)(u16 macid, u16 framesize, u16 bytesavail, u8 __far *buf,
                                   u8 __far *indicate, u16 ds);
    u16 (NDIS_PASCAL *IndComplete)(u16 macid, u16 ds);
    u16 (NDIS_PASCAL *RxChain)(u16 macid, u16 framesize, u16 handle, void __far *rxd,
                               u8 __far *indicate, u16 ds);
    u16 (NDIS_PASCAL *Status)(u16 macid, u16 p1, u8 __far *indicate, u16 op, u16 ds);
} ProtLwrDisp;

typedef struct {
    u8  ptrtype;            /* 0 = physical, 1 = GDT virtual */
    u8  rsv;
    u16 len;
    void __far *ptr;
} DataBlk;

typedef struct {
    u16 immedlen;
    u8 __far *immedptr;
    u16 count;
    DataBlk blk[8];
} TxBufDesc;

typedef struct {
    u16 count;
    DataBlk blk[8];
} TDBufDesc;

/* PROTOCOL.INI image built by PROTMAN */
typedef struct {
    u16 type;               /* 0 = number, 1 = string */
    u16 len;
    union { long num; char str[1]; } v;
} IniParam;

typedef struct KeyEntry {
    struct KeyEntry __far *next, __far *prev;
    char keyword[16];
    u16 nparams;
    IniParam p[1];
} KeyEntry;

typedef struct ModCfg {
    struct ModCfg __far *next, __far *prev;
    char name[16];
    KeyEntry keys[1];
} ModCfg;

typedef struct {
    u16 opcode, status;
    void __far *ptr1;
    void __far *ptr2;
    u16 word1;
} PMReq;
#pragma pack(pop)

/* general request opcodes */
#define GR_DIAG       1
#define GR_ERRLOG     2
#define GR_SETADDR    3
#define GR_OPEN       4
#define GR_CLOSE      5
#define GR_RESET      6
#define GR_FILTER     7
#define GR_ADDMC      8
#define GR_DELMC      9
#define GR_STATS      10
#define GR_CLRSTATS   11
#define GR_INTERRUPT  12
#define GR_FUNCADDR   13
#define GR_LOOKAHEAD  14

#define NDIS_SUCCESS         0x0000
#define NDIS_OUT_OF_RESOURCE 0x0006
#define NDIS_INVALID_PARAM   0x0007
#define NDIS_INVALID_FUNC    0x0008
#define NDIS_NOT_SUPPORTED   0x0009
#define NDIS_HARDWARE_ERROR  0x000A
#define NDIS_TRANSMIT_ERROR  0x000B
#define NDIS_GENERAL_FAILURE 0x00FF

#endif
