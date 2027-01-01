# Settings and debugging

`ux0:data/NightsCollection/config.txt` is written on the first start. The ones a player may want:

| Setting | |
|---|---|
| `widescreen=1` | play in 16:9; `0`: 4:3 |
| `polygon_scale=1` | 3D at the Saturn's resolution; `2` (experimental): the polygons' edges at twice that, too slow for 30 FPS in Mystic Forest and for 60 in some menus |
| `filter=1` | smooth picture; `0`: sharp dots |
| `nights_version=auto`, `xmas_version=auto` | with both discs' data the USA one is played; `usa` / `europe` choose |
| `cd_speed=1` | the Saturn's loading times; `2`: faster |
| `sound_dsp=2` | the sound chip's effects (reverb); `0`: off |

The games' TV SCREEN option (NORMAL / WIDE, for 16:9 televisions) stays at NORMAL: the widescreen of
this port is its own (`widescreen=`).

## Debugging keys

L + R + SELECT writes the last 128 sound commands to `log.txt`.
Debugging: L + R + TRIANGLE cycles four modes, logged with the game frame (0 as always; 1 the games'
culling as in 4:3; 2 the level's code, 0x060B0000-0x060CFFFF, run by the interpreter; 3 the main
program run by the interpreter, slow); with `diag_capture=1`, L + R + SELECT also writes the game's
RAM (`hwram.bin`, `lwram.bin`, `regs.txt`) with the capture.

## Every setting

