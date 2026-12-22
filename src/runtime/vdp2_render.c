/* VDP2 picture in software: the scroll screens, the sprite layer (VDP1 frame buffer), priorities,
 * colour calculation and colour offset, composed line by line into ABGR8888.
 *
 * NBG0-3: cells (8x8 / 16x16 characters, 1- or 2-word pattern names, 16 / 256 / 2048 / 32K colours)
 * or bitmaps, scroll with fraction, zoom and line scroll (NBG0 / 1). RBG0: rotation parameters A
 * (and B, or A/B switched by the coefficient table), coefficient tables per line or per dot (kx / ky
 * / both), screen-over modes. Sprite types 0-7 with mixed palette / RGB dots. Not yet: windows,
 * line colour screen, shadows, mosaic, RBG1, the 640 / 704 dot modes' sprite doubling.
 * This is the reference / fallback renderer; phase 3 draws the same with vitaGL.
 * Phase 6: vdp2_render_begin_split composes the same picture without the sprite layer (the top
 * background dot and the one under it, gpu_iface.h); vdp2_merge_ref is the sprite merge of
 * render_lines on those planes, the reference for the GPU's shader (rt.c's SPLIT_CHECK).
 * Phase 7: the per-picture state and the per-line set-up (scroll, rotation, windows, back screen)
 * are shared with vdp2_gpu.c through vdp2_int.h (the GPU draws the backgrounds from the same values).
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>

static int dbg_no_sprites;

#include "saturn.h"
#include "vdp2_int.h"

/* the state the picture is made of: the live one, or a copy taken at VBlank (vdp2_snapshot) */
static const uint8_t *sreg, *scram, *sfb;
#define R(o) ((uint32_t)be16(sreg + (o)))

#define MAXW 704
static const uint8_t *vram;
static uint32_t cram_rgb[2048];

static inline uint32_t vr8(uint32_t a) { return vram[a & 0x7FFFF]; }
static inline uint32_t vr16(uint32_t a) { a &= 0x7FFFE; return (uint32_t)(vram[a] << 8 | vram[a + 1]); }
static inline uint32_t vr32(uint32_t a) { return vr16(a) << 16 | vr16(a + 2); }
static int sxt(uint32_t v, int bits) { v &= (1u << bits) - 1; return (v >> (bits - 1)) & 1 ? (int)v - (1 << bits) : (int)v; }

static uint32_t abgr555(uint32_t v)
{
    uint32_t r = v & 31, g = (v >> 5) & 31, b = (v >> 10) & 31;
    return 0xFF000000u | ((b << 3 | b >> 2) << 16) | ((g << 3 | g >> 2) << 8) | (r << 3 | r >> 2);
}

static int cram_mode;
static void build_cram(void)
{
    cram_mode = (R(0x0E) >> 12) & 3;
    const uint8_t *c = scram;
    for (int i = 0; i < 2048; i++) {
        if (cram_mode == 2) {
            const uint8_t *p = c + (i & 0x3FF) * 4;
            cram_rgb[i] = 0xFF000000u | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];   /* 0BGR */
        } else {
            int k = cram_mode == 1 ? (i & 0x7FF) : (i & 0x3FF);
            cram_rgb[i] = abgr555(be16(c + k * 2));
        }
    }
}

static inline uint32_t cram_color(uint32_t idx) { return cram_rgb[idx & (cram_mode == 1 ? 0x7FF : 0x3FF)]; }

/* ---- layers ---------------------------------------------------------------------------------- */
typedef Vdp2Layer Layer;            /* vdp2_int.h */

static Layer L[5];
static Vdp2Frame F;               /* (defined below, with render_setup: the per-line set-ups read its widescreen margin) */
static int ws_pic;                /* widescreen: the margin of the frame buffer the picture shows (snapshot 0x1FC) */

static void setup(void)
{
    uint32_t bgon = R(0x20), chctla = R(0x28), chctlb = R(0x2A), plsz = R(0x3A), mpofn = R(0x3C), mpofr = R(0x3E);
    uint32_t craofa = R(0xE4), craofb = R(0xE6), ccctl = R(0xEC), clofen = R(0x110), clofsl = R(0x112);
    memset(L, 0, sizeof L);
    for (int n = 0; n < 5; n++) {
        Layer *l = &L[n];
        uint32_t ctl;
        l->on = (bgon >> n) & 1;
        l->tp = (bgon >> (8 + n)) & 1;
        l->cc_en = (ccctl >> n) & 1;
        l->coff_en = (clofen >> n) & 1;
        l->coff_sel = (clofsl >> n) & 1;
        if (n == 0) { l->prio = R(0xF8) & 7; ctl = chctla & 0xFF; l->cc_ratio = R(0x108) & 31; }
        else if (n == 1) { l->prio = (R(0xF8) >> 8) & 7; ctl = chctla >> 8; l->cc_ratio = (R(0x108) >> 8) & 31; }
        else if (n == 2) { l->prio = R(0xFA) & 7; ctl = chctlb & 0xF; l->cc_ratio = R(0x10A) & 31; }
        else if (n == 3) { l->prio = (R(0xFA) >> 8) & 7; ctl = (chctlb >> 4) & 0xF; l->cc_ratio = (R(0x10A) >> 8) & 31; }
        else { l->prio = R(0xFC) & 7; ctl = chctlb >> 8; l->cc_ratio = R(0x10C) & 31; }
        l->chsz = (ctl & 1) ? 2 : 1;
        if (n < 2 || n == 4) {
            int cn = (ctl >> 4) & 7;
            l->colors = cn == 0 ? 16 : cn == 1 ? 256 : cn == 2 ? 2048 : cn == 3 ? 32768 : 0x1000000;
            l->bitmap = (ctl >> 1) & 1;
            if (l->bitmap) {
                if (n < 2) {
                    static const int bw[4] = {512, 512, 1024, 1024}, bh[4] = {256, 512, 256, 512};
                    l->bmw = bw[(ctl >> 2) & 3];
                    l->bmh = bh[(ctl >> 2) & 3];
                    l->bmaddr = ((mpofn >> (4 * n)) & 7) * 0x20000u;
                    l->bmpal = (R(0x2C) >> (8 * n)) & 0xFF;
                } else {
                    l->bmw = 512;
                    l->bmh = (ctl & 4) ? 512 : 256;
                    l->bmaddr = (mpofr & 7) * 0x20000u;
                    l->bmpal = R(0x2E) & 0xFF;
                }
            }
        } else {
            l->colors = (ctl & 2) ? 256 : 16;
        }
        uint32_t pnc = n < 4 ? R(0x30 + 2 * n) : R(0x38);
        l->onew = (pnc >> 15) & 1;
        l->cnsm = (pnc >> 14) & 1;
        l->sup = pnc & 0x3FF;
        uint32_t sz = n < 4 ? (plsz >> (2 * n)) & 3 : (plsz >> 8) & 3;
        l->pw = sz == 0 ? 1 : 2;
        l->ph = sz == 3 ? 2 : 1;
        l->nplanes_x = n < 4 ? 2 : 4;
        l->page_bytes = (l->chsz == 2 ? 32u * 32u : 64u * 64u) * (l->onew ? 2u : 4u);
        uint32_t off = n < 4 ? (mpofn >> (4 * n)) & 7 : mpofr & 7;
        uint32_t mask = ~(uint32_t)(l->pw * l->ph - 1);
        int np = n < 4 ? 4 : 16;
        for (int k = 0; k < np; k++) {
            /* MPABN0 etc.: plane A (C, E, ...) in bits 5-0, plane B (D, F, ...) in bits 13-8 */
            uint32_t w = n < 4 ? R(0x40 + 4 * n + 2 * (k >> 1)) : R(0x50 + 2 * (k >> 1));
            uint32_t m = ((k & 1) ? (w >> 8) : w) & 0x3F;
            l->plane[k] = (((off << 6) | m) & mask) * l->page_bytes;
        }
        l->palbank = n < 4 ? (craofa >> (4 * n)) & 7 : craofb & 7;
        l->csh = l->chsz == 2 ? 4 : 3;
        l->plsh = 9 + (l->pw == 2);
        l->plhsh = 9 + (l->ph == 2);
        l->nplsh = n < 4 ? 1 : 2;
        l->nsh = l->onew ? 1 : 2;
        l->mapmw = (1u << (l->plsh + l->nplsh)) - 1;
        l->mapmh = (1u << (l->plhsh + l->nplsh)) - 1;
        l->zx = l->zy = 256;
        if (n == 0 || n == 1) {
            uint32_t b = n ? 0x80 : 0x70;
            l->scx = (int)(((R(b) & 0x7FF) << 8) | (R(b + 2) >> 8));
            l->scy = (int)(((R(b + 4) & 0x7FF) << 8) | (R(b + 6) >> 8));
            uint32_t zx = ((R(b + 8) & 7) << 8) | (R(b + 0xA) >> 8), zy = ((R(b + 0xC) & 7) << 8) | (R(b + 0xE) >> 8);
            if (zx) l->zx = (int)zx;
            if (zy) l->zy = (int)zy;
            uint32_t sc = R(0x9A) >> (8 * n);
            l->lsx = (sc >> 1) & 1;
            l->lsy = (sc >> 2) & 1;
            l->lzm = (sc >> 3) & 1;
            l->lsh = (sc >> 4) & 3;
            l->ls_tab = ((((R(0xA0 + 4 * n) & 7) << 16) | R(0xA2 + 4 * n)) * 2) & 0x7FFFF;
        } else if (n < 4) {
            l->scx = (int)(R(n == 2 ? 0x90 : 0x94) & 0x7FF) << 8;
            l->scy = (int)(R(n == 2 ? 0x92 : 0x96) & 0x7FF) << 8;
        } else {
            l->over = (plsz >> 10) & 3;
        }
    }
}

