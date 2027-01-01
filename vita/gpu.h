/* Phase 6: the vitaGL renderer of the Vita build (vita/gpu.c).
 *
 * VDP1: the two frame buffers are render targets of 512 * scale x 256 * scale pixels holding the
 * 16-bit words, drawn from the command lists of gpu_iface.h. A word is stored as its three 5-bit
 * channels times 8 plus 1 in R G B and its MSB as alpha 128 (gpu_shaders.h, GPU_ENC_*): the fast
 * mode draws half-transparency, shadow and MON with the GPU's blending, the MSB being the
 * destination alpha (no copies of the target); the merge and gpu_read_fb decode it.
 * VDP2: the backgrounds become T1 / T2, drawn by the GPU (gpu_vdp2.h, phase 7) or composed by the
 * CPU (gpu_planes); gpu_present merges the sprite layer in fragment shaders (the rules of
 * vdp2_merge_ref; gpu_merge.h) and shows the picture.
 *
 * Every call happens on one thread (the video thread), after vglInit*. The order of the calls is
 * the order of the queue (gpu_iface.h): VQ_ERASE -> gpu_erase, VQ_DRAW -> gpu_draw_list,
 * VQ_FRAME -> gpu_planes + the CPU composition + gpu_present. The integrator may want to call
 * vglSetupRenderTargetScenesNum(1, 6) before vglInit: the frame-buffer targets get several scenes
 * per frame (erase, draw, and in the exact mode destination copies; see vita_main.c).
 */
#ifndef VITA_GPU_H
#define VITA_GPU_H
#include <stdint.h>

#include "gpu_iface.h"

/* config vdp1_exact, set before gpu_init: 0 (default) the fast VDP1 mode (convex polygons per
 * command, fixed-function blending, a few percent of the dots of distorted quads and of stacked
 * half-transparency differ from vdp1.c's software renderer), 1 the exact mode (vdp1.c's lines
 * solved per pixel, destination copies for half-transparency, shadow and MON). gpu_init falls back
 * to 1 when the fast program does not build; gpu_set_exact(1) uses the exact mode whatever this says. */
extern int gpu_vdp1_exact;

/* config vdp1_affine, set before gpu_init: 1 (default) the fast mode draws rectangles with an affine
 * program (no quadratics) and keeps its texels pre-encoded in the atlas; the same bytes as 0 (the
 * one fast program on raw texels), by construction and by the host's fast-mode checks
 * (gpu_vdp1_fast.h's gf_affine_ok). gpu_init falls back to 0 when the two programs do not build. */
extern int gpu_vdp1_affine;
extern int gpu_vdp1_spec;           /* t25: the fast VDP1 programs by class of command (config vdp1_spec) */
extern int gpu_vdp1_nd;             /* t31: opaque commands of a class without discards (config vdp1_nodiscard) */
extern int gpu_vdp1_join;           /* t43: small commands share a draw with a program that draws both (config vdp1_join) */

/* config screen_bars: 1 (default) the screen outside the 4:3 picture is drawn as two black bars,
 * 0 the whole screen is cleared first (as before) */
extern int gpu_screen_bars;

/* config atlas_pool: 1 (default) the VDP1 texture atlases are all made at gpu_init and reused in
 * turn (the GPU waited for when every one may still be read); 0 a fresh atlas texture when the next
 * one may still be read (as before; vitaGL clears every new texture on the CPU) */
extern int gpu_atlas_pool;

/* config gpu_timing, set before gpu_init: 1 (default) the measurements below (gpu_init installs
 * vitaGL's display callback for the swap figures and times a scene per target size once); 0 none */
extern int gpu_timing;

/* the sprite merge (gpu_merge.h), set before gpu_init:
 * merge_table: 1 (default) two passes, the picture without sprites at the Saturn's resolution, then
 *   the sprite dots with their word decoded by a table built on the CPU; 0 the single merge program
 *   of before (fs_merge). The same picture (host transcription of both against vdp2_merge_ref).
 *   gpu_init falls back to 0 when the two programs do not build.
 * merge_skip: 1 (default) no sprite pass when the frame buffer on display holds only word 0 where the
 *   merge reads (erased with word 0, nothing drawn since: the movies); 0 the sprite pass always.
 * merge_direct: 1 (default) with filter=0 at polygon_scale=2 the sprite pass draws straight into the
 *   screen (no merge target, one scene and its copy less); 0 into the merge target, then copied. */
