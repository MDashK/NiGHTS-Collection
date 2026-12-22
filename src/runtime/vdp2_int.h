/* VDP2 internals shared by the software compositor (vdp2_render.c) and the GPU preparation
 * (vdp2_gpu.c). Both work from the same per-picture state (vdp2_int_setup = render_setup on a
 * snapshot) and the same per-line helpers, so that the values the GPU gets cannot drift from the
 * ones the CPU compositor uses: rbg_line's rotation set-up in doubles, nbg_line's line scroll, the
 * window rectangles and the back screen of a line all exist once, here.
 * Not thread-safe: the state is the compositor's (call it where vdp2_render_begin* would be called).
 */
#ifndef VDP2_INT_H
#define VDP2_INT_H
#include <stdint.h>

#include "saturn.h"

typedef struct Vdp2Layer {
    int on, prio, tp;               /* tp: dot 0 is opaque */
    int bitmap, bmw, bmh;
    uint32_t bmaddr, bmpal;
    int chsz, colors, onew, cnsm;
    uint32_t sup;
    int pw, ph, nplanes_x;
    uint32_t plane[16], page_bytes;
    uint32_t palbank;
    int cc_en, cc_ratio, coff_en, coff_sel;
    int scx, scy, zx, zy;           /* 1/256 dots */
    int lsx, lsy, lzm, lsh;
    uint32_t ls_tab;
    int over;                       /* RBG0 screen over process */
    /* log2 of: character size in dots, plane width / height in dots, planes per row, name size */
    uint32_t csh, plsh, plhsh, nplsh, nsh, mapmw, mapmh;
    int win;                        /* the layer uses window 0 or 1 */
} Vdp2Layer;

/* RBG0's screen-over area (t40; test 37, NiGHTS' Jackle: the floor missing): over process 2 makes the
 * dots outside the display area transparent, the area being the map (4 x 4 planes: mapmw + 1 x mapmh + 1
 * dots) or the bitmap; 3 makes those outside 512 x 512 transparent. Until t39: 512 for 2 and 1024 for 3
 * (Jackle's floor, mode 2 on a 2048-dot map, read at x 844, y 1398: gone; Reala's ceiling, past 512
 * shown) */
static inline void vdp2_over_area(const Vdp2Layer *l, int64_t *lx, int64_t *ly)
{
    if (l->over == 3) { *lx = *ly = 512; return; }
    if (l->bitmap) { *lx = l->bmw; *ly = l->bmh; return; }
    *lx = (int64_t)l->mapmw + 1;
    *ly = (int64_t)l->mapmh + 1;
}

/* what a picture's lines need, worked out once per picture (read only while lines are drawn) */
typedef struct Vdp2Frame {
    int w, h, hires, sptype, spclmd, add_mode, back_per_line, off;
    int spr_half;                   /* a sprite dot is two dots of the picture (render_setup) */
    int ws, w0;                     /* widescreen: the margin each side (vdp1.c), the width without it */
    int spccs, spccn;               /* SPCTL: the sprite colour-calculation condition and number */
    uint32_t clofen, clofsl, ccctl, spr_cram_off, bka, wctl[6], lwta[2], lw_on[2];
    int wreg[2][4];
    int no_sprites;                 /* development (VDP2_MASK without bit 5): no sprite layer */
    int coff[2][3];                 /* colour offsets A / B (R G B, -256..255) */
    uint32_t *pix;
    uint32_t *t1, *t2;              /* split output (vdp2_render_begin_split): no sprite layer */
} Vdp2Frame;

/* the state of a picture from snapshot s, nothing composed (render_setup) */
void vdp2_int_setup(const Vdp2Snapshot *s);
const Vdp2Layer *vdp2_int_layers(void);          /* [5]: NBG0-3, RBG0 */
/* t41: RBG0 above *line, as the registers were when the picture started (*line 0: the same all down) */
const Vdp2Layer *vdp2_int_rbg_top(int *line);
const Vdp2Frame *vdp2_int_frame(void);
const uint32_t *vdp2_int_cram(void);             /* [2048]: cram_color(i) = [i & 0x7FF] in every CRAM mode */

/* the scroll screens drawn, highest priority first (ties RBG0, NBG0 .. NBG3); returns the count */
int vdp2_int_order(int act[5]);
/* line y: x0, x1, y0, y1 of windows 0 and 1 (x0 / x1 from the line window tables when on) */
void vdp2_int_windows(int y, int wrect[2][4]);
/* line y: the back screen colour (0xFFBBGGRR, its colour offset applied) */
uint32_t vdp2_int_back(int y);
/* NBG n (0-3), line y: start x and x step in 1/256 dots, the map / bitmap row (not wrapped) */
void vdp2_int_nbg_line(int n, int y, int *sx, int *zx, uint32_t *ay);
/* RBG0, line y (rbg_line's fast path): 16.16 map coordinates of dot 0 and their steps per dot.
 * 1: v = X, Y, dX, dY; 0: the whole line is transparent (coefficient); -1: the coefficient changes
 * along the line (per-dot table, not reproducible outside rbg_line) */
int vdp2_int_rbg_line(int y, int64_t v[4]);
/* the sprite merge's parameters (vdp2_render_begin_split's MergeParams) */
void vdp2_int_merge_params(MergeParams *mp);
/* diagnostics (diag.c): rotation parameter set p (0 A, 1 B) as rbg_line uses it, in the order
 * Xst Yst Zst dXst dYst dX dY A B C D E F Px Py Pz Cx Cy Cz Mx My kx ky KAst dKAst dKAx */
#define VDP2_ROT_NVAL 26
void vdp2_int_rot(int p, double v[VDP2_ROT_NVAL]);

#endif
