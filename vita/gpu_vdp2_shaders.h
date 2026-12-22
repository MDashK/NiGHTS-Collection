/* GLSL of the VDP2 background passes (vita/gpu_vdp2.c; data in src/runtime/vdp2_gpu.h).
 *
 * The core of these shaders is written in the subset of GLSL ES 1.0 that is also C: scalar float
 * maths, bool, if, functions without out parameters; vec4 values are only made by mk4(), the
 * texture functions (vram_texel, cram_texel, line_texel, lay_texel) or uniforms, passed and
 * returned whole, and only their components are computed with. The same text is
 *   - a string here (VDP2_CODE stringifies it; vdp2_fs_source adds the GLSL glue: uniforms,
 *     texture functions, main), compiled at run time by vitaGL;
 *   - C code when VDP2_SHADERS_AS_C is defined: the host's transcription
 *     (work/vdp2gpu/vdp2/vdp2gpu_check.c) supplies C versions of the glue, runs the passes on the CPU
 *     with floats and compares them with vdp2_render.c bit for bit.
 * Rules (vitaGL, the GPU): no mod() (fmod in vitaGL; wrapm() instead, exact for any sign); no
 * division (the GPU's is approximate): only multiplications by exact powers of two; every value
 * is an integer below 2^24 (exact in floats; the fast-math compiler's reassociation and fused
 * multiply-adds cannot change them); bytes from textures are b8(c) = floor(c * 255 + 0.5), which
 * tolerates fp16 results; outputs are (n + 0.25) / 255. Names avoid vitaGL's macros (s, t, ...)
 * and words the Cg compiler takes (line, point, half, fixed, row: "row" alone makes libshacccg
 * fail without a message); texture2DLod everywhere (non-uniform flow).
 */
#ifndef VITA_GPU_VDP2_SHADERS_H
#define VITA_GPU_VDP2_SHADERS_H

#ifdef VDP2_SHADERS_AS_C
#define VDP2_CODE(name, ...) __VA_ARGS__
#else
#define VDP2_CODE(name, ...) static const char name[] = #__VA_ARGS__;
#endif

/* ---- the shared core ------------------------------------------------------------------------------ */
VDP2_CODE(vdp2_core_common,
float b8(float c) { return floor(c * 255.0 + 0.5); }
/* a mod m for an integer a of any sign (m a power of two, rm = 1 / m): the C code's & (m - 1) */
float wrapm(float a, float m, float rm) { float v = chk(a); return v - floor(v * rm) * m; }
/* the bit of value 1 / rp in v */
float bitf(float v, float rp) { return wrapm(floor(v * rp), 2.0, 0.5); }
float hi16(vec4 c) { return b8(c.r) * 256.0 + b8(c.g); }
float lo16(vec4 c) { return b8(c.b) * 256.0 + b8(c.a); }
float u24(vec4 c) { return b8(c.r) * 65536.0 + b8(c.g) * 256.0 + b8(c.b); }
)

/* pass L: one layer's dot at (x, y): its colour R G B (offset applied) and 1, or 0 0 0 0. Colours
 * travel as vec4 (R, G, B, opaque) from the texel to the output: no packing into one number. */