/* palette index (+1) or direct colour: 0 = transparent. An RGB dot is transparent when its MSB is
 * clear, unless the layer's transparency is off (BGON's xxTPON = 1: the code is shown as a colour).
 * t29: until t28 the MSB alone decided: the city behind Christmas NiGHTS' "Christmas Presents" (NBG0,
 * a 32K-colour bitmap stored with every MSB clear, TPON = 1) was not drawn (test 24; Mednafen shows
 * it) */
static inline uint32_t dot_color(const Layer *l, uint32_t dot, uint32_t pal, int *direct)
{
    *direct = 0;
    if (l->colors == 32768) { *direct = 1; return ((dot & 0x8000) || l->tp) ? abgr555(dot) : 0; }
    uint32_t m = l->colors == 16 ? 15 : l->colors == 256 ? 255 : 2047;
    if (!(dot & m) && !l->tp) return 0;
    uint32_t idx = l->colors == 16 ? (pal << 4) + (dot & 15) : l->colors == 256 ? ((pal & 0x70) << 4) + (dot & 255) : dot & 2047;
    return idx + (l->palbank << 8) + 1;
}

/* the decoded character under the last dot: consecutive dots of a line mostly fall in the same one */
/* what one worker changes while it draws lines (two workers can draw two halves of a picture) */
typedef struct RCtx {
    struct { const Layer *l; uint32_t key, cell, pal, hf, vf; } tcache;
    int wrect[2][4];
    uint32_t line[5][MAXW];
    uint8_t ldir[5][MAXW];
} RCtx;

static uint32_t tile_dot(RCtx *cx, const Layer *l, uint32_t x, uint32_t y, int *direct)
{
    x &= l->mapmw;
    y &= l->mapmh;
    uint32_t csh = l->csh, cs = 1u << csh;
    uint32_t key = (x >> csh) | ((y >> csh) << 16);
    uint32_t cell, pal, hf, vf, inx = x & (cs - 1), iny = y & (cs - 1);
    if (cx->tcache.l == l && cx->tcache.key == key) {
        cell = cx->tcache.cell; pal = cx->tcache.pal; hf = cx->tcache.hf; vf = cx->tcache.vf;
        goto have_cell;
    }
    {
        uint32_t pl = ((y >> l->plhsh) << l->nplsh) + (x >> l->plsh);
        uint32_t ix = x & ((1u << l->plsh) - 1), iy = y & ((1u << l->plhsh) - 1);
        uint32_t page = ((iy >> 9) << (l->pw == 2)) + (ix >> 9);
        uint32_t pna = l->plane[pl] + page * l->page_bytes +
                       ((((iy & 511) >> csh) << (9 - csh)) + ((ix & 511) >> csh)) * (1u << l->nsh);
        uint32_t cn;
        hf = vf = 0;
        if (l->onew) {
            uint32_t pn = vr16(pna);
            if (l->cnsm) {
                cn = l->chsz == 1 ? ((l->sup & 0x1C) << 10) | (pn & 0xFFF) : ((l->sup & 0x10) << 10) | ((pn & 0xFFF) << 2) | (l->sup & 3);
            } else {
                cn = l->chsz == 1 ? ((l->sup & 0x1F) << 10) | (pn & 0x3FF) : ((l->sup & 0x1C) << 10) | ((pn & 0x3FF) << 2) | (l->sup & 3);
                vf = (pn >> 11) & 1;
                hf = (pn >> 10) & 1;
            }
            pal = l->colors == 16 ? ((pn >> 12) & 15) | (((l->sup >> 5) & 7) << 4) : ((pn >> 12) & 7) << 4;
        } else {
            uint32_t pn = vr32(pna);
            cn = pn & 0x7FFF;
            vf = pn >> 31;
            hf = (pn >> 30) & 1;
            pal = (pn >> 16) & 0x7F;
        }
        cell = cn * 0x20u;
        cx->tcache.l = l; cx->tcache.key = key; cx->tcache.cell = cell; cx->tcache.pal = pal; cx->tcache.hf = hf; cx->tcache.vf = vf;
    }
have_cell:
    if (hf) inx = cs - 1 - inx;
    if (vf) iny = cs - 1 - iny;
    uint32_t bpc = l->colors == 16 ? 0x20 : l->colors == 256 ? 0x40 : l->colors <= 32768 ? 0x80 : 0x100;
    if (l->chsz == 2) { cell += ((iny >> 3) * 2 + (inx >> 3)) * bpc; inx &= 7; iny &= 7; }
    uint32_t dot;
    if (l->colors == 16) { uint32_t b = vr8(cell + iny * 4 + (inx >> 1)); dot = (inx & 1) ? b & 15 : b >> 4; }
    else if (l->colors == 256) dot = vr8(cell + iny * 8 + inx);
    else if (l->colors <= 32768) dot = vr16(cell + (iny * 8 + inx) * 2);
    else { uint32_t v = vr32(cell + (iny * 8 + inx) * 4); *direct = 1; return ((v & 0x80000000u) || l->tp) ? 0xFF000000u | (v & 0xFF) | (v & 0xFF00) | (v & 0xFF0000) : 0; }
    return dot_color(l, dot, pal, direct);
}

/* bitmap dot: the address is linear (a line that runs past the bitmap's width continues on the
 * next row, as the movies' line scroll tables need: a 320-dot picture packed in a 512-dot bitmap);
 * x is the signed 11-bit scroll coordinate */
