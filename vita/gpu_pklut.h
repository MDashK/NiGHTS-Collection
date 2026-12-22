/* t25: the decode table (pk_lut in the decoder below): PK_LUT_W x PK_LUT_H texels; row p (0-4) colour
 * RAM entry i (its RGBA texel word as the CRAM texture holds it) + position p's colour offset, each
 * channel clamped to 0-255, alpha T1's meta byte of p; row 8 + p the same with T2's priority of p
 * as alpha. Built by the CPU per picture (gpu_vdp2.c); the host's check reads its texels through
 * the same pk_lut_texel. Until t24 the decoder added and clamped the offset and chose the bytes by
 * position itself: 245 instructions in pass LO. */
#ifndef VITA_GPU_PK_LUT
#define VITA_GPU_PK_LUT
#include <stdint.h>
#define PK_LUT_W 2048
#define PK_LUT_H 16
static inline uint32_t pk_lut_texel(uint32_t cram, const float off[4], float a)
{
    int r = (int)(cram & 0xFFu) + (int)off[0], g = (int)((cram >> 8) & 0xFFu) + (int)off[1];
    int b = (int)((cram >> 16) & 0xFFu) + (int)off[2];
    r = r < 0 ? 0 : r > 255 ? 255 : r;
    g = g < 0 ? 0 : g > 255 ? 255 : g;
    b = b < 0 ? 0 : b > 255 ? 255 : b;
    return (uint32_t)r | (uint32_t)g << 8 | (uint32_t)b << 16 | ((uint32_t)(int)a & 0xFFu) << 24;
}
/* out: PK_LUT_W x PK_LUT_H words; cram: 2048 words; per position the offset, the meta byte, the priority */
static inline void pk_lut_build(uint32_t *out, const uint32_t *cram, const float po[5][4], const float meta[5], const float prio[5])
{
    for (int p = 0; p < 5; p++) {
        uint32_t *r1 = out + (size_t)p * PK_LUT_W, *r2 = out + (size_t)(8 + p) * PK_LUT_W;
        for (int i = 0; i < PK_LUT_W; i++) {
            r1[i] = pk_lut_texel(cram[i], po[p], meta[p]);
            r2[i] = pk_lut_texel(cram[i], po[p], prio[p]);
        }
    }
}
#endif
