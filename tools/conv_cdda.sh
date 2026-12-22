#!/usr/bin/env bash
# The disc's audio tracks (extract_disc.py's cdda/trackNN.wav) as OGG Vorbis for the Vita.
#   tools/conv_cdda.sh EXTRACTED_GAME_DIR OUT_DIR      e.g. ../extracted/nights ../extracted/nights/cd
# Needs ffmpeg (WSL: sudo apt install ffmpeg).
set -euo pipefail
IN="$1/cdda"; OUT="$2"
mkdir -p "$OUT"
for w in "$IN"/track*.wav; do
    o="$OUT/$(basename "${w%.wav}").ogg"
    [[ -f "$o" && "$o" -nt "$w" ]] && continue
    trap 'rm -f "$o.part.ogg"' EXIT
    ffmpeg -loglevel error -y -i "$w" -c:a libvorbis -q:a 5 "$o.part.ogg"   # renamed only when complete
    mv -f "$o.part.ogg" "$o"
    echo "$(basename "$o")"
done