static uint32_t bitmap_dot_lin(const Layer *l, int x, uint32_t y, int *direct)
{
    uint32_t size = (uint32_t)(l->bmw * l->bmh);
    uint32_t o = (uint32_t)((int)(y & ((uint32_t)l->bmh - 1)) * l->bmw + x) & (size - 1), dot, pal = l->bmpal & 7;
    if (l->colors == 16) { uint32_t b = vr8(l->bmaddr + o / 2); dot = (x & 1) ? b & 15 : b >> 4; return dot_color(l, dot, pal << 4, direct); }
    if (l->colors == 256) return dot_color(l, vr8(l->bmaddr + o), pal << 4, direct);
    if (l->colors <= 32768) return dot_color(l, vr16(l->bmaddr + o * 2), 0, direct);
    uint32_t v = vr32(l->bmaddr + o * 4);
    *direct = 1;
    return ((v & 0x80000000u) || l->tp) ? 0xFF000000u | (v & 0xFFFFFF) : 0;
}

static uint32_t bitmap_dot(const Layer *l, uint32_t x, uint32_t y, int *direct)
{
    return bitmap_dot_lin(l, (int)(x & ((uint32_t)l->bmw - 1)), y, direct);
}

static inline uint32_t layer_dot(RCtx *cx, const Layer *l, uint32_t x, uint32_t y, int *direct)
{
    return l->bitmap ? bitmap_dot(l, x, y, direct) : tile_dot(cx, l, x, y, direct);
}

/* ---- rotation ------------------------------------------------------------------------------ */
typedef struct {
    double Xst, Yst, Zst, dXst, dYst, dX, dY, A, B, C, D, E, F, Px, Py, Pz, Cx, Cy, Cz, Mx, My, kx, ky;
    double KAst, dKAst, dKAx;
} Rot;

static double fx(uint32_t v, uint32_t mask, int bits) { return sxt(v & mask, bits) / 65536.0; }

static void rot_params(Rot *p, uint32_t base)
{
    uint32_t t[24];
    for (int i = 0; i < 24; i++) t[i] = vr32(base + 4 * i);
    p->Xst = fx(t[0], 0x1FFFFFC0, 29); p->Yst = fx(t[1], 0x1FFFFFC0, 29); p->Zst = fx(t[2], 0x1FFFFFC0, 29);
    p->dXst = fx(t[3], 0x0007FFC0, 19); p->dYst = fx(t[4], 0x0007FFC0, 19);
    p->dX = fx(t[5], 0x0007FFC0, 19); p->dY = fx(t[6], 0x0007FFC0, 19);
    p->A = fx(t[7], 0x000FFFC0, 20); p->B = fx(t[8], 0x000FFFC0, 20); p->C = fx(t[9], 0x000FFFC0, 20);
    p->D = fx(t[10], 0x000FFFC0, 20); p->E = fx(t[11], 0x000FFFC0, 20); p->F = fx(t[12], 0x000FFFC0, 20);
    p->Px = sxt(vr16(base + 0x34), 14); p->Py = sxt(vr16(base + 0x36), 14); p->Pz = sxt(vr16(base + 0x38), 14);
    p->Cx = sxt(vr16(base + 0x3C), 14); p->Cy = sxt(vr16(base + 0x3E), 14); p->Cz = sxt(vr16(base + 0x40), 14);
    p->Mx = fx(t[17], 0x3FFFFFC0, 30); p->My = fx(t[18], 0x3FFFFFC0, 30);
    p->kx = fx(t[19], 0x00FFFFFF, 24); p->ky = fx(t[20], 0x00FFFFFF, 24);
    p->KAst = (t[21] & 0xFFFFFFC0u) / 65536.0;
    p->dKAst = fx(t[22], 0x03FFFFC0, 26);
    p->dKAx = fx(t[23], 0x03FFFFC0, 26);
}

/* coefficient: returns 0 for a transparent dot */
static int coefficient(int param, double ka, double *k)
{
    uint32_t ktctl = R(0xB4) >> (param * 8), ktaof = (R(0xB6) >> (param * 8)) & 7;
    int one_word = (ktctl >> 1) & 1;
    uint32_t addr = (ktaof << 16) + (uint32_t)(int)ka;
    if (one_word) {
        uint32_t v = vr16(addr * 2);
        if (v & 0x8000) return 0;
        *k = sxt(v, 15) / 1024.0;
    } else {
        uint32_t v = vr32(addr * 4);
        if (v & 0x80000000u) return 0;
        *k = sxt(v, 24) / 65536.0;
    }
    return 1;
}

static Rot rot_a, rot_b;            /* read once per picture */
/* t41: RPTA changed while the picture was drawn (vdp2.c's changes in reg 0x180..): lines before rot_line use
 * the tables at the address it had before (rot_a0, rot_b0: NiGHTS' boss ceilings), the others rot_a / rot_b.
 * rot_line 0: no change */
static Rot rot_a0, rot_b0;
static int rot_line;
unsigned vdp2_ras_rpta;             /* pictures drawn with two RBG0 states (the logs) */
/* RBG0 above rot_line: the layer as the registers were when the picture started (the changes' values
 * before put back: NiGHTS' Jackle / Reala change RBG0's map, plane size, screen over, pattern names,
 * colour calculation and RPTA at the horizon; the snapshot holds the floor's) */
static Layer L4top;
static uint8_t treg[0x200];
#define LY(n, y) (((n) == 4 && (y) < rot_line) ? &L4top : &L[(n)])

/* map positions are int64_t, not long: long is 32 bits on the Vita, and a position past 2^31
 * dots (perspective near the horizon) must be tested against the screen-over limits the same way
 * on both platforms */
static void rbg_dot(RCtx *cx, const Layer *l, int64_t ix, int64_t iy, uint32_t *out, uint8_t *dir)
{
    int direct;
    if (l->over >= 2) {
        int64_t lx, ly;
        vdp2_over_area(l, &lx, &ly);
        if (ix < 0 || iy < 0 || ix >= lx || iy >= ly) { *out = 0; return; }
    }
    *out = layer_dot(cx, l, (uint32_t)ix, (uint32_t)iy, &direct);
    *dir = (uint8_t)direct;
}

/* rbg_line's fast path set-up (also the GPU's, vdp2_int_rbg_line): the coefficient (if any) does
 * not change along the line, so the map position is X + x * sxs (16.16). 1: v = X, Y, sxs, sys;
 * 0: the line is transparent; -1: per-dot coefficients (the slow path) */
static int rbg_line_setup(int y, int64_t v[4])
{
    uint32_t rpmd = R(0xB0) & 3;
    const Rot *ra = y < rot_line ? &rot_a0 : &rot_a, *rb = y < rot_line ? &rot_b0 : &rot_b;   /* t41 */
    int param = rpmd == 1 ? 1 : 0;
    const Rot *r = param ? rb : ra;
    uint32_t ktctl = R(0xB4) >> (param * 8);
    if ((ktctl & 1) && r->dKAx != 0) return -1;
    double kx = r->kx, ky = r->ky, xp_over = 0;
    int use_xp = 0;
    if (ktctl & 1) {
        double k;
        if (!coefficient(param, r->KAst + r->dKAst * y, &k)) {
            if (rpmd == 2 && param == 0) { r = rb; ktctl = R(0xB4) >> 8; kx = r->kx; ky = r->ky; param = 1; }
            else return 0;
        } else {
            switch ((ktctl >> 2) & 3) {
            case 0: kx = ky = k; break;
            case 1: kx = k; break;
            case 2: ky = k; break;
            case 3: xp_over = k; use_xp = 1; break;
            }
        }
    }
    double xs = r->Xst + r->dXst * y - r->Px, ys = r->Yst + r->dYst * y - r->Py, zs = r->Zst - r->Pz;
    double Xsp = r->A * xs + r->B * ys + r->C * zs;
    double Ysp = r->D * xs + r->E * ys + r->F * zs;
    double Xp = r->A * (r->Px - r->Cx) + r->B * (r->Py - r->Cy) + r->C * (r->Pz - r->Cz) + r->Cx + r->Mx;
    double Yp = r->D * (r->Px - r->Cx) + r->E * (r->Py - r->Cy) + r->F * (r->Pz - r->Cz) + r->Cy + r->My;
    if (use_xp) Xp = xp_over;
    double dX = r->A * r->dX + r->B * r->dY, dY = r->D * r->dX + r->E * r->dY;
    v[0] = (int64_t)floor((kx * Xsp + Xp) * 65536.0);
    v[1] = (int64_t)floor((ky * Ysp + Yp) * 65536.0);
    v[2] = (int64_t)floor(kx * dX * 65536.0);
    v[3] = (int64_t)floor(ky * dY * 65536.0);
    v[0] -= F.ws * v[2];                               /* widescreen: dot 0 is the game's -ws */
    v[1] -= F.ws * v[3];
    return 1;
}

