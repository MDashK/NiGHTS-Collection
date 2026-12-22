/* GLSL of the cache composition (vdp2_gpu=2, GPU plan R1): "vdp2 cells T1", "vdp2 cells T2" and
 * "vdp2 bitmaps" draw T1 and T2 of gpu_iface.h from the cell cache (src/runtime/vdp2_cache.h: data,
 * uniforms) instead of passes L and C (gpu_vdp2_shaders.h, vdp2_gpu=1).
 *
 * Written, like gpu_vdp2_shaders.h, in the subset of GLSL ES 1.0 that is also C (see its rules): the
 * text is a string for vitaGL here, and C code for the host's transcription check when
 * VDP2_SHADERS_AS_C is defined (work/gpu2/s3/check/vdp2c_check.c supplies the glue: textures,
 * uniforms, mk4, b8v, b8rg, prog_kind, t2_kind). vdp2_core_common (b8, wrapm, ...) comes from
 * gpu_vdp2_shaders.h. Every value is an integer below 2^24 or an exact texel coordinate. A byte read
 * from a texture goes through b8 / b8v / b8rg (rounded: exact also for fp16 texture values)
 * wherever it is computed with; it is used unrounded (byte * 255: off by up to 0.13 with fp16
 * values, 0.38 for a 16-bit value below 705) only where it places a texture coordinate at a texel
 * centre (a line's first map cell column and dot, its map row and dot row; a map entry's palette
 * byte until it is rounded for the dot found), where it is tested half a dot away from any integer
 * (window edges) or compared with 0.5 (a map entry's A, 0 or 255; an atlas dot, 0 or >= 1).
 * Per dot: the windows (only when some layer or the sprite uses one), then the priority positions
 * front to back (unrolled: libshacccg failed on the loop form of pass C); a position is skipped
 * outside its window, and the walk stops at the first dot that shows (T2: at the one under it when
 * that one has colour calculation); the colour RAM is read once, for the dot found. An empty map
 * entry (A = 255) skips the atlas.
 */
#ifndef VITA_GPU_VDP2C_SHADERS_H
#define VITA_GPU_VDP2C_SHADERS_H

#include "gpu_vdp2_shaders.h"
#include "vdp2_cache.h"

/* Specialised cells programs: sp_np() (the positions compiled: 1 + the last one with a layer),
 * sp_win() (the windows), sp_rg() (RBG0 by the general rotation maths), sp_cc() (T2: a layer with
 * colour calculation) are constants of each program, so that the compiler drops what a picture
 * does not use (on the Vita's compiler the branches of vc_compose cost much of their length even
 * where they are not taken). A program draws any picture whose specialisation it covers: as many
 * positions or more, and every feature the picture has. The bitmaps program is always the general
 * one. Bits: 0-2 positions, 3 windows, 4 RBG0 maths, 5 colour calculation, 6 (t42) an NBG with
 * horizontal zoom (sp_zm()): a program with it draws only pictures that have one, and none without it
 * draws them, so that the others stay as they were; the general T1 / T2 programs have it too. */
#define VDP2C_SP_ALL (5u | 8u | 16u | 32u)
#define VDP2C_SP_ZOOM 64u
static inline unsigned vdp2c_spec_of(const float (*u)[4])
{
    unsigned np = 0, rg = u[VDP2C_U_G1][0] > 0.5f, zm = 0;
    for (unsigned k = 0; k < 5; k++) {
        if (u[VDP2C_U_A + k][0] > 0.5f) np = k + 1;
        if (u[VDP2C_U_A + k][0] > 1.5f && u[VDP2C_U_A + k][0] < 2.5f) rg = 1;
        if (u[VDP2C_U_A + k][0] > 0.5f && u[VDP2C_U_A + k][0] < 1.5f && u[VDP2C_U_B + k][1] > 0.5f) zm = VDP2C_SP_ZOOM;
    }
    return np | (u[VDP2C_U_G2][2] > 0.5f ? 8u : 0u) | (rg ? 16u : 0u) | (u[VDP2C_U_G0][3] > 0.5f ? 32u : 0u) | zm;
}
static inline int vdp2c_spec_covers(unsigned prog, unsigned pic) { return (prog & 7u) >= (pic & 7u) && (pic & ~prog & 56u) == 0 && !((pic ^ prog) & VDP2C_SP_ZOOM); }
/* the specialisations built (besides the general one), T1 then T2, smallest first: the first that
 * covers a picture draws it (T1 is never told colour calculation: its sp_cc() is 1). From the
 * host's pad runs and demo (work/t9/cfgstat.sh, widescreen): NiGHTS in play 5 positions with
 * windows and colour calculation, Christmas 4; menus and cards 1-3 positions, mostly without
 * colour calculation (T2 then the back screen: 18-54 instructions instead of 742); the general
 * RBG0 maths only in a dozen pictures (the general programs). Without RBG0's maths "vdp2 cells T1"
 * has 425 instructions instead of 600 with 5 positions, 239 with 3 (Vita3K, work/t9/csc). */
/* t35 (test 31: NiGHTS' boss at ~20 fps, the GPU 43-48 ms a picture): every boss picture with RBG0 by the
 * general maths went to the general programs, T1 and T2, as no specialisation had bit 16; before RBG0
 * turns to its general maths the boss draws with T1 22 / 23 / 2c and T2 05 / 0d (no colour
 * calculation: T2 is then the back screen, the walk and RBG0's maths compiled out as stt is the
 * constant 2). Added after the others (a picture without bit 16 picks the same program as before):
 * T1 2, 3 and 4 positions (windows) with RBG0 maths, T2 5 with windows and RBG0 maths, no colour
 * calculation. */
#define VDP2C_NSPEC 8
static const unsigned vdp2c_spec_list[2][VDP2C_NSPEC] = {{2u | 32u, 3u | 32u, 4u | 8u | 32u, 5u | 8u | 32u, 2u | 16u | 32u,
                                                          3u | 16u | 32u, 4u | 8u | 16u | 32u, 0},
                                                         {5u, 5u | 8u, 2u | 32u, 4u | 8u | 32u, 5u | 8u | 32u, 5u | 8u | 16u, 0, 0}};
