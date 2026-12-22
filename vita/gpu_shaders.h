/* GLSL sources of the vitaGL renderer (vita/gpu.c). Included by gpu.c only.
 *
 * vitaGL turns GLSL into Cg with macros (glsl_utils.c), which shapes how these are written:
 *   - "s", "t", "ss", "tt", "sampler", "matrix" are macros there: never used as names;
 *   - mod() becomes fmod(): only used on non-negative values, where both agree;
 *   - no integer bit operations: words are floats (exact up to 2^24) and bits are taken with
 *     floor(x / 2^n) and mod(x, 2^m);
 *   - one-argument vector constructors (vec2(x)) are avoided (Cg does not take them everywhere);
 *   - texture fetches inside loops use texture2DLod (explicit level, nothing depends on
 *     derivatives in divergent flow).
 * Bytes read from RGBA8 textures are floor(c * 255 + 0.5); integers written to RGBA8 targets are
 * (n + 0.25) / 255, which gives n whether the output conversion rounds or truncates.
 */
#ifndef VITA_GPU_SHADERS_H
#define VITA_GPU_SHADERS_H

/* The VDP1 frame-buffer targets (both modes; gpu.h): a 16-bit word w is stored as
 *   R = 8 (w & 31) + GPU_ENC_O, G = 8 ((w >> 5) & 31) + GPU_ENC_O, B = 8 ((w >> 10) & 31) + GPU_ENC_O,
 *   A = GPU_ENC_A when w has the MSB, else 0,
 * and read back as floor(c / 8) per channel, MSB = A >= 64. Palette words (MSB 0) are their 15 bits
 * split the same way, losslessly. The fast mode draws half-transparency, shadow and MON with the
 * fixed-function blend on these bytes (gpu.c, flush_fast), the MSB being the destination alpha:
 *   half-transparency  RGB = S (1 - Ad) + D Ad, A = the source's: about (S + D) / 2 over an MSB word
 *                      (Ad = 128 / 255), S over any other;
 *   shadow             RGB = GPU_ENC_K Ad + D (1 - Ad), A kept: about D / 2 over an MSB word;
 *   MON                A = GPU_ENC_A only.
 * The 8-bit result keeps the half step the Saturn's (d + s) >> 1 drops; since nested truncated
 * halvings equal one truncation at the end, the decode stays right as long as the offset plus the
 * blend's error stays inside the remaining fraction. GPU_ENC_O = 1, GPU_ENC_K = 1 make a single
 * operation on any word decode exactly as the Saturn's per-channel (d + s) >> 1 and d >> 1 for every
 * blend precision modelled (real result rounded or truncated, per-product rounding or truncation,
 * division by 256 instead of 255, the shader's +0.25 kept: work/vdp2gpu/blend/model.c), and two
 * stacked half-transparencies too when the real result is rounded or truncated; three stacked are
 * one step off in 12% (rounded) / 1.3% (truncated) of random cases. */
#define GPU_ENC_O 1
#define GPU_ENC_K 1
#define GPU_ENC_A 128
#define GPU_STR_(x) #x
#define GPU_STR(x) GPU_STR_(x)
/* GLSL: the bytes of a word's channels c (0..31) and MSB m (0 / 1) as a colour (the +0.25 as above) */
#define GPU_GLSL_ENC                                                                               \
    "vec4 enc_word(vec3 c, float m)\n"                                                             \
    "{\n"                                                                                          \
    "    return vec4((c * 8.0 + vec3(" GPU_STR(GPU_ENC_O) ".25, " GPU_STR(GPU_ENC_O) ".25, "         \
    GPU_STR(GPU_ENC_O) ".25)) / 255.0, (m * " GPU_STR(GPU_ENC_A) ".0 + 0.25) / 255.0);\n"           \
    "}\n"

/* the Gouraud of the VDP1 fast programs: per channel the four coefficients c0 - 16, cu, cv, cuv
 * (bilinear in u, v), integers that came through interpolation (rounded: on the Vita a constant
 * comes out of interpolation up to ~2^-16 of itself off, test-10 captures); the three channels'
 * values at bs = (1, u, v, u v), truncated towards 0 as the software's stepping does */
#define GPU_GLSL_GOUR                                                                              \
    "vec3 gouraud3(vec4 r, vec4 g, vec4 b, vec4 bs)\n"                                             \
    "{\n"                                                                                          \
    "    vec4 h = vec4(0.5, 0.5, 0.5, 0.5);\n"                                                     \
    "    vec3 gv = vec3(dot(floor(r + h), bs), dot(floor(g + h), bs), dot(floor(b + h), bs));\n"   \
    "    return sign(gv) * floor(abs(gv) + vec3(0.000244, 0.000244, 0.000244));\n"                 \
    "}\n"

/* ---- shared by the simple passes (erase, copy, merge, final picture) ------------------------- */
static const char vs_simple[] =
    "attribute vec2 a_xy;\n"
    "attribute vec2 a_uv;\n"
    "varying vec2 v_uv;\n"
    "void main()\n"
    "{\n"
    "    v_uv = a_uv;\n"
    "    gl_Position = vec4(a_xy.x, a_xy.y, 0.0, 1.0);\n"
    "}\n";

/* erase: a solid word */
static const char fs_fill[] =
    "precision highp float;\n"
    "uniform vec4 u_color;\n"
    "varying vec2 v_uv;\n"
    "void main()\n"
    "{\n"
    "    gl_FragColor = u_color;\n"
    "}\n";

/* a texture copied texel for texel (v_uv lands on texel centres), also the final picture */
static const char fs_copy[] =
    "precision highp float;\n"
    "uniform sampler2D u_src;\n"
    "varying vec2 v_uv;\n"
    "void main()\n"
    "{\n"
    "    gl_FragColor = texture2D(u_src, v_uv);\n"
    "}\n";

/* ---- VDP1 ------------------------------------------------------------------------------------------
 * One bounding rectangle per command (Saturn pixel edges, clipped on the CPU); every attribute but
 * a_pos.xy is the same on the four corners, so the varyings are constants (rounded before use: the
 * interpolation of a constant may be a hair off).
 *   a_pos   edge x, edge y of this corner; nl (lines the software draws), ngeom (rows they span)
 *   a_ab    A.x A.y B.x B.y     a_cd   C.x C.y D.x D.y      (pixel centres, integers)
 *   a_tex   atlas x, atlas y, tw, th
 *   a_mode  colr, kind, flip x, flip y
 *   a_flags colour calculation & 3, Gouraud, mesh, MON
 *   a_gour  the four Gouraud words (A B C D)
 *   a_clip  user clipping x1 y1 x2 y2      a_sclip  system clipping x2 y2, user clip mode
 *           (0 off, 1 draw inside, 2 draw outside), axis-aligned rectangle (1)
 */
static const char vs_vdp1[] =
    "attribute vec4 a_pos;\n"
    "attribute vec4 a_ab;\n"
    "attribute vec4 a_cd;\n"
    "attribute vec4 a_tex;\n"
    "attribute vec4 a_mode;\n"
    "attribute vec4 a_flags;\n"
    "attribute vec4 a_gour;\n"
    "attribute vec4 a_clip;\n"
    "attribute vec4 a_sclip;\n"
    "varying vec4 v_pos;\n"
    "varying vec4 v_ab;\n"
    "varying vec4 v_cd;\n"
    "varying vec4 v_tex;\n"
    "varying vec4 v_mode;\n"
    "varying vec4 v_flags;\n"
    "varying vec4 v_gour;\n"
    "varying vec4 v_clip;\n"
    "varying vec4 v_sclip;\n"
    "void main()\n"
    "{\n"
    "    v_pos = a_pos;\n"
    "    v_ab = a_ab;\n"
    "    v_cd = a_cd;\n"
    "    v_tex = a_tex;\n"
    "    v_mode = a_mode;\n"
    "    v_flags = a_flags;\n"
    "    v_gour = a_gour;\n"
    "    v_clip = a_clip;\n"
    "    v_sclip = a_sclip;\n"
    "    gl_Position = vec4(a_pos.x / 256.0 - 1.0, a_pos.y / 128.0 - 1.0, 0.0, 1.0);\n"
    "}\n";

