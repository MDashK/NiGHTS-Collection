/* The sprite merge in two passes (GPU plan R2, work/perf/GPU_PLAN.md): its fragment programs and the
 * CPU side that feeds them. Included by vita/gpu.c, and by the host's transcription (outside the
 * repository: work/gpu2/s2/mcheck/merge_check.c), which runs the same code on every picture of a
 * host run and compares it with vdp2_merge_ref bit for bit.
 *
 * The picture is vdp2_merge_ref's: T1 / T2 (gpu_iface.h: the planes texture, 704 x 512, T1 in rows
 * 0 .., T2 in rows 256 ..) merged with the VDP1 frame buffer on display (the target of gpu.c: per
 * 5-bit channel c the byte 8c + 1, the MSB as alpha 128; read back as floor(byte / 8), MSB = alpha
 * >= 64, which every byte the fast mode's blending leaves decodes right).
 *
 * Pass LO ("merge lo"), at the picture's resolution (w x h, into the LO target 704 x 256): per dot
 * the picture without the sprite layer (T1, or T1 blended with T2 where T1's layer has colour
 * calculation) in R G B, and in A what the next pass needs to place a sprite dot of priority sp
 * there: 16 t1 + t2, where the sprite is on top when sp >= t1 (t1 = max(T1's priority, 1), or 8 =
 * never when the sprite window / frame buffer does not reach the dot: T2 bit 31), and is blended
 * under T1 (T1's colour calculation with the sprite as the dot under it) when sp < t1 and
 * sp >= t2 (t2 = max(T2's priority, 1) when T1 has colour calculation and the sprite may show,
 * else 0 = never).
 *
 * Pass HI ("merge hi"), at the frame buffer's resolution (w * os x h * os; os = the polygon scale,
 * or 1 for gpu_read_picture): per output dot the frame buffer's word is decoded by a table built
 * on the CPU (LUT, 1024 x 64 texels, texel = the word: x = r5 + 32 g5, y = b5 + 32 msb):
 *   R, G  where the sprite dot's colour is in the colour table (COL, 256 x 136 texels: rows 0-7
 *         the colour RAM as MergeParams.cram, dot code dc at texel dc; rows 8-135 the 32768 RGB
 *         words, word w at texel 2048 + (w & 0x7FFF), abgr555 of it),
 *   B     16 sp + 15: sp the dot's priority (PRISA-PRISD, RGB dots PRISA's first), 0 = no sprite
 *         dot (word 0, dot code 0 of a palette dot, or priority 0); as 16 sp + 15 against A of
 *         LO (16 t1 + t2, t2 <= 7) a raw comparison of the two texels tells sp >= t1,
 *   A     the sprite's colour-calculation weight of the dot under it: 0 = no colour calculation
 *         for this word (CCCTL bit 6 off, or SPCTL's condition SPCCCS / SPCCN not met:
 *         vdp2_sprite_cc), else the ratio + 1 (CCRSA-CCRSD) or 32 in add mode.
 * A dot with word 0 (most of them) copies LO; a sprite dot on top takes its colour (+ the sprite's
 * colour offset), blended with T1 when A says so; a sprite dot under T1 is blended in when t2
 * allows it; any other dot copies LO. The table depends only on SPCTL, PRISA-D, CCRSA-D, CCCTL bits
 * 6 and 8 (gm_lut_key): gpu.c rebuilds it only when they change. The colour RAM stays a fetch, so
 * its animation costs nothing but the 8 KB copy per picture it cost before.
 *
 * The merge program is written in the subset of GLSL ES 1.0 that is also C (as
 * gpu_vdp2_shaders.h; same rules): MERGE_CODE stringifies it for vitaGL, MERGE_SHADERS_AS_C makes
 * it C for the host, whose glue supplies the texture functions (nearest, clamped), mk4, the
 * uniforms, min / max / clamp and a monitored floor. No mod() and no division in the shaders:
 * products with powers of two and floor; every value an integer below 2^24 (blends <= 255 * 64);
 * bytes from textures as floor(c * 255 + 0.5) or compared with a margin of at least 0.06 / 255
 * (fp16 texture results stay exact: their error is below 2^-11 of the value); outputs (n + 0.25) /
 * 255, or a texel's own value + 0.25 / 255 (its byte again).
 */
#ifndef VITA_GPU_MERGE_H
#define VITA_GPU_MERGE_H
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "gpu_iface.h"
#ifndef MERGE_SHADERS_AS_C
#include "gpu_unpack.h"
#endif

#define GM_LO_W 704                /* the LO target (a picture of at most 704 x 256) */
#define GM_LO_H 256
#define GM_LUT_W 1024              /* the word table: texel = the 16-bit word */
#define GM_LUT_H 64
#define GM_COL_W 256               /* the colour table: 8 rows of colour RAM, 128 rows of RGB words */
#define GM_COL_H 136
#define GM_COL_RGB 2048            /* the first texel of the RGB words */

#ifdef MERGE_SHADERS_AS_C
#define MERGE_CODE(name, ...) __VA_ARGS__
#else
#define MERGE_CODE(name, ...) static const char name[] = #__VA_ARGS__;
#endif

/* ---- the shared core ------------------------------------------------------------------------------ */
MERGE_CODE(merge_core_common,
float m_b8(float c) { return floor(c * 255.0 + 0.5); }
/* vdp2_render.c's blend of one channel: a on top, b under it, weights wt + wu = 32 (ratio mode:
 * 31 - ratio and ratio + 1) or 32 and 32 (add mode: a + b, then the clamp) */
float m_mix(float a, float b, float wt, float wu) { return min(floor((a * wt + b * wu) * 0.03125), 255.0); }
/* the weight of the dot under a background dot of layer n (0-4; T1 bits 28-30): ratio + 1, or 32 */
float layer_wu(float n) { return n < 1.5 ? (n < 0.5 ? u_lw0.x : u_lw0.y) : (n < 2.5 ? u_lw0.z : (n < 3.5 ? u_lw0.w : u_lw1.x)); }
/* the output of integers r g b a (0..255): (n + 0.25) / 255 gives n whether the GPU rounds or truncates */
vec4 m_out(float r, float g, float b, float a) { return mk4((r + 0.25) / 255.0, (g + 0.25) / 255.0, (b + 0.25) / 255.0, (a + 0.25) / 255.0); }
)

/* pass LO: picture dot (x, y); returns the output: R G B the picture without the sprite layer, A
 * the meta byte 16 t1 + t2 (see the top of this file). A texel's colour goes out as itself + 0.25 /
 * 255 (its byte again, also from an fp16 texel value: an error below 0.125 / 255). */
MERGE_CODE(merge_core_lo,
vec4 lo_px(float x, float y)
{
    vec4 a1 = pl_texel(x, y);
    vec4 a2 = pl_texel(x, y + 256.0);
    float m1 = m_b8(a1.a);
    float h1 = floor(m1 * 0.125);
    float n1 = floor(h1 * 0.5);
    float t1 = a2.a > 0.5 ? max(m1 - h1 * 8.0, 1.0) : 8.0;
    if (h1 - n1 * 2.0 > 0.5 && (n1 < 4.5 || n1 > 5.5)) {
        float wu = layer_wu(n1);
        float wt = 32.0 - wu * u_lw1.y;
        float t2 = a2.a > 0.5 ? max(m_b8(a2.a) - 128.0, 1.0) : 0.0;
        return m_out(m_mix(m_b8(a1.r), m_b8(a2.r), wt, wu), m_mix(m_b8(a1.g), m_b8(a2.g), wt, wu), m_mix(m_b8(a1.b), m_b8(a2.b), wt, wu),
                     t1 * 16.0 + t2);
    }
    return mk4(a1.r + 0.00098, a1.g + 0.00098, a1.b + 0.00098, (t1 * 16.0 + 0.25) / 255.0);
}
)

