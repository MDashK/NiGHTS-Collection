/* VDP1: registers, the two frame buffers and a software renderer of the command list.
 *
 * The command list is read from VRAM when drawing starts (PTMR = 1 at once, PTMR = 2 at each frame
 * change) and drawn into the draw buffer like the chip does it: quads are drawn as a run of lines
 * from edge A-D to edge B-C, each line textured along the sprite's width. Modes: normal / scaled /
 * distorted sprites, polygons, polylines, lines, system / user clipping, local coordinates, colour
 * modes (4/8 bit banks and look-up tables, RGB), transparent pixels, end codes, mesh, shadow,
 * half-luminance, half-transparency and Gouraud shading. The frame buffer is 512 x 256 x 16 bit.
 *
 * Phase 6 (vdp1_gpu != 0, see gpu_iface.h): the list is walked as before, but each drawing command
 * is recorded as a Vdp1Cmd with the texels it uses decoded, and the list, the erases and (rt.c) the
 * pictures go to the queue for the GPU. vdp1_replay_list draws a recorded list with this file's
 * renderer: the host checks that it gives the same frame buffers as drawing from VRAM.
 */
#include <stdlib.h>
#include <string.h>

#include "saturn.h"
#include "game.h"

int vdp1_cpu_fb;                 /* the buffer the CPU sees and the VDP1 draws into */
static uint16_t reg[16];
static uint16_t edsr, lopr, copr;
static int erase_pending, erase_armed, draw_pending;
static int sys_clip_x = 511, sys_clip_y = 255;
static int user_x1, user_y1, user_x2 = 511, user_y2 = 255;
static int draw_local_x, local_y;   /* the local coordinates as the game set them */
static Vdp1List *rec;            /* the list being recorded (vdp1_gpu != 0) */

/* Widescreen (vdp1_ws, the Vita's widescreen=1): in play (the game's mode byte = 1: 0x060FFC00 in
 * NiGHTS, 0x060FFB00 in Christmas NiGHTS, the slave's GBR of GameConfig) with a low-resolution picture, everything is drawn WS_M(w) dots further right and the
 * clipping that covers the screen is widened by twice that, so the frame buffer holds a picture
 * w + 2 WS_M(w) dots wide (16:9: 352 -> 470, 320 -> 426); the VDP2 composes that width (vdp2_render.c,
 * from the margin each buffer was drawn with: vdp1_fb_margin). The registers keep the game's values;
 * the margin is applied where they are used. The HUD's sprites (hud_shift) go to the screen's edges. */
int vdp1_ws;
static int ws_m;                 /* the margin of the list being drawn */
static int fb_ws[2];             /* the margin each frame buffer was last drawn with */
static int ws_drawn;          /* a list was drawn since the last field */
int vdp1_fb_margin(int buf) { return fb_ws[buf & 1]; }
int vdp1_ws_margin_now(void)
{
    extern uint8_t vdp2_reg[];
    if (!vdp1_ws || !game) return 0;
    /* t42: also the scene between a dream and its boss (test 38: the children on a dark ground, 4:3 with
     * bars between two 16:9 parts): mode 0 straight after play. Mode 0 after anything else is the start
     * or the way into a stage: 4:3 as before */
    static int cur = -1, prev = -1;
    int m = sat->hwram[game->slave_gbr & 0xFFFFF];
    if (m != cur) { prev = cur; cur = m; }
    if (m != 1 && !(m == 0 && prev == 1)) return 0;
    int hres = vdp2_reg[1] & 7;                    /* TVMD HRESO: 0 320, 1 352 dots; else hi-res / exclusive */
    return hres == 0 ? 53 : hres == 1 ? 59 : 0;
}
/* the clipping as the game set it, with the margin: a rectangle that covers the screen's width is
 * widened to the picture's, any other one moves with the picture */
static inline int ws_sys_x(void) { return sys_clip_x >= 319 ? sys_clip_x + 2 * ws_m : sys_clip_x + ws_m; }
static inline int ws_user_x1(void) { return user_x1 <= 0 && user_x2 >= 319 ? user_x1 : user_x1 + ws_m; }
static inline int ws_user_x2(void) { return user_x1 <= 0 && user_x2 >= 319 ? user_x2 + 2 * ws_m : user_x2 + ws_m; }
/* the HUD (both games' play: the ideya and the gauge on the left, the score on the right; the time,
 * the links and the texts stay in the middle): a sprite drawn as an upright rectangle wholly in a top
 * corner or in the bottom-left corner moves by the margin to that side. The HUD is told from the 3D
 * world by its depth (t44): both games put every command in the same depth-sorted lists (0601F1EC), the
 * HUD's at depth 0 and so last, and keep the depth's low 16 bits, their key inside a list, in the
 * command's unused last word; the world's (which starts at the near plane, 32 away) have any value
 * there. Until t43 it was told by what it is made of, which failed both ways (tests 40 and 41): pieces
 * of Splash Garden's water jets, bushes and balloons drawn just at their own size moved too, and the
 * ideya's sphere, drawn larger for an instant when it is caught, stayed a margin to the right of its
 * box. hud_kind leaves the texts' letters where they are. */
static int hud_kind(int comm, uint16_t pmod, int tw, int th)
{
    if (comm == 0) return 1;                                                /* the ideya's box */
    if (comm == 1 && (pmod & 0x1000)) return (tw >= 64 && th <= 9) || (tw == 16 && th == 14);   /* gauge, a chip turning */
    if (comm == 1) return tw <= 32;                                         /* the score, the ideya's sphere */
    return comm <= 3 && (pmod & 0x1400) == 0x1000 && th <= 8;               /* the bars */
}
#define HUD(comm, pmod, w, h) (!vram16(a + 0x1E) && hud_kind(comm, pmod, w, h))
static void hud_shift(int px[4], int py[4])
{
    if (!(py[0] == py[1] && py[2] == py[3] && px[0] == px[3] && px[1] == px[2])) return;
    int x1 = px[0], x2 = px[0], y1 = py[0], y2 = py[0];
    for (int k = 1; k < 4; k++) {
        if (px[k] < x1) x1 = px[k];
        if (px[k] > x2) x2 = px[k];
        if (py[k] < y1) y1 = py[k];
        if (py[k] > y2) y2 = py[k];
    }
    x1 -= ws_m;                                        /* the game's coordinates */
    x2 -= ws_m;
    if (x1 < 0 || x2 > 351 || y1 < 0) return;
    int d = 0;
    /* the score's digits from x ~264 leftwards, ~21 dots each: its fifth (a score of 10000 or more)
     * starts at ~247, a sixth at ~226 (test 19: the 1 of 15410 stayed behind at 250); the time stays
     * in the middle (x 165-198). The gauge's bottom zone: below the picture's height - 36 (204 in
     * the European 240 lines; 188 in the USA discs' 224, where the gauge is at ~195: test 21) */
    if (x2 < 140 && (y2 < 64 || y1 > vdp2_lines() - 36)) d = -ws_m;
    else if (x1 > 215 && y2 < 64) d = ws_m;
    for (int k = 0; k < 4; k++) px[k] += d;
}

