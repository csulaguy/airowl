#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""OWLCS.SYS (our Card Services) in Unicorn on a fake ThinkPad 755C: a two-socket 82365 with the Aironet
model in socket 1, card memory seen through the controller's memory windows. Tests OWLCS on its own
through its IDC entry, then AIROWL.OS2 and OWLCS.SYS loaded together, AIROWL using OWLCS for real."""
import struct, sys, os
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import harness as H
from harness import check, Env, build_ini, STUB_SEG, RP_SEG, CODE_SEG, SEL_BASE, CIS, MAC
from unicorn import *
from unicorn.x86_const import *

CS_DATA, CS_CODE = 0xA000, 0xB000
ARG = 0x41000                                   # argument buffers (segment 4100h)
CB = 0x830                                      # fake client callback: 5000:0830
BLOCKRET = 0x820                                # ProcBlock: back from a timer tick
COMMON = {}                                     # common memory bytes for long-link tests

def load_at(path, mu, bases):
    d = open(path, 'rb').read()
    ne = struct.unpack_from('<I', d, 0x3c)[0]
    nseg = struct.unpack_from('<H', d, ne + 0x1c)[0]
    segtab = ne + struct.unpack_from('<H', d, ne + 0x22)[0]
    align = struct.unpack_from('<H', d, ne + 0x32)[0]
    for i in range(nseg):
        off, ln, fl, mn = struct.unpack_from('<HHHH', d, segtab + i * 8)
        fo = off << align
        mu.mem_write(bases[i] << 4, b'\0' * 0x10000)
        mu.mem_write(bases[i] << 4, d[fo:fo + ln])
        if fl & 0x100:
            r = fo + ln; n = struct.unpack_from('<H', d, r)[0]
            for j in range(n):
                atype, rtype, o, x, y = struct.unpack_from('<BBHHH', d, r + 2 + j * 8)
                assert rtype & 3 == 0, 'OWLCS imports nothing'
                tseg, toff = bases[x - 1], y
                seg_lin = bases[i] << 4
                while True:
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

class CsEnv(Env):
    def __init__(s, airowl, owlcs, opts=None):
        opts = dict(opts or {})
        Env.__init__(s, airowl, None, opts)
        mu = s.mu
        load_at(owlcs, mu, [CS_DATA, CS_CODE])
        s.strat_off, s.idc_off = struct.unpack_from('<HH', s.rd(CS_DATA << 4, 10), 6)
        s.pcic.cardsock = opts.get('sock', 1)
        s.pcic.r[2][0] = s.pcic.r[3][0] = 0xFF          # one controller, two sockets
        for k in range(4): s.pcic.r[k][1] = 0
        mu.mem_write(0xD0000, b'\xFF' * 0x10000)         # nothing in the upper memory hole
        for a_ in opts.get('rom', ()): mu.mem_write(a_, b'\x55\xAA' * 2048)
        s.romlist = opts.get('rom', ())
        s.attrw = []; s.cardcfg = 0; s.events = []; s.cstimer = None; s.blockticks = 0
        s.ctxoff = None; s.armed = 0; s.semlog = []; s.lastesbx = None
        s.cis = list(opts.get('cis', CIS))
        mu.hook_add(UC_HOOK_MEM_READ, s.memr, begin=SEL_BASE << 4, end=((SEL_BASE + 0x400) << 4))
        mu.hook_add(UC_HOOK_MEM_READ, s.memr, begin=0xD0000, end=0xDFFFF)
        mu.hook_add(UC_HOOK_MEM_WRITE, s.memw2, begin=SEL_BASE << 4, end=((SEL_BASE + 0x400) << 4))
        mu.hook_add(UC_HOOK_CODE, s.lsl2, begin=CS_CODE << 4, end=(CS_CODE << 4) + 0xFFFF)

    def lsl2(s, mu, addr, size, ud):
        if mu.mem_read(addr, 2) == b'\x0f\x03':
            mu.reg_write(UC_X86_REG_AX, 0x7FFF); mu.reg_write(UC_X86_REG_IP, mu.reg_read(UC_X86_REG_IP) + 3)

    # ------------------------------------------------ the card's memory, through the 82365's windows
    def phys_of(s, addr):
        if 0xD0000 <= addr < 0xE0000: return addr
        sel = (addr >> 4) & ~0xFF
        if sel in s.selmap: return s.selmap[sel] + (addr - (sel << 4))
        return None
    def decode(s, pa):
        for sock in range(2):
            r = s.pcic.r[sock]
            for w in range(5):
                if not r[6] & (1 << w): continue
                b = 0x10 + 8 * w
                start = (r[b] | (r[b + 1] & 0x0F) << 8) << 12
                stop = ((r[b + 2] | (r[b + 3] & 0x0F) << 8) << 12) + 0xFFF
                if start <= pa <= stop:
                    off = r[b + 4] | (r[b + 5] & 0x3F) << 8
                    return sock, (pa + (off << 12)) & 0x3FFFFFF, bool(r[b + 5] & 0x40)
        return None
    def card_byte(s, sock, ca, attr):
        if sock != s.pcic.cardsock or not s.pcic.r[sock][2] & 0x10: return 0xFF
        if attr:
            if ca == 0x3E0: return s.cardcfg
            if ca % 2 == 0 and ca // 2 < len(s.cis): return s.cis[ca // 2]
            return 0xFF
        return COMMON.get(ca, 0xFF)
    def memr(s, mu, access, addr, size, value, ud):
        for i in range(size):
            pa = s.phys_of(addr + i)
            if pa is None or not (0xD0000 <= pa < 0xE0000): continue
            if any(r <= pa < r + 4096 for r in s.romlist): continue
            d = s.decode(pa)
            mu.mem_write(addr + i, bytes([s.card_byte(d[0], d[1], d[2]) if d else 0xFF]))
    def memw2(s, mu, access, addr, size, value, ud):
        pa = s.phys_of(addr)
        if pa is None: return
        d = s.decode(pa)
        if d and d[0] == s.pcic.cardsock and d[2]:
            s.attrw.append((d[1], value & 0xFF))
            if d[1] == 0x3E0: s.cardcfg = value & 0xFF; s.card.cor = (0x3E0, value & 0xFF)

    # card I/O only while configured
    def port_in(s, mu, port, size, ud):
        cs = s.pcic.cardsock
        if cs is None or not (s.cardcfg & 0x3F) or not (s.pcic.r[cs][2] & 0x10):
            io = s.pcic.iowin() if cs is not None else None
            if io is not None and io <= port < io + 64: return 0xFFFF if size == 2 else 0xFF
        if cs is None and port not in (0x3E0, 0x3E1, 0x21, 0xA1, 0x20, 0xA0, 0x40, 0x43):
            return 0xFFFF if size == 2 else 0xFF
        return Env.port_in(s, mu, port, size, ud)

    # ------------------------------------------------ kernel bits OWLCS needs, and the client side
    def stub(s, mu, addr, size, ud):
        o = addr - (STUB_SEG << 4)
        if o == CB:                                      # a client callback
            s.lastesbx = (mu.reg_read(UC_X86_REG_ES), mu.reg_read(UC_X86_REG_BX))
            s.events.append((mu.reg_read(UC_X86_REG_AX) & 0xFF, mu.reg_read(UC_X86_REG_CX), mu.reg_read(UC_X86_REG_DX),
                             mu.reg_read(UC_X86_REG_DS), mu.reg_read(UC_X86_REG_DI), mu.reg_read(UC_X86_REG_SI)))
            if s.cb_action: s.cb_action(s)
            return s.retf(ax=0, cf=0)
        if o == BLOCKRET: return s.block_tick()
        if o == 0:
            dl = mu.reg_read(UC_X86_REG_DL); ds = mu.reg_read(UC_X86_REG_DS)
            if dl == 0x3D:                               # Save_Message
                si = mu.reg_read(UC_X86_REG_SI)
                mid, n, p = struct.unpack('<HHI', s.rd((ds << 4) + si, 8))
                t = s.rd(s.far(p), 256); t = t[:t.index(0)].decode('latin1')
                s.out += t if mid == 1178 else '[message %d]' % mid
                return s.retf()
            if dl == 0x1D and ds == CS_DATA: s.cstimer = mu.reg_read(UC_X86_REG_AX); return s.retf()
            eax = mu.reg_read(UC_X86_REG_EAX)
            if dl == 0x63:                               # AllocateCtxHook
                s.ctxoff = eax & 0xFFFF; mu.reg_write(UC_X86_REG_EAX, 0x00C70001); return s.retf()
            if dl == 0x65:                               # ArmCtxHook
                assert mu.reg_read(UC_X86_REG_EBX) == 0x00C70001 and mu.reg_read(UC_X86_REG_ECX) == 0xFFFFFFFF
                s.armed += 1; return s.retf()
            if dl in (0x67, 0x68, 0x69):                 # Open/Close/PostEventSem
                s.semlog.append((dl, eax)); return s.retf(cf=1 if dl == 0x67 and eax == 0xBAD else 0)
            if dl == 0x2E:
                phys = (mu.reg_read(UC_X86_REG_AX) << 16) | mu.reg_read(UC_X86_REG_BX)
                if 0xD0000 <= phys < 0xE0000:
                    s.selmap[mu.reg_read(UC_X86_REG_SI)] = phys; return s.retf()
            if dl == 0x2A:                               # AttachDD: OWLCS is PCMCIA$
                bx = mu.reg_read(UC_X86_REG_BX); di = mu.reg_read(UC_X86_REG_DI)
                if s.rd((ds << 4) + bx, 8) == b'PCMCIA$ ':
                    mu.mem_write((ds << 4) + di, struct.pack('<6H', 0, 0, 0, s.idc_off, CS_CODE, CS_DATA)); return s.retf()
            if dl == 0x04 and s.cstimer is not None:     # ProcBlock: time passes, OWLCS's timer ticks
                s.block_runs = s.runs; s.blockticks = 0
                return s.push_tick()
        return Env.stub(s, mu, addr, size, ud)
    def push_tick(s):
        mu = s.mu
        sp = mu.reg_read(UC_X86_REG_SP) - 4; ss = mu.reg_read(UC_X86_REG_SS)
        mu.mem_write((ss << 4) + sp, struct.pack('<HH', BLOCKRET, STUB_SEG)); mu.reg_write(UC_X86_REG_SP, sp)
        mu.reg_write(UC_X86_REG_CS, CS_CODE); mu.reg_write(UC_X86_REG_IP, s.cstimer)
    def block_tick(s):
        s.blockticks += 1
        if s.runs > s.block_runs: return s.retf(cf=0)    # woken by ProcRun
        if s.blockticks > 40: return s.retf(cf=1)        # timed out
        s.push_tick()

    # ------------------------------------------------ helpers
    def init(s, cmdline='OWLCS.SYS', basedev=True):
        mu = s.mu; rp = RP_SEG << 4
        mu.mem_write(0x42000, cmdline.encode() + b'\0')
        mu.mem_write(rp, bytes([23, 0, 0x1B if basedev else 0]) + b'\0' * 20)
        mu.mem_write(rp + 14, struct.pack('<HH', 0, STUB_SEG)); mu.mem_write(rp + 18, struct.pack('<HH', 0, 0x4200))
        s.call_far(CS_CODE, s.strat_off, regs={UC_X86_REG_ES: RP_SEG, UC_X86_REG_BX: 0})
        return struct.unpack('<H', s.rd(rp + 3, 2))[0]
    def tick(s, n=1):
        for _ in range(n): s.call_far(CS_CODE, s.cstimer)
    def call(s, fn, args=b'', dx=0, cx=None, regs=None):
        mu = s.mu
        mu.mem_write(ARG, bytes(args) + b'\0' * 64)
        r = {UC_X86_REG_AX: 0xAF00 | fn, UC_X86_REG_DX: dx, UC_X86_REG_ES: ARG >> 4, UC_X86_REG_BX: 0,
             UC_X86_REG_CX: len(args) if cx is None else cx, UC_X86_REG_DI: STUB_SEG, UC_X86_REG_SI: CB}
        r.update(regs or {})
        ax = s.call_far(CS_CODE, s.idc_off, regs=r)
        s.cf = mu.reg_read(UC_X86_REG_EFLAGS) & 1; s.dx = mu.reg_read(UC_X86_REG_DX)
        s.res = s.rd(ARG, max(len(args), cx or 0) + 64)
        return ax if s.cf else 0
    def status(s):                                       # the IOCtl, as CSSTAT does it
        rp = RP_SEG << 4; data = 0x8C000
        s.mu.mem_write(rp, bytes([29, 0, 0x10]) + b'\0' * 26)
        s.mu.mem_write(rp + 13, bytes([0x92, 1])); s.mu.mem_write(rp + 19, struct.pack('<HH', 0, data >> 4))
        s.call_far(CS_CODE, s.strat_off, regs={UC_X86_REG_ES: RP_SEG, UC_X86_REG_BX: 0})
        st = struct.unpack('<H', s.rd(rp + 3, 2))[0]
        raw = s.rd(data, 5000)
        hd = struct.unpack_from('<H', raw, 4 + 16 + 4 * 86 + 8 * 9)[0]
        lg = raw[4 + 16 + 4 * 86 + 8 * 9 + 2:][:4096]
        return st, raw, (lg[hd:] + lg[:hd]).replace(b'\0', b'').decode('latin1')

    def ioctl(s, fn, args=b'', h=0, sem=0, cat=0x0D, ifn=0x4F, plen=None):
        """Card Services through the IOCtl, as IBM's PC Card Director (EZPLAY2.DLL) calls it"""
        rp = RP_SEG << 4; prm = 0x8C000; data = 0x8E000
        s.mu.mem_write(prm, struct.pack('<HHIH', fn, h, sem, len(args) if plen is None else plen) + bytes(args) + b'\0' * 64)
        s.mu.mem_write(data, b'\xEE\xEE')
        s.mu.mem_write(rp, bytes([29, 0, 0x10]) + b'\0' * 26)
        s.mu.mem_write(rp + 13, bytes([cat, ifn])); s.mu.mem_write(rp + 15, struct.pack('<HH', 0, prm >> 4))
        s.mu.mem_write(rp + 19, struct.pack('<HH', 0, data >> 4))
        s.call_far(CS_CODE, s.strat_off, regs={UC_X86_REG_ES: RP_SEG, UC_X86_REG_BX: 0})
        st = struct.unpack('<H', s.rd(rp + 3, 2))[0]
        s.pr = s.rd(prm, 10 + len(args) + 64); s.pdata = s.rd(data, 2)
        return st, struct.unpack_from('<H', s.pr, 0)[0], struct.unpack_from('<H', s.pr, 2)[0], s.pr[10:]
    def run_ctx(s):
        s.call_far(CS_CODE, s.ctxoff)

