#!/usr/bin/env bash
# Builds the NiGHTS Collection VPK (WSL / Linux with VitaSDK).
#   vita/build.sh GEN_DIR_NIGHTS GEN_DIR_XMAS [LAUNCHER_DIR]   -> vita/out/NightsCollection.vpk
# GEN_DIR_*: the output of tools/recomp.py for each game (made from your own discs). Optional, in the
# environment: GEN_DIR_U / GEN_DIR_Y, recomp.py nightsu's / xmasu's output (the USA discs, 60 Hz).
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
export VITASDK="${VITASDK:-/usr/local/vitasdk}"
export PATH="$VITASDK/bin:$PATH"
GEN_N="$(cd "$1" && pwd)"
GEN_X="$(cd "$2" && pwd)"
LAUNCHER_DIR="$(cd "${3:-$ROOT/../launcher}" && pwd)"   # the launcher pictures (not in the repository)
WORK="${NIGHTS_VITA_WORK:-$HOME/.cache/nights_vita}"
mkdir -p "$WORK" "$HERE/out"
MUSASHI_GEN="$WORK/musashi"
if [[ ! -f "$MUSASHI_GEN/m68kops.c" ]]; then
    mkdir -p "$MUSASHI_GEN"
    gcc -O0 -o "$WORK/m68kmake" "$ROOT/third_party/musashi/m68kmake.c"
    "$WORK/m68kmake" "$MUSASHI_GEN" "$ROOT/third_party/musashi/m68k_in.c" > /dev/null
fi
GEN_U=""
if [[ -n "${GEN_DIR_U:-}" ]]; then GEN_U="$(cd "$GEN_DIR_U" && pwd)"; fi
GEN_Y=""
if [[ -n "${GEN_DIR_Y:-}" ]]; then GEN_Y="$(cd "$GEN_DIR_Y" && pwd)"; fi
configure() {
    cmake -S "$HERE" -B "$WORK/build" -DCMAKE_BUILD_TYPE=Release -DGEN_DIR_N="$GEN_N" -DGEN_DIR_X="$GEN_X" -DGEN_DIR_U="$GEN_U" -DGEN_DIR_Y="$GEN_Y" -DLAUNCHER_DIR="$LAUNCHER_DIR" -DMUSASHI_GEN="$MUSASHI_GEN" -DELF_PAD="$1" > /dev/null
}
configure 0
rm -f "$WORK/build/NightsCollection.vpk"
# vita-elf-create fails now and then with "segment 1 overlaps" (the code ending less than ~3.6 KB
# before a 64 KB boundary, vita/elf_pad.c): built again with an 8 KB pad then
if ! cmake --build "$WORK/build" -j"$(nproc)" > "$WORK/build.log" 2>&1; then
    if grep -q "segment 1 overlaps" "$WORK/build.log"; then
        echo "vita-elf-create: the code ends too close to a 64 KB boundary: built again with ELF_PAD=8192"
        configure 8192
        cmake --build "$WORK/build" -j"$(nproc)" > "$WORK/build.log" 2>&1 || { grep -v "^\[" "$WORK/build.log"; exit 1; }
    else
        grep -v "^\[" "$WORK/build.log"
        exit 1
    fi
fi
grep -v "^\[" "$WORK/build.log" || true
cp "$WORK/build/NightsCollection.vpk" "$HERE/out/"
cp "$WORK/build/nights" "$HERE/out/NightsCollection.elf"   # the unstripped ELF of this VPK, for tools/vita_core.py
echo "Done: vita/out/NightsCollection.vpk"
