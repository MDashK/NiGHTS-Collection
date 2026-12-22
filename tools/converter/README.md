# NightsConv: the disc converter

Windows program (C#, .NET 8, WinForms) that makes the port's data (`ux0:data/NightsCollection/`)
from the user's own Saturn discs.
It does in one step what `extract_disc.py`, `conv_cdda.sh`, `capture_sfx.py`
and `prepare_vita_data.py` do for development, without Python, WSL or ffmpeg.

## Input

For each of the two games (one is enough), chosen with Browse or by drag and drop:

- a `.cue` with one BIN per track, or with one BIN for the whole disc (also when the gaps between
  the tracks are left out);
- a `.zip` with it, read directly;
- a raw image of the whole disc without a CUE sheet (`.img` / `.ccd`, `.mdf` / `.mds`, `.bin`);
- the disc in a CD drive (raw sectors with the READ CD command; data sectors are checked with their
  own check codes and read again when they do not match).

An ISO is refused (the movies and the music are not in it); for CHD, 7z and RAR the program says
what to do first.

The VPK holds the games' programs recompiled from these four discs, so only they are accepted
(`Discs.cs`: md5 of `0NIGHTS` and of the program modules; the header is only shown):

| Folder | Disc | Header | `0NIGHTS` md5 |
|---|---|---|---|
| `nights` | NiGHTS into Dreams... (Europe), 50 Hz | MK-81020 V1.001 | `5b35c424ce0a4a8d2734daf4a5de049a` |
| `nightsu` | NiGHTS into Dreams... (USA), 60 Hz | MK-81020 V1.000 | `620868ce36294feaf48273d80576d682` |
| `xmas` | Christmas NiGHTS into Dreams... (Europe), 50 Hz | 610-6483 V1.000 | `802d5d04c3212b9c348c44a91d84039e` |
| `xmasu` | Christmas NiGHTS into Dreams... (USA), 60 Hz | MK-81067 V1.001 | `31ef33bebd8acee301dacb1e5f6c77eb` |

## Output

`<output>/data/NightsCollection/<folder>/`, 255 to 320 MB a game, and a README.txt with what to do:

- `data.img`: the two data tracks as raw 2352-byte sectors. Each sector of a file is checked with its
  check code: a damaged image is refused, naming the files it hits;
- `toc.txt`: the track table, written last (a folder without it is not complete);
- `files/0NIGHTS`: the main program;
- `cd/trackNN.ogg`: the music, OGG Vorbis quality 5, with exactly the track's length (it loops by
  position);
- `sfx/move.wav`, `sfx/select.wav`: the launcher's sounds. The game's own sound driver (68000 code,
  `SDDRVS.TSK`) and sound bank (`TTLSND.PRS`, `TTLXSND.PRS` on Christmas NiGHTS) are run on this
  port's sound chip and 68000, and asked for those two sounds.

Running it again with the same output folder adds the other game (for one drive and two discs).

Without a window:

    NightsConv.exe --cli <output> <disc> [<disc>]
    NightsConv.exe --check <disc>...

## Building

The native part first (Visual Studio 2019 or later, C++), then the program (.NET 8 SDK):

    tools\converter\native\build.cmd
    cd tools\converter\NightsConv
    dotnet publish -c Release -o ../publish

The result is one `NightsConv.exe`; it needs the .NET 8 Desktop Runtime (x64). An `app.ico` in
`NightsConv/` becomes its icon (not in the repository).

`native/nightsnative.cpp` holds the OGG Vorbis encoder's interface (libogg and libvorbis, Xiph.Org,
BSD licence: `third_party/libogg`, `third_party/libvorbis`) and the sound driver's runner
(`src/audio/scsp.cpp`, `third_party/musashi`).

## Tests

    dotnet run -c Release --project tools/converter/tests -- <disc.cue> [<folder>]

makes odd, damaged and cut-short images and a CD drive with reading errors in memory from one good
image (one BIN per track) and checks what the converter does with each; with a folder, also a whole
conversion from the simulated drive. Not tested: a real disc in a real drive.