static inline int vdp2c_spec_pick(int t2, unsigned pic, const int *built)
{
    if (!t2) pic |= 32u;
    for (int i = 0; i < VDP2C_NSPEC; i++)
        if (vdp2c_spec_list[t2][i] && built[i] && vdp2c_spec_covers(vdp2c_spec_list[t2][i], pic)) return i;
    return -1;
}
/* "vdp2 cells T12"'s specialisations (t23), smallest first, the general one last: menus 2-3 positions
 * without colour calculation, 2 with it, Christmas in play 4 with windows, NiGHTS 5. t29: 3 and 4 with
 * colour calculation and no windows: vdp2_cache.c now leaves out a layer empty on every line (NiGHTS
 * in play: NBG2 in most pictures) and windows with no dot inside (every picture of play that had
 * windows), so NiGHTS' play is mostly 4 positions without windows (host EMPTY_STAT) */
/* t35: NiGHTS' boss with RBG0 by the general maths (the general walk until now): 2, 3 or 4 positions
 * with windows, no colour calculation (test 31's T1 22 / 23 / 2c, T2 05 / 0d before RBG0's maths) */
/* t40: the same with colour calculation (test 37: Twin Seeds, and Reala's pictures with it, took the general
 * walk, 632 instructions) */
/* t42: a boss with NBG1 zoomed over the turning floor (test 39: 3 positions, RBG0 maths, colour
 * calculation), and any other picture with a zoom */
#define VDP2C_NFSPEC 15
static const unsigned vdp2c_fspec_list[VDP2C_NFSPEC] = {2u, 3u, 2u | 32u, 3u | 32u, 4u | 32u, 4u | 8u | 32u, 5u | 8u | 32u,
                                                         2u | 16u, 3u | 16u, 2u | 16u | 32u, 3u | 16u | 32u, 4u | 8u | 16u,
                                                         3u | 16u | 32u | VDP2C_SP_ZOOM, VDP2C_SP_ALL | VDP2C_SP_ZOOM, VDP2C_SP_ALL};
static inline int vdp2c_fspec_pick(unsigned pic, const int *built)
{
    for (int i = 0; i < VDP2C_NFSPEC; i++)
        if (built[i] && vdp2c_spec_covers(vdp2c_fspec_list[i], pic)) return i;
    return -1;
}