static void rbg_line(RCtx *cx, const Layer *l, int y, int w, uint32_t *out, uint8_t *dir)
{
    uint32_t rpmd = R(0xB0) & 3;
    Rot ra = y < rot_line ? rot_a0 : rot_a, rb = y < rot_line ? rot_b0 : rot_b;   /* t41 */
    /* fast path: the coefficient (if any) does not change along the line */
    {
        int64_t v[4];
        int k = rbg_line_setup(y, v);
        if (k == 0) { memset(out, 0, sizeof(uint32_t) * (size_t)w); return; }
        if (k > 0) {
            int64_t X = v[0], Y = v[1], sxs = v[2], sys = v[3];
            for (int x = 0; x < w; x++, X += sxs, Y += sys)
                rbg_dot(cx, l, X >> 16, Y >> 16, &out[x], &dir[x]);
            return;
        }
    }
    for (int x0 = 0; x0 < w; x0++) {
        const int x = x0 - F.ws;                       /* the game's dot (widescreen) */
        int param = rpmd == 1 ? 1 : 0;
        Rot *r = param ? &rb : &ra;
        uint32_t ktctl = R(0xB4) >> (param * 8);
        double kx = r->kx, ky = r->ky, Xp_override = 0;
        int use_xp = 0;
        if (ktctl & 1) {
            double k;
            double ka = r->KAst + r->dKAst * y + r->dKAx * x;
            if (!coefficient(param, ka, &k)) {
                if (rpmd == 2 && param == 0) { param = 1; r = &rb; ktctl = R(0xB4) >> 8; kx = r->kx; ky = r->ky; }
                else { out[x0] = 0; continue; }
            } else {
                switch ((ktctl >> 2) & 3) {
                case 0: kx = ky = k; break;
                case 1: kx = k; break;
                case 2: ky = k; break;
                case 3: Xp_override = k; use_xp = 1; break;
                }
            }
        }
        double xs = r->Xst + r->dXst * y - r->Px, ys = r->Yst + r->dYst * y - r->Py, zs = r->Zst - r->Pz;
        double Xsp = r->A * xs + r->B * ys + r->C * zs;
        double Ysp = r->D * xs + r->E * ys + r->F * zs;
        double Xp = r->A * (r->Px - r->Cx) + r->B * (r->Py - r->Cy) + r->C * (r->Pz - r->Cz) + r->Cx + r->Mx;
        double Yp = r->D * (r->Px - r->Cx) + r->E * (r->Py - r->Cy) + r->F * (r->Pz - r->Cz) + r->Cy + r->My;
        if (use_xp) Xp = Xp_override;
        double dX = r->A * r->dX + r->B * r->dY, dY = r->D * r->dX + r->E * r->dY;
        /* int64_t: a double converted to a 32-bit long saturates on ARM past 2^31 (x86-64: exact) */
        int64_t ix = (int64_t)floor(kx * (Xsp + dX * x) + Xp), iy = (int64_t)floor(ky * (Ysp + dY * x) + Yp);
        int direct;
        if (l->over >= 2) {
            int64_t lx, ly;
            vdp2_over_area(l, &lx, &ly);
            if (ix < 0 || iy < 0 || ix >= lx || iy >= ly) { out[x0] = 0; continue; }
        }
        out[x0] = layer_dot(cx, l, (uint32_t)ix, (uint32_t)iy, &direct);
        dir[x0] = (uint8_t)direct;
    }
}

/* NBG n's line y: start x and step in 1/256 dots, the map row (also the GPU's, vdp2_int_nbg_line) */
static inline void nbg_line_setup(int n, int y, int *psx, int *pzx, uint32_t *pay)
{
    const Layer *l = &L[n];
    int sx = l->scx, sy = l->scy + y * l->zy, zx = l->zx;
    if ((n == 0 || n == 1) && (l->lsx || l->lsy || l->lzm)) {
        uint32_t a = l->ls_tab + (uint32_t)(y >> l->lsh) * 4u * (uint32_t)(l->lsx + l->lsy + l->lzm);
        int k = 0;
        /* the table's X is added to the scroll register; its Y is the line's vertical position
         * (the table advances it line by line itself, e.g. a 320-dot picture in a 512-dot bitmap) */
        if (l->lsx) sx = l->scx + (int)((vr32(a + 4 * k++) >> 8) & 0x7FFFF);
        if (l->lsy) sy = l->scy + (int)((vr32(a + 4 * k++) >> 8) & 0x7FFFF);
        if (l->lzm) { int z = (int)((vr32(a + 4 * k++) >> 8) & 0x7FF); if (z) zx = z; }
    }
    *psx = sx - F.ws * zx;                             /* widescreen: dot 0 is the game's -ws */
    *pzx = zx;
    *pay = (uint32_t)(sy >> 8);
}

static void nbg_line(RCtx *cx, int n, int y, int w, uint32_t *out, uint8_t *dir)
{
    const Layer *l = &L[n];
    int sx, zx;
    uint32_t ay;
    nbg_line_setup(n, y, &sx, &zx, &ay);
    for (int x = 0; x < w; x++) {
        int direct;
        int ax = (sx + x * zx) >> 8;
        if (l->bitmap) {
            ax &= 0x7FF;
            if (ax >= 0x400) ax -= 0x800;
            out[x] = bitmap_dot_lin(l, ax, ay, &direct);
        } else {
            out[x] = tile_dot(cx, l, (uint32_t)ax, ay, &direct);
        }
        dir[x] = (uint8_t)direct;
    }
}

/* windows 0 / 1 (rectangles): may layer n show at (x, y)? wb = its window control byte. Each window
 * gives an area (its inside, or with WnA its outside); LOG combines the two areas (0 OR, 1 AND) and
 * the layer is hidden in the result: with AND it shows where either window lets it, with OR where
 * both do (test 12: NiGHTS's paraloop vortex is NBG3 inside a round line window 0, window 1 empty,
 * AND; it was hidden, the two being taken the other way round) */
static inline int window_ok(const RCtx *cx, uint32_t wb, int x, int y)
{
    const int (*wrect)[4] = cx->wrect;
    int e0 = (wb & 2) != 0, e1 = (wb & 8) != 0, v0 = 1, v1 = 1;
    if (!e0 && !e1) return 1;
    if (e0) { int in = y >= wrect[0][2] && y <= wrect[0][3] && x >= wrect[0][0] && x <= wrect[0][1]; v0 = (wb & 1) ? in : !in; }
    if (e1) { int in = y >= wrect[1][2] && y <= wrect[1][3] && x >= wrect[1][0] && x <= wrect[1][1]; v1 = (wb & 4) ? in : !in; }
    if (e0 && e1) return (wb & 0x80) ? (v0 || v1) : (v0 && v1);
    return e0 ? v0 : v1;
}

/* ---- composition ------------------------------------------------------------------------- */
static int coff[2][3];