/* the common part of the VDP1 fragment shader; followed by fs_vdp1_nodst or fs_vdp1_dst (the
 * destination word: none, or the copy of the target made before the batch), then fs_vdp1_main */
static const char fs_vdp1_head[] =
    "precision highp float;\n"
    "uniform sampler2D u_atlas;\n"
    "uniform vec4 u_info;\n"            /* 1 / atlas w, 1 / atlas h, scale, exact mode */
    "varying vec4 v_pos;\n"
    "varying vec4 v_ab;\n"
    "varying vec4 v_cd;\n"
    "varying vec4 v_tex;\n"
    "varying vec4 v_mode;\n"
    "varying vec4 v_flags;\n"
    "varying vec4 v_gour;\n"
    "varying vec4 v_clip;\n"
    "varying vec4 v_sclip;\n"
    "\n"
    "float byte_of(float c) { return floor(c * 255.0 + 0.5); }\n"
    "\n"
    /* floor(a / b) and ceil(a / b) of integers (b > 0), exact while |a| < 2^24 */
    "float idiv_floor(float a, float b)\n"
    "{\n"
    "    float q = floor(a / b);\n"
    "    if (q * b > a) q -= 1.0;\n"
    "    else if ((q + 1.0) * b <= a) q += 1.0;\n"
    "    return q;\n"
    "}\n"
    "float idiv_ceil(float a, float b) { return -idiv_floor(-a, b); }\n"
    "\n"
    /* ceil((k * dmin - floor(dmaj / 2)) / dmaj) for 0 <= k <= dmaj and dmin <= dmaj < 16384, with no
     * product reaching 2^24 (k * dmin alone would for lines longer than 4096): k = 64 k1 + k0 and
     * 64 dmin = c dmaj + r give k dmin = k1 c dmaj + (k1 r + k0 dmin), the last term < 2^23 */
    "float minor_step(float k, float dmin, float dmaj)\n"
    "{\n"
    "    float k1 = floor(k / 64.0), k0 = k - k1 * 64.0;\n"
    "    float c = idiv_floor(dmin * 64.0, dmaj), r = dmin * 64.0 - c * dmaj;\n"
    "    return k1 * c + idiv_ceil(k1 * r + k0 * dmin - floor(dmaj * 0.5), dmaj);\n"
    "}\n"
    /* the software line(): Bresenham with err = (dx > dy ? dx : -dy) / 2. Step k along the major
     * axis has the minor coordinate a + sign * ceil((k * dminor - floor(dmajor / 2)) / dmajor)
     * (worked out from the error recurrence; dx == dy counts as y-major, as there). Returns the
     * step k (n: the line's step count), or -1 when the pixel is not on the line. */
    "float line_hit(vec2 sp, vec2 a, vec2 b, out float n)\n"
    "{\n"
    "    float dx = abs(b.x - a.x), dy = abs(b.y - a.y);\n"
    "    float sx = a.x < b.x ? 1.0 : -1.0, sy = a.y < b.y ? 1.0 : -1.0;\n"
    "    float k;\n"
    "    if (dx > dy) {\n"
    "        n = dx;\n"
    "        k = (sp.x - a.x) * sx;\n"
    "        if (k < 0.0 || k > n) return -1.0;\n"
    "        if (sp.y != a.y + sy * minor_step(k, dy, dx)) return -1.0;\n"
    "    } else {\n"
    "        n = dy;\n"
    "        k = (sp.y - a.y) * sy;\n"
    "        if (k < 0.0 || k > n) return -1.0;\n"
    "        if (sp.x != a.x + sx * (n > 0.0 ? minor_step(k, dx, dy) : 0.0)) return -1.0;\n"
    "    }\n"
    "    return k;\n"
    "}\n"
    /* the integer stepping of vdp1.c's quad() / line(): texel column (k * (tw - 1)) / n of a line,
     * texture row round(i * (th - 1) / nl) of line i (halves up), each reversed when flipped */
    "float tex_col(float k, float n, float tw, float flip)\n"
    "{\n"
    "    float u = n > 0.0 ? idiv_floor(k * (tw - 1.0), n) : 0.0;\n"
    "    if (flip > 0.5) u = (tw - 1.0) - u;\n"
    "    return clamp(u, 0.0, tw - 1.0);\n"
    "}\n"
    "float tex_row(float i, float nl, float th, float flip)\n"
    "{\n"
    "    float v = nl > 0.0 ? idiv_floor(2.0 * i * (th - 1.0) + nl, 2.0 * nl) : 0.0;\n"
    "    if (flip > 0.5) v = (th - 1.0) - v;\n"
    "    return clamp(v, 0.0, th - 1.0);\n"
    "}\n"
    /* quad()'s edge point i of nl: sign(d) * round(|d| * i / nl), halves away from p0; |d| = q nl + r
     * first so that the products stay small (|d| up to 16383, nl up to 1024) */
    "float edge_off(float d, float i, float nl)\n"
    "{\n"
    "    if (nl < 0.5) return 0.0;\n"
    "    float ad = abs(d), q = idiv_floor(ad, nl);\n"
    "    float o = q * i + idiv_floor(2.0 * (ad - q * nl) * i + nl, 2.0 * nl);\n"
    "    return d < 0.0 ? -o : o;\n"
    "}\n"
    "vec2 edge_pt(vec2 p0, vec2 p1, float i, float nl)\n"
    "{\n"
    "    return p0 + vec2(edge_off(p1.x - p0.x, i, nl), edge_off(p1.y - p0.y, i, nl));\n"
    "}\n"
    "\n"
    /* (u, v) with p = lerp(lerp(a, b, u), lerp(d, c, u), v), both in [0, 1] (a hair of slack);
     * false when p is outside the patch or the patch has no area. k2 v^2 + k1 v + k0 = 0 solved
     * in the stable form (no cancellation when k2 is small). A root is only taken when the patch
     * maps it back onto p: next to a collapsed edge (a triangle, C == D) the spurious root v = 1
     * comes out a hair off with an approximate division and gives any u there */
    "bool try_u(vec2 h, vec2 e, vec2 f, vec2 g, float v, out vec2 uv)\n"
    "{\n"
    "    vec2 den = e + g * v;\n"
    "    float u;\n"
    "    uv = vec2(0.0, 0.0);\n"
    "    if (abs(den.x) >= abs(den.y)) {\n"
    "        if (den.x == 0.0) return false;\n"
    "        u = (h.x - f.x * v) / den.x;\n"
    "    } else {\n"
    "        u = (h.y - f.y * v) / den.y;\n"
    "    }\n"
    "    uv = vec2(u, v);\n"
    "    vec2 r = e * u + f * v + g * (u * v) - h;\n"
    "    return u > -0.0001 && u < 1.0001 && v > -0.0001 && v < 1.0001 && abs(r.x) + abs(r.y) < 0.05;\n"
    "}\n"
    "bool inv_bilinear(vec2 p, vec2 a, vec2 b, vec2 c, vec2 d, out vec2 uv)\n"
    "{\n"
    "    vec2 e = b - a, f = d - a, g = a - b + c - d, h = p - a;\n"
    "    float k2 = g.x * f.y - g.y * f.x;\n"
    "    float k1 = e.x * f.y - e.y * f.x + h.x * g.y - h.y * g.x;\n"
    "    float k0 = h.x * e.y - h.y * e.x;\n"
    "    uv = vec2(0.0, 0.0);\n"
    "    if (k2 == 0.0) {\n"
    "        if (k1 == 0.0) return false;\n"
    "        return try_u(h, e, f, g, -k0 / k1, uv);\n"
    "    }\n"
    "    float w = k1 * k1 - 4.0 * k0 * k2;\n"
    "    if (w < 0.0) return false;\n"
    "    w = sqrt(w);\n"
    "    float q = -0.5 * (k1 + (k1 >= 0.0 ? w : -w));\n"
    "    if (try_u(h, e, f, g, q / k2, uv)) return true;\n"
    "    if (q == 0.0) return false;\n"
    "    return try_u(h, e, f, g, k0 / q, uv);\n"
    "}\n"
    "\n"
    /* L1 distance from p to the segment a-b and where on it (0..1). The L1 distance to an x-major
     * segment is the vertical distance, Bresenham's test, so "within 0.5" covers what the
     * software's edge lines cover (ties at exactly 0.5 are taken: slightly fat rather than gaps). */
    "float edge_l1(vec2 p, vec2 a, vec2 b, out float at)\n"
    "{\n"
    "    vec2 d = b - a, h = p - a;\n"
    "    float best = abs(h.x) + abs(h.y), c, q;\n"
    "    at = 0.0;\n"
    "    c = abs(h.x - d.x) + abs(h.y - d.y);\n"
    "    if (c < best) { best = c; at = 1.0; }\n"
    "    if (d.x != 0.0) {\n"
    "        q = clamp(h.x / d.x, 0.0, 1.0);\n"
    "        c = abs(h.x - q * d.x) + abs(h.y - q * d.y);\n"
    "        if (c < best) { best = c; at = q; }\n"
    "    }\n"
    "    if (d.y != 0.0) {\n"
    "        q = clamp(h.y / d.y, 0.0, 1.0);\n"
    "        c = abs(h.x - q * d.x) + abs(h.y - q * d.y);\n"
    "        if (c < best) { best = c; at = q; }\n"
    "    }\n"
    "    return best;\n"
    "}\n"
    "\n"
    /* a 15-bit RGB word: r g b (0..31); the MSB is kept apart */
    "vec3 rgb5(float wd)\n"
    "{\n"
    "    return vec3(mod(wd, 32.0), mod(floor(wd / 32.0), 32.0), mod(floor(wd / 1024.0), 32.0));\n"
    "}\n"
    /* Gouraud colour word -> the signed offsets (-16..15) */
    "vec3 gdec(float wd) { return rgb5(wd) - vec3(16.0, 16.0, 16.0); }\n"
    "vec3 trunc3(vec3 x) { return sign(x) * floor(abs(x)); }\n"
    GPU_GLSL_ENC;

