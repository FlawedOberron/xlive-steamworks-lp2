#!/bin/sh
# The drawing thread limit (src/mods/threads.cpp) against the real code of all four game builds, under Wine.
#   tests/threads/run.sh FOLDER    the unpacked exes: LP2DX11.exe.unpacked.exe, LP2DX9.exe.unpacked.exe, LP2DX11.retail.exe, LP2DX9.retail.exe
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
EXES=$(cd "${1:?folder with the unpacked exes}" && pwd)
OUT=$(mktemp -d)
trap 'rm -rf "$OUT"' EXIT
sed -n '/^void\* Detour(/,/^}/p' "$ROOT/src/mods/parts.cpp" > "$OUT/detour.inc"
i686-w64-mingw32-g++ -std=c++17 -O1 -static -Wl,--image-base,0x10000000 -I"$OUT" -I"$ROOT/src" \
	"$ROOT/tests/threads/threads_test.cpp" "$ROOT/src/mods/threads.cpp" -o "$OUT/threads_test.exe"
export WINEPREFIX="$OUT/prefix" WINEDEBUG=-all WINEDLLOVERRIDES="mscoree,mshtml=;winedbg.exe=d"
wineboot -i >/dev/null 2>&1
bad=0 build=0
for exe in LP2DX11.exe.unpacked.exe LP2DX9.exe.unpacked.exe LP2DX11.retail.exe LP2DX9.retail.exe; do
	{ wine "$OUT/threads_test.exe" "Z:$EXES/$exe" $build > "$OUT/$build.log" 2>&1 && touch "$OUT/$build.ok"; } &
	build=$((build + 1))
done
wait
for build in 0 1 2 3; do
	echo "build $build"
	tr -d '\r' < "$OUT/$build.log"
	[ -f "$OUT/$build.ok" ] || bad=1
done
wineserver -k 2>/dev/null || true # this throwaway prefix's only
exit $bad