static int coff_zero[2];
static uint32_t offset(uint32_t c, int sel)
{
    if (coff_zero[sel]) return c;
    int r = (int)(c & 255) + coff[sel][0], g = (int)((c >> 8) & 255) + coff[sel][1], b = (int)((c >> 16) & 255) + coff[sel][2];
    r = r < 0 ? 0 : r > 255 ? 255 : r;
    g = g < 0 ? 0 : g > 255 ? 255 : g;
    b = b < 0 ? 0 : b > 255 ? 255 : b;
    return 0xFF000000u | (uint32_t)b << 16 | (uint32_t)g << 8 | (uint32_t)r;
}

static uint32_t merge_offset(const MergeParams *mp, uint32_t c, int sel)
{
    int r = (int)(c & 255) + mp->coff[sel][0], g = (int)((c >> 8) & 255) + mp->coff[sel][1], b = (int)((c >> 16) & 255) + mp->coff[sel][2];
    r = r < 0 ? 0 : r > 255 ? 255 : r;
    g = g < 0 ? 0 : g > 255 ? 255 : g;
    b = b < 0 ? 0 : b > 255 ? 255 : b;
    return 0xFF000000u | (uint32_t)b << 16 | (uint32_t)g << 8 | (uint32_t)r;
}

/* SPCTL's sprite colour-calculation condition (SPCCCS cond, SPCCN num): whether a sprite dot of
 * priority pri (its PRISA-PRISD value; RGB dots: PRISA's first) and word sp takes part in the colour
 * calculation that CCCTL bit 6 turns on. Without it every sprite dot on top was blended: on the
 * Dreams screen (SPCCCS 1, SPCCN 2: only priority-2 dots, the glows) Elliot (RGB dots, priority 4)
 * was added to the clouds behind him and his dark clothes showed them through. */
int vdp2_sprite_cc(int cond, int num, int pri, uint32_t sp)
{
    switch (cond & 3) {
    case 0: return pri <= num;
    case 1: return pri == num;
    case 2: return pri >= num;
    default: return (sp >> 15) & 1;
    }
}

static uint32_t blend(uint32_t top, uint32_t under, int ratio, int add)
{
    uint32_t out = 0xFF000000u;
    for (int s = 0; s < 24; s += 8) {
        int a = (int)((top >> s) & 255), b = (int)((under >> s) & 255), v;
        v = add ? a + b : (a * (31 - ratio) + b * (ratio + 1)) / 32;
        out |= (uint32_t)(v > 255 ? 255 : v) << s;
    }
    return out;
}

int vdp2_snapshot_fb = 1;

void vdp2_snapshot(Vdp2Snapshot *s)
{
    extern uint8_t vdp2_reg[0x200];
    memcpy(s->reg, vdp2_reg, sizeof s->reg);
    vdp2_ras_store(s->reg);                              /* t41: 0x180-0x1FB, the changes made while drawing */
    /* t43: only the pages written since this copy was last made */
    if (!s->tracked) {
        memcpy(s->vram, sat->vdp2_vram, sizeof s->vram);
        memcpy(s->vseq, vdp2_vram_seq, sizeof s->vseq);
        s->tracked = 1;
    } else {
        for (int p = 0; p < VRAM_NPAGE; p++)
            if (s->vseq[p] != vdp2_vram_seq[p]) {
                s->vseq[p] = vdp2_vram_seq[p];
                memcpy(s->vram + (size_t)p * VRAM_PAGE, sat->vdp2_vram + (size_t)p * VRAM_PAGE, VRAM_PAGE);
            }
    }
    vdp2_vram_now++;                                     /* the writes from here on are newer than this copy */
    memcpy(s->cram, sat->vdp2_cram, sizeof s->cram);
    int tvmr = vdp1_tvmr();
    s->reg[0x1FE] = (uint8_t)(tvmr >> 8);                /* past VDP2's registers: VDP1's TVMR (render_setup) */
    s->reg[0x1FF] = (uint8_t)tvmr;
    s->reg[0x1FC] = (uint8_t)vdp1_fb_margin(vdp1_display_buf());   /* widescreen: the buffer's margin (render_setup) */
    if (vdp2_snapshot_fb) memcpy(s->fb, vdp1_display_fb(), sizeof s->fb);
}

/* what a picture's lines need, worked out once per picture (read only while lines are drawn) */
static Vdp2Frame F;

static void render_setup(uint32_t *pix)
{
    uint32_t tvmd = R(0x00);
    int hres = tvmd & 7;
    F.pix = pix;
    F.t1 = F.t2 = NULL;
    F.w = hres == 1 ? 352 : hres == 2 ? 640 : hres == 3 ? 704 : 320;
    /* widescreen (vdp1.c vdp1_ws): the frame buffer on display was drawn with a margin of ws dots
     * on each side (low resolution only): the picture is that much wider on both sides, every layer,
     * window and rotation read at its dot x - ws (nbg_line_setup, rbg_line_setup, window_rects) */
    F.ws = hres < 2 ? ws_pic : 0;
    F.w0 = F.w;
    F.w += 2 * F.ws;
    int vres = (tvmd >> 4) & 3;
    F.h = vres == 0 ? 224 : vres == 1 ? 240 : 256;
    F.off = !(tvmd & 0x8000);
    if (F.off) return;
    build_cram();
    setup();
    {
        uint32_t rpta = ((((R(0xBC) & 7) << 16) | R(0xBE)) * 2) & 0x7FF7C;
        rot_params(&rot_a, rpta);
        rot_params(&rot_b, rpta + 0x80);
        /* t41: the registers changed while drawing: the state the picture started with (each
         * register's value before its first change) gives RBG0 above the first change's line */
        rot_line = 0;
        int n = sreg[0x180] <= 20 ? sreg[0x180] : 0, first = -1;
        if (n) {
            memcpy(treg, sreg, sizeof treg);
            for (int i = n - 1; i >= 0; i--) {              /* backwards: the oldest value of each register */
                uint32_t ln = be16(sreg + 0x182 + 6 * i), rg = be16(sreg + 0x184 + 6 * i), old = be16(sreg + 0x186 + 6 * i);
                if (rg < 0x120) wbe16(treg + rg, old);
                if (first < 0 || (int)ln < first) first = (int)ln;
            }
            const uint8_t *keep = sreg;
            sreg = treg;
            setup();
            L4top = L[4];
            uint32_t r0 = ((((R(0xBC) & 7) << 16) | R(0xBE)) * 2) & 0x7FF7C;
            sreg = keep;
            setup();
            /* only RBG0's own data per line: its place in the order (on, priority) stays the picture's */
            if ((r0 != rpta || memcmp(&L4top, &L[4], sizeof L4top)) && L4top.on == L[4].on && L4top.prio == L[4].prio) {
                rot_params(&rot_a0, r0);
                rot_params(&rot_b0, r0 + 0x80);
                rot_line = first + 1 > 0 ? first + 1 : 1;
                vdp2_ras_rpta++;
            }
        }
    }
#ifndef __vita__
    {   /* development: VDP2_MASK = bits of the layers to show (0-3 NBG, 4 RBG0, 5 sprites) */
        const char *m = getenv("VDP2_MASK");
        dbg_no_sprites = 0;
        if (m) {
            int mask = (int)strtol(m, NULL, 0);
            for (int n = 0; n < 5; n++) if (!((mask >> n) & 1)) L[n].on = 0;
            if (!(mask & 32)) dbg_no_sprites = 1;
        }
    }
#endif
    F.no_sprites = dbg_no_sprites;
    for (int n = 0; n < 2; n++) {
        uint32_t b = n ? 0x11A : 0x114;
        coff[n][0] = sxt(R(b), 9); coff[n][1] = sxt(R(b + 2), 9); coff[n][2] = sxt(R(b + 4), 9);
        coff_zero[n] = !coff[n][0] && !coff[n][1] && !coff[n][2];
        for (int k = 0; k < 3; k++) F.coff[n][k] = coff[n][k];
    }
    F.clofen = R(0x110); F.clofsl = R(0x112); F.ccctl = R(0xEC);
    uint32_t spctl = R(0xE0);
    F.sptype = spctl & 15; F.spclmd = (spctl >> 5) & 1;
    F.spccs = (spctl >> 12) & 3; F.spccn = (spctl >> 8) & 7;
    F.spr_cram_off = ((R(0xE6) >> 4) & 7) << 8;
    F.add_mode = (F.ccctl >> 8) & 1;
    F.bka = ((((R(0xAC) & 7) << 16) | R(0xAE)) * 2) & 0x7FFFF;
    F.back_per_line = (R(0xAC) >> 15) & 1;
    F.hires = hres >= 2;
    /* a hi-res picture shows the VDP1 frame buffer at 16 bits a dot (TVMR bit 0 clear, 512 dots a
     * line) with each of its dots two dots wide: Christmas NiGHTS' menus and clock (Mednafen
     * captures: the menu card and the clock were half as wide here, at the left). 8 bits a dot (1024
     * a line, one dot each) is not drawn by vdp1.c; both games use 16 bits. The live registers
     * (vdp2_render) have no TVMR at 0x1FE: 0, 16 bits. */
    F.spr_half = F.hires && !(R(0x1FE) & 1);
    for (int n = 0; n < 2; n++) {
        F.wreg[n][0] = (int)(R(0xC0 + 8 * n) & 0x3FF) >> (F.hires ? 0 : 1);
        F.wreg[n][2] = (int)(R(0xC2 + 8 * n) & 0x3FF);
        F.wreg[n][1] = (int)(R(0xC4 + 8 * n) & 0x3FF) >> (F.hires ? 0 : 1);
        F.wreg[n][3] = (int)(R(0xC6 + 8 * n) & 0x3FF);
    }
    uint32_t wc[6] = {R(0xD0) & 0xFF, R(0xD0) >> 8, R(0xD2) & 0xFF, R(0xD2) >> 8, R(0xD4) & 0xFF, R(0xD4) >> 8};
    memcpy(F.wctl, wc, sizeof wc);
    /* line windows: when LWTAn bit 15 is set, the X extent of window n comes from a table of
     * (start X, end X) words, one pair per line (the Y extent stays the register one) */
    for (int n = 0; n < 2; n++) {
        uint32_t u = R(0xD8 + 4 * n), lo = R(0xDA + 4 * n);
        F.lw_on[n] = (u >> 15) & 1;
        F.lwta[n] = ((((u & 7) << 16) | lo) * 2) & 0x7FFFF;
    }
}

