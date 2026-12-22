/* Phase 7: a picture prepared for the GPU's VDP2 passes (see vdp2_gpu.h, vita/gpu_vdp2.c).
 *
 * Everything here comes from vdp2_render.c's own per-picture state and per-line set-up
 * (vdp2_int.h): what the GPU gets is what the CPU compositor would have used. The work is per line
 * and per layer, never per dot (a few thousand operations per picture).
 *
 * The uniforms of a layer draw (vec4 each; divisors are powers of two, given with their exact
 * reciprocals so that the shaders never divide):
 *   u_l0  source (0-3 NBGn, 4 RBG0), colour mode (0: 16, 1: 256, 2: 2048, 3: 32K, 4: 16M colours),
 *         dot 0 opaque (TPON), palette bank * 256 (CRAOFA / CRAOFB)
 *   u_l1  map wrap: width, height, 1 / width, 1 / height (cells: the whole map of planes; bitmaps:
 *         the bitmap)
 *   u_l2  character size cs, 1 / cs, plane width, 1 / plane width (dots)
 *   u_l3  plane height, 1 / plane height, planes per map row, pages per plane row
 *   u_l4  page bytes, pattern name bytes, 1-word names, 16 x 16 characters
 *   u_l5  1-word names: character number = add + (name mod m) * mul: add, m, 1 / m, mul
 *   u_l6  flip bits in 1-word names, palette add (16 colours), bytes per 8 x 8 cell, 512 / cs
 *   u_l7 .. u_l10  the 16 plane addresses (bytes, wrapped to the VRAM)
 *   u_l11 bitmap address, bitmap palette * 16, bitmap dots, 1 / bitmap dots
 *   u_l12 colour offset R, G, B, on
 * The compose pass: u_p0 .. u_p4 = the active layers in priority order (render_lines' order):
 *   band row (256n), T1 meta byte (priority + 8 * colour calculation + 16 * layer), 1, window p;
 *   unused positions 0. u_w0 .. u_w4: their window q. u_spr = the dots the sprite covers (512, 1024 in a
 *   hi-res picture, 0: sprite layer off), sprite window p,
 *   w, h; u_sprw = its window q. A window control byte (WCTL) becomes p and q
 *   (vdp2_gpu_win_decode), so that the shader evaluates window_ok as
 *   p + (1 - 2p) (q.x + q.y in0) (q.z + q.w in1), in0 / in1 being 1 inside window 0 / 1 on the line
 *   (the Y range is folded into the LINE table's x0 > x1).
 */
#include <string.h>

#include "vdp2_gpu.h"
#include "vdp2_int.h"

static void put16(uint8_t *t, uint32_t a, uint32_t b)
{
    t[0] = (uint8_t)(a >> 8); t[1] = (uint8_t)a;
    t[2] = (uint8_t)(b >> 8); t[3] = (uint8_t)b;
}

static void put24(uint8_t *t, uint32_t v)
{
    t[0] = (uint8_t)(v >> 16); t[1] = (uint8_t)(v >> 8); t[2] = (uint8_t)v; t[3] = 0;
}

static void set4(float *u, float a, float b, float c, float d) { u[0] = a; u[1] = b; u[2] = c; u[3] = d; }

/* RBG0's dots on line y that rbg_dot does not make transparent (screen over 2 / 3): X + x * sxs is
 * linear in x, so they are one run; found the way rbg_dot tests them */
void vdp2_gpu_rbg_range(const Vdp2Layer *l, const int64_t v[4], int w, int *xa, int *xb)
{
    if (l->over < 2) { *xa = 0; *xb = w - 1; return; }
    int64_t lx, ly;                            /* int64_t as rbg_dot: long is 32 bits on the Vita */
    vdp2_over_area(l, &lx, &ly);
    int a = -1, b = -1;
    int64_t X = v[0], Y = v[1];
    for (int x = 0; x < w; x++, X += v[2], Y += v[3]) {
        int64_t ix = X >> 16, iy = Y >> 16;
        if (!(ix < 0 || iy < 0 || ix >= lx || iy >= ly)) {
            if (a < 0) a = x;
            b = x;
        }
    }
    if (a < 0) { *xa = 1; *xb = 0; }
    else { *xa = a; *xb = b; }
}