/* the destination word of the exact mode: none, or the copy of the target made before the batch */
static const char fs_vdp1_nodst[] =
    "float dest_word() { return 0.0; }\n";

static const char fs_vdp1_dst[] =
    "uniform sampler2D u_dest;\n"
    "uniform vec4 u_dinfo;\n"           /* 1 / target w, 1 / target h */
    "float dest_word()\n"
    "{\n"
    "    vec2 hp = floor(v_pos.xy * u_info.z) + vec2(0.5, 0.5);\n"
    "    vec4 c = texture2D(u_dest, hp * u_dinfo.xy);\n"
    "    vec3 f = floor(floor(c.rgb * 255.0 + vec3(0.5, 0.5, 0.5)) / 8.0);\n"   /* the encoding above */
    "    return f.x + 32.0 * f.y + 1024.0 * f.z + (byte_of(c.a) > 63.5 ? 32768.0 : 0.0);\n"
    "}\n";

static const char fs_vdp1_main[] =
    "void main()\n"
    "{\n"
    /* the sample in pixel-centre units, snapped to the (hi-res) pixel centre so that the maths
     * below sees exact values whatever the interpolation of v_pos did; the Saturn pixel */
    "    vec2 p = (floor(v_pos.xy * u_info.z) + vec2(0.5, 0.5)) / u_info.z - vec2(0.5, 0.5);\n"
    "    vec2 sp = floor(p + vec2(0.5, 0.5));\n"
    "    vec4 sc = floor(v_sclip + vec4(0.5, 0.5, 0.5, 0.5));\n"
    "    vec4 uc = floor(v_clip + vec4(0.5, 0.5, 0.5, 0.5));\n"
    "    vec4 md = floor(v_mode + vec4(0.5, 0.5, 0.5, 0.5));\n"
    "    vec4 fl = floor(v_flags + vec4(0.5, 0.5, 0.5, 0.5));\n"
    "    vec4 ab = floor(v_ab + vec4(0.5, 0.5, 0.5, 0.5));\n"
    "    vec4 cd = floor(v_cd + vec4(0.5, 0.5, 0.5, 0.5));\n"
    /* plot(): frame, system clip, user clip, mesh */
    "    if (sp.x < 0.0 || sp.y < 0.0 || sp.x > sc.x || sp.y > sc.y || sp.x >= 512.0 || sp.y >= 256.0) discard;\n"
    "    if (sc.z > 0.5) {\n"
    "        bool inside = sp.x >= uc.x && sp.x <= uc.z && sp.y >= uc.y && sp.y <= uc.w;\n"
    "        if (sc.z > 1.5 ? inside : !inside) discard;\n"
    "    }\n"
    "    if (fl.z > 0.5 && mod(sp.x + sp.y, 2.0) > 0.5) discard;\n"
    "    float pix = md.x;\n"
    "    float fu = 0.0, fv = 0.0;\n"
    "    if (md.y > 1.5) {\n"                               /* VDP1_LINE */
    "        float ln;\n"
    "        float lk = line_hit(sp, ab.xy, ab.zw, ln);\n"
    "        if (lk < 0.0) discard;\n"
    "        fu = ln > 0.0 ? lk / ln : 0.0;\n"
    "    } else {\n"
    "        vec2 uv;\n"
    "        float best = 0.0;\n"
    /* axis-aligned at scale 1: the pixel is step kx of nx on its row's lines, row ry of the
     * |dv| the edges go down (kx < 0: not known in integers) */
    "        float kx = -1.0, nx = 0.0, ry = 0.0, adv = 0.0;\n"
    "        if (sc.w > 0.5) {\n"                           /* axis-aligned: the box is the cover */
    "            float du = ab.z - ab.x, dv = cd.w - ab.y;\n"
    "            uv = vec2(du != 0.0 ? (p.x - ab.x) / du : 0.0, dv != 0.0 ? (p.y - ab.y) / dv : 0.0);\n"
    "            if (u_info.z < 1.5) { kx = abs(sp.x - ab.x); nx = abs(du); ry = abs(sp.y - ab.y); adv = abs(dv); }\n"
    "        } else if (!inv_bilinear(p, ab.xy, ab.zw, cd.xy, cd.zw, uv)) {\n"
    /* outside: (u, v) from the nearest edge (L1); covered within 0.5, or when one of the
     * software's lines passes there (they reach up to about 1.5 out) */
    "            float at, dd;\n"
    "            best = edge_l1(p, ab.xy, ab.zw, at); uv = vec2(at, 0.0);\n"
    "            dd = edge_l1(p, ab.zw, cd.xy, at); if (dd < best) { best = dd; uv = vec2(1.0, at); }\n"
    "            dd = edge_l1(p, cd.xy, cd.zw, at); if (dd < best) { best = dd; uv = vec2(1.0 - at, 1.0); }\n"
    "            dd = edge_l1(p, cd.zw, ab.xy, at); if (dd < best) { best = dd; uv = vec2(0.0, 1.0 - at); }\n"
    "            if (best > 1.5) discard;\n"
    "        }\n"
    "        uv = clamp(uv, vec2(0.0, 0.0), vec2(1.0, 1.0));\n"
    "        fu = uv.x;\n"
    /* the lines that land on this row: t in [v - 0.5/ngeom, v + 0.5/ngeom); the last one drawn
     * wins, or an earlier one where the last one's texel is transparent */
    "        float nl = floor(v_pos.z + 0.5), ng = floor(v_pos.w + 0.5);\n"
    "        float hv = ng > 0.0 ? 0.5 / ng : 4096.0;\n"
    "        float imax = clamp(ceil(nl * (uv.y + hv)) - 1.0, 0.0, nl);\n"
    "        float imin = clamp(ceil(nl * (uv.y - hv)), 0.0, nl);\n"
    "        if (kx >= 0.0) {\n"
    /* aligned: the float bounds are within one of the exact ones (the last / first line whose
     * edge point lands on row ry); put them right with the software's own rounding */
    "            if (imax < nl && edge_off(adv, imax + 1.0, nl) <= ry) imax += 1.0;\n"
    "            else if (imax > 0.0 && edge_off(adv, imax, nl) > ry) imax -= 1.0;\n"
    "            if (imin > 0.0 && edge_off(adv, imin - 1.0, nl) >= ry) imin -= 1.0;\n"
    "            else if (imin < nl && edge_off(adv, imin, nl) < ry) imin += 1.0;\n"
    "            if (imin > imax && u_info.w > 0.5) discard;\n"  /* between lines (nl capped at 1024) */
    "        }\n"
    "        imin = min(imin, imax);\n"
    "        float il = imax;\n"
    "        vec4 tx = floor(v_tex + vec4(0.5, 0.5, 0.5, 0.5));\n"
    "        bool done = false;\n"
    "        if (sc.w < 0.5 && u_info.z < 1.5) {\n"
    /* distorted, scale 1: the software's own lines near v (from the last), each rasterized as
     * line() does: the first that passes here gives the texel and the Gouraud position exactly.
     * None (a gap between the software's lines): the patch's (u, v) below fills it */
    "            bool hit = false;\n"
    "            float top = min(nl, imax + 3.0);\n"
    "            for (int k = 0; k < 8; k++) {\n"
    "                float ii = top - float(k);\n"
    "                if (ii < 0.0 || ii < imin - 3.0) break;\n"
    "                float ln;\n"
    "                float lk = line_hit(sp, edge_pt(ab.xy, cd.zw, ii, nl), edge_pt(ab.zw, cd.xy, ii, nl), ln);\n"
    "                if (lk < 0.0) continue;\n"
    "                hit = true;\n"
    "                if (md.y < 0.5) {\n"
    "                    float ui = tex_col(lk, ln, tx.z, md.z), vi = tex_row(ii, nl, tx.w, md.w);\n"
    "                    vec4 te = texture2DLod(u_atlas, (tx.xy + vec2(ui + 0.5, vi + 0.5)) * u_info.xy, 0.0);\n"
    "                    if (te.b < 0.5 / 255.0) continue;\n"
    "                    pix = byte_of(te.r) + 256.0 * byte_of(te.g);\n"
    "                }\n"
    "                fu = ln > 0.0 ? lk / ln : 0.0;\n"
    "                il = ii;\n"
    "                done = true;\n"
    "                break;\n"
    "            }\n"
    /* only transparent texels land here; or a gap, left as it is in exact mode (u_info.w) */
    "            if (!done && (hit || u_info.w > 0.5)) discard;\n"
    "        }\n"
    "        if (!done) {\n"
    "            if (best > 0.5001) discard;\n"
    "            if (md.y < 0.5 && u_info.z > 1.5) {\n"
    /* hi-res: the software's truncation puts texel edges on pixel centres, which would show
     * half a pixel off between the sub-pixels. Here the texture spans the pixel squares of the
     * quad instead (what a 1:1 sprite does at scale 1): u, v stretched by the lengths of the
     * edges around (lerped), one texel per sample, no line logic */
    "                float wl = mix(max(abs(ab.z - ab.x), abs(ab.w - ab.y)), max(abs(cd.x - cd.z), abs(cd.y - cd.w)), uv.y);\n"
    "                float hl = mix(max(abs(cd.z - ab.x), abs(cd.w - ab.y)), max(abs(cd.x - ab.z), abs(cd.y - ab.w)), uv.x);\n"
    "                float ux = (uv.x * wl + 0.5) / (wl + 1.0), vy = (uv.y * hl + 0.5) / (hl + 1.0);\n"
    "                if (md.z > 0.5) ux = 1.0 - ux;\n"
    "                if (md.w > 0.5) vy = 1.0 - vy;\n"
    "                float ui = clamp(floor(ux * tx.z), 0.0, tx.z - 1.0), vi = clamp(floor(vy * tx.w), 0.0, tx.w - 1.0);\n"
    "                vec4 te = texture2D(u_atlas, (tx.xy + vec2(ui + 0.5, vi + 0.5)) * u_info.xy);\n"
    "                if (te.b < 0.5 / 255.0) discard;\n"
    "                pix = byte_of(te.r) + 256.0 * byte_of(te.g);\n"
    "            } else if (md.y < 0.5) {\n"                /* VDP1_QUAD: the texel, as quad() / line() */
    /* aligned: line()'s column in integers; otherwise (a gap filled in) the patch's u */
    "                float ui;\n"
    "                if (kx >= 0.0) ui = tex_col(kx, nx, tx.z, md.z);\n"
    "                else ui = tex_col(floor(uv.x * (tx.z - 1.0)), tx.z - 1.0, tx.z, md.z);\n"
    "                bool found = false;\n"
    "                for (int k = 0; k < 8; k++) {\n"
    "                    float ii = imax - float(k);\n"
    "                    if (ii < imin) break;\n"
    "                    float vi = tex_row(ii, nl, tx.w, md.w);\n"
    "                    vec4 te = texture2DLod(u_atlas, (tx.xy + vec2(ui + 0.5, vi + 0.5)) * u_info.xy, 0.0);\n"
    "                    if (te.b > 0.5 / 255.0) {\n"
    "                        pix = byte_of(te.r) + 256.0 * byte_of(te.g);\n"
    "                        il = ii;\n"
    "                        found = true;\n"
    "                        break;\n"
    "                    }\n"
    "                }\n"
    "                if (!found) discard;\n"
    "            }\n"
    "        }\n"
    "        fv = u_info.z > 1.5 ? uv.y : (nl > 0.0 ? il / nl : 0.0);\n"
    "    }\n"
    /* plot(): MON, then the colour calculation in the Saturn's order (vdp1.c): shadow on the
     * destination; else Gouraud on the source (any MSB), then half-luminance or half-transparency
     * (with an MSB destination: (d + s) >> 1 per channel), the source's MSB kept */
    "    float msb = pix >= 32768.0 ? 1.0 : 0.0;\n"
    "    vec3 c = rgb5(pix);\n"
    "    float dw = dest_word();\n"                        /* one fetch, whatever needs it */
    "    if (fl.w > 0.5) {\n"                               /* MON */
    "        c = rgb5(dw);\n"
    "        msb = 1.0;\n"
    "    } else if (fl.x == 1.0) {\n"                       /* shadow */
    "        if (dw < 32768.0) discard;\n"
    "        c = floor(rgb5(dw) * 0.5);\n"
    "        msb = 1.0;\n"
    "    } else {\n"
    "        if (fl.y > 0.5) {\n"                           /* Gouraud: gouraud_at(fu, fv) */
    "            vec4 gw = floor(v_gour + vec4(0.5, 0.5, 0.5, 0.5));\n"
    "            vec3 ga = gdec(gw.x), gb = gdec(gw.y), gc = gdec(gw.z), gd = gdec(gw.w);\n"
    "            vec3 top = ga + (gb - ga) * fu;\n"
    "            vec3 bot = gd + (gc - gd) * fu;\n"
    "            vec3 gv = trunc3(top + (bot - top) * fv);\n"
    "            c = clamp(c + gv, vec3(0.0, 0.0, 0.0), vec3(31.0, 31.0, 31.0));\n"
    "        }\n"
    "        if (fl.x == 2.0) c = floor(c * 0.5);\n"       /* half luminance */
    "        else if (fl.x == 3.0 && dw >= 32768.0) c = floor((c + rgb5(dw)) * 0.5);\n"   /* half transparency */
    "    }\n"
    "    gl_FragColor = enc_word(c, msb);\n"
    "}\n";