VDP2_CODE(vdp2c_core,
/* window_ok decoded on the CPU (vdp2_gpu.c): q, p of a window control byte; in0 / in1 = the dot is
 * inside window 0 / 1 on its line */
float vc_win(vec4 q, float p, float in0, float in1)
{
    return p + (1.0 - 2.0 * p) * ((q.x + q.y * in0) * (q.z + q.w * in1));
}
/* the dot (inx, iny) of map cell (cx, cy) of the layer whose region starts at map u b.z, v c.z:
 * mk4(B of the entry, the dot, 0, > 0.5 when it shows), B and the dot as byte * 255, not rounded
 * (only the dot found needs them exact: vc_compose rounds them). The slot's column and row are
 * rounded (they are multiplied by 8); cx, inx, cy, iny may be off by up to 0.13 (they only place
 * texture coordinates at texel centres). Dot 0 reads 0 in any precision, a dot >= 1 at least 0.87. */
vec4 vc_cell(float cx, float inx, float cy, float iny, vec4 b, vec4 c)
{
    vec4 e = map_tex(cx * 0.001953125 + b.z, cy * 0.001953125 + c.z);
    if (e.a > 0.5) return mk4(0.0, 0.0, 0.0, 0.0);
    vec4 eb = b8rg(e);
    vec4 d = atlas_tex(eb.r * 0.0078125 + (inx + 0.5) * 0.0009765625, eb.g * 0.0078125 + (iny + 0.5) * 0.0009765625);
    return mk4(eb.b, d.r * 255.0, 0.0, d.r * 255.0 + b.w);
}
/* RBG0 with the general rotation maths of pass L (16.16 split: X + x dX = 65536 (Xi + Si x) + Xf +
 * (256 Sf1 + Sf0) x): mk4(cx, inx, cy, iny) of its dot x, cx = -1 outside the line's [xa, xb] */
vec4 vc_rbg(float x, float yv)
{
    float u0 = u_g1.y;
    vec4 tr = b8v(line_tex(u0, yv));
    if (x < tr.r * 256.0 + tr.g || x > tr.b * 256.0 + tr.a) return mk4(-1.0, 0.0, 0.0, 0.0);
    vec4 ti = b8v(line_tex(u0 + 0.03125, yv));
    vec4 tsx = b8v(line_tex(u0 + 0.0625, yv));
    vec4 tf = b8v(line_tex(u0 + 0.09375, yv));
    vec4 tg = b8v(line_tex(u0 + 0.125, yv));
    float qx = tg.r * x + floor((tf.r * 256.0 + tf.g + tg.g * x) * 0.00390625);
    float qy = tg.b * x + floor((tf.b * 256.0 + tf.a + tg.a * x) * 0.00390625);
    float ix = wrapm(ti.r * 256.0 + ti.g + (tsx.r * 256.0 + tsx.g) * x + floor(qx * 0.00390625), u_g1.z, u_g1.w);
    float iy = wrapm(ti.b * 256.0 + ti.a + (tsx.b * 256.0 + tsx.a) * x + floor(qy * 0.00390625), u_g2.x, u_g2.y);
    float cx = floor(ix * 0.125);
    float cy = floor(iy * 0.125);
    return mk4(cx, ix - cx * 8.0, cy, iy - cy * 8.0);
}
float vc_c5(float v) { return v * 8.0 + floor(v * 0.25); }
/* a bitmap layer's dot (NBG, 16M or 32K colours; bitmap_dot_lin): mk4(R, G, B, 1) or 0 0 0 0; c.x
 * the layer's TPON (t29: 1, a dot with its MSB clear is a colour too, vdp2_render.c's dot_color) */
vec4 vc_bmp(vec4 a, vec4 b, vec4 c, float x, float yv)
{
    vec4 t0 = b8v(line_tex(a.y, yv));
    vec4 t1 = b8v(line_tex(a.y + 0.03125, yv));
    float ax = floor((t0.r * 65536.0 + t0.g * 256.0 + t0.b + x * (t1.r * 256.0 + t1.g)) * 0.00390625);
    ax = wrapm(ax, 2048.0, 0.00048828125);
    if (ax >= 1024.0) ax = ax - 2048.0;
    float o = wrapm((t1.b * 256.0 + t1.a) * b.x + ax, b.z, b.w);
    if (a.x < 3.5) {
        vec4 v = b8v(vram_texel(wrapm(b.y + o, 131072.0, 0.00000762939453125)));
        return mk4(v.a, v.b, v.g, v.r >= 128.0 || c.x > 0.5 ? 1.0 : 0.0);
    }
    float hw = floor(o * 0.5);
    vec4 v = b8v(vram_texel(wrapm(b.y + hw, 131072.0, 0.00000762939453125)));
    float wd = o - hw * 2.0 < 0.5 ? v.r * 256.0 + v.g : v.b * 256.0 + v.a;
    if (wd < 32768.0 && c.x < 0.5) return mk4(0.0, 0.0, 0.0, 0.0);
    return mk4(vc_c5(wrapm(wd, 32.0, 0.03125)), vc_c5(wrapm(floor(wd * 0.03125), 32.0, 0.03125)),
               vc_c5(wrapm(floor(wd * 0.0009765625), 32.0, 0.03125)), 1.0);
}
/* the layer at a priority position (a, b, c = u_ak, u_bk, u_ck) at x on the line at LINE v yv
 * (rg: RBG0's cell when it uses the general maths): cells vc_cell's mk4(palette byte, dot, 0, > 0.5
 * when it shows), bitmaps mk4(R, G, B, 1 when it shows) */
vec4 vc_pos(vec4 a, vec4 b, vec4 c, float x, float yv, vec4 rg, vec4 tb)
{
    if (prog_kind() > 0.5) return vc_bmp(a, b, c, x, yv);
    float cx = rg.x;
    float inx = rg.y;
    float cy = rg.z;
    float iny = rg.w;
    if (sp_rg() < 0.5 || a.x < 1.5) {
        /* one add per dot: the line's first map cell column XI >> 3 and the dot XI & 7 in it, its
         * cell row and dot row (unrounded bytes: their errors stay below 0.13, and the floor below
         * is taken half a dot away from any integer); tb: the LINE texel of its column a.y on the
         * line (line_p0 .. line_p4) */
        float xz = x;
        if (sp_zm() > 0.5 && b.y > 0.5) {
            /* t42: horizontal zoom: the start's 1/256 dots and the step, the next column (below 2^24) */
            vec4 tz = b8v(line_tex(a.y + 0.03125, yv));
            xz = floor((tz.r + x * (tz.g * 256.0 + tz.b)) * 0.00390625);
        }
        float t8 = tb.g * 255.0 + xz;
        float q = floor((t8 + 0.5) * 0.125);
        cx = tb.r * 255.0 + q;
        if (sp_zm() > 0.5 && b.y > 0.5) cx = wrapm(floor(cx + 0.5), b.x, c.y);
        else if (cx > b.x - 0.5) cx = cx - b.x;
        inx = t8 - q * 8.0;
        cy = tb.b * 255.0;
        iny = tb.a * 255.0;
    } else if (cx < 0.0) return mk4(0.0, 0.0, 0.0, 0.0);
    return vc_cell(cx, inx, cy, iny, b, c);
}
/* 1 when the layer at a position shows wherever its window lets it, without reading it: cells with
 * one add per dot (no RBG0 range) whose dot 0 is opaque (TPON): no dot is transparent */
float vc_opaque(vec4 a, vec4 b) { return prog_kind() < 0.5 && a.x < 1.5 && b.w > 0.5 ? 1.0 : 0.0; }
/* T1 (rows 0 ..) or T2 (rows 256 ..) of split_line at (x, prow), as the bytes of the word: cells
 * one program per plane (t2_kind() 0 / 1), bitmaps one program, the plane told by the row; both
 * rectangles with the same uniforms. stt: 0 looking for the top dot, 1 (T2) for the one under it,
 * 2 done; rm: the meta byte of the dot found (T1: priority + 8 cc + 16 layer; T2: priority), < 0
 * none: the back screen. Bitmap pictures have
 * at most two layers (NBG0 / NBG1): positions 2-4 only in "vdp2 cells".
 * T2 shortcuts: no layer with colour calculation (u_g0.w = 0): T2 is the back screen everywhere,
 * no walk; T1's dot found on a layer that is opaque everywhere (vc_opaque): only whether it shows
 * matters to T2, not its colour, so it is not read. */
vec4 vc_compose(float x, float prow)
{
    float lower = t2_kind() < -0.5 ? (prow > 255.5 ? 1.0 : 0.0) : t2_kind();
    float y = prow - lower * 256.0;
    float yv = (y + 0.5) * 0.00390625;
    float in0 = 0.0;
    float in1 = 0.0;
    if (sp_win() > 0.5 && u_g2.z > 0.5) {
        /* windows 0 / 1 on this line: x0, x1 as bytes * 255, not rounded (the CPU clamps them to w
         * <= 704 and writes 1, 0 for none: off by less than 0.38 with fp16 texture values); inside
         * when x + 0.5 - x0 and x1 + 0.5 - x are both positive (never both negative: x0 <= x1 + 1) */
        vec4 w0 = line_w0(yv);
        vec4 w1 = line_w1(yv);
        float xh = x + 0.5;
        in0 = (xh - w0.r * 65280.0 - w0.g * 255.0) * (w0.b * 65280.0 + w0.a * 255.0 + 1.0 - xh) > 0.0 ? 1.0 : 0.0;
        in1 = (xh - w1.r * 65280.0 - w1.g * 255.0) * (w1.b * 65280.0 + w1.a * 255.0 + 1.0 - xh) > 0.0 ? 1.0 : 0.0;
    }
    float stt = lower > 0.5 && (sp_cc() < 0.5 || u_g0.w < 0.5) ? 2.0 : 0.0;
    /* T1 under the sprite (u_hs.x = the polygon scale: "vdp2 cells T1" reads the frame buffer on
     * display and the merge's word table, spr_hide): hs = the lowest priority of the sprite dots over
     * this dot when each shows without colour calculation, else 0. The walk stops at the first
     * position of priority <= hs: whatever it or a later one shows, the merge puts the sprite on top
     * (sp >= T1's priority) and never reads T1 there. T1 is then 0 0 0 with the meta byte of that
     * priority, no colour calculation and layer 6 (none: a mark); T2 the back screen (t1_cc) */
    float hs = 0.0;
    if (spr_on() > 0.5 && lower < 0.5 && u_hs.x > 0.5 && x < u_g0.y && vc_win(u_sprw, u_g0.z, in0, in1) > 0.5) hs = spr_hide(x, y);
    /* T2 where T1's dot has no colour calculation (u_g0.x = 1: "vdp2 cells T2" drawn after T1, in a
     * scene of its own, reads T1 from the planes; t1_cc: bit 3 of its meta byte): the walk would find
     * that dot again and stop at it (its layer's u_c.w = 0), giving the back screen; it is not walked */
    if (lower > 0.5 && stt < 0.5 && u_g0.x > 0.5 && t1_cc(x, y) < 0.5) stt = 2.0;
    float rm = -1.0;
    /* under the sprite from position 0 on: RBG0's maths and the line's flags are not needed */
    if (spr_on() > 0.5 && sp_np() > 0.5 && stt < 0.5 && u_a0.x > 0.5 && hs > u_a0.w - 0.5) { stt = 2.0; rm = 96.0 + u_a0.w; }
    vec4 rg = mk4(-1.0, 0.0, 0.0, 0.0);
    if (prog_kind() < 0.5 && sp_rg() > 0.5 && stt < 1.5 && u_g1.x > 0.5) rg = vc_rbg(x, yv);
    /* LINE column 28: positions 0-3 whose layer has only empty cells on this line (vdp2_cache.c):
     * skipped without reading them (0 or 255: compared with 0.5 in any precision) */
    vec4 ef = mk4(0.0, 0.0, 0.0, 0.0);
    if (prog_kind() < 0.5 && sp_np() > 0.5 && stt < 1.5) ef = line_ef(yv);
    vec4 res = mk4(0.0, 0.0, 0.0, 0.0);
    vec4 roff = res;
    vec4 d = res;
    if (sp_np() > 0.5 && stt < 1.5 && u_a0.x > 0.5 && ef.x < 0.5 && vc_win(u_w0, u_o0.w, in0, in1) > 0.5) {
        if (lower > 0.5 && stt < 0.5 && vc_opaque(u_a0, u_b0) > 0.5) d = mk4(0.0, 0.0, 0.0, 1.0);
        else d = vc_pos(u_a0, u_b0, u_c0, x, yv, rg, line_p0(yv));
        if (d.w > 0.5) {
            if (lower < 0.5 || stt > 0.5) { res = d; roff = u_o0; rm = lower < 0.5 ? u_a0.z : u_a0.w; stt = 2.0; }
            else stt = u_c0.w > 0.5 ? 1.0 : 2.0;
        }
    }
    if (spr_on() > 0.5 && sp_np() > 1.5 && stt < 0.5 && u_a1.x > 0.5 && hs > u_a1.w - 0.5) { stt = 2.0; rm = 96.0 + u_a1.w; }
    if (sp_np() > 1.5 && stt < 1.5 && u_a1.x > 0.5 && ef.y < 0.5 && vc_win(u_w1, u_o1.w, in0, in1) > 0.5) {
        if (lower > 0.5 && stt < 0.5 && vc_opaque(u_a1, u_b1) > 0.5) d = mk4(0.0, 0.0, 0.0, 1.0);
        else d = vc_pos(u_a1, u_b1, u_c1, x, yv, rg, line_p1(yv));
        if (d.w > 0.5) {
            if (lower < 0.5 || stt > 0.5) { res = d; roff = u_o1; rm = lower < 0.5 ? u_a1.z : u_a1.w; stt = 2.0; }
            else stt = u_c1.w > 0.5 ? 1.0 : 2.0;
        }
    }
    if (spr_on() > 0.5 && sp_np() > 2.5 && stt < 0.5 && u_a2.x > 0.5 && hs > u_a2.w - 0.5) { stt = 2.0; rm = 96.0 + u_a2.w; }
    if (prog_kind() < 0.5 && sp_np() > 2.5 && stt < 1.5 && u_a2.x > 0.5 && ef.z < 0.5 && vc_win(u_w2, u_o2.w, in0, in1) > 0.5) {
        if (lower > 0.5 && stt < 0.5 && vc_opaque(u_a2, u_b2) > 0.5) d = mk4(0.0, 0.0, 0.0, 1.0);
        else d = vc_pos(u_a2, u_b2, u_c2, x, yv, rg, line_p2(yv));
        if (d.w > 0.5) {
            if (lower < 0.5 || stt > 0.5) { res = d; roff = u_o2; rm = lower < 0.5 ? u_a2.z : u_a2.w; stt = 2.0; }
            else stt = u_c2.w > 0.5 ? 1.0 : 2.0;
        }
    }
    if (spr_on() > 0.5 && sp_np() > 3.5 && stt < 0.5 && u_a3.x > 0.5 && hs > u_a3.w - 0.5) { stt = 2.0; rm = 96.0 + u_a3.w; }
    if (prog_kind() < 0.5 && sp_np() > 3.5 && stt < 1.5 && u_a3.x > 0.5 && ef.w < 0.5 && vc_win(u_w3, u_o3.w, in0, in1) > 0.5) {
        if (lower > 0.5 && stt < 0.5 && vc_opaque(u_a3, u_b3) > 0.5) d = mk4(0.0, 0.0, 0.0, 1.0);
        else d = vc_pos(u_a3, u_b3, u_c3, x, yv, rg, line_p3(yv));
        if (d.w > 0.5) {
            if (lower < 0.5 || stt > 0.5) { res = d; roff = u_o3; rm = lower < 0.5 ? u_a3.z : u_a3.w; stt = 2.0; }
            else stt = u_c3.w > 0.5 ? 1.0 : 2.0;
        }
    }
    if (spr_on() > 0.5 && sp_np() > 4.5 && stt < 0.5 && u_a4.x > 0.5 && hs > u_a4.w - 0.5) { stt = 2.0; rm = 96.0 + u_a4.w; }
    if (prog_kind() < 0.5 && sp_np() > 4.5 && stt < 1.5 && u_a4.x > 0.5 && vc_win(u_w4, u_o4.w, in0, in1) > 0.5) {
        if (lower > 0.5 && stt < 0.5 && vc_opaque(u_a4, u_b4) > 0.5) d = mk4(0.0, 0.0, 0.0, 1.0);
        else d = vc_pos(u_a4, u_b4, u_c4, x, yv, rg, line_p4(yv));
        if (d.w > 0.5) {
            if (lower < 0.5 || stt > 0.5) { res = d; roff = u_o4; rm = lower < 0.5 ? u_a4.z : u_a4.w; stt = 2.0; }
            else stt = u_c4.w > 0.5 ? 1.0 : 2.0;
        }
    }
    /* T2 bit 7: the sprite may show (u_g0.y: the dots the frame buffer covers, 512 or 1024 in a hi-res
     * picture, 0 with the sprite layer off; inside the sprite window) */
    float spr = 0.0;
    if (lower > 0.5) spr = (x < u_g0.y ? 128.0 : 0.0) * vc_win(u_sprw, u_g0.z, in0, in1);
    if (spr_on() > 0.5 && rm > 95.5) return mk4(0.0, 0.0, 0.0, rm);
    if (rm < 0.0) {
        vec4 bk = b8v(line_bk(yv));
        return mk4(bk.r, bk.g, bk.b, lower > 0.5 ? spr : 80.0);
    }
    vec4 cl = res;
    if (prog_kind() < 0.5) cl = b8v(cram_tex(floor(res.r + 0.5) * 16.0 + floor(res.g + 0.5)));
    return mk4(clamp(cl.r + roff.r, 0.0, 255.0), clamp(cl.g + roff.g, 0.0, 255.0), clamp(cl.b + roff.b, 0.0, 255.0), rm + spr);
}/* "vdp2 cells T12" (vdp2_fused=1, t23): T1 and T2 of the dot in one walk, as a packed texel
 * (gpu_unpack.h): the positions, windows, flags and RBG0 maths of vc_compose, the first dot that
 * shows is T1's, the next one T2's when T1's layer has colour calculation (u_ck.w; T2 otherwise, or
 * none found, the back screen: position 5). vc_cidx: the colour RAM index cram_tex reads (it clamps
 * past 2047: the index is kept at 2047 there). Cells only (bitmaps: "vdp2 bitmaps"). */
float vc_cidx(vec4 d)
{
    float i = floor(d.r + 0.5) * 16.0 + floor(d.g + 0.5);
    return i > 2047.0 ? 2047.0 : i;
}
vec4 vc_fused(float x, float y)
{
    float yv = (y + 0.5) * 0.00390625;
    float in0 = 0.0;
    float in1 = 0.0;
    if (sp_win() > 0.5 && u_g2.z > 0.5) {
        vec4 w0 = line_w0(yv);
        vec4 w1 = line_w1(yv);
        float xh = x + 0.5;
        in0 = (xh - w0.r * 65280.0 - w0.g * 255.0) * (w0.b * 65280.0 + w0.a * 255.0 + 1.0 - xh) > 0.0 ? 1.0 : 0.0;
        in1 = (xh - w1.r * 65280.0 - w1.g * 255.0) * (w1.b * 65280.0 + w1.a * 255.0 + 1.0 - xh) > 0.0 ? 1.0 : 0.0;
    }
    float stt = 0.0;
    float i1 = 0.0;
    float p1 = 5.0;
    float i2 = 0.0;
    float p2 = 5.0;
    vec4 rg = mk4(-1.0, 0.0, 0.0, 0.0);
    if (sp_rg() > 0.5 && u_g1.x > 0.5) rg = vc_rbg(x, yv);
    vec4 ef = mk4(0.0, 0.0, 0.0, 0.0);
    if (sp_np() > 0.5) ef = line_ef(yv);
    vec4 d = ef;
    if (sp_np() > 0.5 && u_a0.x > 0.5 && ef.x < 0.5 && vc_win(u_w0, u_o0.w, in0, in1) > 0.5) {
        d = vc_pos(u_a0, u_b0, u_c0, x, yv, rg, line_p0(yv));
        if (d.w > 0.5) {
            if (stt > 0.5) { i2 = vc_cidx(d); p2 = 0.0; stt = 2.0; }
            else { i1 = vc_cidx(d); p1 = 0.0; stt = sp_cc() > 0.5 && u_c0.w > 0.5 ? 1.0 : 2.0; }
        }
    }
    if (sp_np() > 1.5 && stt < 1.5 && u_a1.x > 0.5 && ef.y < 0.5 && vc_win(u_w1, u_o1.w, in0, in1) > 0.5) {
        d = vc_pos(u_a1, u_b1, u_c1, x, yv, rg, line_p1(yv));
        if (d.w > 0.5) {
            if (stt > 0.5) { i2 = vc_cidx(d); p2 = 1.0; stt = 2.0; }
            else { i1 = vc_cidx(d); p1 = 1.0; stt = sp_cc() > 0.5 && u_c1.w > 0.5 ? 1.0 : 2.0; }
        }
    }
    if (sp_np() > 2.5 && stt < 1.5 && u_a2.x > 0.5 && ef.z < 0.5 && vc_win(u_w2, u_o2.w, in0, in1) > 0.5) {
        d = vc_pos(u_a2, u_b2, u_c2, x, yv, rg, line_p2(yv));
        if (d.w > 0.5) {
            if (stt > 0.5) { i2 = vc_cidx(d); p2 = 2.0; stt = 2.0; }
            else { i1 = vc_cidx(d); p1 = 2.0; stt = sp_cc() > 0.5 && u_c2.w > 0.5 ? 1.0 : 2.0; }
        }
    }
    if (sp_np() > 3.5 && stt < 1.5 && u_a3.x > 0.5 && ef.w < 0.5 && vc_win(u_w3, u_o3.w, in0, in1) > 0.5) {
        d = vc_pos(u_a3, u_b3, u_c3, x, yv, rg, line_p3(yv));
        if (d.w > 0.5) {
            if (stt > 0.5) { i2 = vc_cidx(d); p2 = 3.0; stt = 2.0; }
            else { i1 = vc_cidx(d); p1 = 3.0; stt = sp_cc() > 0.5 && u_c3.w > 0.5 ? 1.0 : 2.0; }
        }
    }
    if (sp_np() > 4.5 && stt < 1.5 && u_a4.x > 0.5 && vc_win(u_w4, u_o4.w, in0, in1) > 0.5) {
        d = vc_pos(u_a4, u_b4, u_c4, x, yv, rg, line_p4(yv));
        if (d.w > 0.5) {
            if (stt > 0.5) { i2 = vc_cidx(d); p2 = 4.0; stt = 2.0; }
            else { i1 = vc_cidx(d); p1 = 4.0; stt = sp_cc() > 0.5 && u_c4.w > 0.5 ? 1.0 : 2.0; }
        }
    }
    float spr = (x < u_g0.y ? 1.0 : 0.0) * vc_win(u_sprw, u_g0.z, in0, in1);
    float h1 = floor(i1 * 0.00390625);
    float h2 = floor(i2 * 0.00390625);
    return mk4(i1 - h1 * 256.0, h1 + 8.0 * p1, i2 - h2 * 256.0, h2 + 8.0 * p2 + 64.0 * spr);
}
)