/* t28: an upright rectangle (polygon, scaled or distorted sprite) that spans the game's whole width
 * is widened to the picture's, as the clipping is: a full-screen overlay. The see-through bands that
 * darken the floor towards the horizon at the boss Gillwing covered only the middle 4:3 of the
 * widescreen picture: a dark rectangle with bands (tests 21 and 23). The 3D world's polygons are not
 * upright rectangles (they keep their shape: the game's own projection draws them into the margin) */
static void ws_span(int px[4], int py[4])
{
    int x1 = px[0], x2 = px[0], y1 = py[0], y2 = py[0];
    for (int k = 1; k < 4; k++) {
        if (px[k] < x1) x1 = px[k];
        if (px[k] > x2) x2 = px[k];
        if (py[k] < y1) y1 = py[k];
        if (py[k] > y2) y2 = py[k];
    }
    const int w0 = ws_m == 59 ? 352 : 320;             /* the game's width (vdp1_ws_margin_now) */
    if (x1 - ws_m > 0 || x2 - ws_m < w0 - 1) return;
    for (int k = 0; k < 4; k++)
        if ((px[k] != x1 && px[k] != x2) || (py[k] != y1 && py[k] != y2)) return;
    for (int k = 0; k < 4; k++) px[k] += px[k] == x1 ? -ws_m : ws_m;
#ifndef __vita__
    static int said;
    if (said < 16) {
        said++;
        rt_log("vdp1: widescreen: a rectangle over the game's width (x %d..%d, y %d..%d, frame %d) widened to the picture's",
               x1 - ws_m, x2 - ws_m, y1, y2, rt_frame_count());
    }
#endif
}

#define FBW 512
#define FBH 256

enum { TVMR = 0, FBCR = 1, PTMR = 2, EWDR = 3, EWLR = 4, EWRR = 5, ENDR = 6 };

void vdp1_reset(void)
{
    memset(reg, 0, sizeof reg);
    edsr = lopr = copr = 0;
    vdp1_cpu_fb = 0;
    mem_remap_vdp1_fb();
}

int vdp1_fb_width(void) { return FBW; }
const uint8_t *vdp1_display_fb(void) { return sat->vdp1_fb[vdp1_cpu_fb ^ 1]; }
int vdp1_display_buf(void) { return vdp1_cpu_fb ^ 1; }
int vdp1_tvmr(void) { return reg[TVMR]; }

static inline uint16_t vram16(uint32_t a) { a &= 0x7FFFE; return (uint16_t)(sat->vdp1_vram[a] << 8 | sat->vdp1_vram[a + 1]); }
static inline uint8_t vram8(uint32_t a) { return sat->vdp1_vram[a & 0x7FFFF]; }

/* x in [x1, x2), y in [y1, y2), clamped to the buffer */
static void fill_rect(uint8_t *fb, int x1, int y1, int x2, int y2, uint16_t col)
{
    if (x1 < 0) x1 = 0;
    if (y1 < 0) y1 = 0;
    if (x2 > FBW) x2 = FBW;
    if (y2 > FBH) y2 = FBH;
    for (int y = y1; y < y2; y++)
        for (int x = x1; x < x2; x++) wbe16(fb + (y * FBW + x) * 2, col);
}

/* the erase (or the GPU's erase event) of buffer buf with the current EWDR / EWLR / EWRR */
static void erase_buffer(int buf)
{
    /* t43: erased outside play, the buffer has nothing drawn with a margin any more: the picture goes
     * back to 4:3 even when no list is drawn after it. The comic strip after the Christmas dream is
     * VDP2 only: the last list was the play's, and the 512-dot pictures wrapped into the margins
     * (test 40) */
    if (fb_ws[buf] && !vdp1_ws_margin_now()) fb_ws[buf] = 0;
    uint16_t col = reg[EWDR];
    int x1 = ((reg[EWLR] >> 9) & 0x3F) * 8, y1 = reg[EWLR] & 0x1FF;
    int x3 = ((reg[EWRR] >> 9) & 0x7F) * 8, y3 = reg[EWRR] & 0x1FF;
    if (x3 >= 320) x3 += 2 * vdp1_ws_margin_now();   /* widescreen: the whole picture */
    if (x3 > FBW) x3 = FBW;
    if (y3 > FBH - 1) y3 = FBH - 1;
    if (x1 >= x3 || y1 > y3) return;
    if (vdp1_gpu != 1) fill_rect(sat->vdp1_fb[buf], x1, y1, x3, y3 + 1, col);
    if (vdp1_gpu) vq_push_erase(buf, x1, y1, x3, y3 + 1, col);
}

void vdp1_replay_erase(const VqEvent *e, uint8_t *fb) { fill_rect(fb, e->x1, e->y1, e->x2, e->y2, e->word); }

/* ---- pixel plotting --------------------------------------------------------------------------- */
typedef struct {
    uint16_t pmod, colr;
    int mesh, clip_mode, user_clip, mon, ccalc, replay;
    int g[4][3];                  /* gouraud colours of the vertices (R, G, B as -16..15) */
    uint8_t *fb;                  /* the frame buffer drawn into */
    int sx2, sy2, ux1, uy1, ux2, uy2;   /* system / user clipping as they were at this command */
    const uint32_t *tex;          /* replay: the recorded texels (else texel() reads VRAM) */
} DrawState;

/* the state of a command from its PMOD, COLR and Gouraud words (VRAM or a recorded Vdp1Cmd) */
static void draw_state(DrawState *ds, uint16_t pmod, uint16_t colr, const uint16_t *gw)
{
    memset(ds, 0, sizeof *ds);
    ds->pmod = pmod;
    ds->colr = colr;
    ds->mon = pmod & 0x8000;
    ds->mesh = pmod & 0x100;
    ds->user_clip = pmod & 0x400;
    ds->clip_mode = (pmod >> 9) & 1;
    ds->ccalc = pmod & 7;
    if (ds->ccalc & 4)
        for (int k = 0; k < 4; k++) {
            ds->g[k][0] = (gw[k] & 31) - 16;
            ds->g[k][1] = ((gw[k] >> 5) & 31) - 16;
            ds->g[k][2] = ((gw[k] >> 10) & 31) - 16;
        }
}