def reg(e, attr=0x000C, mask=0x0180, ds=0x7777):
    return e.call(0x10, struct.pack('<HH4HH', attr, mask, 0x1111, ds, 0x3333, 0, 0x0201))

def standalone(airowl, owlcs):
    print('== OWLCS.SYS on its own (fake 755C: two sockets, Aironet in socket 1)')
    e = CsEnv(airowl, owlcs); e.cb_action = None
    st = e.init('OWLCS.SYS /V')
    print('   ' + e.out.replace('\r\n', '\n   ').rstrip())
    check(st == 0x0100, 'INIT as a BASEDEV (status %04X)' % st)
    check('socket 0: empty' in e.out and 'socket 1: card 015F/000A' in e.out, 'boot screen: socket 0 empty, Aironet 015F/000A in socket 1')
    check(e.pcic.r[1][2] == 0x91 and e.pcic.r[1][3] == 0x40 and e.pcic.r[0][2] == 0, 'card powered (5 V) and out of reset; empty socket unpowered')
    check(e.pcic.r[0][5] == 0 and e.pcic.r[1][5] == 0, 'no status-change interrupts (polled)')
    check(e.cstimer is not None, 'timer registered')

    e.call(0x0B, b'\0' * 64)
    check(e.cf == 0 and e.res[2:4] == b'CS' and struct.unpack_from('<H', e.res, 4)[0] == 2 and struct.unpack_from('<H', e.res, 8)[0] == 0x0210,
          'GetCardServicesInfo: "CS", 2 sockets, level 2.10')

    r = reg(e); h = e.dx
    check(r == 0 and h == 0x5301 and e.events == [], 'RegisterClient: handle 5301, events wait for the timer')
    e.tick()
    check([x[:3] for x in e.events] == [(0x40, 1, 0), (0x82, 0, 0)], 'timer: CARD_INSERTION socket 1, then REGISTRATION_COMPLETE (%s)' % e.events)
    check(all(x[3] == 0x7777 and x[4] == 0x1111 and x[5] == 0x3333 for x in e.events), 'callback: DS/DI/SI = client data words 1/0/2')
    e.events.clear()

    # tuples
    t = struct.pack('<HHBBHII', 1, 0, 0x20, 0, 0, 0, 0) + b'\0\0'
    e.call(0x07, t, h)
    check(e.cf == 0 and e.res[16] == 0x20 and e.res[17] == 4, 'GetFirstTuple MANFID')
    td = bytearray(e.res[:18]) + b'\0\0'; struct.pack_into('<H', td, 16, 32)
    e.call(0x0D, bytes(td) + b'\0' * 32, h)
    n = struct.unpack_from('<H', e.res, 18)[0]
    check(e.res[20:20 + n] == bytes([0x20, 4, 0x5F, 0x01, 0x0A, 0x00]), 'GetTupleData: code and link first, as IBM\'s (%s)' % e.res[20:20 + n].hex())
    td[5] = 2
    e.call(0x0D, bytes(td) + b'\0' * 32, h)
    n = struct.unpack_from('<H', e.res, 18)[0]
    check(e.res[20:20 + n] == bytes([0x5F, 0x01, 0x0A, 0x00]), 'GetTupleData offset 2: the body')
    codes = []
    t = struct.pack('<HHBBHII', 1, 0, 0xFF, 0, 0, 0, 0) + b'\0\0'
    r = e.call(0x07, t, h)
    while r == 0 and len(codes) < 20:
        codes.append(e.res[16]); r = e.call(0x0A, e.res[:18], h)
    check(codes == [0x01, 0x20, 0x1A, 0x1B] and r == 0x1F, 'walk: 01 20 1A 1B, then NO_MORE_ITEMS (%s, %02X)' % (codes, r))
    r = e.call(0x07, struct.pack('<HHBBHII', 0, 0, 0xFF, 0, 0, 0, 0) + b'\0\0', h)
    check(r == 0x14, 'tuples on the empty socket: NO_CARD')

    # long link into common memory
    COMMON.clear()
    for i, b in enumerate([0x13, 3, ord('C'), ord('I'), ord('S'), 0x15, 4, 4, 1, ord('X'), 0, 0xFF]): COMMON[0x100 + i] = b
    e.cis = CIS[:-1] + [0x12, 4, 0x00, 0x01, 0, 0, 0xFF]
    codes = []; r = e.call(0x07, struct.pack('<HHBBHII', 1, 1, 0xFF, 0, 0, 0, 0) + b'\0\0', h)
    while r == 0 and len(codes) < 20: codes.append(e.res[16]); r = e.call(0x0A, e.res[:18], h)
    check(codes == [0x01, 0x20, 0x1A, 0x1B, 0x12, 0x13, 0x15], 'LONGLINK_C followed into common memory, link tuples returned on request (%s)' % codes)
    e.cis = list(CIS); COMMON.clear()

    e.call(0x04, struct.pack('<H', 1) + b'\0' * 35, h)
    check(e.cf == 0 and struct.unpack_from('<H', e.res, 20)[0] == 0x015F and struct.unpack_from('<I', e.res, 8)[0] == 0x3E0 and e.res[16] == 1,
          'GetConfigurationInfo: manufacturer 015F, configuration registers at 3E0h, COR present')
    e.call(0x0C, struct.pack('<HHH', 1, 0, 0), h)
    check(struct.unpack_from('<H', e.res, 2)[0] & 0xC0 == 0xC0, 'GetStatus: card detected, ready')

    # resources
    io = lambda b, n=64, a1=0x08, l=6: struct.pack('<HHBBHBBB', 1, b, n, a1, 0, 0, 0, l)
    r = e.call(0x1F, io(0x3F8, 8), h)
    check(r == 0x1E, 'RequestIO 3F8h (COM1) refused: IN_USE')
    r = e.call(0x1F, io(0), h)
    check(r == 0 and struct.unpack_from('<H', e.res, 2)[0] == 0x100, 'RequestIO anywhere: 100h, 64 ports')
    r = e.call(0x1F, io(0x340), h)
    check(r == 0x1E, 'second RequestIO on the same socket: IN_USE')
    irqr = lambda mask: struct.pack('<HHBBH', 1, 0, 0, 0x30, mask)
    e.irq = (0x1234, 10)                                  # someone has IRQ 10 hooked (unmasked in the PIC)
    r = e.call(0x20, irqr((1 << 10) | (1 << 11)), h)
    check(r == 0 and e.res[4] == 11, 'RequestIRQ 10|11 with 10 in use: 11')
    e.irq = None
    cfg = struct.pack('<HHBBBBIBBBBB', 1, 2, 50, 50, 50, 2, 0x3E0, 0, 0, 0, 0x41, 1)
    r = e.call(0x30, cfg, h)
    p1 = e.pcic.r[1]
    check(r == 0 and p1[3] == 0x60 | 11 and p1[6] & 0x40 and p1[8] | p1[9] << 8 == 0x100 and p1[10] | p1[11] << 8 == 0x13F and p1[7] & 0x0F == 3,
          'RequestConfiguration: I/O mode, IRQ 11 steered, window 0 = 100h-13Fh, 16-bit')
    check((0x3E0, 0x41) in e.attrw and e.cardcfg == 0x41, 'COR 41h written at 3E0h through our attribute window')
    e.mu.reg_write(UC_X86_REG_DX, 0)
    check(e.call(0x1F, io(0x340), h) == 0x1E and e.call(0x30, cfg, h) == 0x1D, 'while configured: RequestIO IN_USE, RequestConfiguration CONFIGURATION_LOCKED')
    check(e.call(0x1E, struct.pack('<HH', 1, 0), 0x5302) == 0x21, 'a bad client handle: BAD_HANDLE')
    st, raw, lgs = e.status()
    check(st == 0x0100 and raw[0] == 0 and raw[1] == 4 and raw[2] == 2, 'status IOCtl (CSSTAT): version 0.4, 2 sockets')

    # suspend: the socket loses power behind our back
    e.attrw.clear(); e.pcic.r[1][2] = 0; e.pcic.r[1][3] = 0; e.pcic.r[1][6] = 0
    e.tick(20)
    check([x[0] for x in e.events] == [0x0B] and e.pcic.r[1][2] == 0x91 and e.pcic.r[1][3] == 0x60 | 11 and (0x3E0, 0x41) in e.attrw and e.pcic.r[1][6] & 0x40,
          'power lost (suspend): card powered again, configuration and I/O window restored, PM_RESUME sent (%s)' % e.events)
    e.events.clear()

    r = e.call(0x1E, struct.pack('<HH', 1, 0), h)
    check(r == 0 and not e.pcic.r[1][6] & 0xC0 and e.pcic.r[1][3] == 0x40 and e.cardcfg == 0, 'ReleaseConfiguration: windows off, memory interface, COR 0')
    check(e.call(0x1B, io(0x100), h) == 0 and e.call(0x1C, irqr(1 << 11), h) == 0, 'ReleaseIO, ReleaseIRQ')

    # memory window
    r = e.call(0x21, struct.pack('<HHIIB', 1, 0x06, 0, 4096, 0), h); wh = e.dx
    base = struct.unpack_from('<I', e.res, 4)[0]
    check(r == 0 and wh == 0x5710 and base == 0xD2000, 'RequestWindow: handle 5710, at D2000h (after our two CIS pages)')
    e.memr(e.mu, 0, base, 4, 0, None)                    # what an instruction reading there would see
    check(bytes(e.mu.mem_read(base, 4)) == b'\x01\xff\x03\xff', 'the client reads attribute memory (the CIS) through it')
    check(e.call(0x14, struct.pack('<IB', 0x1000, 0), wh) == 0 and e.pcic.r[1][0x14] == (1 - 0xD2) & 0xFF, 'MapMemPage: card offset 1000h')
    check(e.call(0x1D, b'', wh) == 0 and not e.pcic.r[1][6] & 1, 'ReleaseWindow')

    # removal and insertion
    e.pcic.cardsock = None; e.tick(2)
    check([x[:2] for x in e.events] == [(0x05, 1)] and e.pcic.r[1][2] == 0, 'removal: CARD_REMOVAL, socket powered off')
    e.events.clear(); e.pcic.cardsock = 1; e.tick(3)
    check(e.events == [], 'insertion: nothing before the card has settled')
    e.tick(20)
    check([x[:2] for x in e.events] == [(0x40, 1)] and e.pcic.r[1][2] == 0x91, 'insertion: powered, reset, CARD_INSERTION')
    e.events.clear()
    check(e.call(0x02, b'', h) == 0 and e.call(0x02, b'', h) == 0x21, 'DeregisterClient; again: BAD_HANDLE')
    st, raw, lgs = e.status()
    if '-v' in sys.argv: print(lgs)

    # registers: everything but AX/DX/flags comes back
    reg(e); h = e.dx
    keep = {UC_X86_REG_ESI: 0x1234, UC_X86_REG_EDI: 0x56780000 | STUB_SEG, UC_X86_REG_EBP: 0x9ABC0000, UC_X86_REG_FS: 0x0120, UC_X86_REG_GS: 0x0130,
            UC_X86_REG_EBX: 0x11110000}
    e.call(0x0C, struct.pack('<HHH', 1, 0, 0), h, regs=keep)
    bad = {k: hex(e.mu.reg_read(k)) for k, v in keep.items() if e.mu.reg_read(k) != v}
    check(not bad and e.mu.reg_read(UC_X86_REG_ES) == ARG >> 4, 'IDC entry keeps every register but AX/DX (%s)' % bad)

    # pool options and a busy page
    e = CsEnv(airowl, owlcs, {'rom': (0xD0000,)}); e.cb_action = None
    st = e.init('OWLCS.SYS /IO:300-33F /IRQ:5 /MEM:D000-D7FF')
    reg(e); h = e.dx
    check(st == 0x0100 and e.call(0x1F, io(0), h) == 0 and struct.unpack_from('<H', e.res, 2)[0] == 0x300, '/IO:300-33F: I/O from the given range')
    check(e.call(0x20, irqr(0xFFFF), h) == 0 and e.res[4] == 5, '/IRQ:5')
    st, raw, _ = e.status()
    check(struct.unpack_from('<I', raw, 4)[0] == 0xD1000, 'ROM at D0000h: our CIS windows start at D1000h')
    e = CsEnv(airowl, owlcs, {'sock': None}); e.cb_action = None
    check(e.init() == 0x0100 and 'socket 1: empty' in e.out, 'no card at boot: both sockets empty, loads')