VDP2_CODE(vdp2_core_layer,
vec4 clear4() { return mk4(0.0, 0.0, 0.0, 0.0); }
/* the VRAM address wrapped at 512 KB, as vr8 */
float vwrap(float a) { return wrapm(a, 524288.0, 0.0000019073486328125); }
/* the VRAM texel (4 bytes) holding byte a, any a >= 0 */
vec4 vram_at(float a) { return vram_texel(floor(vwrap(a) * 0.25)); }
float vram_b8(float a)
{
    float aw = vwrap(a);
    float i = floor(aw * 0.25);
    float k = aw - i * 4.0;
    vec4 c = vram_texel(i);
    return k < 1.5 ? (k < 0.5 ? b8(c.r) : b8(c.g)) : (k < 2.5 ? b8(c.b) : b8(c.a));
}
/* the 16-bit word at an even address */
float vram_w16(float a)
{
    float aw = vwrap(a);
    float i = floor(aw * 0.25);
    vec4 c = vram_texel(i);
    return aw - i * 4.0 < 1.0 ? hi16(c) : lo16(c);
}
/* a 5-bit channel as abgr555 widens it */
float c5(float v) { return v * 8.0 + floor(v * 0.25); }
vec4 rgb555(float wd)
{
    return mk4(c5(wrapm(wd, 32.0, 0.03125)), c5(wrapm(floor(wd * 0.03125), 32.0, 0.03125)),
               c5(wrapm(floor(wd * 0.0009765625), 32.0, 0.03125)), 1.0);
}
vec4 cram_rgb(float idx)
{
    vec4 c = cram_texel(idx);
    return mk4(b8(c.r), b8(c.g), b8(c.b), 1.0);
}
/* a 16M-colour dot (32-bit word at a multiple of 4: MSB, B, G, R): opaque when the MSB is set, or
 * always with the layer's transparency off (u_l0.z = TPON: t29, vdp2_render.c's dot_color) */
vec4 rgb24(float a)
{
    vec4 c = vram_at(a);
    if (b8(c.r) < 128.0 && u_l0.z < 0.5) return clear4();
    return mk4(b8(c.a), b8(c.b), b8(c.g), 1.0);
}
/* dot_color: a palette / 2048 / 32K-colour dot (a 32K one transparent when its MSB is clear and the
 * layer's transparency is on) */
vec4 dot_color(float dt, float pal)
{
    float cm = u_l0.y;
    if (cm > 2.5) return dt >= 32768.0 || u_l0.z > 0.5 ? rgb555(dt) : clear4();
    float d;
    float idx;
    if (cm < 0.5) { d = wrapm(dt, 16.0, 0.0625); idx = pal * 16.0 + d; }
    else if (cm < 1.5) { d = wrapm(dt, 256.0, 0.00390625); idx = wrapm(floor(pal * 0.0625), 8.0, 0.125) * 256.0 + d; }
    else { d = wrapm(dt, 2048.0, 0.00048828125); idx = d; }
    if (d < 0.5 && u_l0.z < 0.5) return clear4();
    return cram_rgb(wrapm(idx + u_l0.w, 2048.0, 0.00048828125));
}
/* the dot (inx, iny) of an 8 x 8 cell at byte address cell */
vec4 cell_dot(float cell, float inx, float iny, float pal)
{
    float cm = u_l0.y;
    if (cm < 0.5) {
        float b = vram_b8(cell + iny * 4.0 + floor(inx * 0.5));
        return dot_color(wrapm(inx, 2.0, 0.5) > 0.5 ? wrapm(b, 16.0, 0.0625) : floor(b * 0.0625), pal);
    }
    if (cm < 1.5) return dot_color(vram_b8(cell + iny * 8.0 + inx), pal);
    if (cm < 3.5) return dot_color(vram_w16(cell + (iny * 8.0 + inx) * 2.0), pal);
    return rgb24(cell + (iny * 8.0 + inx) * 4.0);
}
float pick4(vec4 v, float k) { return k < 1.5 ? (k < 0.5 ? v.x : v.y) : (k < 2.5 ? v.z : v.w); }
float plane_base(float pl)
{
    return pl < 7.5 ? (pl < 3.5 ? pick4(u_l7, pl) : pick4(u_l8, pl - 4.0)) : (pl < 11.5 ? pick4(u_l9, pl - 8.0) : pick4(u_l10, pl - 12.0));
}
/* tile_dot: the dot at map position (ax, ay), both already wrapped to the map */
vec4 tile_dot(float ax, float ay)
{
    float cs = u_l2.x;
    float rcs = u_l2.y;
    float px = floor(ax * u_l2.w);
    float py = floor(ay * u_l3.y);
    float ix = ax - px * u_l2.z;
    float iy = ay - py * u_l3.x;
    float pl = py * u_l3.z + px;
    float page = floor(iy * 0.001953125) * u_l3.w + floor(ix * 0.001953125);
    float cx = floor(wrapm(ix, 512.0, 0.001953125) * rcs);
    float cy = floor(wrapm(iy, 512.0, 0.001953125) * rcs);
    float pna = plane_base(pl) + page * u_l4.x + (cy * u_l6.w + cx) * u_l4.y;
    float cn;
    float pal;
    float hf = 0.0;
    float vf = 0.0;
    if (u_l4.z > 0.5) {
        float pn = vram_w16(pna);
        cn = u_l5.x + wrapm(pn, u_l5.y, u_l5.z) * u_l5.w;
        if (u_l6.x > 0.5) { vf = bitf(pn, 0.00048828125); hf = bitf(pn, 0.0009765625); }
        float p12 = floor(pn * 0.000244140625);
        pal = u_l0.y < 0.5 ? p12 + u_l6.y : wrapm(p12, 8.0, 0.125) * 16.0;
    } else {
        vec4 pw = vram_at(pna);
        float hw = hi16(pw);
        cn = wrapm(lo16(pw), 32768.0, 0.000030517578125);
        vf = floor(hw * 0.000030517578125);
        hf = bitf(hw, 0.00006103515625);
        pal = wrapm(hw, 128.0, 0.0078125);
    }
    float cell = cn * 32.0;
    float inx = wrapm(ax, cs, rcs);
    float iny = wrapm(ay, cs, rcs);
    if (hf > 0.5) inx = cs - 1.0 - inx;
    if (vf > 0.5) iny = cs - 1.0 - iny;
    if (u_l4.w > 0.5) {
        cell = cell + (floor(iny * 0.125) * 2.0 + floor(inx * 0.125)) * u_l6.z;
        inx = wrapm(inx, 8.0, 0.125);
        iny = wrapm(iny, 8.0, 0.125);
    }
    return cell_dot(cell, inx, iny, pal);
}
/* bitmap_dot_lin at dot offset o of the bitmap (0 <= o < its size) */
vec4 bitmap_dot(float o)
{
    float cm = u_l0.y;
    float bma = u_l11.x;
    if (cm < 0.5) {
        float b = vram_b8(bma + floor(o * 0.5));
        return dot_color(wrapm(o, 2.0, 0.5) > 0.5 ? wrapm(b, 16.0, 0.0625) : floor(b * 0.0625), u_l11.y);
    }
    if (cm < 1.5) return dot_color(vram_b8(bma + o), u_l11.y);
    if (cm < 3.5) return dot_color(vram_w16(bma + o * 2.0), 0.0);
    return rgb24(bma + o * 4.0);
}
vec4 layer_px(float x, float y)
{
    vec4 pc;
    if (u_l0.x < 3.5) {
        /* nbg_line: the line's start and step (1/256 dots), its map row */
        vec4 t0 = line_texel(2.0 * u_l0.x, y);
        vec4 t1 = line_texel(2.0 * u_l0.x + 1.0, y);
        float ax = floor((u24(t0) + x * hi16(t1)) * 0.00390625);
        float ay = lo16(t1);
        if (lay_kind() > 0.5) {
            ax = wrapm(ax, 2048.0, 0.00048828125);
            if (ax >= 1024.0) ax = ax - 2048.0;
            pc = bitmap_dot(wrapm(ay * u_l1.x + ax, u_l11.z, u_l11.w));
        } else {
            pc = tile_dot(wrapm(ax, u_l1.x, u_l1.z), ay);
        }
    } else {
        /* rbg_line: X + x dX in 16.16 as 65536 (Xi + Si x) + Xf + (256 Sf1 + Sf0) x */
        vec4 tr = line_texel(8.0, y);
        if (x < hi16(tr) || x > lo16(tr)) return clear4();
        vec4 ti = line_texel(9.0, y);
        vec4 tsx = line_texel(10.0, y);
        vec4 tf = line_texel(11.0, y);
        vec4 tg = line_texel(12.0, y);
        float qx = b8(tg.r) * x + floor((hi16(tf) + b8(tg.g) * x) * 0.00390625);
        float qy = b8(tg.b) * x + floor((lo16(tf) + b8(tg.a) * x) * 0.00390625);
        float ix = wrapm(hi16(ti) + hi16(tsx) * x + floor(qx * 0.00390625), u_l1.x, u_l1.z);
        float iy = wrapm(lo16(ti) + lo16(tsx) * x + floor(qy * 0.00390625), u_l1.y, u_l1.w);
        if (lay_kind() > 0.5) pc = bitmap_dot(iy * u_l1.x + ix);
        else pc = tile_dot(ix, iy);
    }
    if (pc.w < 0.5) return clear4();
    if (u_l12.w > 0.5)
        return mk4(clamp(pc.x + u_l12.x, 0.0, 255.0), clamp(pc.y + u_l12.y, 0.0, 255.0), clamp(pc.z + u_l12.z, 0.0, 255.0), 1.0);
    return pc;
}
)