#ifndef VDP2_SHADERS_AS_C
/* the GLSL glue of both programs: LINE 32 x 256, MAP 512 x 512, ATLAS 1024 x 1024, CRAM 2048 x 1,
 * VRAM 512 x 256 (texel centres, exact); b8v is b8 on the four bytes at once, b8rg on R and G (B and
 * A only scaled to 0-255) */
static const char fs_vdp2c_glue[] =
    "precision highp float;\n"
    "uniform sampler2D u_line;\n"
    "uniform sampler2D u_map;\n"
    "uniform sampler2D u_atlas;\n"
    "uniform sampler2D u_cramt;\n"
    "uniform sampler2D u_vram;\n"
    "uniform vec4 u_a0;\nuniform vec4 u_a1;\nuniform vec4 u_a2;\nuniform vec4 u_a3;\nuniform vec4 u_a4;\n"
    "uniform vec4 u_b0;\nuniform vec4 u_b1;\nuniform vec4 u_b2;\nuniform vec4 u_b3;\nuniform vec4 u_b4;\n"
    "uniform vec4 u_c0;\nuniform vec4 u_c1;\nuniform vec4 u_c2;\nuniform vec4 u_c3;\nuniform vec4 u_c4;\n"
    "uniform vec4 u_w0;\nuniform vec4 u_w1;\nuniform vec4 u_w2;\nuniform vec4 u_w3;\nuniform vec4 u_w4;\n"
    "uniform vec4 u_o0;\nuniform vec4 u_o1;\nuniform vec4 u_o2;\nuniform vec4 u_o3;\nuniform vec4 u_o4;\n"
    "uniform vec4 u_g0;\nuniform vec4 u_sprw;\nuniform vec4 u_g1;\nuniform vec4 u_g2;\nuniform vec4 u_hs;\n"
    "varying vec2 v_uv;\n"
    "float chk(float a) { return a; }\n"
    "vec4 mk4(float a, float b, float c, float d) { return vec4(a, b, c, d); }\n"
    "vec4 b8v(vec4 c) { return floor(c * 255.0 + 0.5); }\n"
    "vec4 b8rg(vec4 c) { return vec4(floor(c.rg * 255.0 + 0.5), c.ba * 255.0); }\n"
    "vec4 line_tex(float u, float v) { return texture2DLod(u_line, vec2(u, v), 0.0); }\n"
    "vec4 map_tex(float u, float v) { return texture2DLod(u_map, vec2(u, v), 0.0); }\n"
    "vec4 atlas_tex(float u, float v) { return texture2DLod(u_atlas, vec2(u, v), 0.0); }\n"
    "vec4 cram_tex(float i) { return texture2DLod(u_cramt, vec2((i + 0.5) * 0.00048828125, 0.5), 0.0); }\n"
    "vec4 vram_texel(float i)\n"
    "{\n"
    "    float ty = floor(i * 0.001953125);\n"
    "    return texture2DLod(u_vram, vec2((i - ty * 512.0 + 0.5) * 0.001953125, (ty + 0.5) * 0.00390625), 0.0);\n"
    "}\n";