Settings: `ux0:data/NightsCollection/config.txt`
(written on first start; `nights_version=auto` (default) starts NiGHTS from the USA disc's data when
`ux0:data/NightsCollection/nightsu` holds it (60 Hz), else the European one, `usa` / `europe` choose;
`xmas_version` the same for Christmas NiGHTS (`xmasu`); `vdp1_spec=0` draws every VDP1 command with
the general programs (default `1`: a program per class of command); `vdp1_nodiscard=0` draws the
VDP1 commands that are not blended and have no transparent texel with the programs that test every dot
(default `1`: without those tests, which on the Vita's GPU cost about as much as the drawing; at
most a dot more or less on an outline, where the GPU's own rounding of the corners differs; lines keep
the tests); `vsync=0` puts each
picture on the screen at the vblank after the GPU finished it (default `1`: with the USA discs, at
30 pictures a second, each picture stays two fields, and the game's field is the screen's 59.94 Hz
instead of the Saturn's 59.83); `merge_one=0` merges the VDP1
frame buffer with the backgrounds in two passes (default `1`: one pass at `polygon_scale=1`, the same
picture); `vdp1_join=0` gives every change of VDP1 program a draw call of its own (default `1`: small
commands share a draw with a program that draws both); `pace_buffer=0` shows each picture as soon as
it may, skipping one when late (default `1`: a small delay hides a single slow picture);
`vdp2_hide=1` marks in a depth buffer, at
`polygon_scale=1`, the dots where a sprite dot without colour calculation is surely on top, so that
the backgrounds' and the merge's programs may skip them (the same picture; default `0`: on the Vita
the GPU ran the programs there anyway, and the marking cost 1-3 ms);
`polygon_scale=2` draws the 3D at twice the Saturn's resolution: with `vdp1_msaa=1` (default) the
VDP1 frame buffer is multisampled, 1024x512 dots whose colours are worked out once for every dot
of the Saturn (finer edges, the same textures), with `vdp1_msaa=0`, or when the test at the start finds
that the GPU does it otherwise (in the log), every dot is worked out on its own (finer textures too,
several times slower); a test that hung the console leaves `shader_cache/msaa_test.txt`, and the starts
after it do without the part that hung until the file is deleted; `scale_auto=1` uses it in play only, changing where it is not seen (a
faded picture, or one of another size), and gives it up for the rest of a scene where the GPU keeps being
late (default `0`: always);
`merge_plain=0` merges, at both scales, without the short programs for pictures whose sprites are all
RGB dots, also under one see-through layer as in Mystic Forest (default `1`, the same picture);
`vdp1_curves=0` ends the quads that fold over themselves on straight lines, as until t49 (default `1`:
on the Saturn's curve);
`merge_rgb=0` merges the sprites' RGB dots at `polygon_scale=2` by the word table like the others
(default `1`: a shorter way for them, the same picture);
`vdp2_gpu=2` (default) draws the backgrounds on the GPU from a cache of decoded cells, `vdp2_gpu=1`
with the earlier GPU passes that decode every layer's dot for every picture (slower; also used for
the rare pictures the cache does not cover, counted in the log's `vdp2 cache:` lines),
`vdp2_gpu=0` on the CPU; `vdp1_exact=1` uses the slower, exact VDP1 colour maths; `gpu_check=1`
compares the GPU's VDP1 with the software renderer in the log). A `config.txt` written by an earlier
version (no `config_version=2` line) says `vdp2_gpu=1`, the default it wrote: the first start of this
version reads it as `vdp2_gpu=2`, writes it back as 2 and adds `config_version=2` (logged as
`settings: config.txt of an earlier version ...`); from then on `vdp2_gpu=1` is read as written.
The first start after an update compiles the new GPU programs (the screen stays black for a minute
or two; they are kept in `shader_cache` afterwards).
Keys that switch a speed-up back to the earlier way of drawing, to tell where a fault comes from
(each gives the same picture, except where noted; all on by default): `vdp1_affine=0` draws every
VDP1 shape with the general fast program on raw texels (instead of runs of rectangles by a cheaper
affine program and pre-encoded texels); `dead_lists=0` draws every VDP1 list, also those erased
before any shown picture could show them; `atlas_pool=0` makes a fresh VDP1 texture atlas whenever
the next one may still be in use by the GPU (instead of reusing the six made at start and waiting
for the GPU when all are in use, which the log counts as `waits for the GPU`); `vram_pages=0` copies
the whole VDP2 VRAM to the GPU for every picture that reads it (instead of the 2 KB pages that
changed); `screen_bars=0` clears the whole screen before the picture (instead of drawing the two
black side bars); `merge_table=0` merges the sprite layer with the single merge program of before
(instead of two passes: the picture without sprites at the Saturn's resolution, then the sprite
dots with their word decoded by a table built on the CPU); `merge_skip=0` runs the sprite pass also
when the VDP1 frame buffer on display holds nothing (the movies); `merge_direct=0` merges into a
picture-sized target that is then copied to the screen (instead of drawing the sprite pass straight
into the screen, which it does with `filter=0` at `polygon_scale=2`; on 224- and 256-line pictures a
screen row that falls exactly between two of the 2x sub-rows of one Saturn line may show the other
sub-row than the copy does); `vdp2_gpu=1` (see above) draws the backgrounds with the per-dot passes
instead of the cell cache; `vdp2_spec=0` draws every cell-cache picture with the general programs
(default `1`: also with programs made for the layers a picture uses, which the GPU runs faster);
`vdp2_fused=0` draws the cell cache's two planes with two programs (default `1`: one walk of the
layers gives both, packed as colour-RAM indices that the sprite merge decodes);
`vdp2_line_vary=0` makes the cell-cache programs work out where each line's parameters are read
(default `1`: the vertex program gives those places, so the GPU can fetch them before the program
runs); `vdp1_hold=0` draws every VDP1 list when it arrives (default `1`: a list that no picture
waiting to be shown would show is kept back and drawn only if a picture shown later needs it, so
the lists of pictures skipped while the GPU is behind cost nothing); `merge_vary=0` makes the sprite
merge work out where it reads the backgrounds and the frame buffer (default `1`: the vertex program
gives those places, so the GPU fetches them before the program runs); `tex_swizzle=0` keeps the VDP1 texture atlases and the cell cache's atlas and maps in rows
(default `1`: in the GPU's own swizzled order, which its texture cache reads faster in 2D); `vdp2_t2_read=1` makes the cell cache's second plane (the dot under a dot with colour
calculation) read the first plane, drawn in a scene of its own, and search the layers only under dots
with colour calculation (default `0`: it searches at every dot; on the Vita the extra scene and read
cost more than they saved); `vdp2_sprite_skip=1` makes the cell cache's first plane stop searching
where the VDP1 frame buffer on display has a sprite dot that the merge puts on top without colour
calculation (default `0`: the frame-buffer test cost more than it saved); `return_drain=0` keeps drawing the game's pictures during the fade back
to the launcher (instead of showing the last picture again, darker every 16 ms); `tex_cache=0`
writes every VDP1 texture of every list into the atlas (instead of drawing a texture an earlier list
already put in the current atlas from there); `sound_idle=0` runs the sound driver's idle loop on the
68000 cycle by cycle (instead of parking it while it has nothing to do: the sound then differs by a
sample or two in when commands are seen, the music's timer is seen in the same cycle); `pace=0` shows
the newest picture whenever the video thread is ready (instead of following the game: the first field
of each VDP1 picture when the game makes one every second field, as in play; every field otherwise,
or every second field evenly while the video thread cannot keep up); in play every
picture stays its two fields, and when the drawing is more than `pace_latency` fields behind (default
`5`) the game rests one field, 10% slower at most (the log's "rhythm" lines count the vblanks each
picture stayed and these rests); `cd_speed=2` reads the disc at twice
the Saturn's speed and without seek times (default `1`, the Saturn's 150 sectors a second, and the time
its drive takes to get to a read that starts away from the last one: longer loads, during which the
loading animations, such as a stage's name card, show for longer); `widescreen=0` keeps play in 4:3
(default `1`: in play the scene is drawn 16:9, wider on both sides, with the HUD at the screen's
edges; menus, movies and hi-res screens stay 4:3); `sound_dsp=0` leaves out the sound
chip's effects (reverb, and the sound effects that go through them); with `1` or `2` (default) they run
in a thread of their own: on the Vita's fourth core when the system lets applications use it (a
plugin; `sound_fx_core3=0`: never), else in the idle time of the other cores, below the game and the
video threads (`sound_fx_high=1`: above them, on the video's and the sound's cores); a block of
11.6 ms that thread has not got to in time (it may fall about 70 ms behind) is played without them
rather than not at all. The first start after installing compiles the graphics programs (about a
minute and a half): the screen shows how far it got.
Measurements: `gpu_timing=1` (default) logs once at start the cost of an empty and a filled scene per
render-target size, and the swap figures (`gpu: N swaps ...`: where the swap waits, how many pictures
the GPU is behind, free VRAM / RAM; from vitaGL's display callback, installed only with
`gpu_timing` 1 or 2), and, with `timed_pictures=1` (default 0 since t39: each timed picture stops the
game 0.1-0.25 s), once per run (in the first scene whose VDP1 lists reach 350 commands: play) and up
to 3 times more where the GPU falls behind, what `gpu_timing=2` logs every 250: the GPU time of the
VDP2 passes (or of the cell cache's T1 / T2 scene), the merge and one VDP1 list (each waits for the GPU:
that picture stops ~100 ms; it is merged through the merge target, which then stays allocated, also
with `merge_direct`); `gpu_timing=0` measures nothing; `vgl_gc_core=0`,
`1` or `2` puts vitaGL's garbage-collector thread on that core (default `-1`: vitaGL's choice), an
experiment. With `gpu_timing` 1 or 2 the timed picture's backgrounds are also drawn with the general
programs both ways (`vdp2_line_vary` 0 and 1) and its timed VDP1 list twice more into a scratch
target with trivial programs, to see how much of each is the programs' work.
In a game, holding L + R + SELECT saves the last 30 seconds of sound played as
`ux0:data/NightsCollection/<game>/diag/sound_NNN.wav` (`sound_record=0`: not kept, no 5 MB of
memory for it), to compare a sound effect with the Saturn's. With `diag_capture=1` the same buttons
also save a diagnostic capture of the current picture to `diag/NNN/`, which `nights_host replay`
redraws on the PC (it slows the game down while it records). `diag_capture=1` also slows the whole
game down while it is on: the backgrounds are drawn as two programs instead of one walk, the merge
takes two passes, and VDP1 lists of pictures never shown are drawn anyway (7-9 ms more of the GPU per
picture); set it only to take a capture, and measure speed with `diag_capture=0`. With
`gpu_timing=1`, besides the one timed picture of a run, up to three more are timed where the GPU falls
behind (34.5 ms or more per picture: NiGHTS' top view, a boss), with the general background programs
timed on the same picture. Settings in `config.txt` are read
without spaces and in any case (`Diag_Capture = 1` is `diag_capture=1`); a line no setting reads is
named in the game's `log.txt` (`settings: config.txt's lines not understood`), and L + R + SELECT
without a picture capture says why there.