static inline void plot(const DrawState *ds, int x, int y, uint16_t pix, const int *gc)
{
    if (x < 0 || y < 0 || x > ds->sx2 || y > ds->sy2 || x >= FBW || y >= FBH) return;
    if (ds->user_clip) {
        int in = x >= ds->ux1 && x <= ds->ux2 && y >= ds->uy1 && y <= ds->uy2;
        if (ds->clip_mode ? in : !in) return;
    }
    if (ds->mesh && ((x ^ y) & 1)) return;
    if (!ds->replay) CENSUS(census_vdp1_plot());
    uint8_t *p = ds->fb + (y * FBW + x) * 2;
    uint16_t dst = (uint16_t)(p[0] << 8 | p[1]);
    /* The colour calculation in the Saturn's order (as Mednafen does it): the source word is
     * Gouraud-shaded first, whatever its MSB (palette words too); half-luminance and
     * half-transparency then work on the shaded word and keep its MSB. Half-transparency averages
     * with the destination only when that has the MSB, and any source takes part (the written MSB
     * is the source's). Shadow ignores the source (Gouraud + shadow, a prohibited mode, is drawn as
     * shadow here; Mednafen draws black). */
    if (ds->mon) { wbe16(p, dst | 0x8000); return; }
    if ((ds->ccalc & 3) == 1) {                        /* shadow: the destination halved */
        if (dst & 0x8000) wbe16(p, (uint16_t)(0x8000 | ((dst >> 1) & 0x3DEF)));
        return;
    }
    if ((ds->ccalc & 4) && gc) {                       /* Gouraud: each 5-bit channel, clamped */
        int r = (pix & 31) + gc[0], g = ((pix >> 5) & 31) + gc[1], b = ((pix >> 10) & 31) + gc[2];
        r = r < 0 ? 0 : r > 31 ? 31 : r;
        g = g < 0 ? 0 : g > 31 ? 31 : g;
        b = b < 0 ? 0 : b > 31 ? 31 : b;
        pix = (uint16_t)((pix & 0x8000) | (b << 10) | (g << 5) | r);
    }
    if ((ds->ccalc & 3) == 2) {                        /* half luminance */
        pix = (uint16_t)((pix & 0x8000) | ((pix >> 1) & 0x3DEF));
    } else if ((ds->ccalc & 3) == 3 && (dst & 0x8000)) {
        /* half transparency: (d + s) >> 1 per channel. The sum of the 15-bit words less each
         * channel's odd bit is even in every channel, so one shift halves them all */
        uint32_t sum = (uint32_t)(pix & 0x7FFF) + (dst & 0x7FFF) - ((pix ^ dst) & 0x0421);
        pix = (uint16_t)((pix & 0x8000) | (sum >> 1));
    }
    wbe16(p, pix);
}

/* texel of a sprite: returns 0 for a transparent dot, 1 for a dot, 2 for an end code.
 * End codes (code 15 / 255 / 0x7FFF with ECD clear) count along the row in texture order: the
 * first one is only a transparent dot, the second ends the row (it and every texel after it are
 * not drawn). The games' textures are made for that: they bracket each row's dots with two end
 * codes ("0 0 F 5 3 F 0 0", empty rows "F F 0 ..."); NiGHTS's sparkles (the stars that come out of
 * his hands in flight) are made that way, and stopping at the first end code drew none of them. */
static int texel(const DrawState *ds, uint32_t src, int w, int u, int v, uint16_t *out)
{
    int mode = (ds->pmod >> 3) & 7, spd = ds->pmod & 0x40, ecd = ds->pmod & 0x80;
    uint32_t c;
    switch (mode) {
    case 0: case 1: {
        uint8_t b = vram8(src + (uint32_t)(v * w + u) / 2);
        c = (u & 1) ? (b & 15) : (b >> 4);
        if (!ecd && c == 15) return 2;
        if (!spd && c == 0) return 0;
        if (mode == 0) *out = (uint16_t)((ds->colr & 0xFFF0) | c);
        else *out = vram16((uint32_t)ds->colr * 8 + c * 2);
        return 1;
    }
    case 2: case 3: case 4: {
        c = vram8(src + (uint32_t)(v * w + u));
        if (!ecd && c == 255) return 2;
        if (!spd && c == 0) return 0;
        uint32_t mask = mode == 2 ? 0x3F : mode == 3 ? 0x7F : 0xFF;
        *out = (uint16_t)((ds->colr & ~mask) | (c & mask));
        return 1;
    }
    default: {
        c = vram16(src + (uint32_t)(v * w + u) * 2);
        if (!ecd && c == 0x7FFF) return 2;
        if (!spd && !(c & 0x8000)) return 0;
        *out = (uint16_t)c;
        return 1;
    }
    }
}

static void gouraud_at(const DrawState *ds, float fu, float fv, int *gc)
{
    /* bilinear over the quad: A (0,0) B (1,0) C (1,1) D (0,1) */
    for (int k = 0; k < 3; k++) {
        float top = ds->g[0][k] + (ds->g[1][k] - ds->g[0][k]) * fu;
        float bot = ds->g[3][k] + (ds->g[2][k] - ds->g[3][k]) * fu;
        gc[k] = (int)(top + (bot - top) * fv);
    }
}

/* where row v of a sprite ends: the texel of its second end code (texel() above), or w */
static int row_end(const DrawState *ds, uint32_t src, int w, int v)
{
    if (ds->pmod & 0x80) return w;                     /* ECD: no end codes */
    int ec = 0;
    for (int u = 0; u < w; u++) {
        uint16_t pix;
        if (texel(ds, src, w, u, v, &pix) == 2 && ++ec == 2) return u;
    }
    return w;
}

/* a line from (x0,y0) to (x1,y1), textured along the sprite's width at row vi (tex: w x h at src),
 * from texel 0 to w - 1 (hrev: from w - 1 to 0). Texel i of n steps is (i * (w - 1)) / n in
 * integers: the GPU's shader (vita/gpu_shaders.h) computes the same quotient exactly, which a float
 * t = i / n would not give it (its division is a reciprocal and a multiply). gv: the Gouraud row.
 * End codes are counted in texture order whichever way the line is drawn (row_end). */