/* ---- VDP1, fast mode (vdp1_exact=0) ----------------------------------------------------------------
 * The shapes of gpu_vdp1_fast.h, one convex polygon each (no bounding box, no search of the
 * software's lines): every value the fragment needs is either affine in the pixel (interpolated)
 * or constant over the shape, so the work per fragment is a coverage test, the patch's (u, v) from
 * two quadratics solved side by side, one texel and plot()'s colour maths. Attributes (all four
 * components used):
 *   a_pos   x, y (pixel edges), then the colour word and the flags in pieces below 2^12 (below):
 *           z = r + 32 g of an untextured command's word, or -1 - ax / 8 for a textured one (its
 *           texture at ax, ay in the atlas, both multiples of 8: gpu.c's pack); w = flags (Gouraud
 *           1, mesh 2, 4 x mode) + 32 hi, hi = b + 32 MSB of the word, or ay / 8
 *   a_cov   the coverage functions (drawn when all >= 0)
 *   a_q     K1u K0u K1v K0v          a_k   K2u K2v, line count n and offset h (scale 1: v
 *           snapped to the software line seen on the pixel; n = 0: not)
 *   a_tex   texel = floor(a w + b) + the texture's place: au bu av bv (b: within the texture;
 *           textures stored flipped)
 *   a_gr a_gg a_gb  Gouraud r g b: the four coefficients c0 - 16, cu, cv, cuv (bilinear in u, v)
 * Constants arrive through interpolation, and on the Vita not exactly: up to ~2^-16 of their
 * value off (the test-8 and test-10 captures: an untextured command's word, sent whole, came out
 * one less in whole triangles: a dark colour's red, or red and green, went to the top (Elliot's
 * clothes, the arrow); the Gouraud sent packed into integers up to 2^21 lost its red). So every
 * constant that must be exact is an integer below 2^12, rounded here, and the texel coordinates
 * keep the texture's place in the atlas out of their fractions. */
