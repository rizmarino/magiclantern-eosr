#!/bin/sh
# Cross-build the Windows converter (crx2mlv.exe command line + crx2mlv-gui.exe) from Linux with Zig.
# Needs: Zig (https://ziglang.org, tested 0.17.1) and the LibRaw 0.22.1 source tree.
#   sh build_windows.sh /path/to/LibRaw /path/to/zig [outdir]
# Output: <outdir>/crx2mlv.exe and crx2mlv-gui.exe, static, no DLLs needed (x86_64 Windows 10/11).
set -eu
LIBRAW=${1:?LibRaw source dir}
ZIG=${2:?zig binary}
OUT=${3:-$(dirname "$0")/win}
HERE=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$OUT/obj"
OUT=$(cd "$OUT" && pwd)
T="-target x86_64-windows-gnu"
CXXF="-O2 -std=gnu++17 -w -D_USE_MATH_DEFINES -DLIBRAW_NODLL -DLIBRAW_NOTHREADS -I$LIBRAW"

# LibRaw: the library objects of its Makefile.dist (object/X.o: src/....cpp)
SRCS=$(sed -n 's#^object/\([a-z0-9_]*\)\.o: \(src/[^ ]*\.cpp\)$#\2#p' "$LIBRAW/Makefile.dist" | sort -u)
LIBOBJS=""
TODO=""
for s in $SRCS; do
  o="$OUT/obj/libraw_$(basename "$s" .cpp).o"
  LIBOBJS="$LIBOBJS $o"
  [ "$o" -nt "$LIBRAW/$s" ] || TODO="$TODO $s"
done
export ZIG T CXXF OUT
cd "$LIBRAW"
printf '%s\n' $TODO | xargs -r -P 4 -I{} sh -c \
  'echo "cc {}"; "$ZIG" c++ $T $CXXF -c -o "$OUT/obj/libraw_$(basename {} .cpp).o" {}'
cd "$HERE"
rm -f "$OUT/obj/libraw.a"
"$ZIG" ar rcs "$OUT/obj/libraw.a" $LIBOBJS

APPF="-O2 -std=c++17 -DLIBRAW_NODLL -DLIBRAW_NOTHREADS -DLIBRAW_LIBRARY_BUILD -I$LIBRAW -Wall -Wno-unused-function"
"$ZIG" c++ $T $APPF -c -o "$OUT/obj/core.o" "$HERE/crx2mlv_core.cpp"
"$ZIG" c++ $T $APPF -o "$OUT/crx2mlv.exe" "$HERE/crx2mlv_cli.cpp" "$OUT/obj/core.o" "$OUT/obj/libraw.a" -lws2_32 -lshell32
if [ -f "$HERE/crx2mlv_gui.cpp" ]; then
  "$ZIG" c++ $T $APPF -municode -Wl,--subsystem,windows -o "$OUT/crx2mlv-gui.exe" "$HERE/crx2mlv_gui.cpp" "$HERE/crx2mlv_gui.rc" \
    "$OUT/obj/core.o" "$OUT/obj/libraw.a" -lws2_32 -lshell32 -lgdi32 -lcomctl32 -lcomdlg32 -lole32 -luuid -luxtheme
fi
rm -f "$OUT"/*.pdb
ls -la "$OUT"/*.exe