static void line(const DrawState *ds, int x0, int y0, int x1, int y1, int textured, uint32_t src,
                 int w, int h, int hrev, int vi, float gv)
{
    int dx = abs(x1 - x0), dy = abs(y1 - y0);
    int n = dx > dy ? dx : dy;
    int sx = x0 < x1 ? 1 : -1, sy = y0 < y1 ? 1 : -1;
    int err = (dx > dy ? dx : -dy) / 2;
    int x = x0, y = y0;
    if (vi >= h) vi = h - 1;
    if (vi < 0) vi = 0;
    int end_u = textured && !ds->tex ? row_end(ds, src, w, vi) : w;
    int gc[3];
    for (int i = 0; i <= n; i++) {
        int *g = NULL;
        if (ds->ccalc & 4) { gouraud_at(ds, n ? (float)i / (float)n : 0.f, gv, gc); g = gc; }
        if (textured) {
            int ui = n ? i * (w - 1) / n : 0;
            if (hrev) ui = (w - 1) - ui;
            if (ui >= w) ui = w - 1;
            if (ui < 0) ui = 0;
            if (ds->tex) {                             /* recorded: end codes already applied */
                uint32_t tx = ds->tex[vi * w + ui];
                if (tx & 0x10000) plot(ds, x, y, (uint16_t)tx, g);
            } else if (ui < end_u) {
                uint16_t pix;
                if (texel(ds, src, w, ui, vi, &pix) == 1) plot(ds, x, y, pix, g);
            }
        } else {
            plot(ds, x, y, ds->colr, g);
        }
        if (i == n) break;
        int e2 = err;
        if (e2 > -dx) { err -= dy; x += sx; }
        if (e2 < dy) { err += dx; y += sy; }
    }
}

/* the point i of n along p0 -> p1, rounded half away from p0: p0 + sign * round(|p1 - p0| * i / n) */
static int edge_point(int p0, int p1, int i, int n)
{
    int d = abs(p1 - p0);
    int o = n ? (2 * d * i + n) / (2 * n) : 0;
    return p1 >= p0 ? p0 + o : p0 - o;
}

/* a quad A B C D drawn as lines from edge A-D to edge B-C. Integer stepping (as line()): line i of
 * n uses texture row round(i * (h - 1) / n) and the edge points edge_point(); Gouraud keeps the
 * float i / n (it only feeds the 5-bit colour maths). */
static void quad(const DrawState *ds, const int *px, const int *py, int textured, uint32_t src, int w, int h, int flip)
{
    int lad = abs(px[3] - px[0]) > abs(py[3] - py[0]) ? abs(px[3] - px[0]) : abs(py[3] - py[0]);
    int lbc = abs(px[2] - px[1]) > abs(py[2] - py[1]) ? abs(px[2] - px[1]) : abs(py[2] - py[1]);
    int n = lad > lbc ? lad : lbc;
    if (textured && h - 1 > n) n = h - 1;
    if (n > 1024) n = 1024;
    for (int i = 0; i <= n; i++) {
        float t = n ? (float)i / (float)n : 0.f;
        int xl = edge_point(px[0], px[3], i, n), yl = edge_point(py[0], py[3], i, n);
        int xr = edge_point(px[1], px[2], i, n), yr = edge_point(py[1], py[2], i, n);
        int vi = n ? (2 * i * (h - 1) + n) / (2 * n) : 0;
        if (flip & 2) vi = (h - 1) - vi;
        line(ds, xl, yl, xr, yr, textured, src, w, h, flip & 1, vi, t);
    }
}

/* ---- recording (vdp1_gpu != 0) ------------------------------------------------------------------ */
/* The texels of a textured command, decoded once: identical textures (same source, size, colour
 * mode, SPD / ECD, the colour bits that matter, and for mode 1 the look-up table's contents) share
 * one copy, whatever the commands' flips, in one list and (t43) from list to list. Until t42 each list
 * decoded and hashed all of its textures again (test 40: 214,000 texels per picture in Christmas
 * NiGHTS, 28,000 of them new to the GPU's atlas: 10 ms of the game thread).
 *
 * A texture is still good when no page of the VDP1's VRAM it was read from was written since
 * (vdp1_vram_seq, saturn.h), or when those bytes hash as they did.
 *
 * The arena (vdp1_tex_arena) is ARENA_SEGS parts, filled one after the other. The renderer reads it
 * later than the game writes it: a part is written over only when no list in use refers to it. For
 * that the part after the one being filled is retired: from the first list after the last change of
 * part on, its textures are moved (copied) to the part being filled when a list wants them, so no
 * new list refers to it, and it is free once the lists numbered up to its last use are given back. */
#define ARENA_SEGS 4
#define ARENA_SEG_WORDS (1u << 20)
#define TEXE_SETS 2048           /* x TEXE_WAYS textures known: a list has at most some 700 */
#define TEXE_WAYS 4
typedef struct TexEnt {
    uint32_t src, key, tex;      /* tex: its place in the arena (TEX_NONE: a free entry) */
    uint32_t born;               /* arena_turn of its part when it was put there (an older one: written over since) */
    uint32_t seq;                /* vdp1_vram_now when its source was last known to be unchanged */
    uint32_t sh1, sh2;           /* the hash of its source bytes */
    uint32_t used;               /* the serial of the last list that used it */
    uint16_t w, h, lut[16];
} TexEnt;
static TexEnt texe[TEXE_SETS][TEXE_WAYS];
static uint32_t *arena;
static uint32_t arena_turn[ARENA_SEGS];      /* counts the times each part was started */
static uint32_t arena_last[ARENA_SEGS];      /* the serial of the last list that refers to it */
static uint32_t arena_top;                   /* the next free word of the part being filled */
static int arena_cur, arena_retired;         /* arena_retired: the part after arena_cur takes no more users */
static unsigned long tex_stat[6];
static int rec_overflow_logged;

#define TEX_NONE 0xFFFFFFFFu
#define TEX_END 0xFFFFFFFFu      /* in a decode table: an end code */

uint32_t *vdp1_tex_arena(int *words)
{
    if (!arena) {
        arena = (uint32_t *)malloc(sizeof(uint32_t) * ARENA_SEGS * ARENA_SEG_WORDS);
        for (int i = 0; i < TEXE_SETS; i++)
            for (int k = 0; k < TEXE_WAYS; k++) texe[i][k].tex = TEX_NONE;
    }
    *words = (int)(ARENA_SEGS * ARENA_SEG_WORDS);
    return arena;
}

void vdp1_tex_stats(unsigned long v[6])
{
    memcpy(v, tex_stat, sizeof tex_stat);
    memset(tex_stat, 0, sizeof tex_stat);
}