/* pass C: T1 (rows 0 .. 255; program "vdp2 T1", plane_kind() = 0) or T2 (rows 256 ..; "vdp2 T2",
 * plane_kind() = 1) of split_line at (x, row), as the bytes of the word: two programs, so that T1's
 * has no T2 work (the compiler drops it).
 * window_ok is decoded on the CPU (vdp2_gpu.c): with in0 / in1 = the dot inside window 0 / 1 on
 * this line (the Y range folded into x0 > x1), a window control byte is q (vec4) and p: the values
 * w0 = q.x + q.y in0, w1 = q.z + q.w in1, the result p + (1 - 2p) w0 w1 (0 or 1). */
VDP2_CODE(vdp2_core_compose,
float win_val(vec4 q, float p, float in0, float in1)
{
    return p + (1.0 - 2.0 * p) * ((q.x + q.y * in0) * (q.z + q.w * in1));
}
/* the layer at priority position par (band row, T1 meta byte, on, p), window q, at (x, y): its
 * colour and 1 when it shows there (drawn, opaque, inside its window), else alpha 0 */
vec4 shown(vec4 par, vec4 q, float x, float y, float in0, float in1)
{
    if (par.z < 0.5) return mk4(0.0, 0.0, 0.0, 0.0);
    vec4 c = lay_texel(par.x + y, x);
    return mk4(b8(c.r), b8(c.g), b8(c.b), b8(c.a) * win_val(q, par.w, in0, in1));
}
/* Walking up from the lowest priority position: f is the top dot so far (meta = T1's byte; 80 =
 * the back screen: layer 5, priority 0), g the one under it (meta = its priority; 80 mod 8 = 0
 * makes the back screen's). A shown layer d becomes f, the old f becomes g. Written without a loop:
 * libshacccg stops with "fatal internal error" on the loop form of this pass. */
vec4 top_after(vec4 f, vec4 d, float meta)
{
    if (d.w > 0.5) return mk4(d.x, d.y, d.z, meta);
    return f;
}
vec4 under_after(vec4 g, vec4 f, vec4 d)
{
    if (d.w > 0.5) return mk4(f.x, f.y, f.z, wrapm(f.w, 8.0, 0.125));
    return g;
}
vec4 compose_px(float x, float prow)
{
    float lower = plane_kind();
    float y = prow - lower * 256.0;
    vec4 bk = line_texel(13.0, y);
    vec4 tw0 = line_texel(14.0, y);
    vec4 tw1 = line_texel(15.0, y);
    float in0 = x >= hi16(tw0) && x <= lo16(tw0) ? 1.0 : 0.0;
    float in1 = x >= hi16(tw1) && x <= lo16(tw1) ? 1.0 : 0.0;
    vec4 f = mk4(b8(bk.r), b8(bk.g), b8(bk.b), 80.0);
    vec4 g = mk4(b8(bk.r), b8(bk.g), b8(bk.b), 0.0);
    vec4 d = shown(u_p4, u_w4, x, y, in0, in1);
    g = under_after(g, f, d);
    f = top_after(f, d, u_p4.y);
    d = shown(u_p3, u_w3, x, y, in0, in1);
    g = under_after(g, f, d);
    f = top_after(f, d, u_p3.y);
    d = shown(u_p2, u_w2, x, y, in0, in1);
    g = under_after(g, f, d);
    f = top_after(f, d, u_p2.y);
    d = shown(u_p1, u_w1, x, y, in0, in1);
    g = under_after(g, f, d);
    f = top_after(f, d, u_p1.y);
    d = shown(u_p0, u_w0, x, y, in0, in1);
    g = under_after(g, f, d);
    f = top_after(f, d, u_p0.y);
    if (lower < 0.5) return f;
    /* T2 is the dot under T1 only where T1 has colour calculation, else the back screen; bit 7:
     * the sprite may show (sprite layer on, x < 512, inside the sprite window) */
    float spr = (x < u_spr.x ? 128.0 : 0.0) * win_val(u_sprw, u_spr.y, in0, in1);   /* u_spr.x: 512, 1024 (hi-res) or 0 */
    if (bitf(f.w, 0.125) < 0.5) return mk4(b8(bk.r), b8(bk.g), b8(bk.b), spr);
    return mk4(g.x, g.y, g.z, g.w + spr);
}
)