static const char vs_vdp1f[] =
    "attribute vec4 a_pos;\n"
    "attribute vec4 a_cov;\n"
    "attribute vec4 a_q;\n"
    "attribute vec4 a_k;\n"
    "attribute vec4 a_tex;\n"
    "attribute vec4 a_gr;\n"
    "attribute vec4 a_gg;\n"
    "attribute vec4 a_gb;\n"
    "varying vec4 v_pos;\n"
    "varying vec4 v_cov;\n"
    "varying vec4 v_q;\n"
    "varying vec4 v_k;\n"
    "varying vec4 v_tex;\n"
    "varying vec4 v_gr;\n"
    "varying vec4 v_gg;\n"
    "varying vec4 v_gb;\n"
    "void main()\n"
    "{\n"
    "    v_pos = a_pos;\n"
    "    v_cov = a_cov;\n"
    "    v_q = a_q;\n"
    "    v_k = a_k;\n"
    "    v_tex = a_tex;\n"
    "    v_gr = a_gr;\n"
    "    v_gg = a_gg;\n"
    "    v_gb = a_gb;\n"
    "    gl_Position = vec4(a_pos.x / 256.0 - 1.0, a_pos.y / 128.0 - 1.0, 0.0, 1.0);\n"
    "}\n";

/* followed by fs_vdp1f_main. The fast mode never reads the target: half-transparency, shadow and
 * MON are left to the blend state of the draw (see the encoding at the top) */
static const char fs_vdp1f_head[] =
    "precision highp float;\n"
    "uniform sampler2D u_atlas;\n"
    "uniform vec4 u_info;\n"            /* 1 / atlas w, 1 / atlas h, scale, 0 */
    "varying vec4 v_pos;\n"
    "varying vec4 v_cov;\n"
    "varying vec4 v_q;\n"
    "varying vec4 v_k;\n"
    "varying vec4 v_tex;\n"
    "varying vec4 v_gr;\n"
    "varying vec4 v_gg;\n"
    "varying vec4 v_gb;\n"
    "\n"
    "float byte_of(float c) { return floor(c * 255.0 + 0.5); }\n"
    GPU_GLSL_GOUR
    /* a word's 5-bit channels r g b (the MSB dropped) */
    "vec3 rgb5(float wd)\n"
    "{\n"
    "    vec3 c = floor(vec3(wd, wd / 32.0, wd / 1024.0));\n"
    "    return c - floor(c / 32.0) * 32.0;\n"
    "}\n"
    GPU_GLSL_ENC;

/* fs_vdp1f_main in pieces: the affine program (fs_vdp1a_main) and the variant for the pre-encoded
 * atlas (fs_vdp1f_main_enc) share them; fs_vdp1f_main is exactly the text it always had */
#define FS_VDP1F_BEGIN                                                                             \
    "void main()\n"                                                                                \
    "{\n"
#define FS_VDP1F_COV                                                                               \
    "    if (min(min(v_cov.x, v_cov.y), min(v_cov.z, v_cov.w)) < 0.0) discard;\n"
/* the colour word and flags from their pieces (a_pos above): c1, chi as integers; flags: plain
 * Gouraud (0 / 1) needs no more decoding, mesh and the modes are rare; pix: the word, -1 textured */
#define FS_VDP1F_FLAGS                                                                             \
    "    float c1 = floor(v_pos.z + 0.5), c2 = floor(v_pos.w + 0.5);\n"                           \
    "    float chi = floor(c2 * 0.03125);\n"                                                       \
    "    float gour = c2 - chi * 32.0, ccm = 0.0;\n"                                               \
    "    if (gour > 1.5) {\n"                                                                      \
    "        float f2 = floor(gour * 0.5);\n"                                                      \
    "        gour = gour - f2 * 2.0;\n"                                                            \
    "        ccm = floor(f2 * 0.5);\n"                                                             \
    "        if (f2 - ccm * 2.0 > 0.5) {\n"                                                        \
    "            vec2 sp = floor(v_pos.xy);\n"                                                     \
    "            if (mod(sp.x + sp.y, 2.0) > 0.5) discard;\n"                                      \
    "        }\n"                                                                                  \
    "    }\n"                                                                                      \
    "    float pix = c1 < 0.0 ? -1.0 : c1 + 1024.0 * chi;\n"                                       \
    "#define PIX_TEX (pix < 0.0)\n"