/* n words of the arena for list l, or TEX_NONE */
static uint32_t arena_get(const Vdp1List *l, uint32_t n)
{
    if (n > ARENA_SEG_WORDS) return TEX_NONE;
    if (arena_top + n > ARENA_SEG_WORDS) {
        int nx = (arena_cur + 1) % ARENA_SEGS;
        /* not retired yet: this list alone filled the part, and may refer to the next one */
        if (!arena_retired || !vq_done_before(arena_last[nx], 50000)) return TEX_NONE;
        arena_cur = nx;
        arena_top = 0;
        arena_turn[nx]++;
        arena_retired = 0;
    }
    uint32_t t = (uint32_t)arena_cur * ARENA_SEG_WORDS + arena_top;
    arena_top += n;
    arena_last[arena_cur] = l->serial;
    return t;
}

/* a list starts: the part after the one being filled is retired */
static void arena_list_start(void) { arena_retired = 1; }

/* the bytes of VRAM a texture is read from (vram8 / vram16 wrap at the end of the memory) */
static uint32_t tex_bytes(const DrawState *ds, int w, int h)
{
    int mode = (ds->pmod >> 3) & 7;
    uint32_t n = (uint32_t)w * (uint32_t)h;
    return mode <= 1 ? n / 2 : mode <= 4 ? n : n * 2;
}

/* no page of them written since the number seq was given */
static int tex_untouched(uint32_t src, uint32_t bytes, uint32_t seq)
{
    uint32_t p0 = (src & 0x7FFFF) / VRAM_PAGE, p1 = ((src & 0x7FFFF) + bytes - 1) / VRAM_PAGE;
    for (uint32_t p = p0; p <= p1; p++)
        if ((int32_t)(vdp1_vram_seq[p % VRAM_NPAGE] - seq) > 0) return 0;
    return 1;
}

static void tex_src_hash(uint32_t src, uint32_t bytes, uint32_t *ph1, uint32_t *ph2)
{
    uint32_t h1 = 2166136261u, h2 = 0x9E3779B9u ^ bytes;
    src &= 0x7FFFF;                                    /* a multiple of 8 */
    uint32_t n = src + bytes <= 0x80000 ? bytes : 0x80000 - src;
    for (int part = 0; part < 2; part++) {
        const uint8_t *p = sat->vdp1_vram + (part ? 0 : src);
        uint32_t c = part ? bytes - n : n;
        for (uint32_t i = 0; i + 4 <= c; i += 4) {
            uint32_t v;
            memcpy(&v, p + i, 4);
            h1 = (h1 ^ v) * 16777619u;
            h2 = ((h2 << 5) | (h2 >> 27)) ^ (v * 0x85EBCA6Bu);
        }
    }
    *ph1 = h1;
    *ph2 = h2;
}

/* end codes as texel() counts them: each one is a transparent texel, and from a row's second one
 * on nothing more of the row is drawn (in texture order: the flips do not change it) */
static uint32_t decode_tex(Vdp1List *l, const DrawState *ds, uint32_t src, int w, int h, const uint16_t *lut)
{
    uint32_t n = (uint32_t)w * (uint32_t)h;
    uint32_t base = arena_get(l, n + VDP1_TEX_HASH_WORDS);
    if (base == TEX_NONE) return TEX_NONE;
    uint32_t *o = arena + base;
    int mode = (ds->pmod >> 3) & 7, spd = ds->pmod & 0x40, ecd = ds->pmod & 0x80;
    if (mode <= 4) {
        uint32_t tab[256];
        int nc = mode <= 1 ? 16 : 256;
        uint32_t mask = mode == 2 ? 0x3F : mode == 3 ? 0x7F : 0xFF;
        for (int c = 0; c < nc; c++) {
            if (!ecd && c == nc - 1) tab[c] = TEX_END;
            else if (!spd && c == 0) tab[c] = 0;
            else if (mode == 0) tab[c] = 0x10000u | (uint16_t)((ds->colr & 0xFFF0) | c);
            else if (mode == 1) tab[c] = 0x10000u | lut[c];
            else tab[c] = 0x10000u | (uint16_t)((ds->colr & ~mask) | ((uint32_t)c & mask));
        }
        for (int v = 0; v < h; v++) {
            uint32_t *row = o + v * w;
            int u = 0, ec = 0;
            if (mode <= 1) {
                uint32_t ra = src + (uint32_t)(v * w) / 2;
                for (; u < w; u += 2) {                /* w is a multiple of 8 */
                    uint8_t b = vram8(ra + (uint32_t)u / 2);
                    uint32_t t0 = tab[b >> 4], t1 = tab[b & 15];
                    if (t0 == TEX_END) { row[u] = 0; if (++ec == 2) break; } else row[u] = t0;
                    if (t1 == TEX_END) { row[u + 1] = 0; if (++ec == 2) { u++; break; } } else row[u + 1] = t1;
                }
            } else {
                uint32_t ra = src + (uint32_t)(v * w);
                for (; u < w; u++) {
                    uint32_t t = tab[vram8(ra + (uint32_t)u)];
                    if (t == TEX_END) { row[u] = 0; if (++ec == 2) break; } else row[u] = t;
                }
            }
            for (; u < w; u++) row[u] = 0;           /* from the second end code on (u at it) */
        }
    } else {
        for (int v = 0; v < h; v++) {
            uint32_t *row = o + v * w;
            uint32_t ra = src + (uint32_t)(v * w) * 2;
            int u = 0, ec = 0;
            for (; u < w; u++) {
                uint32_t c = vram16(ra + (uint32_t)u * 2);
                if (!ecd && c == 0x7FFF) { row[u] = 0; if (++ec == 2) break; continue; }
                row[u] = (!spd && !(c & 0x8000)) ? 0 : 0x10000u | c;
            }
            for (; u < w; u++) row[u] = 0;
        }
    }
    /* the content hash after the texels (gpu_iface.h: the video thread's texture cache) */
    vdp1_tex_hash(o, w, h, &o[n], &o[n + 1]);
    tex_stat[4]++;
    tex_stat[5] += n;
    return base;
}