/* the LINE texels every dot of a line reads: windows 0 / 1 (columns 0, 1), the back screen (2),
 * the empty-line flags (28), position k's column (u_ak.y; cells: bitmaps read their own);
 * line_* of yv = (y + 0.5) / 256. By the program (dependent reads) or through varyings that
 * vs_vdp2c places (vdp2_line_vary=1: the GPU fetches them before the program runs, PowerVR's
 * non-dependent reads). Both read the same texels. */
static const char fs_vdp2c_lines_dep[] =
    "void line_fetch() {}\n"
    "vec4 line_w0(float v) { return line_tex(0.015625, v); }\n"
    "vec4 line_w1(float v) { return line_tex(0.046875, v); }\n"
    "vec4 line_bk(float v) { return line_tex(0.078125, v); }\n"
    "vec4 line_ef(float v) { return line_tex(0.890625, v); }\n"
    "vec4 line_p0(float v) { return line_tex(u_a0.y, v); }\n"
    "vec4 line_p1(float v) { return line_tex(u_a1.y, v); }\n"
    "vec4 line_p2(float v) { return line_tex(u_a2.y, v); }\n"
    "vec4 line_p3(float v) { return line_tex(u_a3.y, v); }\n"
    "vec4 line_p4(float v) { return line_tex(u_a4.y, v); }\n";
