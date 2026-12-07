#!/bin/sh
set -e
cp -f libws.a libws.a.bak
echo "=== members before ==="
ppu-ar t libws.a | grep -i misc || true

export PS3DEV=/opt/ps3dev
export PSL1GHT=/opt/ps3dev
export PORTLIBS=/opt/ps3dev/portlibs/ppu

W=$(pwd)
CF="-O2 -w -fpermissive -I$W/shim -I$W -I$W/deps/lightrec -I$W/deps/libchdr/deps/zlib-1.3.1 -I$PSL1GHT/ppu/include -I$PORTLIBS/include -D__BIG_ENDIAN__ -DCPU_IS_BIG_ENDIAN=1 -DWORDS_BIGENDIAN=1 -DHAVE_LROUND -D_GNU_SOURCE -DNDEBUG -DPS3 -D__GAMECUBE__ -DHW_RVL -D__PSL1GHT__"

ppu-gcc $CF -c misc.c -o obj/misc.c.o
echo "=== new object ==="
ls -l obj/misc.c.o

ppu-ar rcs libws.a obj/misc.c.o
echo "=== members after ==="
ppu-ar t libws.a | grep -i misc || true
