/* Texel order of GXM's swizzled textures (SCE_GXM_TEXTURE_SWIZZLED, square power-of-two sizes): the
 * texel (x, y) is at the Morton index with y's bits in the even places and x's in the odd ones
 * (bit 0 = y bit 0, bit 1 = x bit 0, ...: PowerVR's twiddled order, as Vita3K's encode_morton). An
 * 8 x 8 block at a multiple of 8 is then 64 texels in a row, block (bx, by) from texel
 * tex_swz(bx, by) << 6.
 *
 * The cell atlas and the map sets of the VDP2 cache (vdp2_cache.c) and the VDP1 atlas (vita/gpu.c)
 * are written this way when the Vita reads them as swizzled textures (vdp2_cache.h
 * Vdp2CConfig.swizzled, gpu.c tex_swizzle=1): their texels are read in 2D blocks, which a linear
 * texture (rows 4 KB apart) gives the GPU's texture cache in many separate lines. Plain C (the host's
 * checks read the same layout). */
#ifndef TEX_SWIZZLE_H
#define TEX_SWIZZLE_H
#include <stdint.h>

/* v's 16 low bits spread to the even bit places */
static inline uint32_t tex_spread(uint32_t v)
{
    v &= 0xFFFFu;
    v = (v | (v << 8)) & 0x00FF00FFu;
    v = (v | (v << 4)) & 0x0F0F0F0Fu;
    v = (v | (v << 2)) & 0x33333333u;
    v = (v | (v << 1)) & 0x55555555u;
    return v;
}

/* the index of texel (x, y) in a swizzled square texture */
static inline uint32_t tex_swz(uint32_t x, uint32_t y) { return (tex_spread(x) << 1) | tex_spread(y); }

/* the place of texel (i, j) (0-7) inside its 8 x 8 block */
static inline uint32_t tex_swz8(uint32_t i, uint32_t j) { return tex_swz(i & 7u, j & 7u); }

/* t43: a whole 8 x 8 block from 8 rows (row stride st words; out and in aligned to 16 bytes) in the
 * order above. Two rows zipped are two 2 x 2 tiles (y the lowest bit); written front to back, as
 * uncached memory likes it. GCC's vectors: vzip on the Vita, punpck on a PC (checked there against
 * tex_swz8: work/t43/ft/swz.c) */
typedef uint32_t TexV4 __attribute__((vector_size(16)));
static inline void tex_swz_block(uint32_t *out, const uint32_t *in, uint32_t st)
{
    typedef uint32_t M4 __attribute__((vector_size(16)));
    const M4 lo = {0, 4, 1, 5}, hi = {2, 6, 3, 7};
    TexV4 *o = (TexV4 *)out;
    for (int by = 0; by < 2; by++, in += 4 * st)
        for (int bx = 0; bx < 2; bx++) {
            const TexV4 a = *(const TexV4 *)(in + 4 * bx), b = *(const TexV4 *)(in + 4 * bx + st);
            const TexV4 c = *(const TexV4 *)(in + 4 * bx + 2 * st), d = *(const TexV4 *)(in + 4 * bx + 3 * st);
            TexV4 *q = o + by * 4 + bx * 8;
            q[0] = __builtin_shuffle(a, b, lo);
            q[1] = __builtin_shuffle(c, d, lo);
            q[2] = __builtin_shuffle(a, b, hi);
            q[3] = __builtin_shuffle(c, d, hi);
        }
}

#endif