static uint32_t find_tex(Vdp1List *l, const DrawState *ds, uint32_t src, int w, int h)
{
    int mode = (ds->pmod >> 3) & 7;
    uint16_t lut[16];
    uint32_t colr = ds->colr, lh = 0;
    /* only what the decoded texels depend on goes into the key */
    switch (mode) {
    case 0: colr &= 0xFFF0; break;
    case 1:
        for (int c = 0; c < 16; c++) { lut[c] = vram16((uint32_t)ds->colr * 8 + (uint32_t)c * 2); lh = lh * 31 + lut[c]; }
        colr = 0;
        break;
    case 2: colr &= ~0x3Fu; break;
    case 3: colr &= ~0x7Fu; break;
    case 4: colr &= ~0xFFu; break;
    default: colr = 0; break;
    }
    if (mode != 1) memset(lut, 0, sizeof lut);
    uint32_t key = (uint32_t)(ds->pmod & 0xF8) << 16 | colr;
    uint32_t hv = (src * 2654435761u) ^ (key * 40503u) ^ ((uint32_t)w << 20) ^ ((uint32_t)h << 8) ^ (lh * 97u);
    hv ^= hv >> 15;
    TexEnt *set = texe[hv % TEXE_SETS], *e = NULL, *old = set;
    const uint32_t bytes = tex_bytes(ds, w, h), words = (uint32_t)(w * h) + VDP1_TEX_HASH_WORDS;
    tex_stat[0]++;
    for (int k = 0; k < TEXE_WAYS; k++) {
        TexEnt *x = &set[k];
        if (x->tex != TEX_NONE && x->born != arena_turn[x->tex / ARENA_SEG_WORDS]) x->tex = TEX_NONE;   /* written over */
        if (x->tex != TEX_NONE && x->src == src && x->key == key && x->w == w && x->h == h && !memcmp(x->lut, lut, sizeof lut)) {
            e = x;
            break;
        }
        /* the entry to give up: a free one, or the one unused for longest */
        if (old->tex != TEX_NONE && (x->tex == TEX_NONE || (int32_t)(x->used - old->used) < 0)) old = x;
    }
    int fresh = 0;
    if (e) {
        if (tex_untouched(src, bytes, e->seq)) {
            tex_stat[1]++;
        } else {                                       /* a page of it was written: the same bytes again? */
            uint32_t h1, h2;
            tex_src_hash(src, bytes, &h1, &h2);
            tex_stat[2]++;
            if (h1 != e->sh1 || h2 != e->sh2) {
                uint32_t t = decode_tex(l, ds, src, w, h, lut);
                if (t == TEX_NONE) return TEX_NONE;
                e->tex = t;
                e->sh1 = h1;
                e->sh2 = h2;
                fresh = 1;
            }
            e->seq = vdp1_vram_now;
        }
        int sg = (int)(e->tex / ARENA_SEG_WORDS);
        if (arena_retired && sg == (arena_cur + 1) % ARENA_SEGS) {   /* moved out of the retired part */
            uint32_t from = e->tex, t = arena_get(l, words);
            if (t == TEX_NONE) return TEX_NONE;
            /* arena_get may just have started that very part: then t is its beginning (from is there
             * still, at t or after it) */
            memmove(arena + t, arena + from, 4 * (size_t)words);
            tex_stat[3]++;
            e->tex = t;
            fresh = 1;
        }
    } else {
        uint32_t t = decode_tex(l, ds, src, w, h, lut);
        if (t == TEX_NONE) return TEX_NONE;
        e = old;
        e->src = src; e->key = key; e->tex = t;
        e->w = (uint16_t)w; e->h = (uint16_t)h;
        memcpy(e->lut, lut, sizeof lut);
        tex_src_hash(src, bytes, &e->sh1, &e->sh2);
        e->seq = vdp1_vram_now;
        fresh = 1;
    }
    if (fresh) e->born = arena_turn[e->tex / ARENA_SEG_WORDS];
    if (fresh || e->used != l->serial) {
        e->used = l->serial;
        l->ntex += (int)words;
        arena_last[e->tex / ARENA_SEG_WORDS] = l->serial;
    }
    return e->tex;
}

int vdp1_list_pack(const Vdp1List *l, Vdp1Cmd *cmd, uint32_t *tex)
{
    enum { N = 16384 };                                /* > 2 x a list's commands (vq.c) */
    static struct { uint32_t gen, from, to; } map[N];
    static uint32_t gen;
    int n = 0;
    if (++gen == 0) { memset(map, 0, sizeof map); gen = 1; }
    for (int i = 0; i < l->ncmd; i++) {
        cmd[i] = l->cmd[i];
        if (cmd[i].kind != VDP1_QUAD) continue;
        uint32_t from = cmd[i].tex, k = (from * 2654435761u) >> 18;
        while (map[k].gen == gen && map[k].from != from) k = (k + 1) & (N - 1);
        if (map[k].gen != gen) {
            int words = cmd[i].tw * cmd[i].th + VDP1_TEX_HASH_WORDS;
            map[k].gen = gen;
            map[k].from = from;
            map[k].to = (uint32_t)n;
            memcpy(tex + n, l->texels + from, 4 * (size_t)words);
            n += words;
        }
        cmd[i].tex = map[k].to;
    }
    return n;
}

static void record(const DrawState *ds, int kind, const int *px, const int *py, int flip,
                   uint32_t src, int w, int h, const uint16_t *gw)
{
    Vdp1List *l = rec;
    uint32_t tex = 0;
    if (l->ncmd >= l->cap_cmd) goto overflow;
    if (kind == VDP1_QUAD && (tex = find_tex(l, ds, src, w, h)) == TEX_NONE) goto overflow;
    Vdp1Cmd *c = &l->cmd[l->ncmd++];
    for (int k = 0; k < 4; k++) { c->x[k] = (int16_t)px[k]; c->y[k] = (int16_t)py[k]; }
    c->kind = (uint8_t)kind;
    c->flip = (uint8_t)(kind == VDP1_QUAD ? flip & 3 : 0);
    c->pmod = ds->pmod;
    c->colr = ds->colr;
    c->tw = (uint16_t)(kind == VDP1_QUAD ? w : 0);
    c->th = (uint16_t)(kind == VDP1_QUAD ? h : 0);
    c->tex = tex;
    for (int k = 0; k < 4; k++) c->gour[k] = (ds->ccalc & 4) ? gw[k] : 0;
    c->sclip[0] = (int16_t)ds->sx2; c->sclip[1] = (int16_t)ds->sy2;
    c->uclip[0] = (int16_t)ds->ux1; c->uclip[1] = (int16_t)ds->uy1;
    c->uclip[2] = (int16_t)ds->ux2; c->uclip[3] = (int16_t)ds->uy2;
    return;
overflow:
    l->overflow++;
    if (!rec_overflow_logged) { rec_overflow_logged = 1; rt_log("VDP1: a list is full (%d commands, %d texels): commands dropped", l->ncmd, l->ntex); }
}

static void record_line(const DrawState *ds, int x0, int y0, int x1, int y1, const uint16_t *gw)
{
    int px[4] = {x0, x1, x1, x0}, py[4] = {y0, y1, y1, y0};
    record(ds, VDP1_LINE, px, py, 0, 0, 0, 0, gw);
}

