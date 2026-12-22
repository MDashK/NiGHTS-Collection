/* T1 and T2 from the packed planes of "vdp2 cells T12" (vdp2_fused=1, gpu_vdp2c_shaders.h vc_fused).
 *
 * One walk of the layers per dot gives both planes (T2 was a second program walking them again:
 * test 17, 17.4 ms against T1's 12.3 in play), written as the bytes of one texel (rows 0 .. h-1 of
 * the planes texture):
 *   R  T1's colour RAM index, low 8 bits     G  its high 3 bits + 8 x T1's position (0-4; 5: back screen)
 *   B  T2's index, low 8 bits                A  its high 3 bits + 8 x T2's position + 64 when the
 *                                               sprite may show there (T2's bit 7 of the unpacked word)
 * pk_t1 / pk_t2 make of such a texel w (bytes) on picture line y exactly the texel "vdp2 cells T1" /
 * "vdp2 cells T2" write (gpu_vdp2c_shaders.h vc_compose): the colour RAM's colour plus the
 * position's colour offset, clamped, with the position's meta byte (T1: priority + 8 colour
 * calculation + 16 layer) or priority (T2: + 128 for the sprite); the back screen's colour of the
 * line with 80 (T1) or the sprite bit alone (T2). The merge (gpu_merge.h, its packed glue) reads its
 * planes through them; the host's check (work/gpu2/final/check/vdp2c_check.c) compares them with the
 * CPU's T1 / T2.
 *
 * Written in the subset of GLSL ES 1.0 that is also C (gpu_vdp2_shaders.h's rules): UNPACK_AS_C makes
 * it C for the host, whose glue supplies mk4, clamp, floor and pk_cram(i) (the colour RAM entry i as
 * bytes), pk_back(y) (line y's back screen colour as bytes), pk_off(p) (position p's colour offset,
 * u_op), pk_meta1(p) (u_ap.z), pk_prio2(p) (u_ap.w).
 */
/* one guard per form: a file may hold the C functions (UNPACK_AS_C defined) and the GLSL text (included
 * again without it, as gpu_merge.h does) */
#ifdef UNPACK_AS_C
#ifndef VITA_GPU_UNPACK_C
#define VITA_GPU_UNPACK_C
#define VITA_GPU_UNPACK_BODY
#undef UNPACK_CODE
#define UNPACK_CODE(name, ...) __VA_ARGS__
#endif
#else
#ifndef VITA_GPU_UNPACK_GLSL
#define VITA_GPU_UNPACK_GLSL
#define VITA_GPU_UNPACK_BODY
#undef UNPACK_CODE
#define UNPACK_CODE(name, ...) static const char name[] = #__VA_ARGS__;
#endif
#endif

#include "gpu_pklut.h"

#ifdef VITA_GPU_UNPACK_BODY
#undef VITA_GPU_UNPACK_BODY

UNPACK_CODE(unpack_core,
vec4 pk_t1(vec4 w, float y)
{
    float p = floor(w.g * 0.125);
    if (p > 4.5) {
        vec4 bk = pk_back(y);
        return mk4(bk.r, bk.g, bk.b, 80.0);
    }
    return pk_lut(w.r + (w.g - p * 8.0) * 256.0, p);
}
vec4 pk_t2(vec4 w, float y)
{
    float sb = floor(w.a * 0.015625);
    float h = w.a - sb * 64.0;
    float p = floor(h * 0.125);
    if (p > 4.5) {
        vec4 bk = pk_back(y);
        return mk4(bk.r, bk.g, bk.b, sb * 128.0);
    }
    vec4 c = pk_lut(w.b + (h - p * 8.0) * 256.0, p + 8.0);
    return mk4(c.r, c.g, c.b, c.a + sb * 128.0);
}
)

#endif