/* t21: the varyings' texels read at the start of main (line_fetch), whether or not the dot then needs
 * them: reads inside the walk's branches stayed dependent (Vita3K's GXP statistics); at the top of
 * main the GPU fetches them before the program runs (as the merge's first reads: 0 dependent). The
 * compiler drops those a program never uses (its specialisation) */
static const char fs_vdp2c_lines_vary[] =
    "varying vec2 v_lw0;\nvarying vec2 v_lw1;\nvarying vec2 v_lbk;\nvarying vec2 v_lef;\n"
    "varying vec2 v_lp0;\nvarying vec2 v_lp1;\nvarying vec2 v_lp2;\nvarying vec2 v_lp3;\nvarying vec2 v_lp4;\n"
    "vec4 g_lw0;\nvec4 g_lw1;\nvec4 g_lbk;\nvec4 g_lef;\nvec4 g_lp0;\nvec4 g_lp1;\nvec4 g_lp2;\nvec4 g_lp3;\nvec4 g_lp4;\n"
    "void line_fetch()\n"
    "{\n"
    "    g_lw0 = texture2D(u_line, v_lw0);\n"
    "    g_lw1 = texture2D(u_line, v_lw1);\n"
    "    g_lbk = texture2D(u_line, v_lbk);\n"
    "    g_lef = texture2D(u_line, v_lef);\n"
    "    g_lp0 = texture2D(u_line, v_lp0);\n"
    "    g_lp1 = texture2D(u_line, v_lp1);\n"
    "    g_lp2 = texture2D(u_line, v_lp2);\n"
    "    g_lp3 = texture2D(u_line, v_lp3);\n"
    "    g_lp4 = texture2D(u_line, v_lp4);\n"
    "}\n"
    "vec4 line_w0(float v) { return g_lw0; }\n"
    "vec4 line_w1(float v) { return g_lw1; }\n"
    "vec4 line_bk(float v) { return g_lbk; }\n"
    "vec4 line_ef(float v) { return g_lef; }\n"
    "vec4 line_p0(float v) { return g_lp0; }\n"
    "vec4 line_p1(float v) { return g_lp1; }\n"
    "vec4 line_p2(float v) { return g_lp2; }\n"
    "vec4 line_p3(float v) { return g_lp3; }\n"
    "vec4 line_p4(float v) { return g_lp4; }\n";