/* draws a recorded list with the software renderer (see gpu_iface.h for what the fields mean) */
void vdp1_replay_list(const Vdp1List *l, uint8_t *fb)
{
    for (int i = 0; i < l->ncmd; i++) {
        const Vdp1Cmd *c = &l->cmd[i];
        DrawState ds;
        draw_state(&ds, c->pmod, c->colr, c->gour);
        ds.replay = 1;
        ds.fb = fb;
        ds.sx2 = c->sclip[0]; ds.sy2 = c->sclip[1];
        ds.ux1 = c->uclip[0]; ds.uy1 = c->uclip[1]; ds.ux2 = c->uclip[2]; ds.uy2 = c->uclip[3];
        int px[4], py[4];
        for (int k = 0; k < 4; k++) { px[k] = c->x[k]; py[k] = c->y[k]; }
        switch (c->kind) {
        case VDP1_QUAD:
            ds.tex = l->texels + c->tex;
            quad(&ds, px, py, 1, 0, c->tw, c->th, c->flip);
            break;
        case VDP1_POLY:
            quad(&ds, px, py, 0, 0, 1, 1, 0);
            break;
        default:
            line(&ds, px[0], py[0], px[1], py[1], 0, 0, 1, 1, 0, 0, 0.f);
            break;
        }
    }
}

/* ---- the command list ------------------------------------------------------------------------- */
static int sx13(uint16_t v) { return (int16_t)(v << 3) >> 3; }

static void draw_list(void)
{
    uint32_t a = 0, ret = 0;
    int guard = 0;
    int sw = vdp1_gpu != 1;                            /* rasterize here */
    rec = vdp1_gpu ? vq_list_get(vdp1_cpu_fb) : NULL;
    if (rec) arena_list_start();
    ws_m = vdp1_ws_margin_now();
    fb_ws[vdp1_cpu_fb] = ws_m;
    ws_drawn = 1;
    while (guard++ < 20000) {
        uint16_t ctrl = vram16(a);
        copr = (uint16_t)(a >> 3);
        if (ctrl & 0x8000) break;
        int jp = (ctrl >> 12) & 7, comm = ctrl & 15;
        uint32_t next = a + 0x20;
        if (!(jp & 4)) {
            DrawState ds;
            uint16_t pmod = vram16(a + 4), gw[4] = {0, 0, 0, 0};
            if (pmod & 4) {
                uint32_t ga = (uint32_t)vram16(a + 0x1C) * 8;
                for (int k = 0; k < 4; k++) gw[k] = vram16(ga + k * 2);
            }
            draw_state(&ds, pmod, vram16(a + 6), gw);
            ds.fb = sat->vdp1_fb[vdp1_cpu_fb];
            ds.sx2 = ws_m ? ws_sys_x() : sys_clip_x; ds.sy2 = sys_clip_y;
            ds.ux1 = ws_m ? ws_user_x1() : user_x1; ds.uy1 = user_y1;
            ds.ux2 = ws_m ? ws_user_x2() : user_x2; ds.uy2 = user_y2;
            if (ds.sx2 > FBW - 1) ds.sx2 = FBW - 1;
            const int local_x = draw_local_x + ws_m;   /* (the game's local X, the margin added) */
            uint32_t src = (uint32_t)vram16(a + 8) * 8;
            uint16_t size = vram16(a + 0xA);
            int w = ((size >> 8) & 0x3F) * 8, h = size & 0xFF;
            int xa = sx13(vram16(a + 0xC)), ya = sx13(vram16(a + 0xE));
            int xb = sx13(vram16(a + 0x10)), yb = sx13(vram16(a + 0x12));
            int xc = sx13(vram16(a + 0x14)), yc = sx13(vram16(a + 0x16));
            int xd = sx13(vram16(a + 0x18)), yd = sx13(vram16(a + 0x1A));
            int flip = (ctrl >> 4) & 3;
            int px[4] = {0}, py[4] = {0};
            switch (comm) {
            case 0:                                    /* normal sprite */
                if (!w || !h) break;
                px[0] = xa + local_x; py[0] = ya + local_y;
                px[1] = px[0] + w - 1; py[1] = py[0];
                px[2] = px[1]; py[2] = py[0] + h - 1;
                px[3] = px[0]; py[3] = py[2];
                if (ws_m && HUD(comm, ds.pmod, w, h)) hud_shift(px, py);
                if (sw) quad(&ds, px, py, 1, src, w, h, flip);
                if (rec) record(&ds, VDP1_QUAD, px, py, flip, src, w, h, gw);
                break;
            case 1: {                                  /* scaled sprite */
                if (!w || !h) break;
                int zp = (ctrl >> 8) & 15, x0, y0, x1, y1;
                if (zp == 0) { x0 = xa; y0 = ya; x1 = xc; y1 = yc; }
                else {
                    int dw = xb, dh = yb;
                    int hx = (zp & 3) == 1 ? 0 : (zp & 3) == 2 ? dw / 2 : dw;
                    int vy = (zp >> 2) == 1 ? 0 : (zp >> 2) == 2 ? dh / 2 : dh;
                    x0 = xa - hx; y0 = ya - vy; x1 = x0 + dw; y1 = y0 + dh;
                }
                px[0] = x0 + local_x; py[0] = y0 + local_y;
                px[1] = x1 + local_x; py[1] = py[0];
                px[2] = px[1]; py[2] = y1 + local_y;
                px[3] = px[0]; py[3] = py[2];
                if (ws_m) { if (HUD(comm, ds.pmod, w, h)) hud_shift(px, py); ws_span(px, py); }
                if (sw) quad(&ds, px, py, 1, src, w, h, flip);
                if (rec) record(&ds, VDP1_QUAD, px, py, flip, src, w, h, gw);
                break;
            }
            case 2: case 3:                            /* distorted sprite */
                if (!w || !h) break;
                px[0] = xa + local_x; py[0] = ya + local_y; px[1] = xb + local_x; py[1] = yb + local_y;
                px[2] = xc + local_x; py[2] = yc + local_y; px[3] = xd + local_x; py[3] = yd + local_y;
                if (ws_m) { if (HUD(comm, ds.pmod, w, h)) hud_shift(px, py); ws_span(px, py); }
                if (sw) quad(&ds, px, py, 1, src, w, h, flip);
                if (rec) record(&ds, VDP1_QUAD, px, py, flip, src, w, h, gw);
                break;
            case 4:                                    /* polygon */
                px[0] = xa + local_x; py[0] = ya + local_y; px[1] = xb + local_x; py[1] = yb + local_y;
                px[2] = xc + local_x; py[2] = yc + local_y; px[3] = xd + local_x; py[3] = yd + local_y;
                if (ws_m) ws_span(px, py);
                if (sw) quad(&ds, px, py, 0, 0, 1, 1, 0);
                if (rec) record(&ds, VDP1_POLY, px, py, 0, 0, 0, 0, gw);
                break;
            case 5: case 7:                            /* polyline: four lines */
                px[0] = xa + local_x; py[0] = ya + local_y; px[1] = xb + local_x; py[1] = yb + local_y;
                px[2] = xc + local_x; py[2] = yc + local_y; px[3] = xd + local_x; py[3] = yd + local_y;
                for (int k = 0; k < 4; k++) {
                    if (sw) line(&ds, px[k], py[k], px[(k + 1) & 3], py[(k + 1) & 3], 0, 0, 1, 1, 0, 0, 0.f);
                    if (rec) record_line(&ds, px[k], py[k], px[(k + 1) & 3], py[(k + 1) & 3], gw);
                }
                break;
            case 6:                                    /* line */
                if (sw) line(&ds, xa + local_x, ya + local_y, xb + local_x, yb + local_y, 0, 0, 1, 1, 0, 0, 0.f);
                if (rec) record_line(&ds, xa + local_x, ya + local_y, xb + local_x, yb + local_y, gw);
                break;
            case 8: case 11:                           /* user clipping */
                user_x1 = xa; user_y1 = ya; user_x2 = xc; user_y2 = yc;
                break;
            case 9:                                    /* system clipping */
                sys_clip_x = xc; sys_clip_y = yc;
                break;
            case 10:                                   /* local coordinates */
                draw_local_x = xa; local_y = ya;
                break;
            }
            CENSUS(census_vdp1_cmd(comm, ds.pmod, px, py));
        }
        lopr = (uint16_t)(a >> 3);
        switch (jp & 3) {
        case 0: a = next; break;
        case 1: a = (uint32_t)vram16(a + 2) * 8; break;
        case 2: ret = next; a = (uint32_t)vram16(a + 2) * 8; break;
        case 3: a = ret ? ret : next; ret = 0; break;
        }
        a &= 0x7FFFF;
    }
    CENSUS(census_vdp1_list_end());
    vdp1_vram_now++;                                   /* t43: what is written from here on is newer than this list's textures */
    edsr = 2;                                          /* CEF: the list ended */
    scu_raise(SCU_SPRITE_END);
    void scu_dma_event(int);
    scu_dma_event(6);
}