/* window_ok(wb) as p + (1 - 2p) w0 w1, wn = q[2n] + q[2n+1] inn: an enabled window gives v = in
 * (inside) or 1 - in (outside), a disabled one 1; AND multiplies the two; OR is 1 - (1 - v0)(1 - v1)
 * (p = 1, both windows complemented); no window at all is 1 */
void vdp2_gpu_win_decode(uint32_t wb, float q[4], float *p)
{
    int e[2] = {(wb & 2) != 0, (wb & 8) != 0}, inside[2] = {(wb & 1) != 0, (wb & 4) != 0};
    int orl = e[0] && e[1] && (wb & 0x80);              /* LOG = AND of the hidden areas: OR of the shown ones */
    for (int k = 0; k < 2; k++) {
        int v_is_in = orl ? !inside[k] : inside[k];       /* the factor w is in (1) or 1 - in (0) */
        q[2 * k] = !e[k] ? 1.0f : v_is_in ? 0.0f : 1.0f;
        q[2 * k + 1] = !e[k] ? 0.0f : v_is_in ? 1.0f : -1.0f;
    }
    *p = orl ? 1.0f : 0.0f;
}

static void layer_uniforms(const Vdp2Layer *l, int n, const Vdp2Frame *F, Vdp2GpuLayer *g)
{
    float (*u)[4] = g->u;
    memset(g, 0, sizeof *g);
    g->n = n;
    g->bitmap = l->bitmap;
    int cm = l->colors == 16 ? 0 : l->colors == 256 ? 1 : l->colors == 2048 ? 2 : l->colors == 32768 ? 3 : 4;
    set4(u[0], (float)(n < 4 ? n : 4), (float)cm, (float)l->tp, (float)(l->palbank << 8));
    uint32_t mw = l->bitmap ? (uint32_t)l->bmw : l->mapmw + 1, mh = l->bitmap ? (uint32_t)l->bmh : l->mapmh + 1;
    set4(u[1], (float)mw, (float)mh, 1.0f / (float)mw, 1.0f / (float)mh);
    float cs = (float)(1u << l->csh), plw = (float)(1u << l->plsh), plh = (float)(1u << l->plhsh);
    set4(u[2], cs, 1.0f / cs, plw, 1.0f / plw);
    set4(u[3], plh, 1.0f / plh, (float)(1u << l->nplsh), l->pw == 2 ? 2.0f : 1.0f);
    set4(u[4], (float)l->page_bytes, (float)(1u << l->nsh), (float)l->onew, l->chsz == 2 ? 1.0f : 0.0f);
    /* tile_dot's 1-word character numbers as add + (pn mod m) * mul (the bits do not overlap) */
    uint32_t sup = l->sup, add, m, mul = l->chsz == 2 ? 4 : 1;
    if (l->cnsm) {
        m = 4096;
        add = l->chsz == 1 ? (sup & 0x1C) << 10 : ((sup & 0x10) << 10) | (sup & 3);
    } else {
        m = 1024;
        add = l->chsz == 1 ? (sup & 0x1F) << 10 : ((sup & 0x1C) << 10) | (sup & 3);
    }
    set4(u[5], (float)add, (float)m, 1.0f / (float)m, (float)mul);
    uint32_t bpc = l->colors == 16 ? 0x20 : l->colors == 256 ? 0x40 : l->colors <= 32768 ? 0x80 : 0x100;
    set4(u[6], l->onew && !l->cnsm ? 1.0f : 0.0f, l->colors == 16 ? (float)(((sup >> 5) & 7) << 4) : 0.0f, (float)bpc,
         512.0f / cs);
    for (int k = 0; k < 16; k++) u[7 + k / 4][k % 4] = (float)(l->plane[k] & 0x7FFFF);
    if (l->bitmap) {
        float size = (float)(l->bmw * l->bmh);
        set4(u[11], (float)l->bmaddr, (float)((l->bmpal & 7) << 4), size, 1.0f / size);
    }
    if (l->coff_en) {
        const int *c = F->coff[l->coff_sel];
        set4(u[12], (float)c[0], (float)c[1], (float)c[2], 1.0f);
    }
}