extern int gpu_merge_table, gpu_merge_skip, gpu_merge_direct;
/* merge_one (t26): 1 (default) at polygon_scale=1 with the packed planes (vdp2_fused=1) passes LO
 * and HI as one program (gpu_merge.h gm_fs_source_one): the same picture, one scene less; 0 the two
 * passes. gpu_init falls back to 0 when it does not build. */
extern int gpu_merge_one;

/* polygon_scale=2 (t48), set before gpu_init:
 * vdp1_msaa: 1 (default) the frame buffers of scale 2 are multisampled (gpu_msaa.h): the polygons' edges
 *   at 1024 x 512, their programs run once per dot of the Saturn; 0 every one of the 1024 x 512 dots
 *   by a program run of its own (textures seen at scale 2 too, several times slower). gpu_init falls
 *   back to 0 when its test finds that the GPU places the samples otherwise.
 * scale_auto: 1 scale 2 in play, 1 in the menus and where the GPU cannot keep up (gpu_auto.h); 0 (default, t53) always 2 */
extern int gpu_vdp1_msaa, gpu_scale_auto;
/* t48: 1 (default) the merge at scale 2 takes RGB sprite dots without the word table (gpu_merge.h
 * merge_core_hi_rgb: fewer reads, but a longer program); 0 all by the table */
extern int gpu_merge_rgb;
/* t50: 1 (default) the merge at scale 2 by a short program where the frame buffer holds RGB dots only
 * (gpu_merge.h merge_core_hi_plain); 0 never */
extern int gpu_merge_plain;
/* t50: 1 (default) quads that fold over themselves end on the Saturn's curve (gpu_vdp1_fast.h gf_fold),
 * 0 on straight lines */
void gpu_set_curves(int on);

/* scale 1 or 2: the VDP1 frame buffers are drawn at scale x the Saturn resolution (polygons get
 * sharper; the backgrounds are upscaled nearest). filter: smooth final upscale to 960 x 544.
 * Returns 0, or -1 when a shader did not build (the reason is in the log). */
int gpu_init(int scale, int filter);

/* VQ_DRAW: draw a command list into frame buffer list->buf. The list may be reused afterwards. */
void gpu_draw_list(const Vdp1List *list);

/* VQ_ERASE: x in [x1, x2), y in [y1, y2) of frame buffer buf set to word */
void gpu_erase(int buf, int x1, int y1, int x2, int y2, uint16_t word);

/* The T1 / T2 planes for the next picture: w x h words each, row stride w, writable by the CPU
 * until gpu_present (any thread may write them; the GPU reads a set only during the present that
 * follows, and a set comes back four calls later). Call once per picture, before composing. */
void gpu_planes(int w, int h, uint32_t **t1, uint32_t **t2);

/* Merge the sprite layer of frame buffer display_buf into the planes of this picture (those of
 * gpu_vdp2_compose when it was called since the last present, else those of the last gpu_planes),
 * draw the picture on the screen (4:3, centred, as vita_main.c did with vita2d) and swap.
 * mp->w / mp->h must be the size of those planes (when mp->display_on). */
void gpu_present(int display_buf, const MergeParams *mp);

/* The return to the launcher (vita_main.c): the brightness of the screen from the next present on,
 * 1 (the default) down to 0 (black). The whole screen is darkened after the merge. */
void gpu_set_fade(float k);

/* The picture of the last present shown again (with the fade of now) and swapped, so that a fade
 * goes on while no new picture comes. Nothing happens before the first present. When the picture
 * cannot be drawn again (gpu_shown_intact() == 0) it is shown without its sprites. */
void gpu_show_again(void);

/* 0 when gpu_show_again cannot draw the last picture as it was: merge_direct drew its sprite pass
 * straight into the screen and its VDP1 frame buffer was erased or drawn into since */
int gpu_shown_intact(void);