def together(airowl, owlcs):
    print('== AIROWL.OS2 + OWLCS.SYS together')
    e = CsEnv(airowl, owlcs); e.cb_action = None
    check(e.init() == 0x0100, 'OWLCS INIT')
    out_cs = e.out; e.out = ''
    build_ini(e.mu, [('DRIVERNAME', 'AIROWL$'), ('INTERRUPT', '15,10,0'), ('SSID', 'EMUNET')])
    rp = RP_SEG << 4
    e.mu.mem_write(rp, bytes([23, 0, 0]) + b'\0' * 20); e.mu.mem_write(rp + 14, struct.pack('<HH', 0, STUB_SEG))
    e.ininit = True
    e.call_far(CODE_SEG, 0, regs={UC_X86_REG_ES: RP_SEG, UC_X86_REG_BX: 0})
    e.ininit = False
    print('   ' + (out_cs + e.out).replace('\r\n', '\n   ').rstrip())
    check(struct.unpack('<H', e.rd(rp + 3, 2))[0] == 0x0100 and 'Card Services (PCMCIA.SYS) found' in e.out, 'AIROWL INIT finds OWLCS as PCMCIA$')
    r = H.cs_bind(e)
    lg = H.cs_log(e)
    if '-v' in sys.argv: print(lg[-2500:])
    check(r == 0 and e.card.enabled and '(Card Services)' in lg, 'Bind: AIROWL registers, gets the insertion from OWLCS\'s timer, sets the card up')
    io = e.pcic.r[1][8] | e.pcic.r[1][9] << 8
    check('I/O 140h refused' in lg, '140h refused by OWLCS: 64 ports there would cover 170h-177h (secondary IDE)')
    check(io == 0x100 and e.cardcfg == 0x41 and e.pcic.r[1][3] & 0x2F == 0x20 | 15 and e.irq and e.irq[1] == 15,
          'through OWLCS: I/O 100h, COR 41h, IRQ 15 steered and hooked by AIROWL')
    check(e.rd(e.scp + 0x14, 6) == MAC, 'MAC address at Bind')
    r, f = H.cs_tx(e, 5)
    check(r == 0 and e.card.sent and e.card.sent[-1] == f, 'transmit through the card')
    check(not e.regs_kept, 'Bind keeps the caller\'s registers %s' % e.regs_kept)
    check(e.late_setirq == 0, 'no SetIRQ after INIT')
    st, r, c1, a_ = e.ioctl(0x0E, struct.pack('<HH', 1, 1))
    st, r2, dx, a_ = e.ioctl(0x03, struct.pack('<HHH', 0x190, 0, 0) + b'\0' * 0x19E, h=c1)
    no, nl, vo, vl = struct.unpack_from('<HHHH', a_, 12)
    check(r == 0 and r2 == 0 and a_[no:no + nl - 1] == b'AIROWL Aironet 340/350 NDIS driver' and a_[vo:vo + vl - 1] == b'github.com/csulaguy/airowl',
          'PC Card Director asks who uses socket 1: AIROWL answers with its name')
    # pull the card, put it back
    e.pcic.cardsock = None; e.tick(2)
    lg = H.cs_log(e)
    check('removal' in lg and e.pcic.r[1][2] == 0, 'card pulled: AIROWL told, socket off')
    e.pcic.cardsock = 1; e.card.enabled = False; e.cardcfg = 0; e.autoirq = True
    e.tick(25); e.autoirq = False
    lg = H.cs_log(e)
    check(e.card.enabled and e.cardcfg == 0x41 and e.pcic.r[1][3] & 0x20, 'card back in: AIROWL sets it up again from the callback')