/* pass HI: output dot (ox, oy) of a w * os x h * os picture; u_geo = (1 / os, scale / os,
 * 1 / (512 scale), 1 / (256 scale)): picture dot = floor(o / os), frame-buffer dot o * scale / os
 * (os = scale: the same dot; os = 1 at scale 2: the top-left one of its four). Returns the output.
 * Word 0: every channel byte below 8 and alpha below 64, tested on the texel itself (thresholds
 * half a byte from both sides: 7.5 / 255, alpha 63.5 / 255 scaled to it). The sprite's colour
 * offset (u_coff, / 255) is added to the colour texel in the same scale and clamped to [0, 1]: the
 * byte of the sum, clamped as merge_offset does. */
MERGE_CODE(merge_core_hi,
vec4 hi_px(float ox, float oy)
{
    float px = floor(ox * u_geo.x);
    float py = floor(oy * u_geo.x);
    vec4 lo = lo_texel(px, py);
    vec4 fw = fb_texel(ox * u_geo.y, oy * u_geo.y);
    if (max(max(fw.r, fw.g), max(fw.b, fw.a * 0.11811)) < 0.0294118) return mk4(lo.r + 0.00098, lo.g + 0.00098, lo.b + 0.00098, 1.0);
    float r5 = floor(fw.r * 31.875 + 0.0625);
    float g5 = floor(fw.g * 31.875 + 0.0625);
    float b5 = floor(fw.b * 31.875 + 0.0625);
    float msb = fw.a > 0.25 ? 32.0 : 0.0;
    vec4 d = lut_texel(r5 + g5 * 32.0, b5 + msb);
    /* a blend of a (on top) and b (under it) with weights wt, wu: the sprite on top with colour
     * calculation (b = T1), or T1 with colour calculation and the sprite under it */
    float ar;
    float ag;
    float ab;
    float br;
    float bg;
    float bb;
    float wu;
    float wt;
    if (d.b > lo.a + 0.02) {
        vec4 sc = col_texel(d.r, d.g);
        float sr = clamp(sc.r + u_coff.x, 0.0, 1.0);
        float sg = clamp(sc.g + u_coff.y, 0.0, 1.0);
        float sb = clamp(sc.b + u_coff.z, 0.0, 1.0);
        if (d.a < 0.002) return mk4(sr + 0.00098, sg + 0.00098, sb + 0.00098, 1.0);
        vec4 t1 = pl_texel(px, py);
        ar = m_b8(sr);
        ag = m_b8(sg);
        ab = m_b8(sb);
        br = m_b8(t1.r);
        bg = m_b8(t1.g);
        bb = m_b8(t1.b);
        wu = m_b8(d.a);
        wt = 32.0 - wu * u_coff.w;
    } else {
        float m = m_b8(lo.a);
        float t2 = m - floor(m * 0.0625) * 16.0;
        if (t2 < 0.5 || floor(m_b8(d.b) * 0.0625) < t2) return mk4(lo.r + 0.00098, lo.g + 0.00098, lo.b + 0.00098, 1.0);
        vec4 uc = col_texel(d.r, d.g);
        vec4 t1 = pl_texel(px, py);
        ar = m_b8(t1.r);
        ag = m_b8(t1.g);
        ab = m_b8(t1.b);
        br = m_b8(clamp(uc.r + u_coff.x, 0.0, 1.0));
        bg = m_b8(clamp(uc.g + u_coff.y, 0.0, 1.0));
        bb = m_b8(clamp(uc.b + u_coff.z, 0.0, 1.0));
        wu = layer_wu(floor(m_b8(t1.a) * 0.0625));
        wt = 32.0 - wu * u_lw1.y;
    }
    return m_out(m_mix(ar, br, wt, wu), m_mix(ag, bg, wt, wu), m_mix(ab, bb, wt, wu), 255.0);
}
)

/* t48 (polygon_scale=2): pass HI with a short way for what play draws: in both games' stages every sprite
 * dot is an RGB word (its MSB set) without colour calculation, all of one priority. Such a dot on top
 * needs neither table: its colour is its three channels widened, as the colour table's RGB rows. u_rgb.x
 * (gm_rgb_top): what a dot's LO meta byte must stay below for that, or -1 when RGB words are not that
 * simple in this picture; every other dot goes through hi_px. The same picture. */
MERGE_CODE(merge_core_hi_rgb,
vec4 hi_px_rgb(float ox, float oy)
{
    vec4 fw = fb_texel(ox * u_geo.y, oy * u_geo.y);
    if (fw.a > 0.25) {
        vec4 lo = lo_texel(floor(ox * u_geo.x), floor(oy * u_geo.x));
        if (u_rgb.x > lo.a) {
            float r5 = floor(fw.r * 31.875 + 0.0625);
            float g5 = floor(fw.g * 31.875 + 0.0625);
            float b5 = floor(fw.b * 31.875 + 0.0625);
            return mk4(clamp((r5 * 8.0 + floor(r5 * 0.25)) / 255.0 + u_coff.x, 0.0, 1.0) + 0.00098,
                       clamp((g5 * 8.0 + floor(g5 * 0.25)) / 255.0 + u_coff.y, 0.0, 1.0) + 0.00098,
                       clamp((b5 * 8.0 + floor(b5 * 0.25)) / 255.0 + u_coff.z, 0.0, 1.0) + 0.00098, 1.0);
        }
    }
    return hi_px(ox, oy);
}
)

/* t50 (polygon_scale=2): pass HI where the frame buffer holds nothing but word 0 and RGB words, these of a
 * priority no background exceeds and without colour calculation (gm_plain): play, but for the boxes of
 * the few commands that draw palette words, which the programs above draw again over this one (gpu.c).
 * Two reads and no table, a tenth of hi_px. 8 c + floor(c / 4) = floor(8.25 c). The same picture. */
MERGE_CODE(merge_core_hi_plain,
vec4 hi_px_plain(float ox, float oy)
{
    vec4 fw = fb_texel(ox * u_geo.y, oy * u_geo.y);
    if (fw.a > 0.25) {
        return mk4(clamp(floor(floor(fw.r * 31.875 + 0.0625) * 8.25) / 255.0 + u_coff.x, 0.0, 1.0) + 0.00098,
                   clamp(floor(floor(fw.g * 31.875 + 0.0625) * 8.25) / 255.0 + u_coff.y, 0.0, 1.0) + 0.00098,
                   clamp(floor(floor(fw.b * 31.875 + 0.0625) * 8.25) / 255.0 + u_coff.z, 0.0, 1.0) + 0.00098, 1.0);
    }
    vec4 lo = lo_texel(floor(ox * u_geo.x), floor(oy * u_geo.x));
    return mk4(lo.r + 0.00098, lo.g + 0.00098, lo.b + 0.00098, 1.0);
}
)

