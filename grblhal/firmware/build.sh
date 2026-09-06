#!/usr/bin/env bash
# build.sh - build grblHAL for the StrongHold's BTT Scylla from a pinned upstream source tree.
#
#   1. tools/cmd/fetch-upstream unpacks dresco/STM32H7xx and its submodules at the commits
#      recorded in upstream.lock into build/src/ (GitHub tarballs; no git involved)
#   2. my_machine_map.h is copied to build/src/boards/, my_plugin.c to build/src/Src/
#   3. stronghold.ini is appended to build/src/platformio.ini (once)
#   4. PlatformIO builds env stronghold_bl128; firmware.bin lands in out/
#
# Needs Go (for the fetch tool) and PlatformIO on PATH (brew install platformio; upstream
# offers no other build system), or set PIO=/path/to/pio. The first build downloads the
# ST toolchain (about 1 GB) into ~/.platformio.
#
# Options are passed to fetch-upstream: -clean re-unpacks the source tree.
#
# To move to a newer upstream:
#   (cd tools && go run ./cmd/fetch-upstream -dir ../grblhal/firmware -resolve dresco/STM32H7xx@<sha>)
# then diff build/src/boards/btt_scylla_map.h against my_machine_map.h, rebuild, and
# re-check $I, $pins and $$ on the board.
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
ENV="stronghold_bl128"
SRC="$HERE/build/src"
OUT="$HERE/out"

PIO="${PIO:-pio}"
if ! command -v "$PIO" >/dev/null 2>&1; then
    echo "PlatformIO not found: brew install platformio (or set PIO=/path/to/pio)" >&2
    exit 1
fi

(cd "$ROOT/tools" && go run ./cmd/fetch-upstream -dir "$HERE" "$@")

cp "$HERE/my_machine_map.h" "$SRC/boards/my_machine_map.h"
cp "$HERE/my_plugin.c"      "$SRC/Src/my_plugin.c"
grep -qF "[env:$ENV]" "$SRC/platformio.ini" || cat "$HERE/stronghold.ini" >> "$SRC/platformio.ini"

"$PIO" run -d "$SRC" -e "$ENV"

mkdir -p "$OUT"
cp "$SRC/.pio/build/$ENV/firmware.bin" "$OUT/firmware.bin"
cp "$SRC/.pio/build/$ENV/firmware.elf" "$OUT/firmware.elf"
{
    echo "built:    $(date -u +%Y-%m-%dT%H:%M:%SZ)"
    echo "upstream: $(sed -n 's/^  "repo": "\(.*\)",$/\1/p;s/^  "sha": "\(.*\)",$/@\1/p' "$HERE/upstream.lock" | tr -d '\n')"
    echo "env:      $ENV"
    echo "sha256:   $(shasum -a 256 "$OUT/firmware.bin" | cut -d' ' -f1)"
    echo "size:     $(wc -c < "$OUT/firmware.bin" | tr -d ' ') bytes"
} | tee "$OUT/firmware.txt"
echo "Copy $OUT/firmware.bin to the root of a FAT32 SD card and power-cycle the board."