def late_card(airowl, owlcs):
    print('== card inserted after the protocols bound (AIROWL + OWLCS)')
    for net in (None, '02AABBCCDDEE'):
        e = CsEnv(airowl, owlcs, {'sock': None}); e.cb_action = None
        e.init(); e.out = ''
        keys = [('DRIVERNAME', 'AIROWL$'), ('INTERRUPT', '15,0'), ('SSID', 'EMUNET')] + ([('NETADDRESS', net)] if net else [])
        build_ini(e.mu, keys)
        rp = RP_SEG << 4
        e.mu.mem_write(rp, bytes([23, 0, 0]) + b'\0' * 20); e.mu.mem_write(rp + 14, struct.pack('<HH', 0, STUB_SEG))
        e.ininit = True; e.call_far(CODE_SEG, 0, regs={UC_X86_REG_ES: RP_SEG, UC_X86_REG_BX: 0}); e.ininit = False
        H.cs_bind(e)
        addr_at_bind = e.rd(e.scp + 0x14, 6)
        e.pcic.cardsock = 1; e.autoirq = True; e.tick(25); e.autoirq = False
        lg = H.cs_log(e)
        if '-v' in sys.argv: print(lg[-1500:])
        if net is None:
            check(addr_at_bind == bytes(6) and 'add NETADDRESS = "004096123456"' in lg, 'no NETADDRESS: the zero address the protocols got is reported, with the line to add')
        else:
            want = bytes.fromhex(net)
            check(addr_at_bind == want, 'NETADDRESS: the protocols get the address at Bind, before any card')
            check(bytes(e.card.rids[0xFF10][10:16]) == want and e.card.enabled, 'NETADDRESS: the card is told to use it when it comes')
            r, f = H.cs_tx(e, 7)
            check(r == 0 and e.card.sent and e.card.sent[-1] == f, 'transmit after the late insertion')
        check(e.late_setirq == 0 and e.irq and e.irq[1] == 15 and e.pcic.r[1][3] & 0x0F == 15, 'IRQ 15 hooked at INIT only, steered at insertion')