/* the vertex program of the programs with lines by varyings: u_lv = (the rectangle's first row: 0
 * T1, 256 T2; u_a4.y), u_lu = u_a0.y .. u_a3.y; lv = (y + 0.5) / 256 at the dot centres of line y */
static const char vs_vdp2c[] =
    "attribute vec2 a_xy;\n"
    "attribute vec2 a_uv;\n"
    "uniform vec4 u_lv;\n"
    "uniform vec4 u_lu;\n"
    "varying vec2 v_uv;\n"
    "varying vec2 v_lw0;\nvarying vec2 v_lw1;\nvarying vec2 v_lbk;\nvarying vec2 v_lef;\n"
    "varying vec2 v_lp0;\nvarying vec2 v_lp1;\nvarying vec2 v_lp2;\nvarying vec2 v_lp3;\nvarying vec2 v_lp4;\n"
    "void main()\n"
    "{\n"
    "    v_uv = a_uv;\n"
    "    float lv = (a_uv.y - u_lv.x) * 0.00390625;\n"
    "    v_lw0 = vec2(0.015625, lv);\n"
    "    v_lw1 = vec2(0.046875, lv);\n"
    "    v_lbk = vec2(0.078125, lv);\n"
    "    v_lef = vec2(0.890625, lv);\n"
    "    v_lp0 = vec2(u_lu.x, lv);\n"
    "    v_lp1 = vec2(u_lu.y, lv);\n"
    "    v_lp2 = vec2(u_lu.z, lv);\n"
    "    v_lp3 = vec2(u_lu.w, lv);\n"
    "    v_lp4 = vec2(u_lv.y, lv);\n"
    "    gl_Position = vec4(a_xy.x, a_xy.y, 0.0, 1.0);\n"
    "}\n";

/* the main of "vdp2 cells T12": the packed texel of the dot (gpu_unpack.h) */
static const char fs_vdp2c_main_fused[] =
    "void main()\n"
    "{\n"
    "    line_fetch();\n"
    "    vec2 pp = floor(v_uv);\n"
    "    vec4 o = vc_fused(pp.x, pp.y);\n"
    "    gl_FragColor = (o + vec4(0.25, 0.25, 0.25, 0.25)) / 255.0;\n"
    "}\n";

/* prog_kind: 0 cells, 1 bitmaps; t2_kind: 0 T1, 1 T2, -1 told by the row (both planes in one program) */
/* t1_cc(x, y): bit 3 (colour calculation) of T1's meta byte at the dot, read from the planes (u_t1);
 * only "vdp2 cells T2" reads it (with u_g0.x = 1) */
/* Names: vitaGL puts "#define s x", "#define t y", "st", "ts", "ss", "tt" (GLSL's s / t swizzles) and
 * others before every shader (its glsl_translator_hdr.h): no variable may be called that (t17's
 * "float s" here became "float x", a second x: the program did not compile, and vitaGL then crashed
 * in glLinkProgram, at the first start: compile every changed program in Vita3K before a build goes
 * out, as work/gpu2/final/sc's harness does).
 * spr_hide(x, y) ("vdp2 cells T1" only, u_hs.x > 0): per frame-buffer dot of the picture dot (u_hs.x
 * x u_hs.x of them, read as pass HI reads them: u_hs.yz its texel size) the merge's word table (B =
 * 16 sp + 15, A = 0 without colour calculation; gpu_merge.h): sp, or 0 for word 0, no sprite dot or
 * colour calculation; the lowest of them */
static const char fs_vdp2c_kind_cells_t1[] =
    "float prog_kind() { return 0.0; }\nfloat t2_kind() { return 0.0; }\n"
    "float t1_cc(float x, float y) { return 1.0; }\n";
/* "vdp2 cells T1" with the sprite test (vdp2_sprite_skip=1) or without */
static const char fs_vdp2c_spr_on[] =
    "float spr_on() { return 1.0; }\n"
    "uniform sampler2D u_fb;\n"
    "uniform sampler2D u_lut;\n"
    "float hs_dot(float fx, float fy)\n"
    "{\n"
    "    vec4 fw = texture2DLod(u_fb, vec2((fx + 0.5) * u_hs.y, (fy + 0.5) * u_hs.z), 0.0);\n"
    "    if (max(max(fw.r, fw.g), max(fw.b, fw.a * 0.11811)) < 0.0294118) return 0.0;\n"
    "    float r5 = floor(fw.r * 31.875 + 0.0625);\n"
    "    float g5 = floor(fw.g * 31.875 + 0.0625);\n"
    "    float b5 = floor(fw.b * 31.875 + 0.0625);\n"
    "    float msb = fw.a > 0.25 ? 32.0 : 0.0;\n"
    "    vec4 d = texture2DLod(u_lut, vec2((r5 + g5 * 32.0 + 0.5) * 0.0009765625, (b5 + msb + 0.5) * 0.015625), 0.0);\n"
    "    if (d.a > 0.002) return 0.0;\n"
    "    return floor(floor(d.b * 255.0 + 0.5) * 0.0625);\n"
    "}\n"
    "float spr_hide(float x, float y)\n"
    "{\n"
    "    float k = u_hs.x;\n"
    "    float h = hs_dot(x * k, y * k);\n"
    "    if (k > 1.5 && h > 0.5) h = min(h, hs_dot(x * k + 1.0, y * k));\n"
    "    if (k > 1.5 && h > 0.5) h = min(h, hs_dot(x * k, y * k + 1.0));\n"
    "    if (k > 1.5 && h > 0.5) h = min(h, hs_dot(x * k + 1.0, y * k + 1.0));\n"
    "    return h;\n"
    "}\n";