/* the texel of a textured command: a rounded at scale 1 (the integers tw - 1, th - 1 there), the
 * fraction b, then the texture's place (ax, ay = 8 (-1 - c1), 8 chi). VDP1_S1: scale 1, a constant
 * gpu.c defines in front of every fast program (t26: the scale is fixed for the session; until t25
 * the programs tested u_info.z per dot) */
#define FS_VDP1F_TC                                                                                \
    "        vec2 ta = VDP1_S1 ? floor(v_tex.xz + vec2(0.5, 0.5)) : v_tex.xz;\n"                   \
    "        vec2 tc = floor(ta * uv + v_tex.yw) + vec2(-1.0 - c1, chi) * 8.0;\n"
/* u and v: the branch of K2 s^2 + K1 s + K0 = 0 the set-up chose, as K0 / q (K1 >= 0) or
 * q / K2 (K1 < 0), q = -(K1 + sign(K1) sqrt(disc)) / 2; K2 = 0 gives -K0 / K1 */
#define FS_VDP1F_UV                                                                                \
    "    vec2 k1 = v_q.xz, k0 = v_q.yw;\n"                                                         \
    "    vec2 rt = sqrt(max(k1 * k1 - 4.0 * v_k.xy * k0, vec2(0.0, 0.0)));\n"                     \
    "    vec2 up = step(vec2(0.0, 0.0), k1);\n"                                                    \
    "    vec2 qq = -0.5 * (k1 + (up * 2.0 - vec2(1.0, 1.0)) * rt);\n"                              \
    "    vec2 uv = clamp(mix(qq, k0, up) / mix(v_k.xy, qq, up), vec2(0.0, 0.0), vec2(1.0, 1.0));\n"
/* scale 1: v = i / n of the software line seen here (n lines, v_k.z > 0; never at scale 2:
 * gf_snap's n = 0 there) */
#define FS_VDP1F_SNAP                                                                              \
    "    float sn = floor(v_k.z + 0.5);\n"                                                         \
    "    if (VDP1_S1 && sn > 0.5) uv.y = min(ceil(uv.y * sn + v_k.w) - 1.0, sn) / sn;\n"
/* the texel as gpu_iface.h stores it: R = low byte, G = high byte, B = 1 drawn */
#define FS_VDP1F_TEX                                                                               \
    "    if (PIX_TEX) {\n"                                                                       \
    FS_VDP1F_TC                                                                                    \
    "        vec4 te = texture2D(u_atlas, (tc + vec2(0.5, 0.5)) * u_info.xy);\n"                   \
    "        if (te.b < 0.5 / 255.0) discard;\n"                                                   \
    "        pix = byte_of(te.r) + 256.0 * byte_of(te.g);\n"                                       \
    "    }\n"
/* plot() in the Saturn's order: Gouraud on the source (any MSB), then half-luminance; the
 * blend state does half-transparency (this word is its source), shadow (only the constant
 * GPU_ENC_K counts) and MON (only the alpha is written) */
#define FS_VDP1F_C                                                                                 \
    "    vec3 c = rgb5(pix);\n"
#define FS_VDP1F_GOUR                                                                              \
    "    if (gour > 0.5) {\n"                                                                      \
    "        vec4 bs = vec4(1.0, uv.x, uv.y, uv.x * uv.y);\n"                                      \
    "        vec3 gv = gouraud3(v_gr, v_gg, v_gb, bs);\n"                                          \
    "        c = clamp(c + gv, vec3(0.0, 0.0, 0.0), vec3(31.0, 31.0, 31.0));\n"                    \
    "    }\n"                                                                                      \
    "    if (ccm > 1.5 && ccm < 2.5) c = floor(c * 0.5);\n"   /* half luminance */
#define FS_VDP1F_ENC                                                                               \
    "    vec4 oc = enc_word(c, pix >= 32768.0 ? 1.0 : 0.0);\n"
#define FS_VDP1F_MODES                                                                             \
    "    if (ccm > 0.5 && ccm < 1.5)\n"                         /* shadow */                       \
    "        oc.rgb = vec3(" GPU_STR(GPU_ENC_K) ".25, " GPU_STR(GPU_ENC_K) ".25, " GPU_STR(GPU_ENC_K) ".25) / 255.0;\n" \
    "    if (ccm > 3.5) oc.a = (" GPU_STR(GPU_ENC_A) ".0 + 0.25) / 255.0;\n"   /* MON */           \
    "    gl_FragColor = oc;\n"                                                                     \
    "}\n"

static const char fs_vdp1f_main[] =
    FS_VDP1F_BEGIN FS_VDP1F_COV FS_VDP1F_FLAGS FS_VDP1F_UV FS_VDP1F_SNAP FS_VDP1F_TEX FS_VDP1F_C
    FS_VDP1F_GOUR FS_VDP1F_ENC FS_VDP1F_MODES;

/* ---- the pre-encoded atlas and the affine program (config vdp1_affine=1, gpu_vdp1_fast.h) ---------
 * The atlas of the fast mode holds its texels already in the target encoding (gf_enc_texel):
 * R G B = 8 c + 1 per 5-bit channel, A = 128 with the MSB, 0 without, 255 for a transparent texel.
 * Both programs then take c = floor(byte / 8) and the MSB from the texel (the integers rgb5() and
 * pix >= 32768 gave), so they write the same bytes as fs_vdp1f_main; polygons keep their colour
 * word. The general program (fs_vdp1f_main_enc) is fs_vdp1f_main with that texel decode: c =
 * floor(texel * 255 / 8), byte / 8 = c + 1/8 leaving room for any rounding of the texel's value. */
#define FS_VDP1E_TEX                                                                               \
    "    float msb;\n"                                                                             \
    "    vec3 c;\n"                                                                                \
    "    if (PIX_TEX) {\n"                                                                       \
    FS_VDP1F_TC                                                                                    \
    "        vec4 te = texture2D(u_atlas, (tc + vec2(0.5, 0.5)) * u_info.xy);\n"                   \
    "        if (te.a > 0.75) discard;\n"                                                          \
    "        c = floor(te.rgb * 31.875);\n"                                                        \
    "        msb = te.a > 0.25 ? 1.0 : 0.0;\n"                                                     \
    "    } else {\n"                                                                               \
    "        c = rgb5(pix);\n"                                                                     \
    "        msb = pix >= 32768.0 ? 1.0 : 0.0;\n"                                                  \
    "    }\n"
#define FS_VDP1E_ENC                                                                               \
    "    vec4 oc = enc_word(c, msb);\n"

static const char fs_vdp1f_main_enc[] =
    FS_VDP1F_BEGIN FS_VDP1F_COV FS_VDP1F_FLAGS FS_VDP1F_UV FS_VDP1F_SNAP FS_VDP1E_TEX FS_VDP1F_GOUR
    FS_VDP1E_ENC FS_VDP1F_MODES;

/* The affine program: rectangles (gpu_vdp1_fast.h's gf_affine_ok), drawn as the same polygons.
 * Attributes (location order):
 *   a_pos   as vs_vdp1f's (x, y pixel edges, the colour word / texture place and flags in pieces)
 *   a_uv    u, v (-K0u, -K0v of the shape at the corner: K1 = 1, K2 = 0 there), and the scale-1
 *           snapping n, h (vs_vdp1f's a_k.zw)
 *   a_tex   texel mapping (vs_vdp1f's a_tex)
 *   a_gr a_gg a_gb  Gouraud (vs_vdp1f's)
 * No coverage functions: a rectangle's polygon is its box. u, v replace the quadratics; then
 * fs_vdp1f_main's steps follow on the pre-encoded texel, except that a textured dot with no
 * Gouraud and no mode takes the texel's bytes as they are (what enc_word writes for those c and
 * MSB): the texel + 0.25 / 255, which the output turns into the same bytes whether it rounds or
 * truncates (a texel value within 2^-11 of byte / 255, as fp16 gives it at worst). */