/* t51 (polygon_scale=2): play where one background lies over the sprites (Mystic Forest: a see-through
 * layer over the whole picture), RGB sprites as in merge_core_hi_plain (gm_over). hi_px then decoded T1
 * again for each of a picture dot's four dots. Pass OV ("merge over") writes once per picture dot
 * what a sprite dot there blends with: T1's colour and, in A, the weight (0-32) of what is under it;
 * black and 32 where the sprite is on top. merge_core_hi_over: m_mix with them. */
MERGE_CODE(merge_core_ov,
vec4 ov_px(float x, float y)
{
    vec4 a1 = pl_texel(x, y);
    float m1 = m_b8(a1.a);
    float h1 = floor(m1 * 0.125);
    if (m1 - h1 * 8.0 < u_ov.x + 0.5) return mk4(0.00098, 0.00098, 0.00098, 0.12647059);
    float n1 = floor(h1 * 0.5);
    float wu = h1 - n1 * 2.0 > 0.5 ? layer_wu(n1) : 0.0;
    return mk4(a1.r + 0.00098, a1.g + 0.00098, a1.b + 0.00098, (wu + 0.25) / 255.0);
}
)
MERGE_CODE(merge_core_hi_over,
float ov_mix(float a, float f, float off, float wt, float wu)
{
    float s = clamp(floor(floor(f * 31.875 + 0.0625) * 8.25) / 255.0 + off, 0.0, 1.0);
    return min(floor((floor(a * 255.0 + 0.5) * wt + s * 255.0 * wu) * 0.03125 + 0.0078125), 255.0) / 255.0 + 0.00098;
}
vec4 hi_px_over(float ox, float oy)
{
    vec4 fw = fb_texel(ox * u_geo.y, oy * u_geo.y);
    if (fw.a > 0.25) {
        vec4 ov = ov_texel(floor(ox * u_geo.x), floor(oy * u_geo.x));
        float wu = floor(ov.a * 255.0 + 0.5);
        float wt = 32.0 - wu * u_coff.w;
        return mk4(ov_mix(ov.r, fw.r, u_coff.x, wt, wu), ov_mix(ov.g, fw.g, u_coff.y, wt, wu), ov_mix(ov.b, fw.b, u_coff.z, wt, wu), 1.0);
    }
    vec4 lo = lo_texel(floor(ox * u_geo.x), floor(oy * u_geo.x));
    return mk4(lo.r + 0.00098, lo.g + 0.00098, lo.b + 0.00098, 1.0);
}
)

/* ---- the CPU side (gpu.c, and the host's check) ------------------------------------------------------ */
/* what the word table depends on, in a canonical form (the table is rebuilt when it changes) */
typedef struct {
    uint8_t sptype, spclmd, cc_en, cc_cond, cc_num, rgb_prio, add, pad;
    uint8_t prio[8], ratio[8];
} GmLutKey;

static inline void gm_lut_key(const MergeParams *mp, GmLutKey *k)
{
    memset(k, 0, sizeof *k);
    k->sptype = (uint8_t)(mp->sptype < 0 || mp->sptype > 7 ? 7 : mp->sptype);   /* 8-15 decode as 7 */
    k->spclmd = mp->spclmd != 0;
    k->cc_en = mp->sp_cc_en != 0;
    k->cc_cond = (uint8_t)(mp->sp_cc_cond & 3);
    k->cc_num = (uint8_t)(mp->sp_cc_num & 7);
    k->rgb_prio = (uint8_t)(mp->rgb_sprite_prio & 7);
    k->add = mp->add_mode != 0;
    for (int i = 0; i < 8; i++) {
        k->prio[i] = (uint8_t)(mp->sp_prio[i] & 7);
        k->ratio[i] = (uint8_t)(mp->sp_ratio[i] & 31);
    }
}

/* the table's texel for sprite word sp (vdp2_merge_ref's decode, word for word) */
static inline uint32_t gm_lut_entry(const GmLutKey *k, uint32_t sp)
{
    const uint32_t none = 15u << 16;
    uint32_t cx, cy;
    int pri, ccn = 0;
    if (!sp) return none;
    if ((sp & 0x8000) && k->spclmd) {
        cx = sp & 255;
        cy = 8 + ((sp >> 8) & 127);
        pri = k->rgb_prio;
    } else {
        uint32_t dc;
        int pr;
        switch (k->sptype) {
        case 0: pr = (sp >> 14) & 3; ccn = (sp >> 11) & 7; dc = sp & 0x7FF; break;
        case 1: pr = (sp >> 13) & 7; ccn = (sp >> 11) & 3; dc = sp & 0x7FF; break;
        case 2: pr = (sp >> 14) & 1; ccn = (sp >> 11) & 7; dc = sp & 0x7FF; break;
        case 3: pr = (sp >> 13) & 3; ccn = (sp >> 11) & 3; dc = sp & 0x7FF; break;
        case 4: pr = (sp >> 13) & 3; ccn = (sp >> 10) & 7; dc = sp & 0x3FF; break;
        case 5: pr = (sp >> 12) & 7; ccn = (sp >> 11) & 1; dc = sp & 0x7FF; break;
        case 6: pr = (sp >> 12) & 7; ccn = (sp >> 10) & 3; dc = sp & 0x3FF; break;
        default: pr = (sp >> 12) & 7; ccn = (sp >> 9) & 7; dc = sp & 0x1FF; break;
        }
        if (!dc) return none;
        cx = dc & 255;
        cy = dc >> 8;
        pri = k->prio[pr];
    }
    if (!pri) return none;
    uint32_t wu = 0;
    if (k->cc_en && vdp2_sprite_cc(k->cc_cond, k->cc_num, pri, sp)) wu = k->add ? 32u : k->ratio[ccn] + 1u;
    return cx | cy << 8 | (uint32_t)(16 * pri + 15) << 16 | wu << 24;
}

/* the whole table (GM_LUT_W x GM_LUT_H texels, the word's texel at index word): gm_lut_entry of
 * every word, worked out once per value of the bits above the dot code (priority and
 * colour-calculation bits, MSB: they decide the priority and the weight), the colour's place filled
 * in per word (the host's check compares it with gm_lut_entry word by word) */
static inline void gm_lut_build(const GmLutKey *k, uint32_t *lut)
{
    const uint32_t none = 15u << 16;
    int bits = k->sptype == 7 ? 9 : (k->sptype == 4 || k->sptype == 6) ? 10 : 11;   /* the dot code's */
    uint32_t n = 1u << bits;
    for (uint32_t w0 = 0; w0 < GM_LUT_W * GM_LUT_H; w0 += n) {
        uint32_t *o = lut + w0, base = gm_lut_entry(k, w0 | 1) & 0xFFFF0000u;   /* dot code 1: a sprite dot if its priority is not 0 */
        if (base == none) {
            for (uint32_t i = 0; i < n; i++) o[i] = none;
        } else if ((w0 & 0x8000) && k->spclmd) {               /* RGB words: their colour's place */
            for (uint32_t i = 0; i < n; i++) {
                uint32_t w = w0 | i;
                o[i] = base | (w & 255) | (8 + ((w >> 8) & 127)) << 8;
            }
        } else {                                               /* palette words: dot code 0 is no dot */
            o[0] = none;
            for (uint32_t i = 1; i < n; i++) o[i] = base | (i & 255) | (i >> 8) << 8;
        }
    }
}

/* rows 8-135 of the colour table: the 32768 RGB words (abgr555, as vdp2_render.c widens them) */
static inline void gm_col_rgb(uint32_t *texels)
{
    for (uint32_t w = 0; w < 32768; w++) {
        uint32_t r = w & 31, g = (w >> 5) & 31, b = (w >> 10) & 31;
        texels[w] = 0xFF000000u | (b << 3 | b >> 2) << 16 | (g << 3 | g >> 2) << 8 | (r << 3 | r >> 2);
    }
}

