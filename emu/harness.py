#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Run AIROWL.OS2 in Unicorn (16-bit, real mode stands in for the GDT: every selector is a paragraph)
against a fake OS/2 kernel (DevHlp, DOSCALLS, PROTMAN), an 82365 socket controller and a register-level
Aironet 340/350 model. Exercises INIT, Bind, Open, TransmitChain (virtual and physical buffers), a
received frame through the interrupt path, TransferData, polled mode and the status IOCtl."""
import struct, sys
from unicorn import *
from unicorn.x86_const import *

DATA_SEG, CODE_SEG, STUB_SEG, STK_SEG = 0x1000, 0x2000, 0x5000, 0x3000
PM_SEG, RP_SEG, PROT_SEG, BUF_SEG = 0x6000, 0x6800, 0x7000, 0x7800
SEL_BASE = 0x9000                       # selectors handed out by AllocGDTSelector
STOP = (STUB_SEG << 4) + 0xFF0
MEMWIN = 0xD0000
MAC = bytes([0x00, 0x40, 0x96, 0x12, 0x34, 0x56])
fails = []

def check(cond, what):
    print(('  ok   ' if cond else '  FAIL ') + what)
    if not cond: fails.append(what)

# ------------------------------------------------------------------ hardware models
class PCIC:
    def __init__(s):
        s.idx = 0
        s.r = [[0] * 0x40 for _ in range(4)]
        for k in range(4): s.r[k][0] = 0x84
        s.cardsock = 1
    def rd(s, port):
        if port == 0x3E0: return s.idx
        sock, reg = s.idx >> 6, s.idx & 0x3F
        if reg == 1:
            v = 0
            if sock == s.cardsock:
                v |= 0x0C
                if s.r[sock][2] & 0x10: v |= 0x40
                if s.r[sock][3] & 0x40: v |= 0x20
            return v
        return s.r[sock][reg]
    def wr(s, port, v):
        if port == 0x3E0: s.idx = v
        else: s.r[s.idx >> 6][s.idx & 0x3F] = v
    def iowin(s):
        r = s.r[s.cardsock]
        if not (r[6] & 0x40) or not (r[3] & 0x20): return None
        return r[8] | (r[9] << 8)

class Card:
    def __init__(s):
        s.ev = 0; s.inten = 0; s.status = 0; s.resp = [0, 0, 0]; s.parm = [0, 0, 0]
        s.linkstat = 0
        s.bufs = {}; s.bap = {0: [0, 0], 2: [0, 0]}
        s.nextfid = 0x100; s.txfids = []; s.sent = []
        s.rxfid = 0; s.txcompl = 0; s.txalloc = 0
        s.enabled = False; s.cor = 0; s.booting = 0; s.bootreads = 0
        cfg = bytearray(0xB0); struct.pack_into('<H', cfg, 0, 0xB0); cfg[10:16] = MAC
        cfg[16:18] = b'\x82\x84'                                     # stored rates: 1, 2 only
        cap = bytearray(0x80); struct.pack_into('<H', cap, 0, 0x80)
        cap[40:56] = b'PC4800 (emu)    '.ljust(16, b'\0')
        struct.pack_into('<HH', cap, 118, 0x4251, 0x0017)
        struct.pack_into('<6H', cap, 96, 1, 5, 20, 30, 50, 100)
        cap[86:90] = b'\x82\x84\x0b\x16'                           # supports 1 2 5.5 11
        struct.pack_into('<H', cap, 124, 8)                         # softCap: normalized signal
        st = bytearray(0x84); struct.pack_into('<H', st, 0, 0x84); st[2:8] = MAC
        struct.pack_into('<H', st, 12, 40)                          # raw signal 40
        struct.pack_into('<H', st, 14, 7); st[16:23] = b'EMUNET\0'
        st[123] = 95                                                # noise -95 dBm
        struct.pack_into('<H', st, 98, 6)                           # status channel
        acfg = bytearray(cfg); struct.pack_into('<H', acfg, 102, 6); struct.pack_into('<H', acfg, 116, 30)
        rssi = bytearray(514); struct.pack_into('<H', rssi, 0, 514)
        for i in range(256): rssi[2 + 2 * i] = min(100, i * 2); rssi[3 + 2 * i] = max(10, 100 - i)
        s.rids = {0xFF20: acfg, 0xFF10: bytearray(cfg), 0xFF00: cap, 0xFF50: st, 0xFF04: rssi}
    def buf(s, k):
        return s.bufs.setdefault(k, bytearray(4096))
    def command(s, c):
        if s.booting: return                             # firmware still starting: commands are ignored
        s.status = c & 0xFF; s.resp = [0, 0, 0]
        cmd = c & 0xFF
        if cmd == 0x21:                                  # ACCESS
            rid = s.parm[0]
            if c & 0x100:
                data = bytearray(s.buf(rid)[:struct.unpack_from('<H', s.buf(rid))[0]])
                if rid in (0xFF15, 0xFF16): s.rids[(rid, struct.unpack_from('<H', data, 2)[0])] = data
                s.rids[rid] = data
            else:
                if rid not in s.rids:                    # every RID exists on the real card
                    s.rids[rid] = bytearray(struct.pack('<H', 0x80)) + bytearray(0x7E)
                s.buf(rid)[:len(s.rids[rid])] = s.rids[rid]
        elif cmd == 0x0A:                                # ALLOCATETX
            s.txalloc = s.nextfid; s.nextfid += 0x10; s.txfids.append(s.txalloc); s.ev |= 0x08
        elif cmd == 0x0B:                                # TRANSMIT
            b = s.buf(s.parm[0]); ln = struct.unpack_from('<H', b, 0x36)[0]
            s.sent.append(bytes(b[0x38:0x38 + 12 + ln])); s.txcompl = s.parm[0]; s.ev |= 0x02
        elif cmd == 0x01:
            s.enabled = True; s.linkstat = 0x0400; s.ev |= 0x80
        elif cmd == 0x02:
            s.enabled = False
        if c != 0x0004: s.ev |= 0x10
    def inject(s, frame):
        fid = 0x800; b = s.buf(fid)
        struct.pack_into('<H', b, 0x36, len(frame) - 12); b[0x38:0x38 + len(frame)] = frame
        s.rxfid = fid; s.ev |= 0x01
    def rd(s, off):
        if off == 0x00: return 0
        if off == 0x08: return s.status
        if 0x0a <= off <= 0x0e: return s.resp[(off - 0x0a) // 2]
        if off == 0x10: return s.linkstat
        if off in (0x1c, 0x1e): return 0x2000            # BAP done
        if off == 0x20: return s.rxfid
        if off == 0x22: return s.txalloc
        if off == 0x24: return s.txcompl
        if off == 0x30:
            if s.booting: s.booting -= 1; return 0
            return s.ev
        if off == 0x32: return s.inten
        if off in (0x36, 0x38):
            k, o = s.bap[off - 0x36]; b = s.buf(k); s.bap[off - 0x36][1] += 2
            return b[o] | (b[o + 1] << 8)
        return 0
    def wr(s, off, v):
        if off == 0x00: s.command(v)
        elif 0x02 <= off <= 0x06: s.parm[(off - 2) // 2] = v
        elif off in (0x18, 0x1a): s.bap[off - 0x18][0] = v
        elif off in (0x1c, 0x1e): s.bap[off - 0x1c][1] = v
        elif off == 0x32:
            s.inten = v
            if v & 1 and getattr(s, 'rx_on_enable', None):    # a frame arrives as soon as RX interrupts go on
                f = s.rx_on_enable; s.rx_on_enable = None; s.inject(f)
        elif off == 0x34: s.ev &= ~v
        elif off in (0x36, 0x38):
            k, o = s.bap[off - 0x36]; b = s.buf(k); b[o] = v & 0xFF; b[o + 1] = v >> 8
            s.bap[off - 0x36][1] += 2

CIS = [0x01, 0x03, 0xD9, 0x01, 0xFF,                   # device
       0x20, 0x04, 0x5F, 0x01, 0x0A, 0x00,             # MANFID 015F/000A
       0x1A, 0x05, 0x01, 0x0F, 0xE0, 0x03, 0x01,       # CONFIG: COR at 3E0h
       0x1B, 0x08, 0xC1, 0x01, 0x19, 0x77, 0x55, 0x4D, 0x5D, 0x30,  # CFTABLE entry, index 1
       0xFF]

# ------------------------------------------------------------------ load the NE driver
def load(path, mu):
    d = open(path, 'rb').read()
    ne = struct.unpack_from('<I', d, 0x3c)[0]
    nseg = struct.unpack_from('<H', d, ne + 0x1c)[0]
    segtab = ne + struct.unpack_from('<H', d, ne + 0x22)[0]
    align = struct.unpack_from('<H', d, ne + 0x32)[0]
    modtab = ne + struct.unpack_from('<H', d, ne + 0x28)[0]
    imp = ne + struct.unpack_from('<H', d, ne + 0x2a)[0]
    bases = [DATA_SEG, CODE_SEG]
    for i in range(nseg):
        off, ln, fl, mn = struct.unpack_from('<HHHH', d, segtab + i * 8)
        fo = off << align
        mu.mem_write(bases[i] << 4, d[fo:fo + ln])
        if fl & 0x100:
            r = fo + ln; n = struct.unpack_from('<H', d, r)[0]
            for j in range(n):
                atype, rtype, o, x, y = struct.unpack_from('<BBHHH', d, r + 2 + j * 8)
                if rtype & 3 == 0:
                    tseg, toff = bases[x - 1], y
                elif rtype & 3 == 1:
                    mo = struct.unpack_from('<H', d, modtab + (x - 1) * 2)[0]
                    name = d[imp + mo + 1:imp + mo + 1 + d[imp + mo]].decode()
                    assert name == 'DOSCALLS', name
                    tseg, toff = STUB_SEG, 0x100 + y * 4
                else:
                    raise SystemExit('reloc type %d' % rtype)
                seg_lin = bases[i] << 4
                while True:                              # follow the chain unless additive
                    nxt = struct.unpack_from('<H', mu.mem_read(seg_lin + o, 2))[0]
                    if atype == 2: mu.mem_write(seg_lin + o, struct.pack('<H', tseg))
                    elif atype == 3:
                        add = struct.unpack_from('<H', mu.mem_read(seg_lin + o, 2))[0] if rtype & 4 else 0
                        mu.mem_write(seg_lin + o, struct.pack('<HH', (toff + add) & 0xFFFF, tseg))
                    elif atype == 5:
                        add = struct.unpack_from('<H', mu.mem_read(seg_lin + o, 2))[0] if rtype & 4 else 0
                        mu.mem_write(seg_lin + o, struct.pack('<H', (toff + add) & 0xFFFF))
                    else: raise SystemExit('atype %d' % atype)
                    if rtype & 4 or nxt == 0xFFFF: break
                    o = nxt
    return d

# ------------------------------------------------------------------ the fake kernel
class Env:
    def __init__(s, drv, inifile, opts=None):
        opts = opts or {}
        s.busy_io = opts.get('busy_io', ()); s.taken = opts.get('taken', ()); s.wired = opts.get('wired', set(range(16)))
        s.noisy = opts.get('noisy', ()); s.autoirq = False; s.prevline = False; s.pending = False; s.inirq = False
        s.mu = mu = Uc(UC_ARCH_X86, UC_MODE_16)
        mu.mem_map(0, 0x100000)
        load(drv, mu)
        s.pcic, s.card = PCIC(), Card()
        s.card.bootreads = opts.get('bootreads', 0)      # EVSTAT reads before the firmware answers
        s.out = ''; s.irq = None; s.timer = None; s.eoi = 0; s.sels = []; s.selmap = {}; s.uv = []; s.uvfree = 0; s.ininit = False; s.ring0_in_init = 0; s.dosw_irq = 0; s.irqstack = []
        s.registered = None; s.lookahead = []; s.indcomplete = 0; s.within_lookahead = None
        s.cs = opts.get('cs'); s.cs_async = opts.get('cs_async', False); s.cslog = []; s.cscb = None; s.chain = None
        s.cs_pending = []; s.blocks = 0; s.runs = 0; s.pcic_touch = 0; s.cs_io = None; s.cs_irq = 0
        s.dead_io = opts.get('dead_io', ())             # windows where the card never answers (140h on a 755C)
        s.cs_refuse_io = opts.get('cs_refuse_io', ()); s.cs_args = {}; s.cs_tuplehdr = opts.get('cs_tuplehdr', True)
        s.late_setirq = 0
        s.ini = inifile; s.pm_refuse = opts.get('pm_refuse', False)
        mu.mem_write((STUB_SEG << 4), b'\xCB' * 0x1000)          # every stub is a RETF by default
        mu.hook_add(UC_HOOK_CODE, s.stub, begin=STUB_SEG << 4, end=(STUB_SEG << 4) + 0xFFF)
        mu.hook_add(UC_HOOK_CODE, s.lsl, begin=CODE_SEG << 4, end=(CODE_SEG << 4) + 0xFFFF)
        mu.hook_add(UC_HOOK_INSN, s.port_in, None, 1, 0, UC_X86_INS_IN)
        mu.hook_add(UC_HOOK_INSN, s.port_out, None, 1, 0, UC_X86_INS_OUT)
        mu.hook_add(UC_HOOK_MEM_WRITE, s.memw, begin=SEL_BASE << 4, end=((SEL_BASE + 0x400) << 4))
        s.cis_into(MEMWIN)

    def cis_into(s, lin):
        img = bytearray(b'\xFF' * 4096)
        for i, b in enumerate(CIS): img[i * 2] = b
        s.mu.mem_write(lin, bytes(img))

    # string I/O goes through the same helpers in unicorn, so this sees rep insw/outsw too
    def port_in(s, mu, port, size, ud):
        if port in (0x3E0, 0x3E1): s.pcic_touch += 1; return s.pcic.rd(port)
        for b in s.busy_io:
            if b <= port < b + 64: return 0x1234 if size == 2 else 0x34
        if port in (0x21, 0xA1):                         # IMR: everything masked but what is registered
            m = 0xFF
            if s.irq and (s.irq[1] < 8) == (port == 0x21): m &= ~(1 << (s.irq[1] & 7))
            return m
        if port in (0x20, 0xA0):                         # IRR: noisy lines show a pending request
            v = 0
            for n in s.noisy:
                if (n < 8) == (port == 0x20): v |= 1 << (n & 7)
            return v
        if port in (0x40, 0x43):
            s.pit = (getattr(s, 'pit', 0) + 997) & 0xFFFF
            return (0xFFFF - s.pit) >> (8 if getattr(s, 'pithi', 0) else 0) & 0xFF if False else s.pitbyte()
        io = s.pcic.iowin()
        if io is not None and io <= port < io + 64 and io not in s.dead_io:
            v = s.card.rd(port - io)
            return v if size == 2 else (v & 0xFF)
        return 0xFFFF if size == 2 else 0xFF
    def pitbyte(s):
        # free-running counter that drops fast, so delays finish quickly
        s.pitc = (getattr(s, 'pitc', 0xFFFF) - 40000) & 0xFFFF
        s.pitflip = not getattr(s, 'pitflip', False)
        return (s.pitc & 0xFF) if s.pitflip else (s.pitc >> 8)
    def port_out(s, mu, port, size, value, ud):
        if port in (0x3E0, 0x3E1):
            s.pcic_touch += 1
            s.pcic.wr(port, value & 0xFF)
            if port == 0x3E1 and (s.pcic.idx & 0x3F) == 6:      # memory window 0 on/off
                for sl, phys in s.selmap.items():
                    if phys == MEMWIN:
                        if value & 1: s.cis_into(sl << 4)
                        else: s.mu.mem_write(sl << 4, b'\xFF' * 4096)
            return
        if port in (0x43, 0x20, 0xA0, 0x21, 0xA1): return
        io = s.pcic.iowin()
        if io is not None and io <= port < io + 64: s.card.wr(port - io, value)

    def memw(s, mu, access, addr, size, value, ud):
        sel = addr >> 4 & 0xFFF0
        for sl, phys in s.selmap.items():
            base = sl << 4
            if phys == MEMWIN and base <= addr < base + 4096:
                o = addr - base
                s.card.cor = (o, value); s.card.booting = s.card.bootreads

    def lsl(s, mu, addr, size, ud):
        sp_now = mu.reg_read(UC_X86_REG_SP)
        while s.irqstack and sp_now > s.irqstack[-1]: s.irqstack.pop()   # the handler has returned
        if s.inirq and (mu.reg_read(UC_X86_REG_CS), mu.reg_read(UC_X86_REG_IP)) == s.retaddr:
            s.inirq = False                              # the kernel's IRET restores IF
            mu.reg_write(UC_X86_REG_EFLAGS, mu.reg_read(UC_X86_REG_EFLAGS) | 0x200)
        if s.autoirq and s.irq and s.pcic.cardsock in range(4):
            steer = s.pcic.r[s.pcic.cardsock][3] & 0x0F
            line = bool(s.card.ev & s.card.inten) and steer == s.irq[1] and s.irq[1] in s.wired
            if line and not s.prevline: s.pending = True     # edge triggered
            s.prevline = line
            if s.pending and not s.inirq and mu.reg_read(UC_X86_REG_EFLAGS) & 0x200:
                s.pending = False; s.inirq = True
                cs, ip = mu.reg_read(UC_X86_REG_CS), mu.reg_read(UC_X86_REG_IP)
                sp = mu.reg_read(UC_X86_REG_SP) - 4; ss = mu.reg_read(UC_X86_REG_SS)
                mu.mem_write((ss << 4) + sp, struct.pack('<HH', ip, cs)); mu.reg_write(UC_X86_REG_SP, sp)
                s.irqstack.append(sp)
                s.retaddr = (cs, ip); s.irqdelivered = getattr(s, 'irqdelivered', 0) + 1
                mu.reg_write(UC_X86_REG_EFLAGS, mu.reg_read(UC_X86_REG_EFLAGS) & ~0x200)
                mu.reg_write(UC_X86_REG_CS, CODE_SEG); mu.reg_write(UC_X86_REG_IP, s.irq[0])
                return
        if mu.mem_read(addr, 2) == b'\x0f\x03':          # lsl ax, ax  -> segment limit
            ax = mu.reg_read(UC_X86_REG_AX)
            mu.reg_write(UC_X86_REG_AX, 0x7FFF if ax == CODE_SEG else 0x3FFF)
            mu.reg_write(UC_X86_REG_IP, mu.reg_read(UC_X86_REG_IP) + 3)

    def args(s, n):
        sp = s.mu.reg_read(UC_X86_REG_SP); ss = s.mu.reg_read(UC_X86_REG_SS)
        return bytes(s.mu.mem_read((ss << 4) + sp + 4, n))
    def far(s, p): return ((p >> 16) << 4) + (p & 0xFFFF)
    def rd(s, lin, n): return bytes(s.mu.mem_read(lin, n))
    def retf(s, pop=0, ax=None, cf=0):
        mu = s.mu
        if ax is not None: mu.reg_write(UC_X86_REG_AX, ax)
        fl = mu.reg_read(UC_X86_REG_EFLAGS)
        mu.reg_write(UC_X86_REG_EFLAGS, (fl | 1) if cf else (fl & ~1))
        sp = mu.reg_read(UC_X86_REG_SP); ss = mu.reg_read(UC_X86_REG_SS)
        ip, cs = struct.unpack('<HH', s.rd((ss << 4) + sp, 4))
        mu.reg_write(UC_X86_REG_SP, sp + 4 + pop)
        mu.reg_write(UC_X86_REG_CS, cs); mu.reg_write(UC_X86_REG_IP, ip)

    def stub(s, mu, addr, size, ud):
        o = addr - (STUB_SEG << 4)
        if addr == STOP: mu.emu_stop(); return
        if o == 0:                                       # DevHlp
            dl = mu.reg_read(UC_X86_REG_DL); ax = mu.reg_read(UC_X86_REG_AX); bx = mu.reg_read(UC_X86_REG_BX)
            if dl == 0x1B:
                if not s.ininit: s.late_setirq += 1          # traps the kernel on real OS/2 (0.18/0.19 on a 755C)
                if bx in s.taken: s.retf(cf=1)
                else: s.irq = (ax, bx); s.retf()
            elif dl == 0x1C: s.irq = None; s.prevline = False; s.retf()
            elif dl == 0x31: s.eoi += 1; s.retf()
            elif dl == 0x1D: s.timer = ax; s.retf()
            elif dl == 0x1E: s.timer = None; s.retf()
            elif dl == 0x2D:
                es = mu.reg_read(UC_X86_REG_ES); di = mu.reg_read(UC_X86_REG_DI); cx = mu.reg_read(UC_X86_REG_CX)
                for k in range(cx):
                    sel = SEL_BASE + len(s.sels) * 0x100; s.sels.append(sel)
                    mu.mem_write((es << 4) + di + 2 * k, struct.pack('<H', sel))
                s.retf()
            elif dl == 0x2E:
                if s.ininit: s.ring0_in_init += 1       # would trap on use: INIT runs at ring 3
                phys = (ax << 16) | bx; sel = mu.reg_read(UC_X86_REG_SI); cx = mu.reg_read(UC_X86_REG_CX)
                s.selmap[sel] = phys
                if phys == MEMWIN: mu.mem_write(sel << 4, b'\xFF' * 4096)
                else: mu.mem_write(sel << 4, s.rd(phys, cx or 0x10000))
                s.retf()
            elif dl == 0x17:                             # PhysToUVirt
                dh = mu.reg_read(UC_X86_REG_DX) >> 8
                if dh == 2:
                    s.uvfree += 1; s.selmap.pop(ax, None); s.retf()
                else:
                    phys = (ax << 16) | bx; cx = mu.reg_read(UC_X86_REG_CX)
                    sel = SEL_BASE + 0x300 + len(s.uv) * 0x100; s.uv.append(sel); s.selmap[sel] = phys
                    if phys == MEMWIN: mu.mem_write(sel << 4, b'\xFF' * 4096)
                    else: mu.mem_write(sel << 4, s.rd(phys, cx or 0x10000))
                    mu.reg_write(UC_X86_REG_ES, sel); mu.reg_write(UC_X86_REG_BX, 0); s.retf()
            elif dl == 0x27: s.retf()                    # VerifyAccess ok
            elif dl == 0x2A:                             # AttachDD
                ds = mu.reg_read(UC_X86_REG_DS); nm = s.rd((ds << 4) + bx, 8); di = mu.reg_read(UC_X86_REG_DI)
                if s.cs and nm == b'PCMCIA$ ':
                    mu.mem_write((ds << 4) + di, struct.pack('<6H', 0, 0, 0, 0x800, STUB_SEG, 0x4800)); s.retf()
                else: s.retf(cf=1)
            elif dl == 0x04:                             # ProcBlock
                s.blocks += 1
                if s.cs_pending:
                    ev, s.cs_pending = s.cs_pending, []
                    s.chain = {'ev': ev, 'ax': 0, 'dx': mu.reg_read(UC_X86_REG_DX), 'cf': 0}; s.chain_next()
                else: s.retf(cf=1)                      # timed out
            elif dl == 0x05: s.runs += 1; s.retf()       # ProcRun
            else: print('  DevHlp %02x not modelled' % dl); s.retf(cf=1)
            return
        if o == 0x800: s.cardservices(); return
        if o == 0x810: s.chain_next(); return
        ordn = (o - 0x100) // 4
        if ordn == 138:                                  # DosWrite(h, buf, len, pwritten)
            if s.irqstack and mu.reg_read(UC_X86_REG_SP) <= s.irqstack[-1]: s.dosw_irq += 1   # traps on real OS/2
            pw, ln, buf, h = struct.unpack('<IHIH', s.args(12))
            s.out += s.rd(s.far(buf), ln).decode('latin1'); s.retf(12, 0)
        elif ordn == 70:                                 # DosOpen
            a = s.args(26); name = s.far(struct.unpack_from('<I', a, 22)[0]); ph = s.far(struct.unpack_from('<I', a, 18)[0])
            nm = s.rd(name, 9); mu.mem_write(ph, struct.pack('<H', 7))
            s.retf(26, 0 if nm.startswith(b'PROTMAN$') else 110)
        elif ordn == 59: s.retf(2, 0)                    # DosClose
        elif ordn == 53:                                 # DosDevIOCtl(data, parm, fn, cat, h)
            h, cat, fn, parm, data = struct.unpack('<HHHII', s.args(14))
            rq = s.far(parm); op = struct.unpack('<H', s.rd(rq, 2))[0]
            if cat == 0x81 and fn == 0x58 and op == 1:
                mu.mem_write(rq + 4, struct.pack('<HH', 0, PM_SEG)); mu.mem_write(rq + 2, b'\0\0')
            elif cat == 0x81 and fn == 0x58 and op == 2 and s.pm_refuse:
                mu.mem_write(rq + 2, struct.pack('<H', 0x0023))
            elif cat == 0x81 and fn == 0x58 and op == 2:
                cc = struct.unpack('<I', s.rd(rq + 4, 4))[0]; s.registered = cc
                mu.mem_write(s.far(cc) + 0x20, struct.pack('<H', 5))    # CcModuleID
                mu.mem_write(rq + 2, b'\0\0')
            s.retf(14, 0)
        elif o >= 0x400:                                 # fake protocol's lower dispatch
            k = (o - 0x400) // 0x10
            if k == 2:                                   # RxLookahead(macid, size, avail, buf, ind, ds)
                ds, ind, buf, avail, size, macid = struct.unpack('<HIIHHH', s.args(16))
                s.lookahead.append((macid, size, avail, s.rd(s.far(buf), avail)))
                s.retf(16, 0)
            elif k == 3:
                s.indcomplete += 1; s.retf(4, 0)
            else:
                print('  protocol dispatch %d called' % k); s.retf(0, 0)
        else:
            print('  unexpected stub %04x' % o); mu.emu_stop()

    # ---------------------------------------------------------- fake Card Services (PCMCIA.SYS)
    def chain_next(s):
        """deliver queued callbacks one by one (each returns to 5000:0810), then return to the caller"""
        mu = s.mu; c = s.chain
        if c['ev']:
            ev, sock = c['ev'].pop(0)
            sp = mu.reg_read(UC_X86_REG_SP) - 4; ss = mu.reg_read(UC_X86_REG_SS)
            mu.mem_write((ss << 4) + sp, struct.pack('<HH', 0x810, STUB_SEG)); mu.reg_write(UC_X86_REG_SP, sp)
            mu.reg_write(UC_X86_REG_AX, ev); mu.reg_write(UC_X86_REG_CX, sock); mu.reg_write(UC_X86_REG_DX, 0)
            mu.reg_write(UC_X86_REG_DS, s.cscbds)
            mu.reg_write(UC_X86_REG_CS, s.cscb[0]); mu.reg_write(UC_X86_REG_IP, s.cscb[1])
        else:
            s.chain = None
            mu.reg_write(UC_X86_REG_DX, c['dx']); s.retf(ax=c['ax'], cf=c['cf'])
    def cis_tuples(s):
        t, o = [], 0
        while o < len(CIS) and CIS[o] != 0xFF:
            t.append((o, CIS[o], CIS[o + 2:o + 2 + CIS[o + 1]])); o += 2 + CIS[o + 1]
        return t
    def cardservices(s):
        mu = s.mu; ax = mu.reg_read(UC_X86_REG_AX); fn = ax & 0xFF
        es, bx, cx = mu.reg_read(UC_X86_REG_ES), mu.reg_read(UC_X86_REG_BX), mu.reg_read(UC_X86_REG_CX)
        arg = (es << 4) + bx; a = bytearray(s.rd(arg, cx)); s.cslog.append(fn); s.cs_args[fn] = bytes(a)
        def ok(dx=None):
            mu.mem_write(arg, bytes(a))
            if dx is not None: mu.reg_write(UC_X86_REG_DX, dx)
            s.retf(ax=0, cf=0)
        def bad(code): s.retf(ax=code, cf=1)
        for r_ in (UC_X86_REG_ESI, UC_X86_REG_EDI, UC_X86_REG_EBX, UC_X86_REG_ECX, UC_X86_REG_EBP):
            mu.reg_write(r_, 0xDEAD0000 | (mu.reg_read(r_) & 0xFFFF))   # IBM's code uses 32-bit registers
        mu.reg_write(UC_X86_REG_FS, 0x0BAD); mu.reg_write(UC_X86_REG_GS, 0x0BAD)
        if ax >> 8 != 0xAF: return bad(0x15)
        sock = struct.unpack_from('<H', a, 0)[0] if cx >= 2 else 0
        present = s.pcic.cardsock in range(4)
        if fn == 0x10:                                   # RegisterClient
            s.cscb = (mu.reg_read(UC_X86_REG_DI), mu.reg_read(UC_X86_REG_SI)); s.cscbds = struct.unpack_from('<H', a, 6)[0]
            ev = ([(0x40, s.pcic.cardsock)] if present else []) + [(0x82, 0)]
            if s.cs_async: s.cs_pending = ev; mu.reg_write(UC_X86_REG_DX, 0x55); return s.retf(ax=0, cf=0)
            s.chain = {'ev': ev, 'ax': 0, 'dx': 0x55, 'cf': 0}; return s.chain_next()
        if fn in (0x07, 0x0A, 0x0D):                     # tuples
            if not present or sock != s.pcic.cardsock: return bad(0x02)
            tl = s.cis_tuples()
            if fn == 0x0D:
                cur = struct.unpack_from('<I', a, 0x0C)[0]
                body = [(c, d) for o, c, d in tl if o == cur][0]
                full = [body[0], len(body[1])] + list(body[1]) if s.cs_tuplehdr else list(body[1])
                data = full[a[5]:]                       # IBM's PCMCIA.SYS: code and link come first
                mx = struct.unpack_from('<H', a, 0x10)[0]; n = min(len(data), mx)
                struct.pack_into('<H', a, 0x12, n); a[0x14:0x14 + n] = bytes(data[:n]); return ok()
            start = 0 if fn == 0x07 else struct.unpack_from('<I', a, 0x0C)[0] + 1
            for o, c, d in tl:
                if o >= start and (a[4] == 0xFF or c == a[4]):
                    struct.pack_into('<I', a, 0x0C, o); a[0x10] = c; a[0x11] = len(d); return ok()
            return bad(0x1F)                             # no more items
        if fn == 0x1F:                                   # RequestIO
            base = struct.unpack_from('<H', a, 2)[0]
            if base == 0: base = 0x340
            if base in s.cs_refuse_io or any(b <= base < b + 64 for b in s.busy_io): return bad(0x03)
            s.cs_io = base; struct.pack_into('<H', a, 2, base)
            r = s.pcic.r[sock]; stop = base + a[4] - 1
            r[8], r[9], r[10], r[11] = base & 0xFF, base >> 8, stop & 0xFF, stop >> 8; r[6] |= 0x40
            return ok()
        if fn == 0x20:                                   # RequestIRQ
            mask = struct.unpack_from('<H', a, 6)[0]
            for n in range(16):
                if mask & (1 << n) and n not in s.taken: a[4] = n; s.cs_irq = n; return ok()
            return bad(0x1E)
        if fn == 0x30:                                   # RequestConfiguration
            base = struct.unpack_from('<I', a, 8)[0]; s.card.cor = (base, a[0x0F]); s.card.booting = s.card.bootreads   # powered up here
            s.pcic.r[sock][3] = 0x60 | (s.cs_irq if a[2] & 2 else 0); s.pcic.r[sock][2] = 0x90
            return ok()
        if fn == 0x1E: s.pcic.r[sock][3] = 0; return ok()
        if fn == 0x1B: s.pcic.r[sock][6] &= ~0x40; s.cs_io = None; return ok()
        if fn == 0x1C: s.cs_irq = 0; return ok()
        return bad(0x15)

    def call_far(s, cs, ip, pushes=b'', regs=None):
        mu = s.mu
        sp = 0xFFF0 - len(pushes) - 4
        mu.mem_write((STK_SEG << 4) + sp, struct.pack('<HH', STOP & 0xF, (STOP >> 4)) + pushes)
        mu.reg_write(UC_X86_REG_SS, STK_SEG); mu.reg_write(UC_X86_REG_SP, sp)
        mu.reg_write(UC_X86_REG_DS, 0x4000); mu.reg_write(UC_X86_REG_ES, 0x4000)
        mu.reg_write(UC_X86_REG_EFLAGS, 0x0202)
        for r, v in (regs or {}).items(): mu.reg_write(r, v)
        mu.reg_write(UC_X86_REG_CS, cs); mu.reg_write(UC_X86_REG_IP, ip)
        try:
            mu.emu_start((cs << 4) + ip, STOP, count=20000000)
        except UcError:
            c, i = mu.reg_read(UC_X86_REG_CS), mu.reg_read(UC_X86_REG_IP)
            print('  CRASH at %04x:%04x bytes %s' % (c, i, s.rd((c << 4) + i, 8).hex()))
            raise
        return mu.reg_read(UC_X86_REG_AX)

    def pascal(s, fptr, *args):
        """args: (value, size) left to right; pascal pushes left first so the last ends up lowest"""
        b = b''
        for v, n in args: b = struct.pack('<H' if n == 2 else '<I', v) + b
        return s.call_far(fptr >> 16, fptr & 0xFFFF, b)

# ------------------------------------------------------------------ PROTOCOL.INI tree and a fake protocol
def build_ini(mu, keys):
    """keys: list of (keyword, value) - int or str"""
    base = PM_SEG << 4
    o = 0x18
    mu.mem_write(base, struct.pack('<II', 0, 0) + b'AIROWL_NIF'.ljust(16, b'\0'))
    offs = []
    for kw, val in keys:
        if isinstance(val, int): par = struct.pack('<HHi', 0, 4, val)
        else: v = val.encode() + b'\0'; par = struct.pack('<HH', 1, len(v)) + v
        ent = struct.pack('<II', 0, 0) + kw.encode().ljust(16, b'\0') + struct.pack('<H', 1) + par
        offs.append((o, len(ent))); mu.mem_write(base + o, ent); o += (len(ent) + 1) & ~1
    for i, (eo, _) in enumerate(offs):
        nxt = (PM_SEG << 16) | offs[i + 1][0] if i + 1 < len(offs) else 0
        mu.mem_write(base + eo, struct.pack('<I', nxt))

def fake_protocol(mu):
    base = PROT_SEG << 4
    ldp = (PROT_SEG << 16) | 0x100
    cc = bytearray(64); struct.pack_into('<HH', cc, 0, 64, 0x0102); cc[16:24] = b'TCPIP_NI'
    struct.pack_into('<HH', cc, 0x2C, 9, 0x4321); struct.pack_into('<I', cc, 0x3C - 0x0C + 0x0C + 0x00, 0)
    # CcLDp at offset 0x3C - 8 (SysReq 0x30, SCp 0x34, SSp 0x38, UDp 0x3C, LDp 0x40)? compute below
    mu.mem_write(base, bytes(cc))
    mu.mem_write(base + 0x100, struct.pack('<II', (PROT_SEG << 16), 0) +
                 b''.join(struct.pack('<HH', 0x400 + k * 0x10, STUB_SEG) for k in range(6)))
    return base, ldp

def main():
    drv = sys.argv[1] if len(sys.argv) > 1 else 'out/AIROWL.OS2'
    for mode, irqv in (('interrupt', 10), ('polled', 0)):
        print('== %s mode' % mode)
        e = Env(drv, None); mu = e.mu
        build_ini(mu, [('DRIVERNAME', 'AIROWL$'), ('IOBASE', 0x140), ('INTERRUPT', irqv),
                       ('MEMWINDOW', 0xD000), ('SSID', 'EMUNET'), ('WEPKEY1', '0102030405'), ('TXKEY', 1)])
        rp = RP_SEG << 4
        mu.mem_write(rp, bytes([23, 0, 0]) + b'\0' * 20)
        mu.mem_write(rp + 14, struct.pack('<HH', 0, STUB_SEG))          # DevHlp = 5000:0000
        e.autoirq = True; e.ininit = True
        e.call_far(CODE_SEG, 0, regs={UC_X86_REG_ES: RP_SEG, UC_X86_REG_BX: 0})
        e.autoirq = False; e.ininit = False
        st = struct.unpack('<H', e.rd(rp + 3, 2))[0]
        check(e.ring0_in_init == 0, 'no ring-0 (GDT) mapping used during INIT (it runs at ring 3)')
        check(len(e.uv) >= 1 and e.uvfree == len(e.uv), 'ring-3 PhysToUVirt mappings made and freed (%d/%d)' % (e.uvfree, len(e.uv)))
        print('   ' + e.out.replace('\r\n', '\n   ').rstrip())
        check(st == 0x0100, 'INIT status %04x' % st)
        check(e.registered is not None, 'registered with PROTMAN')
        cc = e.far(e.registered)
        ccb = e.rd(cc, 64)
        check(ccb[12:22] == b'AIROWL_NIF', 'CcName from the PROTOCOL.INI section')
        check(e.pcic.r[1][3] & 0x20 and (e.pcic.r[1][3] & 0x0F) == irqv, 'socket 1 in I/O mode, IRQ %d' % irqv)
        check(e.card.cor and e.card.cor[0] == 0x3E0 and e.card.cor[1] == 0x41, 'COR 41h written at 3E0h')
        check(bytes(e.card.rids[0xFF11][4:10]) == b'EMUNET', 'SSID written to the card')
        k = e.card.rids.get((0xFF15, 0)); t = e.card.rids.get((0xFF15, 0xFFFF))
        check(k is not None and bytes(k[12:17]) == b'\x01\x02\x03\x04\x05' and struct.unpack_from('<H', k, 10)[0] == 5, 'WEP key 1 written (40-bit)')
        check(t is not None and t[4] == 0, 'transmit key = key 1')
        check(struct.unpack_from('<H', e.card.rids[0xFF10], 0x3E)[0] == 0x0101, 'authType = open + WEP')
        authtype = struct.unpack_from('<H', e.card.rids[0xFF10], 0x40 - 0x00 + 0x00 - 0x00 + 0)[0]
        check(len(e.card.txfids) == 3, 'three TX buffers allocated')
        check(e.card.enabled, 'MAC enabled')
        check((e.irq is not None) == (irqv != 0), 'SetIRQ %s' % (e.irq,))
        check(e.timer is not None, 'timer registered')
        check(e.card.inten == (0x1587 if irqv else 0), 'card interrupt mask %04x' % e.card.inten)

        # tables
        sysreq = struct.unpack_from('<I', ccb, 0x24)[0]
        scp = e.far(struct.unpack_from('<I', ccb, 0x28)[0])
        udp = e.far(struct.unpack_from('<I', ccb, 0x30)[0])
        msc = e.rd(scp, 100)
        check(msc[2:11] == b'DIX+802.3' and msc[0x14:0x1a] == MAC, 'MSSC type and permanent address')
        # bind a fake protocol
        pbase, ldp = fake_protocol(mu)
        mu.mem_write(pbase + 0x34, struct.pack('<I', ldp))          # its CcLDp
        mu.mem_write(pbase + 0x20, struct.pack('<HH', 9, 0x4321))   # its CcModuleID, CcDataSeg
        out = (BUF_SEG << 4)
        mu.mem_write(out, b'\0' * 4)
        r = e.pascal(sysreq, ((PROT_SEG << 16), 4), ((BUF_SEG << 16), 4), (0, 2), (2, 2), (0, 2))
        check(r == 0 and struct.unpack('<I', e.rd(out, 4))[0] == e.registered, 'Bind returns our CC')
        genreq, txchain, txdata, rxrel, indon, indoff = struct.unpack_from('<6I', e.rd(udp + 4, 24))
        # NDIS: the packet filter starts at 0. A protocol that is bound but not set up yet (OS/2 TCP/IP until
        # MPTSTART runs ifconfig) must not get frames: 0.23 indicated them and TCP/IP trapped at boot
        bc = b'\xff' * 6 + bytes.fromhex('001122334455') + b'\x08\x06' + bytes(46)
        e.card.inject(bc)
        e.call_far(CODE_SEG, e.irq[0] if irqv else e.timer)
        check(len(e.lookahead) == 0 and e.indcomplete == 0, 'nothing indicated after Bind until the protocol sets a packet filter')
        check(not (e.card.ev & 1), 'the unwanted frame is still taken off the card')
        # TCP/IP never sends OpenAdapter (hardware logs): the adapter is open from Bind, the filter alone enables RX
        check(e.pascal(genreq, (9, 2), (2, 2), (3, 2), (0, 4), (7, 2), (0, 2)) == 0, 'SetPacketFilter directed+broadcast')
        e.card.inject(bc)
        e.call_far(CODE_SEG, e.irq[0] if irqv else e.timer)
        check(len(e.lookahead) == 1 and e.indcomplete == 1, 'broadcast indicated once the filter is set, without OpenAdapter')
        e.lookahead.clear(); e.indcomplete = 0
        check(e.pascal(genreq, (9, 2), (1, 2), (0, 2), (0, 4), (4, 2), (0, 2)) == 0, 'OpenAdapter')
        # transmit: immediate header + one virtual block + one physical block
        frame = bytes.fromhex('ffffffffffff') + MAC + b'\x08\x06' + bytes(range(28)) + b'odd'
        tx = BUF_SEG << 4
        mu.mem_write(tx + 0x100, frame[:14]); mu.mem_write(tx + 0x200, frame[14:30]); mu.mem_write(0x88000, frame[30:])
        desc = struct.pack('<HIH', 14, (BUF_SEG << 16) | 0x100, 2)
        desc += struct.pack('<BBHI', 1, 0, 16, (BUF_SEG << 16) | 0x200)
        desc += struct.pack('<BBHI', 0, 0, len(frame) - 30, 0x88000)
        mu.mem_write(tx, desc)
        r = e.pascal(txchain, (9, 2), (0x77, 2), ((BUF_SEG << 16), 4), (0, 2))
        check(r == 0 and e.card.sent and e.card.sent[-1] == frame, 'TransmitChain sends the frame (%d bytes, odd length)' % len(frame))
        # pointer type 2 (seen from OS/2 TCP/IP): a virtual pointer, as CISCOPCM treats any non-zero type
        f2 = bytes.fromhex('ffffffffffff') + MAC + b'\x08\x06' + bytes(range(50, 78))
        mu.mem_write(tx + 0x300, f2)
        mu.mem_write(tx, struct.pack('<HIH', 0, 0, 1) + struct.pack('<BBHI', 2, 0, len(f2), (BUF_SEG << 16) | 0x300))
        r = e.pascal(txchain, (9, 2), (0x78, 2), ((BUF_SEG << 16), 4), (0, 2))
        check(r == 0 and e.card.sent[-1] == f2, 'pointer type 2 block used as a virtual pointer')
        # receive through the interrupt path (or the timer in polled mode)
        rx = MAC + bytes.fromhex('001122334455') + b'\x08\x00' + bytes(range(100))
        e.card.inject(rx)
        if irqv:
            check(e.eoi >= 2 and getattr(e, 'irqdelivered', 0) >= 1, 'IRQ self-test at load: interrupt arrived and was EOIed (%d delivered, %d EOI)' % (getattr(e, 'irqdelivered', 0), e.eoi))
            e.eoi = 0
            e.call_far(CODE_SEG, e.irq[0])
            check(e.eoi == 1, 'EOI issued')
        else:
            e.call_far(CODE_SEG, e.timer)
        check(len(e.lookahead) == 1 and e.lookahead[0][3] == rx and e.lookahead[0][0] == 5,
              'ReceiveLookahead got the frame with our MAC id')
        check(e.indcomplete == 1, 'IndicationComplete')
        check(not (e.card.ev & 1), 'RX event acknowledged')
        check(e.card.inten == (0x1587 if irqv else 0), 'card interrupts re-enabled')
        # TransferData from inside ReceiveLookahead: the protocol's lookahead routine is real x86 code
        THUNK = 0x5800
        code = bytes([0x55, 0x68, 0x00, 0x78, 0x68, 0x00, 0x03, 0x6A, 0x0E, 0x68, 0x00, 0x78, 0x68, 0x10, 0x03,
                      0x6A, 0x00, 0x9A]) + struct.pack('<I', txdata) + bytes([0x5D, 0xEA, 0x20, 0x04, 0x00, 0x50])
        mu.mem_write(THUNK << 4, code)
        mu.mem_write((PROT_SEG << 4) + 0x100 + 8 + 2 * 4, struct.pack('<HH', 0, THUNK))   # RxLookahead -> thunk
        mu.mem_write((BUF_SEG << 4) + 0x300, b'\0\0')
        mu.mem_write((BUF_SEG << 4) + 0x310, struct.pack('<HBBHI', 1, 1, 0, 50, (BUF_SEG << 16) | 0x400))
        rx2 = MAC + bytes.fromhex('001122334455') + b'\x08\x00' + bytes(range(200, 255)) * 2
        e.card.inject(rx2)
        if irqv: e.call_far(CODE_SEG, e.irq[0])
        else: e.call_far(CODE_SEG, e.timer)
        copied = struct.unpack('<H', e.rd((BUF_SEG << 4) + 0x300, 2))[0]
        check(copied == 50 and e.rd((BUF_SEG << 4) + 0x400, 50) == rx2[14:64], 'TransferData inside lookahead copies 50 bytes from offset 14')
        check(len(e.lookahead) == 2, 'lookahead still reported after TransferData')
        # a frame for someone else is filtered out
        e.card.inject(bytes.fromhex('020000000001') + bytes(6) + b'\x08\x00' + bytes(50))
        if irqv: e.call_far(CODE_SEG, e.irq[0])
        else: e.call_far(CODE_SEG, e.timer)
        check(len(e.lookahead) == 2, 'frame for another station not indicated')
        # status ioctl
        data = 0x8C000
        mu.mem_write(rp, bytes([29, 0, 0x10]) + b'\0' * 26)
        mu.mem_write(rp + 13, bytes([0x91, 1])); mu.mem_write(rp + 19, struct.pack('<HH', 0, data >> 4))
        e.call_far(CODE_SEG, 0, regs={UC_X86_REG_ES: RP_SEG, UC_X86_REG_BX: 0})
        st = struct.unpack('<H', e.rd(rp + 3, 2))[0]
        ver = e.rd(data, 8)
        check(st == 0x0100 and ver[2:8] == MAC, 'status IOCtl returns the MAC')
        ch, txp = struct.unpack('<HH', e.rd(data + 208, 4)); lv = struct.unpack('<8H', e.rd(data + 212, 16))
        pct, dbm, nz = struct.unpack('<3H', e.rd(data + 228, 6))
        rts = bytes(e.rd(data + 234, 8))
        logb = bytes(e.rd(data + 244, 8192)); hd = struct.unpack('<H', e.rd(data + 242, 2))[0]
        logt = (logb[hd:] + logb[:hd]).replace(b'\0', b'').decode('latin1')
        check('tx FFFFFFFFFFFF <- 004096123456 type 0806 len 45' in logt and 'rx 004096123456' in logt, 'packet trace with hex dump in the status log')
        if '-v' in sys.argv: print(logt[-900:])
        check(ch == 6 and txp == 30 and lv[:6] == (1, 5, 20, 30, 50, 100), 'status: channel 6 from the status record, 30 mW, levels %s' % (lv,))
        check(rts[:2] == b'\x82\x84', 'status: allowed rates from actual config')
        check(pct == 80 and dbm == 60 and nz == 95, 'status: signal 80%% -60 dBm from the card table, noise -95 (got %d %d %d)' % (pct, dbm, nz))
    scenarios(drv)
    cs_scenarios(drv)
    print('ALL PASSED' if not fails else '%d FAILED' % len(fails))
    return 1 if fails else 0

def init_only(drv, keys, opts=None, show=False, prerx=None):
    e = Env(drv, None, opts); mu = e.mu
    if prerx: e.card.rx_on_enable = prerx
    build_ini(mu, [('DRIVERNAME', 'AIROWL$')] + keys)
    rp = RP_SEG << 4
    mu.mem_write(rp, bytes([23, 0, 0]) + b'\0' * 20)
    mu.mem_write(rp + 14, struct.pack('<HH', 0, STUB_SEG))
    e.autoirq = True; e.ininit = True
    e.call_far(CODE_SEG, 0, regs={UC_X86_REG_ES: RP_SEG, UC_X86_REG_BX: 0})
    e.autoirq = False; e.ininit = False
    check(e.ring0_in_init == 0, 'no ring-0 mapping during INIT')
    check(e.dosw_irq == 0, 'no screen write from interrupt context during INIT (%d)' % e.dosw_irq)
    e.status = struct.unpack('<H', e.rd(rp + 3, 2))[0]
    if show: print('   ' + e.out.replace('\r\n', '\n   ').rstrip())
    return e

# ------------------------------------------------------------------ Card Services client
def cs_init(drv, keys, opts):
    e = Env(drv, None, opts); mu = e.mu
    build_ini(mu, [('DRIVERNAME', 'AIROWL$')] + keys)
    rp = RP_SEG << 4
    mu.mem_write(rp, bytes([23, 0, 0]) + b'\0' * 20); mu.mem_write(rp + 14, struct.pack('<HH', 0, STUB_SEG))
    e.ininit = True
    e.call_far(CODE_SEG, 0, regs={UC_X86_REG_ES: RP_SEG, UC_X86_REG_BX: 0})
    e.ininit = False
    e.status = struct.unpack('<H', e.rd(rp + 3, 2))[0]
    return e

def cs_bind(e, filt=True):
    mu = e.mu
    ccb = e.rd(e.far(e.registered), 64)
    e.sysreq = struct.unpack_from('<I', ccb, 0x24)[0]
    e.scp = e.far(struct.unpack_from('<I', ccb, 0x28)[0])
    udp = e.far(struct.unpack_from('<I', ccb, 0x30)[0])
    pbase, ldp = fake_protocol(mu)
    mu.mem_write(pbase + 0x34, struct.pack('<I', ldp)); mu.mem_write(pbase + 0x20, struct.pack('<HH', 9, 0x4321))
    mu.mem_write(BUF_SEG << 4, b'\0' * 4)
    e.autoirq = True
    b = b''
    for v, n in (((PROT_SEG << 16), 4), ((BUF_SEG << 16), 4), (0, 2), (2, 2), (0, 2)): b = struct.pack('<H' if n == 2 else '<I', v) + b
    keep = {UC_X86_REG_ESI: 0x12340056, UC_X86_REG_EDI: 0x56780078, UC_X86_REG_EBP: 0x9ABC0000, UC_X86_REG_FS: 0x0120, UC_X86_REG_GS: 0x0130}
    r = e.call_far(e.sysreq >> 16, e.sysreq & 0xFFFF, b, regs=dict(keep))
    e.regs_kept = {k: hex(mu.reg_read(k)) for k, v in keep.items() if mu.reg_read(k) != v}
    e.autoirq = False
    e.genreq, e.txchain = struct.unpack_from('<2I', e.rd(udp + 4, 8))
    if r == 0 and filt:
        e.pascal(e.genreq, (9, 2), (2, 2), (3, 2), (0, 4), (7, 2), (0, 2))     # SetPacketFilter 3, as TCP/IP does
    return r

def cs_tx(e, n):
    f = bytes.fromhex('ffffffffffff') + MAC + b'\x08\x06' + bytes([n]) * 40
    tx = BUF_SEG << 4
    e.mu.mem_write(tx + 0x300, f)
    e.mu.mem_write(tx, struct.pack('<HIH', 0, 0, 1) + struct.pack('<BBHI', 2, 0, len(f), (BUF_SEG << 16) | 0x300))
    r = e.pascal(e.txchain, (9, 2), (n, 2), ((BUF_SEG << 16), 4), (0, 2))
    return r, f

def cs_log(e):
    rp = RP_SEG << 4; data = 0x8C000
    e.mu.mem_write(rp, bytes([29, 0, 0x10]) + b'\0' * 26)
    e.mu.mem_write(rp + 13, bytes([0x91, 1])); e.mu.mem_write(rp + 19, struct.pack('<HH', 0, data >> 4))
    e.call_far(CODE_SEG, 0, regs={UC_X86_REG_ES: RP_SEG, UC_X86_REG_BX: 0})
    logb = bytes(e.rd(data + 244, 8192)); hd = struct.unpack('<H', e.rd(data + 242, 2))[0]
    e.statflags = e.rd(data + 23, 1)[0]
    return (logb[hd:] + logb[:hd]).replace(b'\0', b'').decode('latin1')

def cs_event(e, ev, sock):
    e.autoirq = False
    e.call_far(e.cscb[0], e.cscb[1], regs={UC_X86_REG_AX: ev, UC_X86_REG_CX: sock, UC_X86_REG_DX: 0, UC_X86_REG_DS: e.cscbds})

def cs_rx(e, tag):
    rx = MAC + bytes.fromhex('001122334455') + b'\x08\x00' + bytes([tag]) * 60
    e.lookahead.clear(); e.card.inject(rx)
    e.call_far(CODE_SEG, e.irq[0] if e.irq else e.timer)
    return len(e.lookahead) == 1 and e.lookahead[0][3] == rx

def cs_scenarios(drv):
    print('== Card Services (PCMCIA.SYS) client')
    keys = [('INTERRUPT', '10,0'), ('SSID', 'EMUNET')]
    e = cs_init(drv, keys, {'cs': True})
    print('   ' + e.out.replace('\r\n', '\n   ').rstrip())
    check(e.status == 0x0100 and e.registered is not None, 'INIT with Card Services present: loads and registers with PROTMAN')
    check(e.pcic_touch == 0 and not e.card.enabled, 'INIT leaves the socket alone (no 82365 access, card untouched)')
    check(e.irq is not None and e.irq[1] == 10, 'INIT hooks IRQ 10 already (SetIRQ later traps the kernel)')
    check(cs_bind(e) == 0, 'Bind')
    check(not e.regs_kept, 'Bind keeps the caller\'s FS, GS and 32-bit registers although Card Services trashes them %s' % e.regs_kept)
    lg = cs_log(e)
    if '-v' in sys.argv: print(lg[-1500:])
    check(e.cslog[:1] == [0x10] and {0x07, 0x0D, 0x1F, 0x20, 0x30} <= set(e.cslog), 'Bind: RegisterClient, tuples, RequestIO/IRQ/Configuration (%s)' % ' '.join('%02X' % x for x in e.cslog))
    check(e.pcic_touch == 0, 'still no direct socket controller access')
    check(e.card.cor == (0x3E0, 0x41), 'configuration: COR 3E0h from the CONFIG tuple, index 1 + level IRQ (%s)' % (e.card.cor,))
    cfg = e.cs_args[0x30]
    check(cfg[4] == 50 and cfg[7] == 2 and cfg[2] & 2, 'configuration: 5 V, memory+I/O interface, IRQ steering on')
    io = e.cs_args[0x1F]
    check(io[4] == 64 and io[5] == 0x08 and io[10] == 6, 'RequestIO: 64 ports, 16-bit, 6 address lines')
    check(e.cs_io == 0x140 and e.card.enabled and bytes(e.card.rids[0xFF11][4:10]) == b'EMUNET', 'card at I/O 140h (IOBASE default), MAC enabled, SSID written')
    check(e.irq is not None and e.irq[1] == 10 and e.card.inten == 0x1587, 'IRQ 10 from Card Services hooked, card interrupts on')
    check(e.rd(e.scp + 0x14, 6) == MAC, 'MAC address filled in at Bind')
    check('(Card Services)' in lg and 'IRQ 10' in lg, 'log says the card came up through Card Services')
    check(e.statflags & 3 == 3, 'status IOCtl: Card Services mode, card present')
    r, f = cs_tx(e, 1)
    check(r == 0 and e.card.sent[-1] == f, 'transmit')
    check(cs_rx(e, 1), 'receive through the interrupt')
    # card pulled
    old = e.card; n_sent = len(old.sent)
    cs_event(e, 0x05, e.pcic.cardsock)
    e.pcic.cardsock = 9
    check({0x1E, 0x1B, 0x1C} <= set(e.cslog[-3:]), 'removal: configuration, I/O and IRQ released')
    r, f = cs_tx(e, 2)
    check(r != 0 and len(old.sent) == n_sent, 'transmit with the card gone fails cleanly')
    e.call_far(CODE_SEG, e.timer); e.call_far(CODE_SEG, e.irq[0])
    lg = cs_log(e)
    check('card removed' in lg and e.statflags & 3 == 1, 'removal logged; status: no card')
    # card back
    e.card = Card(); e.pcic.cardsock = 1
    cs_event(e, 0x40, 1)
    check(e.card.enabled and e.cs_io == 0x140 and e.card.inten == 0x1587, 'reinsertion: set up again at the same I/O and IRQ')
    r, f = cs_tx(e, 3)
    check(r == 0 and e.card.sent and e.card.sent[-1] == f, 'transmit after reinsertion')
    check(cs_rx(e, 3), 'receive after reinsertion')
    # suspend / resume: card loses its state
    cs_event(e, 0x0C, 0)
    r, f = cs_tx(e, 4)
    check(r != 0, 'suspended: hands off the card')
    e.card = Card(); e.card.cor = (0x3E0, 0x41)
    cs_event(e, 0x0B, 0)
    r, f = cs_tx(e, 5)
    check(e.card.enabled and r == 0 and e.card.sent and e.card.sent[-1] == f, 'resume: card set up again, transmit works')
    # a Card Services that returns tuple bodies only (the PC Card standard's way)
    e = cs_init(drv, keys, {'cs': True, 'cs_tuplehdr': False}); cs_bind(e)
    check(e.card.enabled and e.card.cor == (0x3E0, 0x41), 'tuple data without the header (standard CS) also works')
    # registration callbacks delivered while Bind is blocked
    e = cs_init(drv, keys, {'cs': True, 'cs_async': True})
    cs_bind(e)
    check(e.blocks >= 1 and e.card.enabled and e.irq and e.irq[1] == 10, 'events delivered during ProcBlock: card set up, IRQ hooked')
    # no card at boot, inserted later (interrupt context: no SetIRQ there, so polled)
    e = cs_init(drv, keys, {'cs': True}); e.pcic.cardsock = 9
    check(cs_bind(e) == 0 and not e.card.enabled and 'no Aironet card yet' in cs_log(e), 'Bind with an empty socket succeeds and says so')
    e.pcic.cardsock = 1
    cs_event(e, 0x40, 1)
    check(e.card.enabled and e.irq and e.irq[1] == 10 and e.pcic.r[1][3] & 0x0F == 10 and e.late_setirq == 0,
          'inserted later: set up with the IRQ hooked at INIT, steered by Card Services, no SetIRQ after INIT')
    check(cs_rx(e, 7), 'receive (polled) after late insertion')
    # Card Services can't give the listed window
    e = cs_init(drv, [('IOBASE', '0x140,0x280')] + keys, {'cs': True, 'cs_refuse_io': (0x140,)})
    cs_bind(e)
    check(e.cs_io == 0x280 and e.card.enabled, 'I/O 140h refused by Card Services -> 280h from the list')
    # the card never answers at 140h (seen on a ThinkPad 755C): next window from the list
    e = cs_init(drv, [('IOBASE', '0x140,0x280,0x340')] + keys, {'cs': True, 'dead_io': (0x140,)}); cs_bind(e)
    r, f = cs_tx(e, 9)
    check(e.cs_io == 0x280 and e.card.enabled and r == 0 and e.card.sent[-1] == f and e.cslog.count(0x30) == 2 and 0x1E in e.cslog,
          'card silent at 140h: configuration and window released, 280h used, transmit works')
    # the firmware needs longer than one probe after Card Services powers the card up (a 755C)
    e = cs_init(drv, [('IOBASE', '0x280,0x340')] + keys, {'cs': True, 'bootreads': 5000}); cs_bind(e)
    r, f = cs_tx(e, 10)
    check(e.cs_io == 0x280 and e.card.enabled and r == 0 and e.cslog.count(0x30) == 1, 'slow firmware start under Card Services: waits, first window 280h used')
    # IRQs are asked for in INTERRUPT order, not as one mask (IBM would take the lowest)
    e = cs_init(drv, [('INTERRUPT', '15,3,0'), ('SSID', 'EMUNET')], {'cs': True}); cs_bind(e)
    check(e.irq is not None and e.irq[1] == 15, 'INTERRUPT = 15,3: Card Services asked for 15 first and it is used')
    e = cs_init(drv, [('INTERRUPT', '15,3,0'), ('SSID', 'EMUNET')], {'cs': True, 'taken': (15,)}); cs_bind(e)
    check(e.irq is not None and e.irq[1] == 3, 'INTERRUPT = 15,3 with 15 taken: 3 used')
    # card in the socket at boot: Bind brings it up, but until TCP/IP sets its packet filter (MPTSTART, later in
    # the boot) nothing may reach it. 0.23 indicated frames here and the 755C trapped (fuckthis.jpg)
    e = cs_init(drv, [('INTERRUPT', '15,3,0'), ('SSID', 'EMUNET')], {'cs': True}); cs_bind(e, filt=False)
    check(e.card.enabled and not cs_rx(e, 0x21) and not cs_rx(e, 0x22), 'card up at Bind: frames held back until the protocol sets a filter')
    e.pascal(e.genreq, (9, 2), (2, 2), (3, 2), (0, 4), (7, 2), (0, 2))
    check(cs_rx(e, 0x23), 'filter set: frames indicated')
    # not an Aironet
    global CIS
    save = CIS; CIS = CIS[:7] + [0x01, 0x01] + CIS[9:]
    e = cs_init(drv, keys, {'cs': True}); cs_bind(e)
    check(not e.card.enabled and 0x1F not in e.cslog, 'another make of card in the socket is left alone')
    CIS = save
    # forced direct mode
    e = cs_init(drv, [('CARDSERVICES', 'NO'), ('IOBASE', 0x140), ('INTERRUPT', 0)], {'cs': True})
    check(e.status == 0x0100 and e.pcic_touch > 0 and e.card.enabled and not e.cslog, 'CARDSERVICES = "NO": socket set up directly as before')

def scenarios(drv):
    print('== resource search')
    e = init_only(drv, [('IOBASE', 'AUTO'), ('INTERRUPT', 'AUTO')], {'busy_io': (0x140,), 'taken': (15,), 'wired': {11}, 'noisy': (9,)})
    check(e.status == 0x0100 and e.pcic.iowin() == 0x240, 'IOBASE AUTO skips a busy 140h, takes 240h (got %s)' % (hex(e.pcic.iowin() or 0)))
    check(e.irq and e.irq[1] == 11, 'INTERRUPT AUTO: 15 taken, 9 noisy, 11 wired -> IRQ 11 (got %s)' % (e.irq,))
    check(e.card.inten == 0x1587, 'card interrupts on after the test')
    e = init_only(drv, [('IOBASE', 0x140), ('INTERRUPT', 3)], {'wired': set()})
    check(e.status == 0x0100 and e.irq is None and (e.pcic.r[1][3] & 15) == 0, 'IRQ 3 not wired -> falls back to polled')
    e = init_only(drv, [('IOBASE', 'AUTO')], {'busy_io': tuple(range(0x100, 0x400, 0x40))})
    check(e.status == 0x810C and 'no usable I/O window' in e.out, 'every I/O window busy -> refuses to load')
    e = init_only(drv, [('INTERRUPT', 'AUTO'), ('MEMWINDOW', 'AUTO')], {'wired': set()})
    check(e.status == 0x0100 and e.irq is None, 'no IRQ works at all -> polled')
    e = init_only(drv, [('IOBASE', '0x140, 0x280'), ('INTERRUPT', '15,3,0')], {'busy_io': (0x140,), 'wired': {3}})
    check(e.status == 0x0100 and e.pcic.iowin() == 0x280 and e.irq and e.irq[1] == 3, 'quoted lists "0x140, 0x280" / "15,3,0" -> 280h, IRQ 3')
    e = init_only(drv, [('IOBASE', '0x140,0x280')], {'bootreads': 5000})
    check(e.status == 0x0100 and e.pcic.iowin() == 0x140, 'direct mode, slow firmware start: waits for the card, first window 140h kept')
    e = init_only(drv, [('INTERRUPT', 10)], {'pm_refuse': True})
    check(e.status == 0x810C and e.timer is None and e.irq is None, 'INIT failing at PROTMAN: timer and IRQ unregistered before the driver is unloaded')
    e = init_only(drv, [('TXPOWER', 100)])
    check(e.status == 0x0100 and struct.unpack_from('<H', e.card.rids[0xFF10], 116)[0] == 100, 'TXPOWER 100 written to the card')
    e = init_only(drv, [])
    check(bytes(e.card.rids[0xFF10][16:24]) == b'\x82\x84\x0b\x16\0\0\0\0' and 'rates 1 2 5.5 11 Mb/s (stored on the card: 1 2 Mb/s)' in e.out, 'default: every rate the card supports, old set logged')
    check(e.card.rids[0xFF10][114] == 3 and e.card.rids[0xFF10][115] == 3 and 'antennas:' in e.out, 'default: both antennas (diversity)')
    e = init_only(drv, [('ANTENNA', 'RIGHT')])
    check(e.card.rids[0xFF10][114] == 1 and e.card.rids[0xFF10][115] == 1, 'ANTENNA = "RIGHT"')
    e = init_only(drv, [('RATES', '1,2,5.5,11')])
    check(bytes(e.card.rids[0xFF10][16:24]) == b'\x02\x04\x0b\x16\0\0\0\0', 'RATES = "1,2,5.5,11"')
    e = init_only(drv, [('RATES', 11)])
    check(bytes(e.card.rids[0xFF10][16:24]) == b'\x16\0\0\0\0\0\0\0', 'RATES = 11 (fixed)')
    e = init_only(drv, [('TXPOWER', 200)])
    check(e.status == 0x0100 and struct.unpack_from('<H', e.card.rids[0xFF10], 116)[0] == 30 and 'not offered' in e.out, 'TXPOWER 200 refused, logged, card setting kept')
    e = Env(drv, None); build_ini(e.mu, [('DRIVERNAME', 'AIROWL'), ('IOBASE', 0x140)])
    rp = RP_SEG << 4; e.mu.mem_write(rp, bytes([23, 0, 0]) + b'\0' * 20); e.mu.mem_write(rp + 14, struct.pack('<HH', 0, STUB_SEG))
    e.call_far(CODE_SEG, 0, regs={UC_X86_REG_ES: RP_SEG, UC_X86_REG_BX: 0})
    check(struct.unpack('<H', e.rd(rp + 3, 2))[0] == 0x0100, 'DriverName = AIROWL (no $) accepted')
    print('== verbose build, LINKWAIT')
    v = drv.replace('AIROWL.OS2', 'AIROWLV.OS2')
    e = init_only(v, [('IOBASE', 'AUTO'), ('INTERRUPT', 'AUTO'), ('SSID', 'EMUNET'), ('WEPKEY1', '0102030405')],
                  {'busy_io': (0x140,), 'taken': (15,), 'wired': {11}, 'noisy': (9,)}, show=True,
                  prerx=b'\xff' * 6 + bytes.fromhex('001122334455') + b'\x08\x06' + bytes(46))
    check(e.status == 0x0100 and 'associated after' in e.out and 'CIS 20 manufacturer' in e.out, 'verbose driver reports the search, the CIS and the association')
    check('channel 6, signal 80% (-60 dBm)' in e.out, 'boot message: real channel and signal')

if __name__ == '__main__':
    sys.exit(main())