/* one line without the sprite layer (see gpu_iface.h): the top background dot and, when it has
 * colour calculation, the one under it; the sprite is merged in later (vdp2_merge_ref, the GPU) */
static void split_line(RCtx *cx, int y, int w, const int *act, int nact, uint32_t back)
{
    const uint32_t *wctl = F.wctl;
    uint32_t *o1 = F.t1 + y * w, *o2 = F.t2 + y * w;
    uint32_t bk = back & 0xFFFFFFu;
    int spr_line = y < 256 && !dbg_no_sprites;
    for (int x = 0; x < w; x++) {
        int b1 = -1, i1 = nact;
        for (int i = 0; i < nact; i++) {
            int n = act[i];
            if (cx->line[n][x] && (!wctl[n] || window_ok(cx, wctl[n], x, y))) { b1 = n; i1 = i; break; }
        }
        uint32_t v1, v2 = bk;
        if (b1 >= 0) {
            const Layer *l = LY(b1, y);
            uint32_t c = cx->ldir[b1][x] ? cx->line[b1][x] : cram_color(cx->line[b1][x] - 1);
            if (l->coff_en) c = offset(c, l->coff_sel);
            v1 = (c & 0xFFFFFFu) | (uint32_t)l->prio << 24 | (uint32_t)l->cc_en << 27 | (uint32_t)b1 << 28;
            if (l->cc_en)                                /* T2 is only read under a blended dot */
                for (int i = i1 + 1; i < nact; i++) {
                    int n = act[i];
                    if (cx->line[n][x] && (!wctl[n] || window_ok(cx, wctl[n], x, y))) {
                        uint32_t c2 = cx->ldir[n][x] ? cx->line[n][x] : cram_color(cx->line[n][x] - 1);
                        if (LY(n, y)->coff_en) c2 = offset(c2, LY(n, y)->coff_sel);
                        v2 = (c2 & 0xFFFFFFu) | (uint32_t)LY(n, y)->prio << 24;
                        break;
                    }
                }
        } else {
            v1 = bk | 5u << 28;                          /* the back screen: priority 0, no CC */
        }
        /* the sprite may show here: inside the frame buffer and its window */
        if (spr_line && (x >> F.spr_half) < 512 && (!wctl[5] || window_ok(cx, wctl[5], x, y))) v2 |= 1u << 31;
        o1[x] = v1;
        o2[x] = v2;
    }
}

/* line y: windows 0 / 1 as x0, x1, y0, y1 (the X extent from the line window table when on) */
static inline void window_rects(int y, int wrect[2][4])
{
    for (int n = 0; n < 2; n++) {
        if (F.lw_on[n]) {
            uint32_t a = F.lwta[n] + (uint32_t)y * 4;
            wrect[n][0] = (int)(vr16(a) & 0x3FF) >> (F.hires ? 0 : 1);
            wrect[n][1] = (int)(vr16(a + 2) & 0x3FF) >> (F.hires ? 0 : 1);
        } else {
            wrect[n][0] = F.wreg[n][0];
            wrect[n][1] = F.wreg[n][1];
        }
        wrect[n][2] = F.wreg[n][2];
        wrect[n][3] = F.wreg[n][3];
        if (F.ws) {   /* widescreen: one that spans the game's width spans the picture's, others move */
            if (wrect[n][0] <= 0 && wrect[n][1] >= F.w0 - 1) wrect[n][1] = F.w - 1;
            else if (wrect[n][0] == 0 && wrect[n][1] == 0) { wrect[n][0] = 1; wrect[n][1] = 0; }
            /* (0, 0) is the game's "no window" (NiGHTS's NBG3 in play): one dot at the screen's edge,
             * in the overscan; moved into the picture it was a line down the left margin: none */
            else { wrect[n][0] += F.ws; wrect[n][1] += F.ws; }
        }
    }
}

/* line y: the back screen, its colour offset applied */
static inline uint32_t back_color(int y)
{
    uint32_t back = abgr555(vr16(F.bka + (F.back_per_line ? (uint32_t)y * 2 : 0)));
    if (F.clofen & 0x20) back = offset(back, (F.clofsl >> 5) & 1);
    return back;
}

/* the enabled scroll screens, highest priority first (ties: RBG0, NBG0 .. NBG3) */
static inline int layer_order(int act[5])
{
    static const int order[5] = {4, 0, 1, 2, 3};
    int nact = 0;
    for (int p = 7; p >= 1; p--)
        for (int i = 0; i < 5; i++) {
            int n = order[i];
            if (L[n].on && L[n].prio == p) act[nact++] = n;
        }
    return nact;
}

/* t42: CCCTL bit 9 (CCRTMD): the ratio of a blend is the one of the dot under it (0: the top one's). NiGHTS'
 * credits (test 39's captures, CCCTL 0203): NBG1 over NBG0, NBG1's ratio left at 0, NBG0's going 0-31 to
 * fade; until t41 NBG1's was used: no fade, NBG0 (the logo) never seen. The back screen's: CCRLB 12-8 */
static inline int back_ratio(void) { return (int)((R(0x10E) >> 8) & 31); }