/* the programs' uniforms for a picture merged at os (1 or scale) with frame buffers at scale:
 * geo (pass HI), coff = the sprite's colour offset / 255 (0 when off) and 1 - add mode, lw0 / lw1 =
 * the weights of the dot under background layers 0-3 / 4, and 1 - add mode */
static inline void gm_uniforms(const MergeParams *mp, int os, int scale, float geo[4], float coff[4], float lw0[4], float lw1[4])
{
    float nadd = mp->add_mode ? 0.0f : 1.0f;
    geo[0] = 1.0f / (float)os;
    geo[1] = (float)scale / (float)os;
    geo[2] = 1.0f / ((mp->spr_half ? 1024.0f : 512.0f) * (float)scale);   /* hi-res: a frame-buffer dot is two */
    geo[3] = 1.0f / (256.0f * (float)scale);
    int co = mp->sp_coff == 1 || mp->sp_coff == 2;
    for (int i = 0; i < 3; i++) coff[i] = co ? (float)mp->coff[mp->sp_coff - 1][i] / 255.0f : 0.0f;
    coff[3] = nadd;
    float wu[5];
    for (int n = 0; n < 5; n++) wu[n] = mp->add_mode ? 32.0f : (float)((mp->layer_ratio[n] & 31) + 1);
    lw0[0] = wu[0];
    lw0[1] = wu[1];
    lw0[2] = wu[2];
    lw0[3] = wu[3];
    lw1[0] = wu[4];
    lw1[1] = nadd;
    lw1[2] = 0.0f;
    lw1[3] = 0.0f;
}

/* u_rgb.x of merge_core_hi_rgb: hi_px's test of the top dot (d.b > lo.a + 0.02) for an RGB word, when
 * RGB words are sprite dots without colour calculation; else -1 */
static inline float gm_rgb_top(const MergeParams *mp)
{
    GmLutKey k;
    gm_lut_key(mp, &k);
    if (!k.spclmd) return -1.0f;
    uint32_t e = gm_lut_entry(&k, 0x8000u);
    if ((e >> 24) != 0 || ((e >> 16) & 255u) == 15u) return -1.0f;
    return (float)((e >> 16) & 255u) / 255.0f - 0.02f;
}

/* whether merge_core_hi_plain serves the RGB words of a picture whose backgrounds' highest priority is
 * pmax (at least 1; 0: not known, or a sprite window) */
static inline int gm_plain(const MergeParams *mp, float pmax)
{
    return pmax > 0.0f && !mp->spr_half && gm_rgb_top(mp) > 0.0f && (float)(mp->rgb_sprite_prio & 7) >= pmax;
}

/* whether pass OV and merge_core_hi_over serve them instead: pmax above the sprites, and no other
 * background (p2: the second highest priority), so that under T1 there the sprite always shows */
static inline int gm_over(const MergeParams *mp, float pmax, float p2)
{
    float rp = (float)(mp->rgb_sprite_prio & 7);
    return pmax > rp && p2 <= rp && !mp->spr_half && gm_rgb_top(mp) > 0.0f;
}

#ifndef MERGE_SHADERS_AS_C
/* ---- the GLSL glue --------------------------------------------------------------------------------- */
static const char fs_mlo_glue[] =
    "precision highp float;\n"
    "uniform sampler2D u_pl;\n"
    "uniform vec4 u_lw0;\n"
    "uniform vec4 u_lw1;\n"
    "varying vec2 v_uv;\n"
    "vec4 mk4(float a, float b, float c, float d) { return vec4(a, b, c, d); }\n"
    "vec4 pl_texel(float x, float y) { return texture2DLod(u_pl, vec2((x + 0.5) / 704.0, (y + 0.5) * 0.001953125), 0.0); }\n";

static const char fs_mlo_main[] =
    "void main()\n"
    "{\n"
    "    vec2 pp = floor(v_uv);\n"
    "    gl_FragColor = lo_px(pp.x, pp.y);\n"
    "}\n";

static const char fs_mhi_glue[] =
    "precision highp float;\n"
    "uniform sampler2D u_pl;\n"
    "uniform sampler2D u_lo;\n"
    "uniform sampler2D u_fb;\n"
    "uniform sampler2D u_lut;\n"
    "uniform sampler2D u_col;\n"
    "uniform vec4 u_geo;\n"
    "uniform vec4 u_coff;\n"
    "uniform vec4 u_lw0;\n"
    "uniform vec4 u_lw1;\n"
    "varying vec2 v_uv;\n"
    "vec4 mk4(float a, float b, float c, float d) { return vec4(a, b, c, d); }\n"
    "vec4 pl_texel(float x, float y) { return texture2DLod(u_pl, vec2((x + 0.5) / 704.0, (y + 0.5) * 0.001953125), 0.0); }\n"
    "vec4 lo_texel(float x, float y) { return texture2DLod(u_lo, vec2((x + 0.5) / 704.0, (y + 0.5) * 0.00390625), 0.0); }\n"
    "vec4 fb_texel(float x, float y) { return texture2DLod(u_fb, vec2((x + 0.5) * u_geo.z, (y + 0.5) * u_geo.w), 0.0); }\n"
    "vec4 lut_texel(float x, float y) { return texture2DLod(u_lut, vec2((x + 0.5) * 0.0009765625, (y + 0.5) * 0.015625), 0.0); }\n"
    "vec4 col_texel(float r, float g)\n"
    "{\n"
    "    return texture2DLod(u_col, vec2(r * 0.99609375 + 0.001953125, (g * 255.0 + 0.5) / 136.0), 0.0);\n"
    "}\n";

static const char fs_mhi_main[] =
    "void main()\n"
    "{\n"
    "    vec2 op = floor(v_uv);\n"
    "    gl_FragColor = hi_px(op.x, op.y);\n"
    "}\n";

/* t21 (merge_vary=1): the reads every dot makes first at its own place (pass LO: T1 and T2; pass HI:
 * the LO target and the frame buffer) at coordinates the vertex program gives, read at the start
 * of main without computing them (the GPU fetches them before the program runs); pl_texel /
 * lo_texel / fb_texel then return them (the cores call them only there with those places). The
 * coordinates are texel centres at the dots' centres: LO's T1 / T2 at (x + 1/2) / 704, (y + 1/2) /
 * 512 and (y + 256 + 1/2) / 512; HI's LO texel floor((o + 1/2) / os) = floor(o / os) for os 1 or 2,
 * its frame-buffer dot o * scale / os + 1/2 (u_vgeo = u_geo) */
static const char vs_mlo_vary[] =
    "attribute vec2 a_xy;\n"
    "attribute vec2 a_uv;\n"
    "varying vec2 v_uv;\n"
    "varying vec2 v_t1;\n"
    "varying vec2 v_t2;\n"
    "void main()\n"
    "{\n"
    "    v_uv = a_uv;\n"
    "    v_t1 = vec2(a_uv.x * 0.0014204545454545455, a_uv.y * 0.001953125);\n"
    "    v_t2 = vec2(a_uv.x * 0.0014204545454545455, (a_uv.y + 256.0) * 0.001953125);\n"
    "    gl_Position = vec4(a_xy.x, a_xy.y, 0.0, 1.0);\n"
    "}\n";