static const char vs_vdp1a[] =
    "attribute vec4 a_pos;\n"
    "attribute vec4 a_uv;\n"
    "attribute vec4 a_tex;\n"
    "attribute vec4 a_gr;\n"
    "attribute vec4 a_gg;\n"
    "attribute vec4 a_gb;\n"
    "varying vec4 v_pos;\n"
    "varying vec4 v_uv;\n"
    "varying vec4 v_tex;\n"
    "varying vec4 v_gr;\n"
    "varying vec4 v_gg;\n"
    "varying vec4 v_gb;\n"
    "void main()\n"
    "{\n"
    "    v_pos = a_pos;\n"
    "    v_uv = a_uv;\n"
    "    v_tex = a_tex;\n"
    "    v_gr = a_gr;\n"
    "    v_gg = a_gg;\n"
    "    v_gb = a_gb;\n"
    "    gl_Position = vec4(a_pos.x / 256.0 - 1.0, a_pos.y / 128.0 - 1.0, 0.0, 1.0);\n"
    "}\n";

static const char fs_vdp1a_head[] =
    "precision highp float;\n"
    "uniform sampler2D u_atlas;\n"
    "uniform vec4 u_info;\n"            /* 1 / atlas w, 1 / atlas h, scale, 0 */
    "varying vec4 v_pos;\n"
    "varying vec4 v_uv;\n"
    "varying vec4 v_tex;\n"
    "varying vec4 v_gr;\n"
    "varying vec4 v_gg;\n"
    "varying vec4 v_gb;\n"
    "\n"
    GPU_GLSL_GOUR
    /* a word's 5-bit channels r g b (the MSB dropped) */
    "vec3 rgb5(float wd)\n"
    "{\n"
    "    vec3 c = floor(vec3(wd, wd / 32.0, wd / 1024.0));\n"
    "    return c - floor(c / 32.0) * 32.0;\n"
    "}\n"
    GPU_GLSL_ENC;

#define FS_VDP1A_REST                                                                              \
    "    vec2 uv = clamp(v_uv.xy, vec2(0.0, 0.0), vec2(1.0, 1.0));\n" \
    "    float sn = floor(v_uv.z + 0.5);\n" \
    "    if (VDP1_S1 && sn > 0.5) uv.y = min(ceil(uv.y * sn + v_uv.w) - 1.0, sn) / sn;\n" \
    "    vec4 te = vec4(0.0, 0.0, 0.0, 0.0);\n" \
    "    if (PIX_TEX) {\n" \
    FS_VDP1F_TC \
    "        te = texture2D(u_atlas, (tc + vec2(0.5, 0.5)) * u_info.xy);\n" \
    "        if (te.a > 0.75) discard;\n" \
    "    }\n" \
    "    vec4 oc;\n" \
    "    if (PIX_TEX && gour < 0.5 && ccm < 0.5) {\n" \
    /* the texel's bytes: byte / 255 + 0.25 / 255 gives the byte whether the output rounds or \
     * truncates (as pass LO of the merge writes its texels) */ \
    "        oc = te + vec4(0.00098, 0.00098, 0.00098, 0.00098);\n" \
    "    } else {\n" \
    "        vec3 c;\n" \
    "        float msb;\n" \
    "        if (PIX_TEX) {\n" \
    "            vec4 tb = floor(te * 255.0 + vec4(0.5, 0.5, 0.5, 0.5));\n" \
    "            c = floor(tb.rgb * 0.125);\n" \
    "            msb = tb.a > 64.0 ? 1.0 : 0.0;\n" \
    "        } else {\n" \
    "            c = rgb5(pix);\n" \
    "            msb = pix >= 32768.0 ? 1.0 : 0.0;\n" \
    "        }\n" \
    "        if (gour > 0.5) {\n" \
    "            vec4 bs = vec4(1.0, uv.x, uv.y, uv.x * uv.y);\n" \
    "            vec3 gv = gouraud3(v_gr, v_gg, v_gb, bs);\n" \
    "            c = clamp(c + gv, vec3(0.0, 0.0, 0.0), vec3(31.0, 31.0, 31.0));\n" \
    "        }\n" \
    "        if (ccm > 1.5 && ccm < 2.5) c = floor(c * 0.5);\n" \
    "        oc = enc_word(c, msb);\n" \
    "        if (ccm > 0.5 && ccm < 1.5)\n" \
    "            oc.rgb = vec3(" GPU_STR(GPU_ENC_K) ".25, " GPU_STR(GPU_ENC_K) ".25, " GPU_STR(GPU_ENC_K) ".25) / 255.0;\n" \
    "        if (ccm > 3.5) oc.a = (" GPU_STR(GPU_ENC_A) ".0 + 0.25) / 255.0;\n" \
    "    }\n" \
    "    gl_FragColor = oc;\n" \
    "}\n"

static const char fs_vdp1a_main[] = FS_VDP1F_BEGIN FS_VDP1F_FLAGS FS_VDP1A_REST;

/* t25: the two programs above for one class of command (gpu.c fcls): textured or a colour word,
 * with or without Gouraud, no mesh and no shadow / half-luminance / MON (half-transparency is the
 * blend state's: the program writes its source as with no mode). The flags and the colour word's
 * kind are constants there, so the compiler drops every other path (Vita3K: the affine program
 * textured without Gouraud 39 instructions, the general one 152). Classes 1 textured, 2 textured
 * with Gouraud, 3 a colour word, 4 a colour word with Gouraud. */
#define FS_VDP1F_FLAGS_SPEC(G, PIX)                                                                \
    "    float c1 = floor(v_pos.z + 0.5), c2 = floor(v_pos.w + 0.5);\n"                           \
    "    float chi = floor(c2 * 0.03125);\n"                                                       \
    "    float gour = " G ", ccm = 0.0;\n"                                                         \
    PIX
/* the colour word's kind: PIX_TEX a constant, so a colour word's program has no texel read */
#define FS_VDP1_SPEC_TEX "    float pix = -1.0;\n#define PIX_TEX true\n"
#define FS_VDP1_SPEC_WORD "    float pix = c1 + 1024.0 * chi;\n#define PIX_TEX false\n"
#define FS_VDP1F_SPEC_MAIN(G, PIX)                                                                 \
    FS_VDP1F_BEGIN FS_VDP1F_COV FS_VDP1F_FLAGS_SPEC(G, PIX) FS_VDP1F_UV FS_VDP1F_SNAP FS_VDP1E_TEX  \
    FS_VDP1F_GOUR FS_VDP1E_ENC FS_VDP1F_MODES
#define FS_VDP1A_SPEC_MAIN(G, PIX) FS_VDP1F_BEGIN FS_VDP1F_FLAGS_SPEC(G, PIX) FS_VDP1A_REST
static const char *const fs_vdp1f_spec[4] = {
    FS_VDP1F_SPEC_MAIN("0.0", FS_VDP1_SPEC_TEX), FS_VDP1F_SPEC_MAIN("1.0", FS_VDP1_SPEC_TEX),
    FS_VDP1F_SPEC_MAIN("0.0", FS_VDP1_SPEC_WORD), FS_VDP1F_SPEC_MAIN("1.0", FS_VDP1_SPEC_WORD),
};
static const char *const fs_vdp1a_spec[4] = {
    FS_VDP1A_SPEC_MAIN("0.0", FS_VDP1_SPEC_TEX), FS_VDP1A_SPEC_MAIN("1.0", FS_VDP1_SPEC_TEX),
    FS_VDP1A_SPEC_MAIN("0.0", FS_VDP1_SPEC_WORD), FS_VDP1A_SPEC_MAIN("1.0", FS_VDP1_SPEC_WORD),
};