static void render_lines(RCtx *cx, int y0, int y1)
{
    uint32_t *pix = F.pix;
    int w = F.w, sptype = F.sptype, spclmd = F.spclmd, add_mode = F.add_mode;
    uint32_t clofen = F.clofen, clofsl = F.clofsl, ccctl = F.ccctl, spr_cram_off = F.spr_cram_off;
    const uint32_t *wctl = F.wctl;
    const uint8_t *fb = sfb;
    int fbw = 512;
    if (F.off) {
        if (!F.t1) for (int i = y0 * w; i < y1 * w; i++) pix[i] = 0xFF000000u;
        return;
    }
    cx->tcache.l = NULL;
    for (int y = y0; y < y1; y++) {
        window_rects(y, cx->wrect);
        for (int n = 0; n < 5; n++) {
            if (!L[n].on || !L[n].prio) continue;
            if (n < 4) nbg_line(cx, n, y, w, cx->line[n], cx->ldir[n]);
            else rbg_line(cx, LY(4, y), y, w, cx->line[4], cx->ldir[4]);   /* t41 */
        }
        uint32_t back = back_color(y);
        uint32_t *o = pix + y * w;
        /* the enabled scroll screens, highest priority first (ties: RBG0, NBG0 .. NBG3) */
        int act[5], nact = layer_order(act);
        if (F.t1) {
            split_line(cx, y, w, act, nact, back);
            continue;
        }
        for (int x = 0; x < w; x++) {
            /* the sprite dot */
            uint32_t sc = 0, sp = 0;
            int sp_pri = 0, sp_ccn = 0;
            int fx = x >> F.spr_half;
            if (y < 256 && fx < fbw && !dbg_no_sprites) {
                sp = be16(fb + (y * fbw + fx) * 2);
                if (sp) {
                    if ((sp & 0x8000) && spclmd) {
                        sc = abgr555(sp);
                        sp_pri = R(0xF0) & 7;
                    } else {
                        uint32_t dc;
                        int pr;
                        switch (sptype) {
                        case 0: pr = (sp >> 14) & 3; sp_ccn = (sp >> 11) & 7; dc = sp & 0x7FF; break;
                        case 1: pr = (sp >> 13) & 7; sp_ccn = (sp >> 11) & 3; dc = sp & 0x7FF; break;
                        case 2: pr = (sp >> 14) & 1; sp_ccn = (sp >> 11) & 7; dc = sp & 0x7FF; break;
                        case 3: pr = (sp >> 13) & 3; sp_ccn = (sp >> 11) & 3; dc = sp & 0x7FF; break;
                        case 4: pr = (sp >> 13) & 3; sp_ccn = (sp >> 10) & 7; dc = sp & 0x3FF; break;
                        case 5: pr = (sp >> 12) & 7; sp_ccn = (sp >> 11) & 1; dc = sp & 0x7FF; break;
                        case 6: pr = (sp >> 12) & 7; sp_ccn = (sp >> 10) & 3; dc = sp & 0x3FF; break;
                        default: pr = (sp >> 12) & 7; sp_ccn = (sp >> 9) & 7; dc = sp & 0x1FF; break;
                        }
                        sc = dc ? cram_color(dc + spr_cram_off) : 0;
                        sp_pri = (int)((R(0xF0 + (pr >> 1) * 2) >> ((pr & 1) * 8)) & 7);
                    }
                    if (!sc || !sp_pri || (wctl[5] && !window_ok(cx, wctl[5], x, y))) sc = 0;
                }
            }
            /* the top scroll screen dot (and where to look for the next one) */
            int b1 = -1, i1 = nact;
            for (int i = 0; i < nact; i++) {
                int n = act[i];
                if (cx->line[n][x] && (!wctl[n] || window_ok(cx, wctl[n], x, y))) { b1 = n; i1 = i; break; }
            }
            int top_sprite = sc && (b1 < 0 || sp_pri >= LY(b1, y)->prio);
            uint32_t c;
            int cc, ratio, co;
            if (top_sprite) {
                c = sc; cc = ((ccctl >> 6) & 1) && vdp2_sprite_cc(F.spccs, F.spccn, sp_pri, sp);
                ratio = (int)((R(0x100 + (sp_ccn >> 1) * 2) >> ((sp_ccn & 1) * 8)) & 31);
                co = (clofen & 0x40) ? 1 + ((clofsl >> 6) & 1) : 0;
            } else if (b1 >= 0) {
                c = cx->ldir[b1][x] ? cx->line[b1][x] : cram_color(cx->line[b1][x] - 1);
                cc = LY(b1, y)->cc_en; ratio = LY(b1, y)->cc_ratio; co = LY(b1, y)->coff_en ? 1 + LY(b1, y)->coff_sel : 0;
            } else {
                o[x] = back;
                continue;
            }
            if (co) c = offset(c, co - 1);
            if (cc) {
                /* the dot under the top one: the next scroll screen, or the sprite */
                uint32_t under;
                int uco;
                int r2 = back_ratio();                 /* t42: the ratio of the dot under it (CCRTMD) */
                if (top_sprite) {
                    if (b1 >= 0) r2 = LY(b1, y)->cc_ratio;
                    if (b1 >= 0) { under = cx->ldir[b1][x] ? cx->line[b1][x] : cram_color(cx->line[b1][x] - 1); uco = LY(b1, y)->coff_en ? 1 + LY(b1, y)->coff_sel : 0; }
                    else { under = back; uco = 0; }
                } else {
                    int b2 = -1;
                    for (int i = i1 + 1; i < nact; i++) {
                        int n = act[i];
                        if (cx->line[n][x] && (!wctl[n] || window_ok(cx, wctl[n], x, y))) { b2 = n; break; }
                    }
                    int spr2 = sc && (b2 < 0 || sp_pri >= LY(b2, y)->prio);
                    if (spr2) r2 = (int)((R(0x100 + (sp_ccn >> 1) * 2) >> ((sp_ccn & 1) * 8)) & 31);
                    else if (b2 >= 0) r2 = LY(b2, y)->cc_ratio;
                    if (spr2) { under = sc; uco = (clofen & 0x40) ? 1 + ((clofsl >> 6) & 1) : 0; }
                    else if (b2 >= 0) { under = cx->ldir[b2][x] ? cx->line[b2][x] : cram_color(cx->line[b2][x] - 1); uco = LY(b2, y)->coff_en ? 1 + LY(b2, y)->coff_sel : 0; }
                    else { under = back; uco = 0; }
                }
                if (uco) under = offset(under, uco - 1);
                c = blend(c, under, (ccctl & 0x200) ? r2 : ratio, add_mode);
            }
            o[x] = c;
        }
    }
}

#define NWORKERS 3
static RCtx ctxs[NWORKERS];

/* a picture in parts: vdp2_render_begin once, then vdp2_render_part for line ranges (each worker
 * index on its own thread at most once at a time) */
void vdp2_render_begin(const Vdp2Snapshot *s, uint32_t *pix, int *w, int *h)
{
    sreg = s->reg; vram = s->vram; scram = s->cram; sfb = s->fb; ws_pic = s->reg[0x1FC] & 0x7F;
    render_setup(pix);
    *w = F.w;
    *h = F.h;
}

static void merge_params(MergeParams *mp);

void vdp2_render_begin_split(const Vdp2Snapshot *s, uint32_t *t1, uint32_t *t2, MergeParams *mp)
{
    sreg = s->reg; vram = s->vram; scram = s->cram; sfb = s->fb; ws_pic = s->reg[0x1FC] & 0x7F;
    render_setup(NULL);
    F.t1 = t1;
    F.t2 = t2;
    merge_params(mp);
}