static const char fs_mlo_glue_vary[] =
    "precision highp float;\n"
    "uniform sampler2D u_pl;\n"
    "uniform vec4 u_lw0;\n"
    "uniform vec4 u_lw1;\n"
    "varying vec2 v_uv;\n"
    "varying vec2 v_t1;\n"
    "varying vec2 v_t2;\n"
    "vec4 g_t1;\n"
    "vec4 g_t2;\n"
    "vec4 mk4(float a, float b, float c, float d) { return vec4(a, b, c, d); }\n"
    "vec4 pl_texel(float x, float y) { return y > 255.5 ? g_t2 : g_t1; }\n";
static const char fs_mlo_main_vary[] =
    "void main()\n"
    "{\n"
    "    g_t1 = texture2D(u_pl, v_t1);\n"
    "    g_t2 = texture2D(u_pl, v_t2);\n"
    "    vec2 pp = floor(v_uv);\n"
    "    gl_FragColor = lo_px(pp.x, pp.y);\n"
    "}\n";
static const char vs_mhi_vary[] =
    "attribute vec2 a_xy;\n"
    "attribute vec2 a_uv;\n"
    "uniform vec4 u_vgeo;\n"
    "varying vec2 v_uv;\n"
    "varying vec2 v_lo;\n"
    "varying vec2 v_fbc;\n"
    "void main()\n"
    "{\n"
    "    v_uv = a_uv;\n"
    "    v_lo = vec2(a_uv.x * u_vgeo.x * 0.0014204545454545455, a_uv.y * u_vgeo.x * 0.00390625);\n"
    "    float hb = 0.5 * (u_vgeo.y - 1.0);\n"
    "    v_fbc = vec2((a_uv.x * u_vgeo.y - hb) * u_vgeo.z, (a_uv.y * u_vgeo.y - hb) * u_vgeo.w);\n"
    "    gl_Position = vec4(a_xy.x, a_xy.y, 0.0, 1.0);\n"
    "}\n";
static const char fs_mhi_glue_vary[] =
    "precision highp float;\n"
    "uniform sampler2D u_pl;\n"
    "uniform sampler2D u_lo;\n"
    "uniform sampler2D u_fb;\n"
    "uniform sampler2D u_lut;\n"
    "uniform sampler2D u_col;\n"
    "uniform vec4 u_geo;\n"
    "uniform vec4 u_coff;\n"
    "uniform vec4 u_lw0;\n"
    "uniform vec4 u_lw1;\n"
    "varying vec2 v_uv;\n"
    "varying vec2 v_lo;\n"
    "varying vec2 v_fbc;\n"
    "vec4 g_lo;\n"
    "vec4 g_fb;\n"
    "vec4 mk4(float a, float b, float c, float d) { return vec4(a, b, c, d); }\n"
    "vec4 pl_texel(float x, float y) { return texture2DLod(u_pl, vec2((x + 0.5) / 704.0, (y + 0.5) * 0.001953125), 0.0); }\n"
    "vec4 lo_texel(float x, float y) { return g_lo; }\n"
    "vec4 fb_texel(float x, float y) { return g_fb; }\n"
    "vec4 lut_texel(float x, float y) { return texture2DLod(u_lut, vec2((x + 0.5) * 0.0009765625, (y + 0.5) * 0.015625), 0.0); }\n"
    "vec4 col_texel(float r, float g)\n"
    "{\n"
    "    return texture2DLod(u_col, vec2(r * 0.99609375 + 0.001953125, (g * 255.0 + 0.5) / 136.0), 0.0);\n"
    "}\n";
static const char fs_mhi_main_vary[] =
    "void main()\n"
    "{\n"
    "    g_lo = texture2D(u_lo, v_lo);\n"
    "    g_fb = texture2D(u_fb, v_fbc);\n"
    "    vec2 op = floor(v_uv);\n"
    "    gl_FragColor = hi_px(op.x, op.y);\n"
    "}\n";

/* t23 (vdp2_fused=1): the planes packed by "vdp2 cells T12" (gpu_unpack.h), read through pk_t1 /
 * pk_t2: the decode table (u_pkl, 2048 x 16: the colour RAM with each position's colour offset,
 * meta byte and priority, t25) and the line table (u_vline, its back screen colour) */
static const char fs_pk_glue[] =
    "uniform sampler2D u_pkl;\n"
    "uniform sampler2D u_vline;\n"
    /* t25: the decode table (gpu_unpack.h pk_lut_build): entry i of row r */
    "vec4 pk_lut(float i, float r) { return floor(texture2DLod(u_pkl, vec2((i + 0.5) * 0.00048828125, (r + 0.5) * 0.0625), 0.0) * 255.0 + 0.5); }\n"
    "vec4 pk_back(float y) { return floor(texture2DLod(u_vline, vec2(0.078125, (y + 0.5) * 0.00390625), 0.0) * 255.0 + 0.5); }\n";
/* pl_texel of packed planes. Pass LO reads T1 and T2 of its own dot only (rows y and y + 256): both
 * decoded once at the start of main from the dot's packed texel (g_d1, g_d2; a decoder per call
 * site made the program 376 instructions); pass HI reads T1 only (rows below 256), decoded where it
 * is needed */
static const char fs_pk_pl_lo[] =
    "vec4 g_d1;\n"
    "vec4 g_d2;\n"
    "vec4 pl_texel(float x, float y) { return y > 255.5 ? g_d2 : g_d1; }\n";
static const char fs_pk_pl_hi[] =
    "vec4 pl_texel(float x, float y)\n"
    "{\n"
    "    vec4 w = floor(texture2DLod(u_pl, vec2((x + 0.5) / 704.0, (y + 0.5) * 0.001953125), 0.0) * 255.0 + 0.5);\n"
    "    return pk_t1(w, y) / 255.0;\n"
    "}\n";
static const char fs_mlo_main_pk[] =
    "void main()\n"
    "{\n"
    "    vec2 pp = floor(v_uv);\n"
    "    vec4 w = floor(texture2DLod(u_pl, vec2((pp.x + 0.5) / 704.0, (pp.y + 0.5) * 0.001953125), 0.0) * 255.0 + 0.5);\n"
    "    g_d1 = pk_t1(w, pp.y) / 255.0;\n"
    "    g_d2 = pk_t2(w, pp.y) / 255.0;\n"
    "    gl_FragColor = lo_px(pp.x, pp.y);\n"
    "}\n";
/* the glue of the packed programs without pl_texel (it follows the decoder) */
static const char fs_mlo_glue_pk[] =
    "precision highp float;\n"
    "uniform sampler2D u_pl;\n"
    "uniform vec4 u_lw0;\n"
    "uniform vec4 u_lw1;\n"
    "varying vec2 v_uv;\n"
    "vec4 mk4(float a, float b, float c, float d) { return vec4(a, b, c, d); }\n";
static const char fs_mlo_glue_pk_vary[] =
    "precision highp float;\n"
    "uniform sampler2D u_pl;\n"
    "uniform vec4 u_lw0;\n"
    "uniform vec4 u_lw1;\n"
    "varying vec2 v_uv;\n"
    "varying vec2 v_t1;\n"
    "varying vec2 v_t2;\n"
    "vec4 g_t1;\n"
    "vec4 mk4(float a, float b, float c, float d) { return vec4(a, b, c, d); }\n";
