# Building

To play, use the VPK of the Releases (see the [README](../README.md)); this page is for changing the port.

Everything starts from your own discs (BIN/CUE, or a ZIP with it). What the steps make (extracted files,
generated code, converted data, builds) comes from the games: `.gitignore` keeps it out of the repository.

Needed: Python 3 (numpy, pillow) and, in WSL or Linux, VitaSDK with vitaGL, vitaShaRK, libvorbis and libogg, gcc and
ffmpeg. The converter is a Windows program with [its own README](../tools/converter/README.md).

The commands below run from the repository's folder and write next to it (`../extracted`, `../work`, `../vita_data`).

## The tools

| Tool | |
|---|---|
| `tools/extract_disc.py IMAGE.zip OUT` (or `IMAGE.cue`) | ISO9660 files (with the interleaved Mode 2 streams), IP.BIN, audio tracks as WAV, `disc.json` |
| `tools/prs.py IN OUT` | PRS (Sonic Team LZ77) decompressor |
| `tools/find_overlays.py FILES_DIR OUT` | decompresses every PRS, finds the SH-2 code overlays and their load address |
| `tools/sh2dec.py FILE BASE START END` | SH-2 decoder / disassembler (shared by the recompiler) |
| `tools/analyze.py GAME FILES PRS [OUT]` | finds the functions of the main program and of every overlay (`tools/games.py` lists them) |
| `tools/recomp.py GAME FILES PRS OUT` | SH-2 -> C: one C function per guest function, function tables per module |
| `tools/find_patches.py GAME FILES PRS` | lists the code and literals the game rewrites at run time through its patch tables (`recomp.py` uses it) |
| `src/runtime/sh2.h`, `gen.h`, `sh2_interp.c` | CPU state, memory access and instruction semantics shared by the generated code and the interpreter |
| `tests/build_difftest.sh GAME GEN FILES PRS` | recompiled code against the interpreter, function by function (WSL) |
| `tests/opfuzz.py`, `tests/opfuzz.c` | the interpreter against an independent SH-2 interpreter, instruction by instruction |
| `tools/converter/` | **NightsConv**, the players' converter: discs or BIN/CUE -> the data for `ux0:` (Windows program; its own README) |
| `tools/conv_cdda.sh EXTRACTED OUT` | audio tracks -> OGG Vorbis (WSL, ffmpeg) |
| `tools/capture_sfx.py` | the launcher's cursor / select sounds, cut from NiGHTS with the host test build (WSL) |
| `tools/prepare_vita_data.py EXTRACTED OUT` | gathers both games' data into `OUT/NightsCollection/` for `ux0:data/` |
| `vita/build.sh GEN_NIGHTS GEN_XMAS [LAUNCHER_DIR]` | builds `vita/out/NightsCollection.vpk` (both games and the launcher; with `GEN_DIR_U` in the environment, also NiGHTS from the USA disc) |

## The steps

Typical run (Windows for the Python steps, WSL for the builds), for each game (`nights`, `xmas`):

```
python tools/extract_disc.py "NiGHTS into Dreams... (Europe).zip" ../extracted/nights
python tools/find_overlays.py ../extracted/nights/files ../work/prs/nights
python tools/recomp.py nights ../extracted/nights/files ../work/prs/nights ../work/gen/nights
bash tests/build_difftest.sh nights ../work/gen/nights ../extracted/nights/files ../work/prs/nights
bash tools/conv_cdda.sh ../extracted/nights ../extracted/nights/cd      # audio tracks -> OGG (WSL, ffmpeg)
```

Christmas NiGHTS from the USA disc goes the same way as game `xmasu` (`GEN_DIR_Y`). NiGHTS from the
USA disc (`NiGHTS into Dreams... (USA)`, game `nightsu`: the same program at 60 Hz,
so play runs at 30 pictures a second, each shown for two of the Vita's 60 refreshes, where the
European disc's 25 are shown for 2 or 3) goes the same way, into `../extracted/nightsu` and
`../work/gen/nightsu` (its entry points, `tools/entries_nightsu.txt`, are the European ones moved to
this disc's addresses). Build with `GEN_DIR_U=../work/gen/nightsu bash vita/build.sh ...`.

then once:

```
bash vita/build.sh ../work/gen/nights ../work/gen/xmas                  # -> vita/out/NightsCollection.vpk
bash tests/build_host.sh nights ../work/gen/nights && python3 tools/capture_sfx.py   # (WSL) -> ../extracted/nights/sfx
python tools/prepare_vita_data.py ../extracted ../vita_data             # -> ../vita_data/NightsCollection
```

`vita/build.sh` needs the European discs of both games; the USA discs are added with `GEN_DIR_U` and `GEN_DIR_Y`.
NightsConv makes the same data as `extract_disc.py`, `conv_cdda.sh`, `capture_sfx.py` and `prepare_vita_data.py`
in one step.

## The launcher's pictures

`vita/build.sh` takes the launcher's pictures (960x544 PNGs: `1.png`, `2.png`, `3.png`,
`fade_screen.png`) from `../launcher` or from its third argument; they are not part of this repository.