static void start_draw(void)
{
    uint64_t t0 = host_time_us();
    edsr = 0;
    draw_list();
    perf_acc[PERF_VDP1] += host_time_us() - t0;
    /* queued after the timing: a synchronous host consumer draws it inside vq_push_draw */
    if (rec) {
        if (rec->ncmd) vq_push_draw(rec);
        else vq_list_release(rec);
        rec = NULL;
    }
    LOGV("VDP1 drew the list into buffer %d (last command %05X)", vdp1_cpu_fb, lopr * 8);
}

void vdp1_vblank_in(void) {}

unsigned vdp1_change_hist[6];

void vdp1_vblank_out(void)
{
    extern int32_t rt_ws_x;
    extern int rt_ws_cull_off;
    rt_ws_x = rt_ws_cull_off ? 0 : vdp1_ws_margin_now();   /* the games' culling, widened (gen.h) */
    /* (the same when nothing was erased nor drawn for a second outside play) */
    static int still;
    if (!(fb_ws[0] | fb_ws[1]) || vdp1_ws_margin_now() || ws_drawn) { still = 0; ws_drawn = 0; }
    else if (++still > 60) fb_ws[0] = fb_ws[1] = 0;
    uint16_t fbcr = reg[FBCR];
    int manual = fbcr & 2;
    int change = !manual || (fbcr & 1);
    /* t44: how many fields the game itself takes for each of its pictures (a slow moment of the game, as on
     * the Saturn, repeats the picture and no other counter shows it) */
    static int since;
    since++;
    if (change) {
        vdp1_change_hist[since > 5 ? 5 : since]++;
        since = 0;
    }
    if (change) {
        LOGV("VDP1 frame change (FBCR %04X): showing buffer %d", fbcr, vdp1_cpu_fb);
        vdp1_cpu_fb ^= 1;
        mem_remap_vdp1_fb();
        edsr = (uint16_t)((edsr & 2) ? 1 : 0);         /* BEF = CEF of the frame before */
        if (!manual) erase_buffer(vdp1_cpu_fb);        /* 1-cycle mode: the new draw buffer */
        reg[FBCR] &= (uint16_t)~1;
    }
    /* manual erase (FCM = 1, FCT = 0) asked during the last field: the buffer on display is erased
     * during this field, behind the beam (it is still seen), see vdp1_after_picture */
    if (erase_pending) { erase_armed = 1; erase_pending = 0; }
    if (change && reg[PTMR] == 2) start_draw();
    else if (draw_pending) { start_draw(); draw_pending = 0; }
}

/* after the field's picture is composed: the manual erase of the buffer on display completes */
void vdp1_after_picture(void)
{
    if (erase_armed) { erase_buffer(vdp1_cpu_fb ^ 1); erase_armed = 0; }
}

uint32_t vdp1_read(uint32_t a, int size)
{
    uint32_t v;
    switch (a & 0x1E) {
    case 0x10: v = edsr; break;
    case 0x12: v = lopr; break;
    case 0x14: v = copr; break;
    case 0x16: v = 0x1000; break;                       /* MODR: version 1 */
    default: v = reg[(a >> 1) & 15];
    }
    if (size == 4) return v << 16 | vdp1_read(a + 2, 2);
    return v;
}

void vdp1_write(uint32_t a, uint32_t v, int size)
{
    if (size == 4) { vdp1_write(a, v >> 16, 2); vdp1_write(a + 2, v & 0xFFFF, 2); return; }
    int r = (a >> 1) & 15;
    if (r > ENDR) return;
    if (r <= PTMR) LOGV("VDP1 %s = %04X (frame %d, draw buffer %d)", r == 0 ? "TVMR" : r == 1 ? "FBCR" : "PTMR", v, rt_frame_count(), vdp1_cpu_fb);
    reg[r] = (uint16_t)v;
    if (r == FBCR && (v & 3) == 2) erase_pending = 1;      /* manual erase at the next field */
    if (r == PTMR && (v & 3) == 1) start_draw();
}