static const char fs_mlo_main_pk_vary[] =
    "void main()\n"
    "{\n"
    "    g_t1 = texture2D(u_pl, v_t1);\n"
    "    vec2 pp = floor(v_uv);\n"
    "    vec4 w = floor(g_t1 * 255.0 + 0.5);\n"
    "    g_d1 = pk_t1(w, pp.y) / 255.0;\n"
    "    g_d2 = pk_t2(w, pp.y) / 255.0;\n"
    "    gl_FragColor = lo_px(pp.x, pp.y);\n"
    "}\n";
static const char fs_mhi_glue_pk[] =
    "precision highp float;\n"
    "uniform sampler2D u_pl;\n"
    "uniform sampler2D u_lo;\n"
    "uniform sampler2D u_fb;\n"
    "uniform sampler2D u_lut;\n"
    "uniform sampler2D u_col;\n"
    "uniform vec4 u_geo;\n"
    "uniform vec4 u_coff;\n"
    "uniform vec4 u_lw0;\n"
    "uniform vec4 u_lw1;\n"
    "varying vec2 v_uv;\n"
    "vec4 mk4(float a, float b, float c, float d) { return vec4(a, b, c, d); }\n"
    "vec4 lo_texel(float x, float y) { return texture2DLod(u_lo, vec2((x + 0.5) / 704.0, (y + 0.5) * 0.00390625), 0.0); }\n"
    "vec4 fb_texel(float x, float y) { return texture2DLod(u_fb, vec2((x + 0.5) * u_geo.z, (y + 0.5) * u_geo.w), 0.0); }\n"
    "vec4 lut_texel(float x, float y) { return texture2DLod(u_lut, vec2((x + 0.5) * 0.0009765625, (y + 0.5) * 0.015625), 0.0); }\n"
    "vec4 col_texel(float r, float g)\n"
    "{\n"
    "    return texture2DLod(u_col, vec2(r * 0.99609375 + 0.001953125, (g * 255.0 + 0.5) / 136.0), 0.0);\n"
    "}\n";
static const char fs_mhi_glue_pk_vary[] =
    "precision highp float;\n"
    "uniform sampler2D u_pl;\n"
    "uniform sampler2D u_lo;\n"
    "uniform sampler2D u_fb;\n"
    "uniform sampler2D u_lut;\n"
    "uniform sampler2D u_col;\n"
    "uniform vec4 u_geo;\n"
    "uniform vec4 u_coff;\n"
    "uniform vec4 u_lw0;\n"
    "uniform vec4 u_lw1;\n"
    "varying vec2 v_uv;\n"
    "varying vec2 v_lo;\n"
    "varying vec2 v_fbc;\n"
    "vec4 g_lo;\n"
    "vec4 g_fb;\n"
    "vec4 mk4(float a, float b, float c, float d) { return vec4(a, b, c, d); }\n"
    "vec4 lo_texel(float x, float y) { return g_lo; }\n"
    "vec4 fb_texel(float x, float y) { return g_fb; }\n"
    "vec4 lut_texel(float x, float y) { return texture2DLod(u_lut, vec2((x + 0.5) * 0.0009765625, (y + 0.5) * 0.015625), 0.0); }\n"
    "vec4 col_texel(float r, float g)\n"
    "{\n"
    "    return texture2DLod(u_col, vec2(r * 0.99609375 + 0.001953125, (g * 255.0 + 0.5) / 136.0), 0.0);\n"
    "}\n";

/* t26 (merge_one=1): passes LO and HI as one program at polygon_scale=1 with packed planes
 * (vdp2_fused=1) and the first reads by varyings: per dot the packed texel and the frame buffer are
 * read, T1 and T2 decoded, lo_px worked out and kept as pass LO's target would keep it (its bytes:
 * lo_px writes byte + 0.25 / 255 everywhere, which the RGBA8 target stores as that byte whether it
 * rounds or truncates, and pass HI read back as byte / 255; here floor(v * 255) / 255 gives the same
 * bytes), then hi_px on it. The same output as the two passes, without the LO target's scene and
 * its write and read of every dot (test 22: pass LO 8.4 ms, pass HI 2.9 ms in play). os = 1:
 * pass HI's frame-buffer dot is the picture dot. */
static const char vs_mone_vary[] =
    "attribute vec2 a_xy;\n"
    "attribute vec2 a_uv;\n"
    "uniform vec4 u_vgeo;\n"
    "varying vec2 v_uv;\n"
    "varying vec2 v_t1;\n"
    "varying vec2 v_fbc;\n"
    "void main()\n"
    "{\n"
    "    v_uv = a_uv;\n"
    "    v_t1 = vec2(a_uv.x * 0.0014204545454545455, a_uv.y * 0.001953125);\n"
    "    float hb = 0.5 * (u_vgeo.y - 1.0);\n"
    "    v_fbc = vec2((a_uv.x * u_vgeo.y - hb) * u_vgeo.z, (a_uv.y * u_vgeo.y - hb) * u_vgeo.w);\n"
    "    gl_Position = vec4(a_xy.x, a_xy.y, 0.0, 1.0);\n"
    "}\n";
static const char fs_mone_glue[] =
    "precision highp float;\n"
    "uniform sampler2D u_pl;\n"
    "uniform sampler2D u_fb;\n"
    "uniform sampler2D u_lut;\n"
    "uniform sampler2D u_col;\n"
    "uniform vec4 u_geo;\n"
    "uniform vec4 u_coff;\n"
    "uniform vec4 u_lw0;\n"
    "uniform vec4 u_lw1;\n"
    "varying vec2 v_uv;\n"
    "varying vec2 v_t1;\n"
    "varying vec2 v_fbc;\n"
    "vec4 g_t1;\n"
    "vec4 g_fb;\n"
    "vec4 g_lo;\n"
    "vec4 mk4(float a, float b, float c, float d) { return vec4(a, b, c, d); }\n"
    "vec4 lo_texel(float x, float y) { return g_lo; }\n"
    "vec4 fb_texel(float x, float y) { return g_fb; }\n"
    "vec4 lut_texel(float x, float y) { return texture2DLod(u_lut, vec2((x + 0.5) * 0.0009765625, (y + 0.5) * 0.015625), 0.0); }\n"
    "vec4 col_texel(float r, float g)\n"
    "{\n"
    "    return texture2DLod(u_col, vec2(r * 0.99609375 + 0.001953125, (g * 255.0 + 0.5) / 136.0), 0.0);\n"
    "}\n";
static const char fs_mone_main[] =
    "void main()\n"
    "{\n"
    "    g_t1 = texture2D(u_pl, v_t1);\n"
    "    g_fb = texture2D(u_fb, v_fbc);\n"
    "    vec2 pp = floor(v_uv);\n"
    "    vec4 w = floor(g_t1 * 255.0 + 0.5);\n"
    "    g_d1 = pk_t1(w, pp.y) / 255.0;\n"
    "    g_d2 = pk_t2(w, pp.y) / 255.0;\n"
    "    g_lo = floor(lo_px(pp.x, pp.y) * 255.0) / 255.0;\n"
    "    gl_FragColor = hi_px(pp.x, pp.y);\n"
    "}\n";

/* t28 (vdp2_hide=1, gpu.c): "merge hide", drawn into the merge target before "merge in one pass" with
 * the depth buffer written (polygon_scale=1: a picture dot is its frame-buffer dot, os = 1). Where the
 * sprite dot has no colour calculation and a priority of at least u_hp.x (the picture's highest
 * background priority, 1 at least) it writes what pass HI makes of it there whatever T1 is: the
 * colour of the sprite dot with the sprite's colour offset, clamped (hi_px's return for d.a = 0);
 * elsewhere nothing (discard: the merge draws the dot). Vertex program vs_simple. */
