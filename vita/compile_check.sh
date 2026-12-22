#!/usr/bin/env bash
# Compiles a game's generated code and the interpreter for the Vita (Cortex-A9) with the flags of
# the final build, to check that it builds and to measure it. No VPK is made (that is phase 2).
#   vita/compile_check.sh GAME GEN_DIR
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
export VITASDK="${VITASDK:-/usr/local/vitasdk}"
export PATH="$VITASDK/bin:$PATH"
GAME=$1; GEN=$2
OBJ="${VITA_CHECK_WORK:-$HOME/.cache/nights_vita_check}/$GAME"
mkdir -p "$OBJ"
# -O2 keeps GCC's sibling calls: guest branches to other functions are "call + return" and must
# become plain branches, or the native stack would grow with every one.
CFLAGS="-mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard -mthumb -O2 -foptimize-sibling-calls -fno-strict-aliasing -w -I$ROOT/src/runtime -I$GEN"
SRCS=("$GEN"/*.c "$ROOT/src/runtime/sh2_interp.c")
for f in "${SRCS[@]}"; do
    o="$OBJ/$(basename "${f%.c}").o"
    if [[ ! -f "$o" || "$f" -nt "$o" ]]; then echo "arm-vita-eabi-gcc -c $f -o $o $CFLAGS"; fi
done | xargs -P "$(nproc)" -I{} sh -c '{}'
arm-vita-eabi-size -t "$OBJ"/*.o | tail -1