int vdp2_gpu_prepare(const Vdp2Snapshot *s, Vdp2GpuPic *pic, uint8_t *line, uint32_t *cram, MergeParams *mp)
{
    vdp2_int_setup(s);
    const Vdp2Frame *F = vdp2_int_frame();
    const Vdp2Layer *L = vdp2_int_layers();
    vdp2_int_merge_params(mp);
    memset(pic, 0, sizeof *pic);
    pic->w = F->w;
    pic->h = F->h;
    pic->display_on = !F->off;
    if (F->off) return 1;
    int w = F->w, h = F->h;
    int rbg = L[4].on && L[4].prio;
    if (rbg) {
        int64_t v[4];
        /* the coefficient changes along the line: rbg_line's slow path, doubles per dot */
        if (vdp2_int_rbg_line(0, v) < 0) { pic->why = "RBG0 coefficients per dot"; return 0; }
    }
    memcpy(cram, vdp2_int_cram(), 2048 * 4);

    for (int y = 0; y < h; y++) {
        uint8_t *row = line + (size_t)y * VDP2G_LINE_W * 4;
        memset(row, 0, VDP2G_LINE_W * 4);
        for (int n = 0; n < 4; n++) {
            const Vdp2Layer *l = &L[n];
            if (!l->on || !l->prio) continue;
            int sx, zx;
            uint32_t ay;
            vdp2_int_nbg_line(n, y, &sx, &zx, &ay);
            ay &= l->bitmap ? (uint32_t)l->bmh - 1 : l->mapmh;
            put24(row + 4 * (2 * n), (uint32_t)sx & 0xFFFFFF);
            put16(row + 4 * (2 * n + 1), (uint32_t)zx, ay);
        }
        if (rbg) {
            const Vdp2Layer *l = &L[4];
            int64_t v[4];
            int xa = 1, xb = 0;
            if (vdp2_int_rbg_line(y, v) > 0) {
                int64_t mw = l->bitmap ? l->bmw : (int64_t)l->mapmw + 1, mh = l->bitmap ? l->bmh : (int64_t)l->mapmh + 1;
                vdp2_gpu_rbg_range(l, v, w, &xa, &xb);
                /* X + x * dX = 65536 (Xi + Si x) + Xf + Sf x: integer parts reduced modulo the map
                 * (the dot address wraps there anyway), the fractions kept whole */
                put16(row + 4 * 9, (uint32_t)((v[0] >> 16) & (mw - 1)), (uint32_t)((v[1] >> 16) & (mh - 1)));
                put16(row + 4 * 10, (uint32_t)((v[2] >> 16) & (mw - 1)), (uint32_t)((v[3] >> 16) & (mh - 1)));
                put16(row + 4 * 11, (uint32_t)(v[0] & 0xFFFF), (uint32_t)(v[1] & 0xFFFF));
                uint8_t *t = row + 4 * 12;
                t[0] = (uint8_t)(v[2] >> 8); t[1] = (uint8_t)v[2];
                t[2] = (uint8_t)(v[3] >> 8); t[3] = (uint8_t)v[3];
            }
            put16(row + 4 * 8, (uint32_t)xa, (uint32_t)xb);
        }
        uint32_t back = vdp2_int_back(y);
        row[4 * 13] = (uint8_t)back; row[4 * 13 + 1] = (uint8_t)(back >> 8); row[4 * 13 + 2] = (uint8_t)(back >> 16);
        int wr[2][4];
        vdp2_int_windows(y, wr);
        for (int k = 0; k < 2; k++) {
            int in_y = y >= wr[k][2] && y <= wr[k][3];
            put16(row + 4 * (14 + k), in_y ? (uint32_t)wr[k][0] : 1u, in_y ? (uint32_t)wr[k][1] : 0u);
        }
    }

    for (int n = 0; n < 5; n++)
        if (L[n].on && L[n].prio) layer_uniforms(&L[n], n, F, &pic->layer[pic->nlayers++]);
    int act[5], nact = vdp2_int_order(act);
    for (int i = 0; i < nact; i++) {
        const Vdp2Layer *l = &L[act[i]];
        float p;
        vdp2_gpu_win_decode(F->wctl[act[i]], pic->cu[5 + i], &p);
        set4(pic->cu[i], (float)(act[i] * 256), (float)(l->prio + 8 * l->cc_en + 16 * act[i]), 1.0f, p);
    }
    float p;
    vdp2_gpu_win_decode(F->wctl[5], pic->cu[11], &p);
    set4(pic->cu[10], F->no_sprites ? 0.0f : F->spr_half ? 1024.0f : 512.0f, p, (float)w, (float)h);
    return 1;
}