static const char fs_merge_hide[] =
    "precision highp float;\n"
    "uniform sampler2D u_fb;\n"
    "uniform sampler2D u_lut;\n"
    "uniform sampler2D u_col;\n"
    "uniform vec4 u_geo;\n"
    "uniform vec4 u_coff;\n"
    "uniform vec4 u_hp;\n"
    "varying vec2 v_uv;\n"
    "void main()\n"
    "{\n"
    "    vec2 pp = floor(v_uv);\n"
    "    vec4 fw = texture2DLod(u_fb, vec2((pp.x + 0.5) * u_geo.z, (pp.y + 0.5) * u_geo.w), 0.0);\n"
    "    if (max(max(fw.r, fw.g), max(fw.b, fw.a * 0.11811)) < 0.0294118) discard;\n"
    "    float r5 = floor(fw.r * 31.875 + 0.0625);\n"
    "    float g5 = floor(fw.g * 31.875 + 0.0625);\n"
    "    float b5 = floor(fw.b * 31.875 + 0.0625);\n"
    "    float msb = fw.a > 0.25 ? 32.0 : 0.0;\n"
    "    vec4 d = texture2DLod(u_lut, vec2((r5 + g5 * 32.0 + 0.5) * 0.0009765625, (b5 + msb + 0.5) * 0.015625), 0.0);\n"
    "    if (d.a > 0.002 || floor(floor(d.b * 255.0 + 0.5) * 0.0625) < u_hp.x - 0.5) discard;\n"
    "    vec4 sc = texture2DLod(u_col, vec2(d.r * 0.99609375 + 0.001953125, (d.g * 255.0 + 0.5) / 136.0), 0.0);\n"
    "    gl_FragColor = vec4(clamp(sc.r + u_coff.x, 0.0, 1.0) + 0.00098, clamp(sc.g + u_coff.y, 0.0, 1.0) + 0.00098,\n"
    "                        clamp(sc.b + u_coff.z, 0.0, 1.0) + 0.00098, 1.0);\n"
    "}\n";

/* t48: the mains of "merge hi" with merge_core_hi_rgb */
static const char fs_mhi_main_rgb[] =
    "void main()\n"
    "{\n"
    "    vec2 op = floor(v_uv);\n"
    "    gl_FragColor = hi_px_rgb(op.x, op.y);\n"
    "}\n";
static const char fs_mhi_main_vary_rgb[] =
    "void main()\n"
    "{\n"
    "    g_lo = texture2D(u_lo, v_lo);\n"
    "    g_fb = texture2D(u_fb, v_fbc);\n"
    "    vec2 op = floor(v_uv);\n"
    "    gl_FragColor = hi_px_rgb(op.x, op.y);\n"
    "}\n";

/* append a stringified core, one statement per line (error messages get useful line numbers) */
/* t52: vs_mhi_vary for the fragment programs that do not use v_uv. vitaGL pairs the varyings of the two
 * shaders by their place, not their name: both must declare the same ones in the same order
 * (work/t51/vary.c). With vs_mhi_vary, v_lo got the dots' numbers and v_fbc the LO target's
 * coordinates (test 46: sprites 704 / 512 too wide, backgrounds black) */
static const char vs_mhi_plain[] =
    "attribute vec2 a_xy;\n"
    "attribute vec2 a_uv;\n"
    "uniform vec4 u_vgeo;\n"
    "varying vec2 v_lo;\n"
    "varying vec2 v_fbc;\n"
    "void main()\n"
    "{\n"
    "    v_lo = vec2(a_uv.x * u_vgeo.x * 0.0014204545454545455, a_uv.y * u_vgeo.x * 0.00390625);\n"
    "    float hb = 0.5 * (u_vgeo.y - 1.0);\n"
    "    v_fbc = vec2((a_uv.x * u_vgeo.y - hb) * u_vgeo.z, (a_uv.y * u_vgeo.y - hb) * u_vgeo.w);\n"
    "    gl_Position = vec4(a_xy.x, a_xy.y, 0.0, 1.0);\n"
    "}\n";
/* t50: "merge hi" with merge_core_hi_plain alone (vertex program vs_mhi_plain) */
static const char fs_mhi_plain_glue[] =
    "precision highp float;\n"
    "uniform sampler2D u_lo;\n"
    "uniform sampler2D u_fb;\n"
    "uniform vec4 u_coff;\n"
    "varying vec2 v_lo;\n"
    "varying vec2 v_fbc;\n"
    "const vec4 u_geo = vec4(1.0, 1.0, 1.0, 1.0);\n"
    "vec4 g_lo;\n"
    "vec4 g_fb;\n"
    "vec4 mk4(float a, float b, float c, float d) { return vec4(a, b, c, d); }\n"
    "vec4 lo_texel(float x, float y) { return g_lo; }\n"
    "vec4 fb_texel(float x, float y) { return g_fb; }\n";
static const char fs_mhi_plain_main[] =
    "void main()\n"
    "{\n"
    "    g_lo = texture2D(u_lo, v_lo);\n"
    "    g_fb = texture2D(u_fb, v_fbc);\n"
    "    gl_FragColor = hi_px_plain(0.0, 0.0);\n"
    "}\n";
/* t51: "merge over" (vertex program vs_mlo_vary, packed planes) and "merge hi" under a layer */
static const char fs_mov_glue[] = "uniform vec4 u_ov;\n";
static const char fs_mov_main[] =
    "void main()\n"
    "{\n"
    "    g_t1 = texture2D(u_pl, v_t1);\n"
    "    vec2 pp = floor(v_uv);\n"
    "    g_d1 = pk_t1(floor(g_t1 * 255.0 + 0.5), pp.y) / 255.0;\n"
    "    gl_FragColor = ov_px(pp.x, pp.y);\n"
    "}\n";
static const char fs_mhi_over_glue[] =
    "uniform sampler2D u_ovt;\n"
    "vec4 g_ov;\n"
    "vec4 ov_texel(float x, float y) { return g_ov; }\n";
static const char fs_mhi_over_main[] =
    "void main()\n"
    "{\n"
    "    g_lo = texture2D(u_lo, v_lo);\n"
    "    g_ov = texture2D(u_ovt, v_lo);\n"
    "    g_fb = texture2D(u_fb, v_fbc);\n"
    "    gl_FragColor = hi_px_over(0.0, 0.0);\n"
    "}\n";
static inline void gm_cat_core(char *buf, size_t n, const char *core)
{
    size_t k = strlen(buf);
    for (const char *p = core; *p && k + 2 < n; p++) {
        buf[k++] = *p;
        if (*p == ';' || *p == '{' || *p == '}') buf[k++] = '\n';
    }
    if (k + 1 < n) buf[k++] = '\n';
    buf[k] = 0;
}

/* the fragment shader of program k: 0 = "merge lo", 1 = "merge hi", with the first reads through
 * varyings when vary (vertex programs vs_mlo_vary / vs_mhi_vary, else vs_simple). Returns its length
 * (0 when buf is too small). */
