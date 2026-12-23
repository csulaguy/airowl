#!/bin/sh
# Build AIROWL.OS2 / AIROWLV.OS2 (OS/2 NDIS driver, quiet and verbose), AIROSTAT.EXE and AIROTEST.EXE (DOS)
set -e
: ${WATCOM:=/opt/watcom}
export WATCOM PATH=$WATCOM/binl64:$PATH
cd "$(dirname "$0")"
mkdir -p out
# DOS test program (small model)
INCLUDE=$WATCOM/h wcl -q -bt=dos -ms -3 -oi -os -s -fo=out/ -fe=out/AIROTEST.EXE dos/airotest.c src/airo.c src/pcic.c src/util.c
# OS/2 driver: 286 code (a 16-bit driver must not touch FS/GS or the upper halves of the 32-bit registers:
# -3 let Watcom use FS/GS as scratch far-pointer registers; the entry stubs now save FS/GS and all 32-bit registers too), compact model (far data pointers: SS != DS in kernel context), DS pinned to DGROUP, no runtime startup
CF="-q -bt=os2 -mc -zu -zdp -s -2 -oi -os -zl -zls -we -i=$WATCOM/h/os21x -i=$WATCOM/h"
for f in src/airo.c src/pcic.c src/util.c; do
  wcc $CF -fo=out/$(basename $f .c).obj $f
done
wcc $CF -fo=out/drv.obj os2/drv.c
wcc $CF -DVERBOSE_DEFAULT=1 -fo=out/drvv.obj os2/drv.c
wasm -q -fo=out/entry.obj os2/entry.asm
for v in "AIROWL drv" "AIROWLV drvv"; do
  set -- $v
  wlink op q name out/$1.OS2 format os2 dll initglobal op map=out/$1.map \
    order clname DATA clname BSS clname CODE \
    file out/entry.obj,out/$2.obj,out/airo.obj,out/pcic.obj,out/util.obj \
    library $WATCOM/lib286/os2/os2.lib,$WATCOM/lib286/os2/clibc.lib
  # NE program flags as in IBM's own NDIS drivers: library module, protected mode only, single data
  python3 -I - out/$1.OS2 <<'PY'
import struct, sys
f = sys.argv[1]; d = bytearray(open(f, 'rb').read())
ne = struct.unpack_from('<I', d, 0x3c)[0]
struct.pack_into('<H', d, ne + 0x0c, 0x8009)
open(f, 'wb').write(d)
PY
done
# OWLCS.SYS: our Card Services + Socket Services (replaces IBM's PCMCIA.SYS + IBM2SS01.SYS)
mkdir -p out/cs
wcc $CF -fo=out/cs/owlcs.obj cs/owlcs.c
wasm -q -fo=out/cs/csentry.obj cs/csentry.asm
wlink op q name out/OWLCS.SYS format os2 dll initglobal op map=out/OWLCS.map \
  order clname DATA clname BSS clname CODE \
  file out/cs/csentry.obj,out/cs/owlcs.obj,out/util.obj \
  library $WATCOM/lib286/os2/clibc.lib
python3 -I - out/OWLCS.SYS <<'PY'
import struct, sys
f = sys.argv[1]; d = bytearray(open(f, 'rb').read())
ne = struct.unpack_from('<I', d, 0x3c)[0]
struct.pack_into('<H', d, ne + 0x0c, 0x8009)
open(f, 'wb').write(d)
PY
INCLUDE=$WATCOM/h/os21x:$WATCOM/h wcl -q -bt=os2 -l=os2 -ms -3 -os -fo=out/ -fe=out/CSSTAT.EXE util/csstat.c
# AIROSTAT.EXE (16-bit OS/2 console program)
INCLUDE=$WATCOM/h/os21x:$WATCOM/h wcl -q -bt=os2 -l=os2 -ms -3 -os -fo=out/ -fe=out/AIROSTAT.EXE util/airostat.c
cp os2/AIROWL.NIF os2/PROTOCOL.SNP out/
ls -l out/*.OS2 out/*.EXE out/*.SYS
# lowercase copies for handing out (OS/2 doesn't care about case)
mkdir -p out/dist && for f in AIROWL.OS2 AIROWLV.OS2 AIROSTAT.EXE AIROTEST.EXE AIROWL.NIF PROTOCOL.SNP OWLCS.SYS CSSTAT.EXE; do cp out/$f out/dist/$(echo $f | tr A-Z a-z); done
cp README.TXT out/dist/readme.txt
cp cs/README.TXT out/dist/owlcs.txt
