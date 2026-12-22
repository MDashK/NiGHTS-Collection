#!/usr/bin/env bash
# Builds the headless test runner for one game (host gcc, WSL / Linux).
#   tests/build_host.sh GAME GEN_DIR       -> $HOME/.cache/nights_host/GAME/nights_host
# HOST_EXTRA: more C files linked in (development checks kept outside the repository, e.g. the
# transcription of the VDP2 GPU shaders that rt.c's VDP2GPU_CHECK calls), compiled with
# HOST_EXTRA_CFLAGS added; they are rebuilt when a vita/gpu_*.h header (the shaders' sources) changes.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
GAME=$1; GEN=$2
case $GAME in nights) DEF="" ;; nightsu) DEF="-DGAME_NIGHTSU" ;; xmasu) DEF="-DGAME_XMASU" ;; xmas) DEF="-DGAME_XMAS" ;; *) echo "game?"; exit 2 ;; esac
OBJ="${HOST_WORK:-$HOME/.cache/nights_host}/$GAME"
mkdir -p "$OBJ"
CFLAGS="-O1 -g -fno-strict-aliasing -foptimize-sibling-calls -I$ROOT/src/runtime -I$GEN -DSH2_CHECK_ALIGN $DEF ${HOST_CFLAGS:-}"
RT=(sh2_interp mem onchip rt bios scu scu_dsp smpc vdp1 vdp2 vdp2_render vdp2_gpu vdp2_cache vq cdblock cdda census diag)
MUS="$ROOT/third_party/musashi"
# Musashi's opcode tables, made by its generator built for this machine
if [[ ! -f "$OBJ/m68kops.c" ]]; then
    gcc -O0 -o "$OBJ/m68kmake" "$MUS/m68kmake.c"
    "$OBJ/m68kmake" "$OBJ" "$MUS/m68k_in.c" > /dev/null
fi
SRCS=()
for f in "${RT[@]}"; do SRCS+=("$ROOT/src/runtime/$f.c"); done
SRCS+=("$ROOT/src/runtime/game_$GAME.c" "$ROOT/src/host/host_main.c" "$ROOT/src/host/diag_replay.c" "$GEN"/*.c)
SRCS+=("$MUS/m68kcpu.c" "$MUS/m68kdasm.c" "$OBJ/m68kops.c" "$MUS/softfloat/softfloat.c")
SRCS+=("$ROOT/src/audio/scsp.cpp" "$ROOT/src/audio/snd_saturn.cpp")
EXTRA=(${HOST_EXTRA:-})
SRCS+=("${EXTRA[@]}")
objs=()
obj_of() { local b; b=$(basename "$1"); echo "$OBJ/${b%.*}.o"; }
for f in "${SRCS[@]}"; do objs+=("$(obj_of "$f")"); done
for f in "${SRCS[@]}"; do
    o="$(obj_of "$f")"
    newer=0
    XF=""
    case "$f" in
        "$GEN"/*) HS=("$ROOT/src/runtime/sh2.h" "$ROOT/src/runtime/gen.h") ;;
        *) HS=("$ROOT"/src/runtime/*.h "$ROOT"/src/audio/*.h) ;;
    esac
    for x in "${EXTRA[@]}"; do
        if [[ "$f" == "$x" ]]; then XF="${HOST_EXTRA_CFLAGS:-}"; HS+=("$ROOT"/vita/gpu_*.h); fi
    done
    for h in "${HS[@]}"; do [[ "$h" -nt "$o" ]] && newer=1; done
    if [[ ! -f "$o" || "$f" -nt "$o" || $newer == 1 ]]; then
        case "$f" in "$GEN"/*|"$MUS"/*|"$OBJ"/*) W="-w" ;; *) W="-Wall -Wextra -Wno-unused-parameter" ;; esac
        case "$f" in *.cpp) CC="g++ -std=c++20" ;; *) CC=gcc ;; esac
        echo "$CC -c $f -o $o $CFLAGS -I$MUS -I$OBJ -I$ROOT/src/audio $W $XF"
    fi
done | xargs -P "$(nproc)" -I{} sh -c '{}'
g++ ${HOST_CFLAGS:-} -o "$OBJ/nights_host" "${objs[@]}" -lm -lpthread
echo "built $OBJ/nights_host"