static inline size_t gm_fs_source(int k, int vary, int packed, char *buf, size_t n);
/* the fused program (merge_one): glue, the decoder, both cores, its main */
static inline size_t gm_fs_source_one(char *buf, size_t n)
{
    if (n < 2) return 0;
    snprintf(buf, n, "%s%s", fs_mone_glue, fs_pk_glue);
    gm_cat_core(buf, n, unpack_core);
    snprintf(buf + strlen(buf), n - strlen(buf), "%s", fs_pk_pl_lo);
    gm_cat_core(buf, n, merge_core_common);
    gm_cat_core(buf, n, merge_core_lo);
    gm_cat_core(buf, n, merge_core_hi);
    snprintf(buf + strlen(buf), n - strlen(buf), "%s", fs_mone_main);
    size_t len = strlen(buf);
    return len + 1 < n ? len : 0;
}
static inline size_t gm_fs_source_plain(char *buf, size_t n)
{
    if (n < 2) return 0;
    snprintf(buf, n, "%s", fs_mhi_plain_glue);
    gm_cat_core(buf, n, merge_core_hi_plain);
    snprintf(buf + strlen(buf), n - strlen(buf), "%s", fs_mhi_plain_main);
    size_t len = strlen(buf);
    return len + 1 < n ? len : 0;
}

/* t51: k = 0 "merge over", 1 "merge hi" under a layer */
static inline size_t gm_fs_source_over(int k, char *buf, size_t n)
{
    if (n < 2) return 0;
    if (k) {
        snprintf(buf, n, "%s%s", fs_mhi_plain_glue, fs_mhi_over_glue);
        gm_cat_core(buf, n, merge_core_hi_over);
    } else {
        snprintf(buf, n, "%s%s%s", fs_mlo_glue_pk_vary, fs_mov_glue, fs_pk_glue);
        gm_cat_core(buf, n, unpack_core);
        snprintf(buf + strlen(buf), n - strlen(buf), "%s", fs_pk_pl_lo);
        gm_cat_core(buf, n, merge_core_common);
        gm_cat_core(buf, n, merge_core_ov);
    }
    snprintf(buf + strlen(buf), n - strlen(buf), "%s", k ? fs_mhi_over_main : fs_mov_main);
    size_t len = strlen(buf);
    return len + 1 < n ? len : 0;
}

/* t53 (polygon_scale=1): the merge in one pass for the pictures gm_plain (over = 0) or gm_over (1) serves:
 * merge_core_hi_plain / merge_core_hi_over, whose LO and OV texels are worked out where they are asked for
 * (kept to bytes, as their targets would). So a dot decodes what shows there: nothing of the
 * backgrounds under a sprite on top, T1 alone under a see-through layer, T1 and T2 where there is no sprite
 * ("merge in one pass" decodes both for every dot). Vertex program vs_mone_vary; the same picture. */
static const char fs_mone_short_glue[] =
    "precision highp float;\n"
    "uniform sampler2D u_pl;\n"
    "uniform sampler2D u_fb;\n"
    "uniform vec4 u_coff;\n"
    "uniform vec4 u_lw0;\n"
    "uniform vec4 u_lw1;\n"
    "uniform vec4 u_ov;\n"
    "varying vec2 v_uv;\n"
    "varying vec2 v_t1;\n"
    "varying vec2 v_fbc;\n"
    "const vec4 u_geo = vec4(1.0, 1.0, 1.0, 1.0);\n"
    "vec4 g_w;\n"
    "vec4 g_fb;\n"
    "vec4 mk4(float a, float b, float c, float d) { return vec4(a, b, c, d); }\n"
    "vec4 fb_texel(float x, float y) { return g_fb; }\n";
static const char fs_mone_short_lo[] =
    "vec4 lo_texel(float x, float y)\n"
    "{\n"
    "    g_d1 = pk_t1(g_w, y) / 255.0;\n"
    "    g_d2 = pk_t2(g_w, y) / 255.0;\n"
    "    return floor(lo_px(x, y) * 255.0) / 255.0;\n"
    "}\n";
static const char fs_mone_short_ov[] =
    "vec4 ov_texel(float x, float y)\n"
    "{\n"
    "    g_d1 = pk_t1(g_w, y) / 255.0;\n"
    "    return floor(ov_px(x, y) * 255.0) / 255.0;\n"
    "}\n";
static inline size_t gm_fs_source_one_short(int over, char *buf, size_t n)
{
    if (n < 2) return 0;
    snprintf(buf, n, "%s%s", fs_mone_short_glue, fs_pk_glue);
    gm_cat_core(buf, n, unpack_core);
    snprintf(buf + strlen(buf), n - strlen(buf), "%s", fs_pk_pl_lo);
    gm_cat_core(buf, n, merge_core_common);
    gm_cat_core(buf, n, merge_core_lo);
    snprintf(buf + strlen(buf), n - strlen(buf), "%s", fs_mone_short_lo);
    if (over) {
        gm_cat_core(buf, n, merge_core_ov);
        snprintf(buf + strlen(buf), n - strlen(buf), "%s", fs_mone_short_ov);
    }
    gm_cat_core(buf, n, over ? merge_core_hi_over : merge_core_hi_plain);
    snprintf(buf + strlen(buf), n - strlen(buf),
             "void main()\n"
             "{\n"
             "    g_w = floor(texture2D(u_pl, v_t1) * 255.0 + 0.5);\n"
             "    g_fb = texture2D(u_fb, v_fbc);\n"
             "    vec2 pp = floor(v_uv);\n"
             "    gl_FragColor = %s(pp.x, pp.y);\n"
             "}\n", over ? "hi_px_over" : "hi_px_plain");
    size_t len = strlen(buf);
    return len + 1 < n ? len : 0;
}

/* t48: k = 2: "merge hi" with the short way of merge_core_hi_rgb (its uniform u_rgb) */
static inline size_t gm_fs_source(int k, int vary, int packed, char *buf, size_t n)
{
    int rgb = k == 2;
    if (n < 2) return 0;
    if (packed) {
        /* glue, the decoder's glue and the decoder (gpu_unpack.h), pl_texel through it */
        snprintf(buf, n, "%s%s", vary ? (k ? fs_mhi_glue_pk_vary : fs_mlo_glue_pk_vary) : (k ? fs_mhi_glue_pk : fs_mlo_glue_pk), fs_pk_glue);
        gm_cat_core(buf, n, unpack_core);
        snprintf(buf + strlen(buf), n - strlen(buf), "%s", k ? fs_pk_pl_hi : fs_pk_pl_lo);
    } else {
        snprintf(buf, n, "%s", vary ? (k ? fs_mhi_glue_vary : fs_mlo_glue_vary) : (k ? fs_mhi_glue : fs_mlo_glue));
    }
    gm_cat_core(buf, n, merge_core_common);
    gm_cat_core(buf, n, k ? merge_core_hi : merge_core_lo);
    if (rgb) {
        snprintf(buf + strlen(buf), n - strlen(buf), "uniform vec4 u_rgb;\n");
        gm_cat_core(buf, n, merge_core_hi_rgb);
    }
    snprintf(buf + strlen(buf), n - strlen(buf), "%s",
             rgb ? (vary ? fs_mhi_main_vary_rgb : fs_mhi_main_rgb) : vary ? (k ? fs_mhi_main_vary : (packed ? fs_mlo_main_pk_vary : fs_mlo_main_vary))
                  : (k ? fs_mhi_main : (packed ? fs_mlo_main_pk : fs_mlo_main)));
    size_t len = strlen(buf);
    return len + 1 < n ? len : 0;
}
#endif

#endif