/* a page equal to its mirror: the words XORed and ORed together (no early exit, no order; memcmp
 * went byte by byte at about 6 ms per picture on the Vita, this loop in C at 4.6-4.8 ms: test 15,
 * the 1 MB read with no prefetch). On ARM with NEON: 64 bytes a step, both streams fetched 512 bytes
 * ahead (the next page's start too: the pages are compared in order) */
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
static int page_differs(const uint8_t *a, const uint8_t *b)
{
    uint32x4_t acc0 = vdupq_n_u32(0), acc1 = vdupq_n_u32(0);
    for (int i = 0; i < VDP2G_PAGE; i += 64) {
        __builtin_prefetch(a + i + 512);
        __builtin_prefetch(b + i + 512);
        const uint32_t *p = (const uint32_t *)(const void *)(a + i), *q = (const uint32_t *)(const void *)(b + i);
        acc0 = vorrq_u32(acc0, veorq_u32(vld1q_u32(p), vld1q_u32(q)));
        acc1 = vorrq_u32(acc1, veorq_u32(vld1q_u32(p + 4), vld1q_u32(q + 4)));
        acc0 = vorrq_u32(acc0, veorq_u32(vld1q_u32(p + 8), vld1q_u32(q + 8)));
        acc1 = vorrq_u32(acc1, veorq_u32(vld1q_u32(p + 12), vld1q_u32(q + 12)));
    }
    uint32x4_t acc = vorrq_u32(acc0, acc1);
    uint32x2_t r = vorr_u32(vget_low_u32(acc), vget_high_u32(acc));
    return (vget_lane_u32(r, 0) | vget_lane_u32(r, 1)) != 0;
}
#else
static int page_differs(const uint8_t *a, const uint8_t *b)
{
    uint64_t acc = 0;
    const uint64_t *p = (const uint64_t *)(const void *)a, *q = (const uint64_t *)(const void *)b;
    for (int i = 0; i < VDP2G_PAGE / 8; i++) acc |= p[i] ^ q[i];
    return acc != 0;
}
#endif

uint32_t vdp2_vram_compare(Vdp2VramTrack *t, const uint8_t *vram)
{
    uint32_t seq = ++t->seq;
    for (int p = 0; p < VDP2G_PAGES; p++) {
        const size_t o = (size_t)p * VDP2G_PAGE;
        if (page_differs(t->mirror + o, vram + o)) {
            memcpy(t->mirror + o, vram + o, VDP2G_PAGE);
            t->page_seq[p] = seq;
        }
    }
    return seq;
}

uint32_t vdp2_vram_compare_snap(Vdp2VramTrack *t, const Vdp2Snapshot *s)
{
    if (!s->tracked || !t->tracked) {
        t->tracked = s->tracked;
        if (s->tracked) memcpy(t->vseq, s->vseq, sizeof t->vseq);
        t->looked += VDP2G_PAGES;
        return vdp2_vram_compare(t, s->vram);
    }
    uint32_t seq = ++t->seq;
    for (int p = 0; p < VDP2G_PAGES; p++) {
        if (t->vseq[p] == s->vseq[p]) continue;
        t->vseq[p] = s->vseq[p];
        t->looked++;
        const size_t o = (size_t)p * VDP2G_PAGE;
        if (page_differs(t->mirror + o, s->vram + o)) {
            memcpy(t->mirror + o, s->vram + o, VDP2G_PAGE);
            t->page_seq[p] = seq;
        }
    }
    return seq;
}

int vdp2_vram_track(Vdp2VramTrack *t, const uint8_t *vram, const void *set_id, uint16_t *pages)
{
    vdp2_vram_compare(t, vram);
    return vdp2_vram_set_pages(t, set_id, pages);
}

int vdp2_vram_set_pages(Vdp2VramTrack *t, const void *set_id, uint16_t *pages)
{
    uint32_t seq = t->seq;
    int k = 0;
    while (k < t->nsets && t->set_id[k] != set_id) k++;
    uint32_t since = 0;                                /* 0: never written, every page */
    if (k < t->nsets) since = t->set_seq[k];
    else if (t->nsets < VDP2G_TRACK_SETS) t->set_id[t->nsets++] = set_id;
    else k = -1;                                       /* untracked: written in full every time */
    int n = 0;
    for (int p = 0; p < VDP2G_PAGES; p++)
        if (!since || t->page_seq[p] > since) pages[n++] = (uint16_t)p;
    if (k >= 0) t->set_seq[k] = seq;
    return n;
}