static const char fs_vdp2c_spr_off[] = "float spr_on() { return 0.0; }\nfloat spr_hide(float x, float y) { return 0.0; }\n";
/* t28 (vdp2_hide=1, gpu_vdp2.c): "vdp2 hide", drawn into the planes target before "vdp2 cells T12"
 * with the depth buffer written: per picture dot (polygon_scale=1: a frame-buffer dot) the frame
 * buffer's word through the merge's word table as hs_dot reads it; where the sprite dot has no colour
 * calculation and a priority of at least u_hp.x (the picture's highest position priority, 1 at least)
 * the packed texel of the back screen with the sprite allowed (gpu_unpack.h: R 0, G 8 x 5, B 0,
 * A 8 x 5 + 64), else nothing (discard: the walk draws the dot). Vertex program vs_vdp2 */
static const char fs_vdp2_hide[] =
    "precision highp float;\n"
    "uniform sampler2D u_fb;\n"
    "uniform sampler2D u_lut;\n"
    "uniform vec4 u_hs;\n"
    "uniform vec4 u_hp;\n"
    "varying vec2 v_uv;\n"
    "void main()\n"
    "{\n"
    "    vec2 pp = floor(v_uv);\n"
    "    vec4 fw = texture2DLod(u_fb, vec2((pp.x + 0.5) * u_hs.y, (pp.y + 0.5) * u_hs.z), 0.0);\n"
    "    if (max(max(fw.r, fw.g), max(fw.b, fw.a * 0.11811)) < 0.0294118) discard;\n"
    "    float r5 = floor(fw.r * 31.875 + 0.0625);\n"
    "    float g5 = floor(fw.g * 31.875 + 0.0625);\n"
    "    float b5 = floor(fw.b * 31.875 + 0.0625);\n"
    "    float msb = fw.a > 0.25 ? 32.0 : 0.0;\n"
    "    vec4 d = texture2DLod(u_lut, vec2((r5 + g5 * 32.0 + 0.5) * 0.0009765625, (b5 + msb + 0.5) * 0.015625), 0.0);\n"
    "    if (d.a > 0.002 || floor(floor(d.b * 255.0 + 0.5) * 0.0625) < u_hp.x - 0.5) discard;\n"
    "    gl_FragColor = vec4(0.25, 40.25, 0.25, 104.25) / 255.0;\n"
    "}\n";
/* "vdp2 cells T2" reading T1 (vdp2_t2_read=1) or not */
static const char fs_vdp2c_kind_cells_t2[] =
    "float prog_kind() { return 0.0; }\nfloat t2_kind() { return 1.0; }\n";
static const char fs_vdp2c_t2r_on[] =
    "uniform sampler2D u_t1;\n"
    "float t1_cc(float x, float y)\n"
    "{\n"
    "    float m = floor(texture2DLod(u_t1, vec2((x + 0.5) / 704.0, (y + 0.5) * 0.001953125), 0.0).a * 255.0 + 0.5);\n"
    "    return floor(m * 0.125) - 2.0 * floor(m * 0.0625);\n"
    "}\n";
static const char fs_vdp2c_t2r_off[] = "float t1_cc(float x, float y) { return 1.0; }\n";
static const char fs_vdp2c_kind_bitmaps[] = "float prog_kind() { return 1.0; }\nfloat t2_kind() { return -1.0; }\n"
                                            "float t1_cc(float x, float y) { return 1.0; }\n";

static const char fs_vdp2c_main[] =
    "void main()\n"
    "{\n"
    "    line_fetch();\n"
    "    vec2 pp = floor(v_uv);\n"
    "    vec4 o = vc_compose(pp.x, pp.y);\n"
    "    gl_FragColor = (o + vec4(0.25, 0.25, 0.25, 0.25)) / 255.0;\n"
    "}\n";

/* the fragment shader of program k: 0 = "vdp2 cells T1", 1 = "vdp2 cells T2", 2 = "vdp2 bitmaps", of
 * specialisation spec (vdp2c_spec_of; VDP2C_SP_ALL: general) with the sprite test (feat & 1, T1),
 * T1 read by T2 (feat & 2, T2) and the lines by varyings (feat & 4: vertex program vs_vdp2c, else
 * vs_vdp2); its length (0: buf too small) */
static inline size_t vdp2c_fs_source(int k, unsigned spec, unsigned feat, char *buf, size_t n);
/* "vdp2 cells T12" of specialisation spec (vdp2c_fspec_list; VDP2C_SP_ALL: general), lines by
 * varyings when vary (vs_vdp2c, else vs_vdp2); its length (0: buf too small) */
static inline size_t vdp2c_fs_fused_source(unsigned spec, int vary, char *buf, size_t n)
{
    if (!vdp2c_fs_source(0, spec, vary ? 4u : 0u, buf, n)) return 0;
    char *m = strstr(buf, "void main()");
    if (!m) return 0;
    *m = 0;
    snprintf(m, n - (size_t)(m - buf), "%s", fs_vdp2c_main_fused);
    size_t len = strlen(buf);
    return len + 1 < n ? len : 0;
}
static inline size_t vdp2c_fs_source(int k, unsigned spec, unsigned feat, char *buf, size_t n)
{
    if (n < 2) return 0;
    if (k == 2) spec = VDP2C_SP_ALL;
    snprintf(buf, n, "%s%s%s%s%sfloat sp_np() { return %u.0; }\nfloat sp_win() { return %u.0; }\nfloat sp_rg() { return %u.0; }\n"
             "float sp_cc() { return %u.0; }\nfloat sp_zm() { return %u.0; }\n", fs_vdp2c_glue, feat & 4u ? fs_vdp2c_lines_vary : fs_vdp2c_lines_dep,
             k == 2 ? fs_vdp2c_kind_bitmaps : k ? fs_vdp2c_kind_cells_t2 : fs_vdp2c_kind_cells_t1,
             k == 0 && (feat & 1) ? fs_vdp2c_spr_on : fs_vdp2c_spr_off, k == 1 ? (feat & 2 ? fs_vdp2c_t2r_on : fs_vdp2c_t2r_off) : "",
             spec & 7u, (spec >> 3) & 1u, (spec >> 4) & 1u, (spec >> 5) & 1u, k < 2 ? (spec >> 6) & 1u : 0u);
    vdp2_cat_core(buf, n, vdp2_core_common);
    vdp2_cat_core(buf, n, vdp2c_core);
    snprintf(buf + strlen(buf), n - strlen(buf), "%s", fs_vdp2c_main);
    size_t len = strlen(buf);
    return len + 1 < n ? len : 0;
}
#endif

#endif
