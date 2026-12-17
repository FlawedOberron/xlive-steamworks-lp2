# Fuzz tests

Mutation fuzzing for the file formats Recolonised accepts from **other players** and from **downloaded
content** — the untrusted inputs a malformed file could attack:

- **map package zip** (`Zip::Open` + `ValidateMapPackage`, which reads every entry, checks its crc32, inflates
  it, and validates the `.arc` archives and thumbnail inside) — a map downloaded from the host;
- **`.arc` archives** (`ArcRead` + `ArcSafeName`);
- **`map.json` / `lpc.json`** (`Json::Parse`) — a map's or part set's manifest.

The harness links only these parser translation units, built with the **same 32-bit MinGW toolchain as the
DLL**, so it runs the shipped code unchanged (not a copy that could drift). It found nothing these checks miss
after the 2026-12-17 hardening; it is here to catch regressions and to extend as the parsers grow.

## Run

    tests/fuzz/run.sh                 # 200k rounds, fixed seed (reproducible)
    tests/fuzz/run.sh 2000000         # more rounds
    tests/fuzz/run.sh 200000 12345    # a different seed base

Needs `wine` and the MinGW cross-compiler (`i686-w64-mingw32-g++`), which the DLL build already uses.

A crash stops the run and leaves the offending bytes at `crashes/crash.bin`, with a note in `crashes/_current.txt`
saying which parser and round. Reproduce it by re-running with the printed seed base, or feed the file to the
game as the matching custom map/part. `build/` and `crashes/` are git-ignored.

## Memory-level checking (AddressSanitizer / UBSan)

`core/json.cpp` is portable, so `run.sh` also builds a **native** sanitizer fuzzer for it, which catches
out-of-bounds reads and undefined behaviour that a bare Wine crash would miss. It is skipped unless the
runtimes are installed:

    sudo dnf install libasan libubsan        # Fedora / Nobara

## Seeds

`corpus/` holds small valid inputs the fuzzer mutates: a real `map.json` and `lpc.json`, a real `.arc`, and a
tiny synthetic but valid map package (`map.zip`). The harness checks the seeds parse cleanly before starting.

## Not covered yet

The part/model readers in `mods/parts.cpp` (`IsModel`, `BuildLpcEntries`, `PatchMaterials`, `UnpackBundle`, …)
are **not** fuzzed here: that file pulls in the whole mod runtime and does not link on its own. The 2026-12-17
model-table fix was checked with a one-off harness that pasted those function bodies. To fold them in properly,
extract the pure validators into their own translation unit, then add targets for them here.
