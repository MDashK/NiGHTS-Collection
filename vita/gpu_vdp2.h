/* Phase 7: the VDP2 backgrounds on the GPU (vita/gpu_vdp2.c; data: src/runtime/vdp2_gpu.h, and for
 * vdp2_gpu=2 src/runtime/vdp2_cache.h).
 *
 * Per picture, on the video thread, after gpu_init and gpu_vdp2_init:
 *   gpu_vdp2_upload(&up)          the next texture set (the GPU may still read the last three)
 * vdp2_gpu=2, first:
 *   gpu_vdp2_cache_prepare(s, vram tracker, &cpic, staging line table, up.cram, &mp)
 *   memcpy up.line2 <- the line table (h rows); bitmaps: up.vram brought up to date
 *     (vdp2_vram_set_pages: the prepare compared the VRAM)
 *   gpu_vdp2_compose_cache(&cpic) T1 / T2 drawn from the cell cache
 * else (vdp2_gpu=1, or a picture the cache does not cover):
 *   vdp2_gpu_prepare(s, &pic, staging line table, up.cram, &mp)
 *   memcpy up.vram <- s->vram (or its changed pages), up.line <- the line table (h rows)
 *   gpu_vdp2_compose(&pic)        pass L (layers) and pass C (T1 / T2) on the GPU
 * then gpu_present(buf, &mp) merges the sprite layer into those planes, as for the CPU path.
 */
#ifndef VITA_GPU_VDP2_H
#define VITA_GPU_VDP2_H
#include <stdint.h>

#include "vdp2_cache.h"
#include "vdp2_gpu.h"

typedef struct GpuVdp2Up {
    uint8_t *vram;                /* 512 x 256 texels = 512 KB: the VRAM snapshot */
    uint8_t *line;                /* 16 x 256 texels: the line table of passes L / C */
    uint32_t *cram;               /* 2048 colours */
    uint8_t *line2;               /* vdp2_gpu=2: VDP2C_LINE_W x 256 texels, the cache programs' line table */
} GpuVdp2Up;

/* the programs (cached like gpu.c's), the targets and the texture sets; mode 1 passes L / C, 2 the
 * cell cache (with passes L / C for what it does not cover). Returns the mode it runs (2, or 1 when
 * the cache did not start: logged), or -1 (logged: the backgrounds go to the CPU) */
int gpu_vdp2_init(int mode);
/* vdp2_t2_read (config, before gpu_vdp2_init): 1 "vdp2 cells T2" reads T1 and walks the layers only
 * where T1's dot has colour calculation (T1 in a scene of its own), 0 walks every dot */
extern int gpu_vdp2_t2_read;
/* vdp2_sprite_skip (config, before gpu_vdp2_init): 1 "vdp2 cells T1" does not search the layers
 * under sprite dots that the merge puts on top without colour calculation (the frame buffer the
 * next gpu_present merges: gpu_vdp2_hide before gpu_vdp2_compose_cache), 0 everywhere */
extern int gpu_vdp2_sprite_skip;
/* vdp2_hide (config, before gpu_vdp2_init; t28): 1 with vdp2_fused at polygon_scale=1, the dots a
 * sprite surely covers (on top, no colour calculation) are marked in the planes target's depth buffer by
 * "vdp2 hide" and the walk is not run there; 0 (default since t29: test 24 timed the walk 10.5 ms
 * without, 11.2 with, the merge 6.5 without, 9.5 with: the GPU still ran the programs there) walks
 * every dot */
extern int gpu_vdp2_hide_on;
/* vdp2_spec (config, before gpu_vdp2_init): 1 the specialised cells programs of
 * gpu_vdp2c_shaders.h's vdp2c_spec_list are built too and draw the pictures they cover */
extern int gpu_vdp2_spec;
/* vdp2_line_vary (config, before gpu_vdp2_init): 1 the cells programs read the line parameters
 * (windows, the positions' scroll, the empty-line flags, the back screen) at coordinates the vertex
 * program gives (no computed texture coordinate: the GPU fetches them before the program runs),
 * 0 at coordinates they work out */
extern int gpu_vdp2_line_vary;
/* the next gpu_vdp2_compose_cache's sprite test: the picture that gpu_present(buf, mp) will show */
void gpu_vdp2_hide(int buf, const MergeParams *mp);
void gpu_vdp2_upload(GpuVdp2Up *up);
/* draws the picture prepared in the set of the last gpu_vdp2_upload; the next gpu_present uses it */
void gpu_vdp2_compose(const Vdp2GpuPic *pic);
/* vdp2_gpu=2: vdp2c_prepare for the next present (1: draw it with gpu_vdp2_compose_cache; 0:
 * pic->why, draw it another way), and the drawing */
int gpu_vdp2_cache_prepare(const Vdp2Snapshot *s, Vdp2VramTrack *t, Vdp2CPic *pic, uint8_t *line, uint32_t *cram, MergeParams *mp);
void gpu_vdp2_compose_cache(const Vdp2CPic *pic);
/* passes L / C can draw (vdp2_gpu=2 makes their layer target at the first picture that needs them);
 * 0: it could not be made (logged): draw that picture on the CPU */
int gpu_vdp2_passes_ready(void);
/* vdp2_gpu=2: the cache's figures since the last call (pictures: shown since then) */
void gpu_vdp2_log(int pictures);
/* measurement: the next gpu_vdp2_compose (of a picture shown) waits for the GPU before, between
 * and after its two passes and logs their times (gpu_vdp2_compose_cache: around its scene); the
 * gpu_present after it logs the merge's. Costs one stall of the GPU pipeline. */
void gpu_vdp2_time(void);
/* check mode: the planes of the last gpu_vdp2_compose read back (704 x 512 words: T1 rows 0 ..,
 * T2 rows 256 ..). Waits for the GPU. Returns 1, or 0 when there are none. */
int gpu_read_planes(uint32_t *out);

#endif
