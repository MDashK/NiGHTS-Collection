/* The VDP1 frame buffers of polygon_scale=2 drawn with the GPU's 4x multisampling (gpu_msaa.c, config
 * vdp1_msaa): the target is 512 x 256 pixels whose 2 x 2 samples are all kept, i.e. the same
 * 1024 x 512 words, but the fragment programs run once per pixel instead of once per word. The
 * polygons' edges are at twice the Saturn's resolution, their insides as at polygon_scale=1.
 * Same thread and rules as gpu.h's calls. */
#ifndef VITA_GPU_MSAA_H
#define VITA_GPU_MSAA_H
#include <stdint.h>

#include <vitaGL.h>

/* fbo's texture (memory data, 2 w x 2 h words) from now on drawn as w x h pixels of four samples:
 * bind it with a viewport of w x h. At most GPU_MSAA_MAX targets, all of one size. */
#define GPU_MSAA_MAX 4
void gpu_msaa_add(GLuint fbo, void *data);
int gpu_msaa_is(GLuint fbo);

/* gpu.c's bind_target: the target bound now (the fragment programs vitaGL makes at a draw are made for
 * four samples while it is one of those) */
void gpu_msaa_bind(GLuint fbo);

/* The render target for w x h pixels, with the samples at the middles of the pixel's quarters: found
 * by drawing into fbo (added before, memory mem) with every order the GPU may number them in. 1, or
 * 0 when the test fails: nothing is multisampled then. fbo is left with garbage. */
int gpu_msaa_start(GLuint fbo, const uint32_t *mem, int w, int h);

/* 1: the first pictures are drawn now; 0: they went well (a start that finds the first without the second
 * does not use multisampling) */
void gpu_msaa_watch(int on);

/* nothing multisampled any more: the screen bound, the GPU idle, our render target destroyed and the
 * targets forgotten */
void gpu_msaa_stop(void);

#endif
