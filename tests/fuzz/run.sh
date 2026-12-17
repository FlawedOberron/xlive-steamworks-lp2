#!/bin/sh
# Builds the fuzzers and runs them. Defaults to 200000 rounds with a fixed seed base (so a crash reproduces);
# pass a round count and/or seed base to change them:
#   tests/fuzz/run.sh                 200000 rounds, seed base 1
#   tests/fuzz/run.sh 2000000         more rounds
#   tests/fuzz/run.sh 200000 12345    a different seed base
# A crash leaves the offending input at tests/fuzz/crashes/crash.bin (what it was parsing is in _current.txt);
# reproduce it against the game by downloading that map/part, or re-run with the printed seed base.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
ITERS=${1:-200000}
SEED=${2:-1}
CORPUS="$HERE/corpus"
CRASH="$HERE/crashes"
mkdir -p "$CRASH"
rm -f "$CRASH/crash.bin"

OUT="$HERE/build"
sh "$HERE/build.sh"

# Wine harness (archive + zip + map-package + JSON). Its own throwaway prefix so it touches nothing else.
PREFIX=$(mktemp -d)
trap 'rm -rf "$PREFIX"' EXIT
echo "== Wine harness: $ITERS rounds from seed $SEED"
code=0
WINEPREFIX="$PREFIX" WINEDEBUG=-all WINEDLLOVERRIDES="mscoree,mshtml=;winedbg.exe=d" \
	wine "$OUT/fuzz.exe" "$ITERS" "$SEED" "$CORPUS" "$CRASH" > "$CRASH/_run.log" 2>&1 || code=$?
tr -d '\r' < "$CRASH/_run.log"
rm -f "$CRASH/_run.log"
if [ "$code" != "0" ]; then
	echo "FUZZER STOPPED (exit $code)."
	[ -f "$CRASH/_current.txt" ] && { echo "last input:"; cat "$CRASH/_current.txt"; echo; }
	[ -f "$CRASH/crash.bin" ] && echo "crashing input saved: $CRASH/crash.bin"
	exit 1
fi

# Native ASan/UBSan JSON fuzzer, if it was built.
if [ -x "$OUT/fuzz_json_native" ]; then
	echo "== Native ASan/UBSan JSON: $ITERS rounds from seed $SEED"
	"$OUT/fuzz_json_native" "$ITERS" "$SEED" "$CORPUS/map.json"
else
	echo "== Native ASan/UBSan JSON: skipped (install libasan libubsan for memory-level checks)"
fi
echo "OK: no crashes."
