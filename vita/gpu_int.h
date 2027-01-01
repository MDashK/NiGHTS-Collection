/* vita/gpu.c's helpers for vita/gpu_vdp2.c (phase 7, the VDP2 passes). Not for the rest of the
 * program: gpu.h is the renderer's interface. Same thread and rules as gpu.h's calls. */
#ifndef VITA_GPU_INT_H
#define VITA_GPU_INT_H
#include <stdint.h>

#include <vitaGL.h>

#include "gpu_iface.h"

/* build(): a program from the shader cache or compiled (0 when it did not build; logged) */
GLuint gpu_int_build(const char *vs, const char *fs, const char *const *attrs, int nattr, const char *name);
/* an RGBA8 texture (nearest, clamped); *mem = its memory (rows of w texels) when mem != NULL */
GLuint gpu_int_make_tex(int w, int h, uint32_t **mem);
/* texture tex (square, a power of two) read from now on as GXM swizzled (1) or linear (0): 0, or -1 */
int gpu_int_tex_layout(GLuint tex, int swz);
GLuint gpu_int_make_fbo(GLuint tex);
/* no target bound (the next gpu_int_bind_target binds its own; before deleting the bound one) */
void gpu_int_unbind(void);
/* render into fbo (w x h); vitaGL ends the scene when the target changes */
void gpu_int_bind_target(GLuint fbo, int w, int h);
/* a rectangle in NDC with (u, v) at its corners (attributes a_xy, a_uv) */
void gpu_int_draw_rect(float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1);
/* the VDP1 commands batched so far, drawn */
void gpu_int_flush(void);
/* the next gpu_present merges this plane texture (704 x 512: T1 in rows 0 .. h-1, T2 in rows
 * 256 .. 256+h-1) for a w x h picture, instead of the planes of the last gpu_planes */
void gpu_int_planes_texture(GLuint tex, int w, int h);
/* the same with planes packed by "vdp2 cells T12" (gpu_unpack.h: rows 0 .. h-1 only) and what the
 * merge decodes them with: the background's colour RAM and line table textures, per position 0-4
 * the meta byte, the priority and the colour offset (the cells programs' u_ak.z, u_ak.w, u_ok) */
typedef struct {
    GLuint vcram, vline;
    GLuint vlut;                    /* t25: the decode table (gpu_unpack.h pk_lut_build) */
    float pm[4], pp[4], pm4[4], po[5][4];
    float spr_pmax;                 /* t50: the highest priority of the picture's background positions (at least 1),
                                     * 0 with a sprite window or in a hi-res picture (gpu_merge.h gm_plain) */
    float spr_p2;                   /* t51: the second highest (0: one position; gm_over) */
    float hide_pmax;                /* t28 (vdp2_hide): > 0, the merge may skip the dots whose sprite dot has
                                     * no colour calculation and at least this priority (no sprite window,
                                     * low resolution); 0: every dot */
} GpuPacked;
void gpu_int_planes_packed(GLuint tex, int w, int h, const GpuPacked *pk);
/* the next gpu_present waits for the GPU after the merge and logs how long the merge took (the
 * GPU's work before it must be finished already: gpu_vdp2.c's timed passes) */
void gpu_int_time_merge(void);
/* presents so far (gpu.c's g_present, the clock of its AGE rule): what the GPU reads for the next
 * present may be rewritten once this has grown by AGE (vdp2_cache.h's VDP2C_AGE) */
unsigned gpu_int_presents(void);
/* "vdp2 cells T1"'s sprite test (gpu_vdp2.c): for the next gpu_present(buf, mp), the frame buffer
 * its pass HI reads, the merge's word table for mp (chosen or built now: the present finds it) and
 * u_hs (the polygon scale, the frame buffer's texel size as pass HI reads it); 0 when that present
 * does not run the two-pass merge */
int gpu_int_merge_hide(int buf, const MergeParams *mp, GLuint *fb, GLuint *lut, float hs[4]);

#endif
