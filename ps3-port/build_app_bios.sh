#!/bin/sh
# Personal DarkStation PS3 build with the user's own PS1 BIOS bundled.
# Do not redistribute the resulting package.
set -e

export PS3DEV=${PS3DEV:-/opt/ps3dev}
export PSL1GHT=${PSL1GHT:-$PS3DEV}
export PATH="$PATH:$PS3DEV/bin:$PS3DEV/ppu/bin:$PS3DEV/spu/bin"

cd "$(dirname "$0")"

BIOS=${BIOS:-/bios/SCPH1001.BIN}
ICON0=${ICON0:-ICON0.png}
OUT=${OUT:-build/wiistation_bios}

mkdir -p build/pkg/USRDIR/system build/pkg/USRDIR/roms

ppu-gcc -O2 -w -mcpu=cell \
    -I"$PSL1GHT/ppu/include" -Iwsapp \
    -c wsapp/main.c -o build/main.o

ppu-gcc -O2 -w -mcpu=cell \
    -I"$PSL1GHT/ppu/include" -Iwsapp \
    -c wsapp/exfat_probe.c -o build/exfat_probe.o

ppu-gcc -O2 -w -mcpu=cell \
    -I"$PSL1GHT/ppu/include" -Iwsapp -Iwsapp/fatfs \
    -c wsapp/exfat_fs.c -o build/exfat_fs.o

ppu-gcc -O2 -w -mcpu=cell \
    -I"$PSL1GHT/ppu/include" -Iwsapp -Iwsapp/fatfs \
    -c wsapp/fatfs/ff.c -o build/ff.o

ppu-gcc -O2 -w -mcpu=cell \
    -I"$PSL1GHT/ppu/include" -Iwsapp -Iwsapp/fatfs \
    -c wsapp/fatfs/ffunicode.c -o build/ffunicode.o

ppu-gcc -O2 -w -mcpu=cell \
    -I"$PSL1GHT/ppu/include" -Iwsapp -Iwsapp/fatfs \
    -c wsapp/fatfs/diskio.c -o build/diskio.o

ppu-gcc -mcpu=cell -Wl,--no-multi-toc -Wl,--gc-sections \
    -L"$PSL1GHT/ppu/lib" \
    build/main.o build/exfat_probe.o build/exfat_fs.o build/ff.o build/ffunicode.o build/diskio.o wsps3/libws.a \
    -lrsx -lgcm_sys -lio -laudio -lsysutil -lsysmodule -lrt -llv2 -lm \
    -o build/wiistation.elf

ppu-strip build/wiistation.elf -o build/ws_stripped.elf
sprxlinker build/ws_stripped.elf

CID=UP0001-WSTN00001_00-0000000000000001
make_self_npdrm build/ws_stripped.elf build/pkg/USRDIR/EBOOT.BIN "$CID"
sfo.py --title "DarkStation PS3" --appid WSTN00001 -f sfo_bios.xml build/pkg/PARAM.SFO
if [ -f "$ICON0" ]; then cp "$ICON0" build/pkg/ICON0.PNG; else cp "$PS3DEV/bin/ICON0.PNG" build/pkg/ICON0.PNG; fi

if [ ! -f "$BIOS" ]; then
    echo "BIOS not found: $BIOS" >&2
    exit 1
fi
cp "$BIOS" build/pkg/USRDIR/system/SCPH1001.BIN

pkg.py --contentid "$CID" build/pkg/ "$OUT.pkg"
cp "$OUT.pkg" "$OUT.gnpdrm.pkg"
package_finalize "$OUT.gnpdrm.pkg"

ls -l "$OUT.pkg" "$OUT.gnpdrm.pkg"
