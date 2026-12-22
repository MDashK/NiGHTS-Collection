#!/usr/bin/env bash
# Builds the differential test for one game (host gcc, WSL / Linux) and runs it.
#   tests/build_difftest.sh GAME GEN_DIR FILES_DIR PRS_DIR [MODULE] [SEEDS]
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
GAME=$1; GEN=$2; FILES=$3; PRS=$4; shift 4
case $GAME in nights) P=n ;; xmas) P=x ;; nightsu) P=u ;; xmasu) P=y ;; *) echo "game?"; exit 2 ;; esac
OBJ="${DIFFTEST_WORK:-$HOME/.cache/nights_difftest}/$GAME"
mkdir -p "$OBJ"
CFLAGS="-O1 -g -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0 -fno-strict-aliasing -foptimize-sibling-calls -w -I$ROOT/src/runtime -I$GEN -DGAME_PREFIX=$P -DSH2_CHECK_ALIGN ${DIFFTEST_CFLAGS:-}"
SRCS=("$GEN"/*.c "$ROOT/src/runtime/sh2_interp.c" "$HERE/difftest.c")
objs=()
for f in "${SRCS[@]}"; do objs+=("$OBJ/$(basename "${f%.c}").o"); done
for f in "${SRCS[@]}"; do
    o="$OBJ/$(basename "${f%.c}").o"
    if [[ ! -f "$o" || "$f" -nt "$o" || "$ROOT/src/runtime/sh2.h" -nt "$o" || "$ROOT/src/runtime/gen.h" -nt "$o" ]]; then
        echo "gcc -c $f -o $o $CFLAGS"
    fi
done | xargs -P "$(nproc)" -I{} sh -c '{}'
gcc ${DIFFTEST_CFLAGS:-} -o "$OBJ/difftest" "${objs[@]}"
ulimit -s 262144 || true
ulimit -v 4000000 || true
"$OBJ/difftest" "$FILES" "$PRS" "$@"