/* Check mode: the picture of the last gpu_present merged again at scale 1 and read back
 * (0xFFBBGGRR, row-major, *w x *h words; out must hold 704 x 256). Call it right after
 * gpu_present, before the next gpu_planes / gpu_draw_list / gpu_erase. Waits for the GPU.
 * Returns 1, or 0 when there is no picture yet. */
int gpu_read_picture(uint32_t *out, int *w, int *h);

/* Check mode: distorted quads (rotated sprites, polygons) drawn exactly as vdp1.c's software
 * renderer does, gaps between its lines included (at scale 1). Off by default: the gaps (which
 * the real VDP1 does not have) are filled. */
void gpu_set_exact(int on);

/* Check mode: frame buffer buf read back as 512 x 256 big-endian words (the layout of
 * sat->vdp1_fb; at scale 2 the top-left sub-pixel of each pixel). Waits for the GPU. Returns 1. */
int gpu_read_fb(int buf, uint8_t *out);

void gpu_shutdown(void);

/* measurements: microseconds spent in vglSwapBuffers since the start (waiting for the GPU) */
extern uint64_t gpu_swap_us;

/* measurements (gpu_timing=1): the next gpu_draw_list waits for the GPU before and after the list
 * and logs its GPU time (one stall); gpu_time_scenes logs what a scene costs on each target size
 * (temporary targets, several stalls: gpu_init calls it once); gpu_log_timing logs and resets the
 * swap figures (where vglSwapBuffers waits, how many pictures the GPU is behind, how often it
 * finishes one) and vitaGL's free VRAM / RAM (nothing with gpu_timing=0) */
void gpu_time_next_list(void);
extern int gpu_time_brief;         /* t36: 1: the timed list alone, without its scratch draws (~0.2 s less of a stop) */
void gpu_time_scenes(void);
void gpu_log_timing(void);
/* t42: each picture stays n vblanks on the screen at least (0: shown at the vblank after the GPU
 * finished it); video thread. The vblanks each one stayed are in gpu_log_timing's lines */
void gpu_next_vblank(int vb);          /* t43: the next gpu_present's picture was made at that vblank of the screen */
int gpu_latency(void);                 /* vblanks from there to the screen, of the last picture shown (0: unknown) */
void gpu_set_interval(int n);

/* measurements: where gpu_draw_list's time goes (CPU time on the video thread, microseconds) and
 * what it handled, since the start: the plan of each list (gpu_plan.h), the texels copied into
 * the atlases (hash look-ups, packing, copies or encoding, and next_atlas: waiting for the GPU when
 * every atlas may still be read), the per-command set-up (gpu_vdp1_fast.h's shapes and vertices,
 * or the exact mode's), and the draw calls (vitaGL copies the vertex arrays there) */
typedef struct {
    uint64_t plan_us, tex_us, setup_us, draw_us;
    unsigned lists, cmds, draws, atlases_made;   /* atlases_made: atlases started (taken in turn) */
    uint64_t texels;                 /* copied into an atlas (each different texture once per list) */
    uint64_t verts;                  /* fast mode: polygon corners sent */
    uint64_t atlas_us;               /* in next_atlas (part of tex_us), its waits for the GPU included */
    unsigned atlas_waits;            /* next_atlas found every atlas in use and waited for the GPU */
    unsigned atlases_new;            /* atlas_pool=0: atlas textures made instead */
    unsigned affine_draws;           /* draw calls of the affine program (part of draws) */
    unsigned dead;                   /* lists skipped as never seen (vita_main.c, gpu_plan.h's gpu_list_dead) */
    uint64_t tex_reused;             /* tex_cache=1: texels drawn from an earlier list's place in the atlas */
} GpuListStats;
extern int gpu_tex_cache;            /* 1: textures kept in the current atlas from list to list (gpu.c) */
extern int gpu_tex_swizzle;
extern int gpu_vdp2_fused;           /* 1: the backgrounds' T1 / T2 in one walk, packed (gpu.c, gpu_vdp2.c) */
extern int gpu_merge_vary;           /* 1: the merge passes' first reads through varyings (gpu.c, gpu_merge.h) */          /* 1: the VDP1 atlases and the VDP2 cache's atlas and maps swizzled (gpu.c) */
extern GpuListStats gpu_list_stats;

#endif