#ifndef VDP2_SHADERS_AS_C
#include <stdio.h>
#include <string.h>

/* the vertex shader of both passes (the same text as gpu_shaders.h's vs_simple) */
static const char vs_vdp2[] =
    "attribute vec2 a_xy;\n"
    "attribute vec2 a_uv;\n"
    "varying vec2 v_uv;\n"
    "void main()\n"
    "{\n"
    "    v_uv = a_uv;\n"
    "    gl_Position = vec4(a_xy.x, a_xy.y, 0.0, 1.0);\n"
    "}\n";

/* GLSL glue of pass L: VRAM 512 x 256, CRAM 2048 x 1, LINE 16 x 256 (texel centres, exact) */
static const char fs_vdp2_layer_glue[] =
    "precision highp float;\n"
    "uniform sampler2D u_vram;\n"
    "uniform sampler2D u_cramt;\n"
    "uniform sampler2D u_line;\n"
    "uniform vec4 u_l0;\nuniform vec4 u_l1;\nuniform vec4 u_l2;\nuniform vec4 u_l3;\nuniform vec4 u_l4;\n"
    "uniform vec4 u_l5;\nuniform vec4 u_l6;\nuniform vec4 u_l7;\nuniform vec4 u_l8;\nuniform vec4 u_l9;\n"
    "uniform vec4 u_l10;\nuniform vec4 u_l11;\nuniform vec4 u_l12;\n"
    "varying vec2 v_uv;\n"
    "float chk(float a) { return a; }\n"
    "vec4 mk4(float a, float b, float c, float d) { return vec4(a, b, c, d); }\n"
    "vec4 vram_texel(float i)\n"
    "{\n"
    "    float ty = floor(i * 0.001953125);\n"
    "    return texture2DLod(u_vram, vec2((i - ty * 512.0 + 0.5) * 0.001953125, (ty + 0.5) * 0.00390625), 0.0);\n"
    "}\n"
    "vec4 cram_texel(float i) { return texture2DLod(u_cramt, vec2((i + 0.5) * 0.00048828125, 0.5), 0.0); }\n"
    "vec4 line_texel(float col, float y) { return texture2DLod(u_line, vec2((col + 0.5) * 0.0625, (y + 0.5) * 0.00390625), 0.0); }\n";

