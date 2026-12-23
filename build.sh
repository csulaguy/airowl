#!/bin/sh
# Build AIROWL.OS2 (OS/2 NDIS driver) and AIROTEST.EXE (DOS test) with Open Watcom 2.
set -e
: ${WATCOM:=/opt/watcom}
export WATCOM PATH=$WATCOM/binl64:$PATH
cd "$(dirname "$0")"
mkdir -p out
# DOS test program (small model)
INCLUDE=$WATCOM/h wcl -q -bt=dos -ms -3 -oi -os -s -fo=out/ -fe=out/AIROTEST.EXE dos/airotest.c src/airo.c src/pcic.c src/util.c
# OS/2 driver: compact model (far data pointers: SS != DS in kernel context), no runtime startup
CF="-q -bt=os2 -mc -zu -zdp -s -3 -oi -os -zl -zls -we -i=$WATCOM/h/os21x -i=$WATCOM/h"
for f in src/airo.c src/pcic.c src/util.c os2/drv.c; do
  wcc $CF -fo=out/$(basename $f .c).obj $f
done
wasm -q -fo=out/entry.obj os2/entry.asm

wlink op q name out/AIROWL.OS2 format os2 dll initglobal op map=out/airowl.map \
  order clname DATA clname BSS clname CODE \
  file out/entry.obj,out/drv.obj,out/airo.obj,out/pcic.obj,out/util.obj \
  library $WATCOM/lib286/os2/os2.lib,$WATCOM/lib286/os2/clibc.lib
ls -l out/AIROWL.OS2 out/AIROTEST.EXE
# NE program flags as in IBM's own NDIS drivers: library module, protected mode only, single data
python3 -I - out/AIROWL.OS2 <<'PY'
import struct, sys
f = sys.argv[1]; d = bytearray(open(f, 'rb').read())
ne = struct.unpack_from('<I', d, 0x3c)[0]
struct.pack_into('<H', d, ne + 0x0c, 0x8009)
open(f, 'wb').write(d)
PY
# AIROSTAT.EXE (16-bit OS/2 console program)
INCLUDE=$WATCOM/h/os21x:$WATCOM/h wcl -q -bt=os2 -l=os2 -ms -3 -os -fo=out/ -fe=out/AIROSTAT.EXE util/airostat.c
ls -l out/AIROSTAT.EXE
