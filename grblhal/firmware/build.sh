#!/usr/bin/env bash
# Build grblHAL for the StrongHold: unpack the pinned upstream (upstream.lock) into build/src,
# overlay my_machine_map.h, my_plugin.c and stronghold.ini, run PlatformIO, copy to out/.
# Needs go and pio (brew install platformio) or PIO=/path/to/pio. Args go to fetch-upstream (-clean).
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
# Rebuilt every time so edits to stronghold.ini take effect; sed cleans a tree an older build.sh appended to.
[ -f "$SRC/platformio.ini.upstream" ] ||
    sed '/^# StrongHold:/,$d' "$SRC/platformio.ini" > "$SRC/platformio.ini.upstream"
cat "$SRC/platformio.ini.upstream" "$HERE/stronghold.ini" > "$SRC/platformio.ini"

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