static const char fs_vdp2_kind_cell[] = "float lay_kind() { return 0.0; }\n";
static const char fs_vdp2_kind_bitmap[] = "float lay_kind() { return 1.0; }\n";

static const char fs_vdp2_layer_main[] =
    "void main()\n"
    "{\n"
    "    vec2 pp = floor(v_uv);\n"
    "    vec4 o = layer_px(pp.x, pp.y);\n"
    "    gl_FragColor = (o + vec4(0.25, 0.25, 0.25, 0.25)) / 255.0;\n"
    "}\n";

/* GLSL glue of pass C: LINE, the layer target (704 x 1280) */
static const char fs_vdp2_compose_glue[] =
    "precision highp float;\n"
    "uniform sampler2D u_line;\n"
    "uniform sampler2D u_lay;\n"
    "uniform vec4 u_p0;\nuniform vec4 u_p1;\nuniform vec4 u_p2;\nuniform vec4 u_p3;\nuniform vec4 u_p4;\n"
    "uniform vec4 u_w0;\nuniform vec4 u_w1;\nuniform vec4 u_w2;\nuniform vec4 u_w3;\nuniform vec4 u_w4;\n"
    "uniform vec4 u_spr;\nuniform vec4 u_sprw;\n"
    "varying vec2 v_uv;\n"
    "float chk(float a) { return a; }\n"
    "vec4 mk4(float a, float b, float c, float d) { return vec4(a, b, c, d); }\n"
    "vec4 line_texel(float col, float y) { return texture2DLod(u_line, vec2((col + 0.5) * 0.0625, (y + 0.5) * 0.00390625), 0.0); }\n"
    "vec4 lay_texel(float ly, float x) { return texture2DLod(u_lay, vec2((x + 0.5) / 704.0, (ly + 0.5) / 1280.0), 0.0); }\n";

