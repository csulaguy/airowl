import struct, sys
d = open(sys.argv[1], 'rb').read()
ne = struct.unpack_from('<I', d, 0x3c)[0]
assert d[ne:ne+2] == b'NE', d[ne:ne+2]
fl = struct.unpack_from('<H', d, ne + 0x0c)[0]
nseg = struct.unpack_from('<H', d, ne + 0x1c)[0]
segtab = ne + struct.unpack_from('<H', d, ne + 0x22)[0]
align = struct.unpack_from('<H', d, ne + 0x32)[0]
modtab = ne + struct.unpack_from('<H', d, ne + 0x28)[0]
imp = ne + struct.unpack_from('<H', d, ne + 0x2a)[0]
autods = struct.unpack_from('<H', d, ne + 0x0e)[0]
print('NE flags %04x autodata seg %d, %d segments' % (fl, autods, nseg))
for i in range(nseg):
    off, ln, sf, mn = struct.unpack_from('<HHHH', d, segtab + i * 8)
    fo = off << align
    print(' seg %d file %05x len %04x flags %04x (%s) min %04x' % (i + 1, fo, ln, sf, 'DATA' if sf & 1 else 'CODE', mn))
    if sf & 0x100:
        r = fo + ln; n = struct.unpack_from('<H', d, r)[0]
        for j in range(n):
            a, t, o, x, y = struct.unpack_from('<BBHHH', d, r + 2 + j * 8)
            if t & 3 == 1:
                mo = struct.unpack_from('<H', d, modtab + (x - 1) * 2)[0]; l = d[imp + mo]
                print('   import %s.%d at %04x' % (d[imp+mo+1:imp+mo+1+l].decode(), y, o))
            elif t & 3 == 0:
                print('   internal seg %d:%04x at %04x (type %d)' % (x, y, o, a))
    if i == 0:
        h = d[fo:fo + 26]
        nxt, attr, strat, idc = struct.unpack_from('<IHHH', h)
        print('   header next %08x attr %04x strategy %04x idc %04x name %r' % (nxt, attr, strat, idc, h[10:18]))
