# NiGHTS Collection - PS Vita

Native PS Vita port of the Sega Saturn's **NiGHTS into Dreams...** and **Christmas NiGHTS into Dreams...**, in one
application with a menu to choose the game.

It is not an emulator: the games' own code was recompiled for the Vita, and the graphics are drawn by its GPU.

## Disclaimer

* No game data is included. You need your own original Sega Saturn discs, or a BIN/CUE image of them.
* This port is AI assisted by Claude.
* Unofficial, non-commercial fan project, not affiliated with or endorsed by SEGA.

## Features

* Both games, European (50 Hz) and USA (60 Hz) versions. The USA versions play at 30 FPS, the European ones at 25, as
  on the Saturn.
* Real widescreen: you see more of the dream on both sides, nothing is stretched.
* Analog flight with the left stick, as with the Saturn's 3D Control Pad.

## What you need

* A PS Vita or PS TV with HENkaku / Ensō, and [VitaShell](https://github.com/TheOfficialFloW/VitaShell).
* `libshacccg.suprx`. If you don't have it, install it with
  [ShaRKBR33D](https://github.com/Rinnegatamante/ShaRKBR33D).
* [CapUnlocker](https://github.com/GrapheneCt/CapUnlocker). It lets the port use the Vita's fourth core, where the sound
  effects run. Copy `CapUnlocker.skprx` to `ur0:tai/`, add the line `ur0:tai/CapUnlocker.skprx` under `*KERNEL` in
  `ur0:tai/config.txt`, and restart the Vita. The games start without it, but parts of the sound may play without their
  effects.
* About 320 MB free on the memory card for each game.
* A Windows PC (64 bits) with the
  [.NET 8 Desktop Runtime (x64)](https://dotnet.microsoft.com/download/dotnet/8.0), for the converter.
* At least one of these discs:

| Game | Version | Disc |
|---|---|---|
| NiGHTS into Dreams... | Europe | MK-81020 V1.001 |
| NiGHTS into Dreams... | USA | MK-81020 V1.000 |
| Christmas NiGHTS into Dreams... | Europe | 610-6483 V1.000 |
| Christmas NiGHTS into Dreams... | USA | MK-81067 V1.001 |

The Japanese versions do not work.

## Installation

Download the latest version from **Releases** and extract it. It has the converter (`Converter`) and the VPK (`PSVita`).

### 1. Convert your discs (on the PC, only once)

1. Open `Converter\NightsConv.exe`.
2. For each game, choose the `.cue` of your BIN/CUE (or a `.zip` with it), or put the original disc in the CD drive and
   press **CD drive**.
3. Choose an output folder and press **Convert**.

With one drive and two discs, convert the first, change the disc, and convert the second into the same output folder.

### 2. Install on the Vita

1. Install `PSVita\NightsCollection.vpk` with VitaShell.
2. Copy the `data` folder that the converter made to `ux0:`. It must end up like this, with only the games you have:

```
ux0:data/NightsCollection/
    nights/     NiGHTS into Dreams... (Europe)
    nightsu/    NiGHTS into Dreams... (USA)
    xmas/       Christmas NiGHTS (Europe)
    xmasu/      Christmas NiGHTS (USA)
```

3. Start **NiGHTS Collection**. The first start takes a minute or two, while the graphics programs are compiled.

To update, install the new VPK over the old one. The data and the saves stay.

## Controls

| PS Vita | Saturn |
|---|---|
| Left stick, D-pad | Direction |
| CROSS / CIRCLE / SQUARE | A / B / C |
| TRIANGLE / SELECT | X / Z |
| L / R | L / R |
| START | Start (also skips the movies) |
| L + R + START, or START + SELECT for 2 seconds | Back to the game menu |

## Saves

Each version saves in its own folder: `ux0:data/NightsCollection/<game>/backup.bin`. Copy these files to keep your saves.

The **Melody Box** and the **Nightopian Collection**, two of the presents of Christmas NiGHTS, use the Nightopians of the
dreams you played in NiGHTS. Play NiGHTS first and they are found by themselves. With saves of both the European and the USA
versions, the one saved last is used.

## Settings

`ux0:data/NightsCollection/config.txt` is written on the first start:

| Setting | |
|---|---|
| `widescreen=1` | `0`: 4:3 |
| `polygon_scale=1` | `2` (experimental): finer 3D edges, at twice the Saturn's resolution, but slower: ex: Mystic Forest drops below 30 FPS |
| `filter=1` | `0`: sharp dots |
| `nights_version=auto`, `xmas_version=auto` | with both versions of a game, the USA one is played; `europe` or `usa` choose |
| `cd_speed=1` | `2`: shorter loading times than the Saturn's |

All the others are in [docs/SETTINGS.md](docs/SETTINGS.md).

## Extra

Press TRIANGLE seven times on a title screen (a sound confirms it): there is no time limit in the dreams, the alarm clock
that hunts you on foot never comes, so you can explore them freely, and in Christmas NiGHTS all the presents are open. It lasts until you close the game and does not change your save.

## Something does not work?

* **"Game data not found" in the menu:** check that the folders are as shown above, in `ux0:data/NightsCollection/`.
* **It closes or stays black at the start:** check that `libshacccg.suprx` is installed.
* **Sound effects or the echo come and go:** check that CapUnlocker is installed. With it, `log.txt` has the line
  `sound: the effects thread on the fourth core (core 3)`.
* **The converter refuses the disc:** it only accepts the four discs above, complete and without errors. Make the image again.

## For developers

* [docs/BUILDING.md](docs/BUILDING.md): the tools, and building the VPK from the discs
* [tools/converter/README.md](tools/converter/README.md): the converter
* [docs/SETTINGS.md](docs/SETTINGS.md): every setting, and the debugging keys

## Credits

Port by **MDashK**, AI assisted by Claude.

* **snicolast**: the Saturn sound chip (`src/audio/scsp.cpp`) is a modified version of the one in SegaRally2Native
  (MIT License with additional terms).
* **Mednafen**: parts of the sound chip were written after its source (GPL v2 or later), and it was the reference for the
  picture and the sound.
* **Karl Stenerud**: Musashi, the 68000 emulator that runs the sound driver (MIT), with SoftFloat by John R. Hauser.
* **Rinnegatamante**: vitaGL and vitaShaRK (LGPL v3).
* **Xiph.Org**: libogg and libvorbis (BSD).
* **Daniel Hepper**: font8x8 (public domain).
* The **VitaSDK** team.

NiGHTS into Dreams... and Christmas NiGHTS into Dreams... are property of SEGA.