static const char fs_vdp2_kind_t1[] = "float plane_kind() { return 0.0; }\n";
static const char fs_vdp2_kind_t2[] = "float plane_kind() { return 1.0; }\n";

static const char fs_vdp2_compose_main[] =
    "void main()\n"
    "{\n"
    "    vec2 pp = floor(v_uv);\n"
    "    vec4 o = compose_px(pp.x, pp.y);\n"
    "    gl_FragColor = (o + vec4(0.25, 0.25, 0.25, 0.25)) / 255.0;\n"
    "}\n";

/* append a stringified core, one statement per line (error messages get useful line numbers) */
static inline void vdp2_cat_core(char *buf, size_t n, const char *core)
{
    size_t k = strlen(buf);
    for (const char *p = core; *p && k + 2 < n; p++) {
        buf[k++] = *p;
        if (*p == ';' || *p == '{' || *p == '}') buf[k++] = '\n';
    }
    if (k + 1 < n) buf[k++] = '\n';
    buf[k] = 0;
}

/* The fragment shader of program k: 0 = "vdp2 cell", 1 = "vdp2 bitmap", 2 = "vdp2 T1", 3 = "vdp2 T2".
 * Returns its length (0 when buf is too small). */
static inline size_t vdp2_fs_source(int k, char *buf, size_t n)
{
    if (n < 2) return 0;
    if (k < 2) {
        snprintf(buf, n, "%s%s", fs_vdp2_layer_glue, k ? fs_vdp2_kind_bitmap : fs_vdp2_kind_cell);
        vdp2_cat_core(buf, n, vdp2_core_common);
        vdp2_cat_core(buf, n, vdp2_core_layer);
        snprintf(buf + strlen(buf), n - strlen(buf), "%s", fs_vdp2_layer_main);
    } else {
        snprintf(buf, n, "%s%s", fs_vdp2_compose_glue, k == 2 ? fs_vdp2_kind_t1 : fs_vdp2_kind_t2);
        vdp2_cat_core(buf, n, vdp2_core_common);
        vdp2_cat_core(buf, n, vdp2_core_compose);
        snprintf(buf + strlen(buf), n - strlen(buf), "%s", fs_vdp2_compose_main);
    }
    size_t len = strlen(buf);
    return len + 1 < n ? len : 0;
}
#endif

#endif