/* ---- the sprite merge (vdp2_merge_ref) ----------------------------------------------------------
 * Output pixel (v_uv = edge coordinates of the target, w * os x h * os); picture pixel = that / os;
 * the sprite word comes from the frame-buffer target (512 * scale x 256 * scale) at the same
 * hi-res pixel when os == scale, at the top-left sub-pixel when os == 1. The planes are one
 * 704 x 512 texture: T1 in rows 0 .. h-1, T2 256 rows below (gpu.c's planes or gpu_vdp2.c's). */
static const char fs_merge[] =
    "precision highp float;\n"
    "uniform sampler2D u_pl;\n"
    "uniform sampler2D u_fb;\n"
    "uniform sampler2D u_cram;\n"
    "uniform sampler2D u_par;\n"
    "uniform vec4 u_dec;\n"     /* 2^pr shift, 2^pr bits, 2^ccn shift, 2^ccn bits (by sptype) */
    "uniform vec4 u_dec2;\n"    /* dot-code mask + 1, spclmd, RGB sprite priority, display on */
    "uniform vec4 u_cc;\n"      /* sprite colour calculation, add mode, sprite colour offset on, RGB dots take part */
    "uniform vec4 u_coff;\n"    /* the sprite's colour offset (R G B) */
    "uniform vec4 u_geo;\n"     /* w, h, os, scale */
    "varying vec2 v_uv;\n"
    "\n"
    "float byte_of(float c) { return floor(c * 255.0 + 0.5); }\n"
    "vec3 bytes3(vec4 c) { return floor(c.rgb * 255.0 + vec3(0.5, 0.5, 0.5)); }\n"
    "vec3 abgr555(float wd)\n"
    "{\n"
    "    vec3 c = vec3(mod(wd, 32.0), mod(floor(wd / 32.0), 32.0), mod(floor(wd / 1024.0), 32.0));\n"
    "    return c * 8.0 + floor(c / 4.0);\n"
    "}\n"
    "vec4 par(float i) { return texture2D(u_par, vec2((i + 0.5) / 8.0, 0.5)); }\n"
    "vec3 blend(vec3 top, vec3 under, float ratio)\n"
    "{\n"
    "    vec3 v;\n"
    "    if (u_cc.y > 0.5) v = top + under;\n"
    "    else v = floor((top * (31.0 - ratio) + under * (ratio + 1.0)) / 32.0);\n"
    "    return min(v, vec3(255.0, 255.0, 255.0));\n"
    "}\n"
    "void main()\n"
    "{\n"
    "    if (u_dec2.w < 0.5) { gl_FragColor = vec4(0.0, 0.0, 0.0, 1.0); return; }\n"
    "    vec2 op = floor(v_uv);\n"
    "    vec2 pp = floor((op + vec2(0.5, 0.5)) / u_geo.z);\n"
    "    vec2 tc = (pp + vec2(0.5, 0.5)) * vec2(1.0 / 704.0, 1.0 / 512.0);\n"
    "    vec4 a1 = texture2D(u_pl, tc);\n"
    "    vec4 a2 = texture2D(u_pl, tc + vec2(0.0, 0.5));\n"
    "    vec3 c1 = bytes3(a1), c2 = bytes3(a2);\n"
    "    float m1 = byte_of(a1.a), m2 = byte_of(a2.a);\n"
    "    float prio1 = mod(m1, 8.0), cc1 = mod(floor(m1 / 8.0), 2.0), layer = mod(floor(m1 / 16.0), 8.0);\n"
    "    float prio2 = mod(m2, 8.0), win = floor(m2 / 128.0);\n"
    /* the sprite dot */
    "    bool has = false;\n"
    "    vec3 sc = vec3(0.0, 0.0, 0.0);\n"
    "    float sppri = 0.0, ccn = 0.0, spcc = 0.0;\n"
    "    if (pp.x < 512.0 && pp.y < 256.0) {\n"
    "        vec2 fp = floor(op * (u_geo.w / u_geo.z));\n"
    "        vec4 fw = texture2D(u_fb, (fp + vec2(0.5, 0.5)) / vec2(512.0 * u_geo.w, 256.0 * u_geo.w));\n"
    "        vec3 f5 = floor(bytes3(fw) / 8.0);\n"   /* the word, as encoded at the top of this file */
    "        float wd = f5.x + 32.0 * f5.y + 1024.0 * f5.z + (byte_of(fw.a) > 63.5 ? 32768.0 : 0.0);\n"
    "        if (wd > 0.5) {\n"
    "            if (wd >= 32768.0 && u_dec2.y > 0.5) {\n"
    "                sc = abgr555(wd);\n"
    "                sppri = u_dec2.z;\n"
    "                spcc = u_cc.w;\n"
    "                has = true;\n"
    "            } else {\n"
    "                float pr = mod(floor(wd / u_dec.x), u_dec.y);\n"
    "                ccn = mod(floor(wd / u_dec.z), u_dec.w);\n"
    "                float dc = mod(wd, u_dec2.x);\n"
    "                if (dc > 0.5) {\n"
    "                    sc = bytes3(texture2D(u_cram, vec2((dc + 0.5) / 2048.0, 0.5)));\n"
    "                    has = true;\n"
    "                }\n"
    "                vec4 pa = par(pr);\n"
    "                sppri = byte_of(pa.r);\n"
    /* SPCTL's colour-calculation condition for this dot (vdp2_sprite_cc): worked out per
     * priority-bits value, or the dot's MSB */
    "                float ok = byte_of(pa.a);\n"
    "                spcc = ok > 1.5 ? (wd >= 32768.0 ? 1.0 : 0.0) : ok;\n"
    "            }\n"
    "            if (sppri < 0.5 || win < 0.5) has = false;\n"
    "        }\n"
    "    }\n"
    "    vec3 spc = sc;\n"
    "    if (u_cc.z > 0.5) spc = clamp(sc + u_coff.rgb, vec3(0.0, 0.0, 0.0), vec3(255.0, 255.0, 255.0));\n"
    /* the top dot (the sprite wins ties) */
    "    bool top_sprite = has && (prio1 < 0.5 || sppri >= prio1);\n"
    "    vec3 c;\n"
    "    float cc, ratio;\n"
    "    if (top_sprite) {\n"
    "        c = spc; cc = u_cc.x * spcc; ratio = byte_of(par(ccn).g);\n"
    "    } else if (prio1 > 0.5) {\n"
    "        c = c1; cc = cc1; ratio = byte_of(par(layer).b);\n"
    "    } else {\n"
    "        gl_FragColor = vec4((c1 + vec3(0.25, 0.25, 0.25)) / 255.0, 1.0);\n"
    "        return;\n"
    "    }\n"
    /* colour calculation with the dot under it */
    "    if (cc > 0.5) {\n"
    "        vec3 under;\n"
    "        if (top_sprite) under = c1;\n"
    "        else if (has && (prio2 < 0.5 || sppri >= prio2)) under = spc;\n"
    "        else under = c2;\n"
    "        c = blend(c, under, ratio);\n"
    "    }\n"
    "    gl_FragColor = vec4((c + vec3(0.25, 0.25, 0.25)) / 255.0, 1.0);\n"
    "}\n";

#endif