def director(airowl, owlcs):
    print('== PC Card Director (EZPLAY2.DLL) through the IOCtl')
    e = CsEnv(airowl, owlcs); e.cb_action = None
    check(e.init('OWLCS.SYS /V') == 0x0100 and e.ctxoff is not None, 'INIT allocates a context hook')
    st, r, dx, a = e.ioctl(0x0B, struct.pack('<HHHHH', 0, 0, 0, 0, 0x200) + b'\0' * 0xCC)
    check(st == 0x0100 and r == 0 and a[2:4] == b'CS' and struct.unpack_from('<H', a, 4)[0] == 2 and struct.unpack_from('<H', a, 8)[0] == 0x0210,
          'GetCardServicesInfo: done, "CS", 2 sockets, level 2.10 (zero-based sockets for EZPLAY2)')
    st, r, dx, a = e.ioctl(6, struct.pack('<HH', 0, 0), cat=0x0D, ifn=0x60, plen=0)
    e.mu.mem_write(0x8C000, struct.pack('<HHH', 6, 0, 0)); e.ioctl  # parameter record is 6 bytes long
    rp = RP_SEG << 4
    e.mu.mem_write(0x8C000, struct.pack('<HHH', 6, 0, 0))
    e.mu.mem_write(rp, bytes([29, 0, 0x10]) + b'\0' * 26); e.mu.mem_write(rp + 13, bytes([0x0D, 0x60]))
    e.mu.mem_write(rp + 15, struct.pack('<HH', 0, 0x8C00)); e.mu.mem_write(rp + 19, struct.pack('<HH', 0, 0x8E00))
    e.call_far(CS_CODE, e.strat_off, regs={UC_X86_REG_ES: RP_SEG, UC_X86_REG_BX: 0})
    st = struct.unpack('<H', e.rd(rp + 3, 2))[0]; p6 = struct.unpack('<HHH', e.rd(0x8C000, 6))
    check(st == 0x0100 and p6 == (6, 2, 0xFFFF) and e.rd(0x8E000, 2) == b'\0\0', 'function 60h: 2 sockets, no boot socket (%s)' % (p6,))

    # a driver (native client) has the card configured
    r = reg(e); hd = e.dx; e.tick(); e.events.clear()
    e.call(0x20, struct.pack('<HBBBBH', 1, 0, 0, 0, 0x10 | 0x20, 1 << 15), hd)
    e.call(0x1F, struct.pack('<HHBBHBBB', 1, 0x100, 64, 0, 0, 0, 0, 0), hd)
    e.call(0x30, struct.pack('<HHBBBBIBBBBB', 1, 2, 50, 0, 0, 2, 0x3E0, 0, 0, 0, 0x41, 1), hd)
    check(e.cf == 0, 'a driver configures the card in socket 1')

    # PC Card Director registers through the IOCtl with an event semaphore
    st, r, h, a = e.ioctl(0x10, struct.pack('<HH4HH', 0x19, 0x00FF, 0, 0, 0, 0, 0x200), sem=0x8000ABCD)
    check(st == 0x0100 and r == 0 and h == 0x5302 and e.semlog == [(0x67, 0x8000ABCD)], 'RegisterClient through the IOCtl: handle 5302, semaphore opened')
    e.tick()
    check(e.armed >= 1 and e.events == [], 'timer: context hook armed, no callback called for the IOCtl client')
    e.run_ctx()
    check(e.semlog[-1] == (0x69, 0x8000ABCD), 'context hook posts the semaphore')
    evs = []
    for _ in range(5):
        st, r, dx, a = e.ioctl(0x34, struct.pack('<HBBHBHHH', 13, 2, 1, h, 0, 0, 0, 0))
        if r: break
        evs.append((a[6], struct.unpack_from('<H', a, 7)[0]))
    check(evs == [(0x40, 1), (0x82, 0)] and r == 0x19 and st == 0x8113, 'VendorSpecific 2,1: events CARD_INSERTION 1, REGISTRATION_COMPLETE, then empty (%s %02X)' % (evs, r))
    st, r, dx, a = e.ioctl(0x34, struct.pack('<HBBBB', 6, 3, 4, 0, 0))
    check(r == 0 and a[4] == 2 and a[5] == 2, 'VendorSpecific 3,4: 2 sockets, 2 built in')

    # what's in the socket and who uses it
    st, r, dx, a = e.ioctl(0x0C, struct.pack('<HHH', 1, 0, 0))
    check(r == 0 and struct.unpack_from('<H', a, 2)[0] & 0x80, 'GetStatus socket 1: card detected')
    st, r, dx, a = e.ioctl(0x04, struct.pack('<H', 1) + b'\0' * 35)
    check(r == 0 and dx == hd and a[25] == 15 and struct.unpack_from('<H', a, 28)[0] == 0x100, 'GetConfigurationInfo: IRQ 15, I/O 100h, owner %04X in DX (as IBM\'s)' % dx)
    st, r, c1, a = e.ioctl(0x0E, struct.pack('<HH', 1, 1))
    st2, r2, c2, a = e.ioctl(0x2A, struct.pack('<HH', 1, 1), h=c1)
    check(r == 0 and c1 == hd and r2 == 0x1F, 'GetFirstClient/GetNextClient socket 1: the driver, then NO_MORE_ITEMS')
    st, r, dx, a = e.ioctl(0x03, struct.pack('<HHH', 0x190, 0, 0) + b'\0' * 0x19E, h=hd)
    no, nl = struct.unpack_from('<HH', a, 12)
    check(r == 0 and a[no:no + nl - 1] == b'Card Services client' and e.events and e.events[-1][0] == 0x14, 'GetClientInfo: CLIENT_INFO sent to the driver; it didn\'t answer, a plain entry')
    def answer(env):
        es, bx = env.lastesbx; b = (es << 4) + bx
        nm = b'TESTDRV\0'
        env.mu.mem_write(b + 2, struct.pack('<9H', 20 + len(nm), 0x000C, 0x100, 0x210, 0, 20, len(nm), 0, 0) + nm)
    e.cb_action = answer
    st, r, dx, a = e.ioctl(0x03, struct.pack('<HHH', 0x190, 0, 0) + b'\0' * 0x19E, h=hd)
    e.cb_action = None
    no, nl = struct.unpack_from('<HH', a, 12)
    check(r == 0 and a[no:no + nl - 1] == b'TESTDRV', 'GetClientInfo: the driver\'s own answer (ES:BX = the record)')
    st, r, dx, a = e.ioctl(0x37, struct.pack('<H', 1) + b'\0' * 11)
    check(r == 0x1F, 'GetFirstWindow: none')
    st, r, dx, a = e.ioctl(0x34, struct.pack('<HBBH', 0x1D, 0, 2, 1) + b'\0' * 23)
    check(r == 0 and a[6 + 1] == 2 and a[6 + 2] == 2, 'VendorSpecific 0,2: IRQ and I/O requests on socket 1 succeeded')
    st, r, dx, a = e.ioctl(0x34, struct.pack('<HBB', 0x54, 0, 3) + b'\0' * 0x50)
    check(r == 0 and a[4 + 15] == 0x80 and a[4 + 10] == 0 and a[20 + 0x10] == 0x80 and a[20 + 0x12] == 0 and a[20] == 0x80, 'VendorSpecific 0,3: IRQ 15 used, IRQ 10 free; D0000h (our CIS window) and C0000h used, D2000h free (%s)' % a[4:84].hex())
    st, r, dx, a = e.ioctl(0x34, struct.pack('<HBBIIBBBB', 16, 1, 4, 0x11223344, 0x55667788, 1, 3, 1, 9), h=h)
    st, r2, dx, a = e.ioctl(0x34, struct.pack('<HBB', 16, 1, 5) + b'\0' * 12)
    check(r == 0 and r2 == 0 and struct.unpack_from('<II', a, 4) == (0x11223344, 0x55667788) and a[13] == 3, 'VendorSpecific 1,4 / 1,5: options kept')

    # "stop the card": Director sends CARD_REMOVAL to the owner
    e.events.clear()
    st, r, dx, a = e.ioctl(0x34, struct.pack('<HBBHBHHHH', 15, 0, 1, hd, 0x05, 1, 0, 0, 0xFFFF))
    check(r == 0 and e.events and e.events[-1][:2] == (0x05, 1), 'VendorSpecific 0,1: CARD_REMOVAL delivered to the driver')

    # the card is pulled: Director hears about it
    e.call(0x1E, struct.pack('<H', 1), hd); e.call(0x1B, struct.pack('<H', 1), hd); e.call(0x1C, struct.pack('<H', 1), hd)
    n = len(e.semlog); e.pcic.cardsock = None; e.tick(3); e.run_ctx()
    st, r, dx, a = e.ioctl(0x34, struct.pack('<HBBHBHHH', 13, 2, 1, h, 0, 0, 0, 0))
    check(len(e.semlog) > n and e.semlog[-1][0] == 0x69 and r == 0 and (a[6], a[7]) == (0x05, 1), 'card pulled: semaphore posted, CARD_REMOVAL socket 1 in the ring')
    st, r, dx, a = e.ioctl(0x02, b'', h=h)
    check(r == 0 and e.semlog[-1] == (0x68, 0x8000ABCD), 'DeregisterClient through the IOCtl closes the semaphore')
    st, r, dx, a = e.ioctl(0x10, struct.pack('<HH4HH', 0x19, 0xFF, 0, 0, 0, 0, 0x200), sem=0xBAD)
    check(r != 0 and st == 0x8113, 'a semaphore that won\'t open: RegisterClient fails')
    st, r, dx, a = e.ioctl(0x21, b'\0' * 13, h=hd)
    check(r == 0x15, 'functions Director doesn\'t use are refused through the IOCtl')

def main():
    airowl = sys.argv[1] if len(sys.argv) > 1 and not sys.argv[1].startswith('-') else 'out/AIROWLV.OS2'
    owlcs = 'out/OWLCS.SYS'
    standalone(airowl, owlcs)
    together(airowl, owlcs)
    late_card(airowl, owlcs)
    director(airowl, owlcs)
    print('ALL PASSED' if not H.fails else '%d FAILED' % len(H.fails))
    return 1 if H.fails else 0

if __name__ == '__main__':
    sys.exit(main())
