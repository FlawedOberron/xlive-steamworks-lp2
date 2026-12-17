#!/bin/sh
# Builds the Wine fuzz harness (tests/fuzz/fuzz.exe) with the same 32-bit MinGW toolchain as the DLL, so it runs
# the shipped parser code unchanged. Also builds the native AddressSanitizer/UBSan JSON fuzzer when the sanitizer
# runtimes are installed. run.sh calls this; you can run it on its own to just build.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$HERE/../.." && pwd)
OUT=${OUT:-$HERE/build}
mkdir -p "$OUT"
CXX=${MINGW_CXX:-i686-w64-mingw32-g++}
CC=${MINGW_CC:-i686-w64-mingw32-gcc}

# puff (the deflate reader package.cpp uses) is C: compile it on its own.
"$CC" -O1 -c "$REPO/src/third-party/puff.c" -o "$OUT/puff.o"

# 1 MB stack: the Windows default thread stack, which is what the mod's parsing runs on. Valid map/part JSON
# nests at most ~7 deep, so this never trips on real data, but a regression of the nesting cap overflows it.
"$CXX" -std=c++17 -O1 -g -static -Wl,--stack,1048576 \
	-I"$REPO/src" -I"$REPO/src/third-party" \
	"$HERE/fuzz.cpp" "$HERE/win_stubs.cpp" \
	"$REPO/src/core/json.cpp" "$REPO/src/mods/package.cpp" "$REPO/src/mods/unpack.cpp" "$REPO/src/mods/received.cpp" \
	"$OUT/puff.o" -lshell32 -o "$OUT/fuzz.exe"
echo "built $OUT/fuzz.exe"

# Native sanitizer build of the JSON reader, if the runtimes are present (Fedora/Nobara: dnf install libasan libubsan).
if echo 'int main(){return 0;}' | g++ -fsanitize=address,undefined -x c++ - -o "$OUT/.san_probe" 2>/dev/null; then
	rm -f "$OUT/.san_probe"
	g++ -std=c++17 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
		-I"$REPO/src" "$HERE/fuzz_json_native.cpp" "$REPO/src/core/json.cpp" -o "$OUT/fuzz_json_native"
	echo "built $OUT/fuzz_json_native (ASan/UBSan)"
else
	echo "skipped fuzz_json_native: AddressSanitizer/UBSan runtime not installed (dnf install libasan libubsan)"
fi