/* the sprite merge's parameters of the picture set up last */
static void merge_params(MergeParams *mp)
{
    mp->w = F.w;
    mp->ws = F.ws;
    mp->h = F.h;
    mp->hires = (R(0x00) & 7) >= 2;
    mp->spr_half = F.spr_half;
    mp->display_on = !F.off;
    if (F.off) return;
    mp->sptype = F.sptype;
    mp->spclmd = F.spclmd;
    for (int k = 0; k < 8; k++) {
        mp->sp_prio[k] = (uint8_t)((R(0xF0 + (k >> 1) * 2) >> ((k & 1) * 8)) & 7);
        mp->sp_ratio[k] = (uint8_t)((R(0x100 + (k >> 1) * 2) >> ((k & 1) * 8)) & 31);
    }
    for (int n = 0; n < 5; n++) mp->layer_ratio[n] = (uint8_t)L[n].cc_ratio;
    mp->layer_ratio[5] = 0;
    if (F.ccctl & 0x200) {
        /* t42 (CCRTMD, back_ratio above): T2 does not say which layer its dot is of, so each layer takes
         * the ratio of the next one in the picture's order (the back screen's under the last), and the
         * sprites the first layer's: the same as render_lines where that layer has a dot there */
        int act[5], nact = layer_order(act);
        for (int i = 0; i < nact; i++) mp->layer_ratio[act[i]] = (uint8_t)(i + 1 < nact ? L[act[i + 1]].cc_ratio : back_ratio());
        for (int k = 0; k < 8; k++) mp->sp_ratio[k] = (uint8_t)(nact ? L[act[0]].cc_ratio : back_ratio());
    }
    mp->sp_cc_en = (F.ccctl >> 6) & 1;
    mp->sp_cc_cond = F.spccs;
    mp->sp_cc_num = F.spccn;
    mp->sp_coff = (F.clofen & 0x40) ? 1 + ((F.clofsl >> 6) & 1) : 0;
    for (int n = 0; n < 2; n++)
        for (int k = 0; k < 3; k++) mp->coff[n][k] = (int16_t)coff[n][k];
    mp->add_mode = F.add_mode;
    mp->rgb_sprite_prio = R(0xF0) & 7;
    for (uint32_t i = 0; i < 4096; i++) mp->cram[i] = cram_color(i + F.spr_cram_off);
}

/* the sprite merge of render_lines, on the planes of vdp2_render_begin_split */
void vdp2_merge_ref(const MergeParams *mp, const uint32_t *t1, const uint32_t *t2, const uint8_t *fb, uint32_t *out)
{
    int w = mp->w, h = mp->h;
    if (!mp->display_on) {
        for (int i = 0; i < w * h; i++) out[i] = 0xFF000000u;
        return;
    }
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int i = y * w + x;
            uint32_t a = t1[i], b = t2[i], sc = 0, sp = 0;
            int sp_pri = 0, sp_ccn = 0;
            if ((b >> 31) && (x >> mp->spr_half) < 512) {
                sp = be16(fb + (y * 512 + (x >> mp->spr_half)) * 2);
                if (sp) {
                    if ((sp & 0x8000) && mp->spclmd) {
                        sc = abgr555(sp);
                        sp_pri = mp->rgb_sprite_prio;
                    } else {
                        uint32_t dc;
                        int pr;
                        switch (mp->sptype) {
                        case 0: pr = (sp >> 14) & 3; sp_ccn = (sp >> 11) & 7; dc = sp & 0x7FF; break;
                        case 1: pr = (sp >> 13) & 7; sp_ccn = (sp >> 11) & 3; dc = sp & 0x7FF; break;
                        case 2: pr = (sp >> 14) & 1; sp_ccn = (sp >> 11) & 7; dc = sp & 0x7FF; break;
                        case 3: pr = (sp >> 13) & 3; sp_ccn = (sp >> 11) & 3; dc = sp & 0x7FF; break;
                        case 4: pr = (sp >> 13) & 3; sp_ccn = (sp >> 10) & 7; dc = sp & 0x3FF; break;
                        case 5: pr = (sp >> 12) & 7; sp_ccn = (sp >> 11) & 1; dc = sp & 0x7FF; break;
                        case 6: pr = (sp >> 12) & 7; sp_ccn = (sp >> 10) & 3; dc = sp & 0x3FF; break;
                        default: pr = (sp >> 12) & 7; sp_ccn = (sp >> 9) & 7; dc = sp & 0x1FF; break;
                        }
                        sc = dc ? mp->cram[dc] : 0;
                        sp_pri = mp->sp_prio[pr];
                    }
                    if (!sp_pri) sc = 0;
                }
            }
            uint32_t top = 0xFF000000u | (a & 0xFFFFFFu), c;
            int p1 = (int)((a >> 24) & 7), layer = (int)((a >> 28) & 7);
            if (sc && sp_pri >= p1) {                    /* the sprite on top (the back screen is 0) */
                c = mp->sp_coff ? merge_offset(mp, sc, mp->sp_coff - 1) : sc;
                if (mp->sp_cc_en && vdp2_sprite_cc(mp->sp_cc_cond, mp->sp_cc_num, sp_pri, sp))
                    c = blend(c, top, mp->sp_ratio[sp_ccn], mp->add_mode);
            } else if (layer != 5 && ((a >> 27) & 1)) {  /* a background dot blended with the one under */
                uint32_t under;
                if (sc && sp_pri >= (int)((b >> 24) & 7)) under = mp->sp_coff ? merge_offset(mp, sc, mp->sp_coff - 1) : sc;
                else under = 0xFF000000u | (b & 0xFFFFFFu);
                c = blend(top, under, mp->layer_ratio[layer], mp->add_mode);
            } else {
                c = top;
            }
            out[i] = c;
        }
}

void vdp2_render_part(int worker, int y0, int y1)
{
    render_lines(&ctxs[worker >= 0 && worker < NWORKERS ? worker : 0], y0, y1);
}

void vdp2_render_snapshot(const Vdp2Snapshot *s, uint32_t *pix, int *w, int *h)
{
    vdp2_render_begin(s, pix, w, h);
    render_lines(&ctxs[0], 0, *h);
}

void vdp2_render(uint32_t *pix, int *pw, int *ph)
{
    extern uint8_t vdp2_reg[0x200];
    sreg = vdp2_reg; vram = sat->vdp2_vram; scram = sat->vdp2_cram; sfb = vdp1_display_fb();
    ws_pic = vdp1_fb_margin(vdp1_display_buf());
    render_setup(pix);
    *pw = F.w;
    *ph = F.h;
    render_lines(&ctxs[0], 0, F.h);
}

/* ---- vdp2_int.h: the same state and set-up for the GPU's preparation (vdp2_gpu.c) -------------- */
void vdp2_int_setup(const Vdp2Snapshot *s)
{
    sreg = s->reg; vram = s->vram; scram = s->cram; sfb = s->fb; ws_pic = s->reg[0x1FC] & 0x7F;
    render_setup(NULL);
}

const Vdp2Layer *vdp2_int_layers(void) { return L; }
const Vdp2Layer *vdp2_int_rbg_top(int *line) { *line = rot_line; return &L4top; }
const Vdp2Frame *vdp2_int_frame(void) { return &F; }
const uint32_t *vdp2_int_cram(void) { return cram_rgb; }
int vdp2_int_order(int act[5]) { return layer_order(act); }
void vdp2_int_windows(int y, int wrect[2][4]) { window_rects(y, wrect); }
uint32_t vdp2_int_back(int y) { return back_color(y); }
void vdp2_int_nbg_line(int n, int y, int *sx, int *zx, uint32_t *ay) { nbg_line_setup(n, y, sx, zx, ay); }
int vdp2_int_rbg_line(int y, int64_t v[4]) { return rbg_line_setup(y, v); }
void vdp2_int_merge_params(MergeParams *mp) { merge_params(mp); }

void vdp2_int_rot(int p, double v[VDP2_ROT_NVAL])
{
    _Static_assert(sizeof(Rot) == VDP2_ROT_NVAL * sizeof(double), "Rot holds the VDP2_ROT_NVAL doubles only");
    memcpy(v, p ? &rot_b : &rot_a, sizeof(Rot));
}
