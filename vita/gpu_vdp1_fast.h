/* The fast VDP1 mode of vita/gpu.c (config vdp1_exact=0, the default): what the CPU works out per
 * command. Plain C (no GL), shared with the host check (work/phase6/gpu/test/fast_check.c), which
 * runs the same set-up and a C transcription of the shader against vdp1.c's software renderer.
 *
 * A command becomes one or two convex shapes (two for a concave or self-crossing quad, split into
 * triangles), and up to GF_FOLD more where such a quad folds (t50: gf_fold). Each shape is drawn as its own polygon: the command's box (gpu_plan.h, clipped to the
 * frame, the system clipping and an inside user clipping; an outside user clipping cuts it into up
 * to four boxes) cut down to the shape. The shader gets, interpolated over the polygon (all of
 * them affine functions of the pixel centre, x / y in Saturn pixels, pixel (i, j) at (i, j)):
 *   cov  up to four coverage functions; a sample is drawn when all are >= 0. A quad edge gives
 *        E + 1/2, E the signed distance from the edge's line along the edge's minor axis (inside
 *        positive): the software's lines cover the pixels within half a pixel of the edge that
 *        way (Bresenham), so the edges land where vdp1.c's do. A sample exactly half a pixel out
 *        (a tie, even line lengths only) is in or out as the software's rounding has it there,
 *        with a margin of half a step either way so that interpolation cannot flip it. The gaps
 *        the software leaves between its lines are filled (the real VDP1 has none either).
 *        A line gets the two sides of its band (half-open, Bresenham's ties) and its two ends.
 *   q    K1 and K0 of the quadratics K2 s^2 + K1 s + K0 = 0 whose roots are u (s = u) and v of
 *        the bilinear patch p = A + e u + f v + g u v (e = B - A, f = D - A, g = A - B + C - D):
 *        quad() draws exactly that patch (line i at v = i / n from edge A-D to edge B-C, texel u
 *        along it). K1 and K0 are affine in p, K2 is per shape. The coefficients are scaled so
 *        that the root inside the patch is always (-K1 + sqrt(K1^2 - 4 K2 K0)) / (2 K2), which
 *        the shader computes in the stable form (K0 / q or q / K2, no cancellation as K2 -> 0).
 *        Rectangles, parallelograms, lines: K2 = 0, K1 = 1, K0 = -u: u itself.
 * and constants: at scale 1 v snapped to the software line seen there (gf_snap), the texel
 * mapping (texel = floor(a w + b) in atlas texels for w = u, v; the textures are stored flipped
 * already), the colour (or -1: textured), the mode flags
 * (Gouraud 1, mesh 2, 4 x (MON ? 4 : colour calculation)) and the Gouraud offsets as bilinear
 * coefficients per channel (c0 - 16, cu, cv, cuv: the value at A, along u, along v, the cross term).
 */
#ifndef VITA_GPU_VDP1_FAST_H
#define VITA_GPU_VDP1_FAST_H
#include <math.h>
#include <stdint.h>
#include <string.h>

#include "gpu_iface.h"
#include "gpu_plan.h"

typedef struct { double a, b, c; } GfAff;          /* a x + b y + c */

typedef struct {
    int ncov;
    GfAff cov[4];
    GfAff q[4];                                     /* K1u K0u K1v K0v */
    float k[4];                                     /* K2u K2v, v snapping: n, h (gf_snap) */
    float tex[4];                                   /* au bu av bv */
    float colr, flags;
    int16_t gc[3][4];                               /* Gouraud r g b: c0 - 16, cu, cv, cuv */
    int line;                                       /* t31: a line's band (gf_line): kept tested per dot */
} GfShape;

typedef struct { float pos[4], cov[4], q[4]; } GfVert;   /* pos: x y (pixel edges), colour, flags */

#define GF_MAXV 8                                   /* a box cut by four half-planes */

static inline double gf_eval(const GfAff *f, double x, double y) { return f->a * x + f->b * y + f->c; }
static inline int gf_iabs(int v) { return v < 0 ? -v : v; }
static inline int gf_linf(int dx, int dy) { dx = gf_iabs(dx); dy = gf_iabs(dy); return dx > dy ? dx : dy; }

/* The coverage of a quad edge. s0 -> s1: the edge as the software makes it (AB, DC: Bresenham lines
 * 0 and n from A to B and from D to C; AD, BC: the lines' end points, rounded half away from A /
 * B); o: +1 when the inside is where cross(s1 - s0, p - s0) > 0, else -1. kind 0 Bresenham, 1
 * rounded end points, 2 an inner diagonal (ties in: both triangles cover it). Kinds 3 and 4: the
 * diagonal two triangles of a blended command share, cut exactly (3 takes the samples on its line,
 * 4 the others: E dmaj is a multiple of 1/4 at the samples of either scale, never -3/8), so that
 * no sample is blended twice. */
static void gf_edge(GfAff *f, int s0x, int s0y, int s1x, int s1y, double o, int kind)
{
    double dx = s1x - s0x, dy = s1y - s0y, adx = fabs(dx), ady = fabs(dy);
    double dmaj = adx > ady ? adx : ady;
    f->a = -o * dy / dmaj;
    f->b = o * dx / dmaj;
    if (kind >= 3) {
        f->c = -(f->a * s0x + f->b * s0y) + (kind == 3 ? 0.375 : -0.375) / dmaj;
        return;
    }
    f->c = -(f->a * s0x + f->b * s0y) + 0.5;
    /* E takes multiples of 1 / dmaj on pixel centres: -1/2 only when dmaj is even */
    if (((int)dmaj & 1) == 0) {
        int incl = 1;
        if (kind != 2) {
            int xmaj = adx > ady;
            double grad = xmaj ? f->b : f->a;               /* dE / d(minor axis) */
            double dmin = xmaj ? dy : dx;
            /* Bresenham takes the pixel on the -minor side at a tie (ceil(t - 1/2)); the rounded
             * end points move away from s0, to the +minor side */
            int side = kind == 0 ? (dmin > 0 ? -1 : 1) : (dmin >= 0 ? 1 : -1);
            int out = grad > 0 ? -1 : 1;
            incl = side == out;
        }
        f->c += (incl ? 0.5 : -0.5) / dmaj;
    }
}

/* A line from (x0, y0) to (x1, y1) as line() draws it: step k of n along the major axis, the minor
 * offset m with m - k dmin / n in [-1/2, 1/2) (ties to the smaller m), or [-1/2 + 1/2n, 1/2 - 1/2n]
 * for odd n (no ties). u = k / n (Gouraud). */
static void gf_line(GfShape *s, int x0, int y0, int x1, int y1)
{
    double dx = x1 - x0, dy = y1 - y0, adx = fabs(dx), ady = fabs(dy);
    s->ncov = 4;
    s->line = 1;
    if (adx == 0 && ady == 0) {                                 /* a point */
        GfAff c0 = {1, 0, 0.5 - x0}, c1 = {-1, 0, 0.5 + x0}, c2 = {0, 1, 0.5 - y0}, c3 = {0, -1, 0.5 + y0};
        s->cov[0] = c0; s->cov[1] = c1; s->cov[2] = c2; s->cov[3] = c3;
        GfAff k1 = {0, 0, 1}, z = {0, 0, 0};
        s->q[0] = k1; s->q[1] = z; s->q[2] = k1; s->q[3] = z;
        return;
    }
    int xmaj = adx > ady;
    double n = xmaj ? adx : ady, dmin = xmaj ? ady : adx;
    double smaj = xmaj ? (dx > 0 ? 1 : -1) : (dy > 0 ? 1 : -1);
    double smin = xmaj ? (y0 < y1 ? 1 : -1) : (x0 < x1 ? 1 : -1);
    GfAff k, m;                                                  /* k: major step; m - t */
    if (xmaj) {
        k.a = smaj; k.b = 0; k.c = -smaj * x0;
        m.a = -smaj * dmin / n; m.b = smin; m.c = -smin * y0 + smaj * x0 * dmin / n;
    } else {
        k.a = 0; k.b = smaj; k.c = -smaj * y0;
        m.a = smin; m.b = -smaj * dmin / n; m.c = -smin * x0 + smaj * y0 * dmin / n;
    }
    double half = (((int)n & 1) == 0) ? 0.5 / n : 0.0;
    GfAff c0 = {k.a, k.b, k.c + 0.5}, c1 = {-k.a, -k.b, n + 0.5 - k.c};
    GfAff c2 = {m.a, m.b, m.c + 0.5 + half}, c3 = {-m.a, -m.b, 0.5 - half - m.c};
    s->cov[0] = c0; s->cov[1] = c1; s->cov[2] = c2; s->cov[3] = c3;
    GfAff k1 = {0, 0, 1}, u = {-k.a / n, -k.b / n, -k.c / n}, z = {0, 0, 0};
    s->q[0] = k1; s->q[1] = u; s->q[2] = k1; s->q[3] = z;
}

/* u and v as affine functions (K2 = 0, K1 = 1, K0 = -u / -v) */
static void gf_affine(GfShape *s, GfAff u, GfAff v)
{
    GfAff k1 = {0, 0, 1};
    GfAff nu = {-u.a, -u.b, -u.c}, nv = {-v.a, -v.b, -v.c};
    s->q[0] = k1; s->q[1] = nu; s->q[2] = k1; s->q[3] = nv;
    s->k[0] = s->k[1] = 0.0f;
}

/* the roots of K2 s^2 + K1 s + K0 on both branches: r[0] on branch +1 ((-K1 + sqrt(disc)) / (2 K2)),
 * r[1] on branch -1; K2 = 0: both -K0 / K1. One square root for the two (the values are the same
 * as computed one branch at a time) */
static void gf_roots(double K2, double K1, double K0, double *r)
{
    if (K2 == 0.0) { r[0] = r[1] = K1 != 0.0 ? -K0 / K1 : 0.0; return; }
    double disc = K1 * K1 - 4.0 * K2 * K0, w = disc > 0.0 ? sqrt(disc) : 0.0;
    r[0] = (-K1 + 1 * w) / (2.0 * K2);
    r[1] = (-K1 + -1 * w) / (2.0 * K2);
}

/* The patch A B C D (x[], y[]): K functions of u and v; the shader computes one branch of each
 * quadratic for the whole shape, so the coefficients are turned (all negated) to make it the one
 * the patch maps the shape's points from. In a convex quad each point has one (u, v) in the patch
 * and the branch never changes; a concave quad's patch can fold over itself (two (u, v) for some
 * points; the software shows the later line): the branch pair valid at most of the shape's sample
 * points (pts, n; the first is its centre) is taken, ties to the root nearer the patch's middle. */
static void gf_patch(GfShape *s, const int *x, const int *y, const double *ptx, const double *pty, int npt)
{
    double ex = x[1] - x[0], ey = y[1] - y[0], fx = x[3] - x[0], fy = y[3] - y[0];
    double gx = x[0] - x[1] + x[2] - x[3], gy = y[0] - y[1] + y[2] - y[3];
    double axv = x[0], ayv = y[0], exf = ex * fy - ey * fx;
    /* u: cross(e, g) u^2 + (cross(e, f) - cross(h, g)) u - cross(h, f) = 0, h = p - A;
     * v: cross(f, g) v^2 + (cross(f, e) - cross(h, g)) v - cross(h, e) = 0 */
    double k2[2] = {ex * gy - ey * gx, fx * gy - fy * gx};
    GfAff k1[2] = {{-gy, gx, exf + axv * gy - ayv * gx}, {-gy, gx, -exf + axv * gy - ayv * gx}};
    GfAff k0[2] = {{-fy, fx, axv * fy - ayv * fx}, {-ey, ex, axv * ey - ayv * ex}};
    int score[4] = {0, 0, 0, 0};                     /* branch pairs: bit 0 u negative, bit 1 v */
    double near[4] = {0, 0, 0, 0};
    /* t26: a pair's bit i matters only where K2 of i is not 0 (below: K2 = 0 takes its sign from K1
     * alone, and both branches are the same root there, so such pairs always score alike) */
    int rel = (k2[0] != 0.0 ? 1 : 0) | (k2[1] != 0.0 ? 2 : 0);
    for (int p = 0; p < npt; p++) {
        /* t26: the points left cannot change the bits that matter once the leader is ahead of every
         * pair that differs from it in them by more than they number (no tie possible either): the
         * same best there as with all of them. A convex quad has one valid pair at every point,
         * decided after 5 of its 9; parallelograms after the centre (the roots' square roots and
         * divisions were most of the set-up of the 3D scenes' distorted quads) */
        if (p > 0) {
            int lead = 0;
            for (int b = 1; b < 4; b++)
                if (score[b] > score[lead]) lead = b;
            int left = npt - p, decided = 1;
            for (int b = 0; b < 4 && decided; b++)
                if (((b ^ lead) & rel) && score[lead] - score[b] <= left) decided = 0;
            if (decided) break;
        }
        /* the two roots of u and of v at this point, worked out once: the four branch pairs share
         * them (the square roots and divisions are most of a distorted quad's set-up) */
        double rt[2][2];
        for (int i = 0; i < 2; i++)
            gf_roots(k2[i], gf_eval(&k1[i], ptx[p], pty[p]), gf_eval(&k0[i], ptx[p], pty[p]), rt[i]);
        for (int b = 0; b < 4; b++) {
            double r[2] = {rt[0][b & 1], rt[1][(b >> 1) & 1]};
            double mx = axv + ex * r[0] + fx * r[1] + gx * r[0] * r[1], my = ayv + ey * r[0] + fy * r[1] + gy * r[0] * r[1];
            if (r[0] > -0.02 && r[0] < 1.02 && r[1] > -0.02 && r[1] < 1.02 && fabs(mx - ptx[p]) + fabs(my - pty[p]) < 0.01)
                score[b]++;
            if (p == 0) near[b] = fabs(r[0] - 0.5) + fabs(r[1] - 0.5);
        }
    }
    int best = 0;
    for (int b = 1; b < 4; b++)
        if (score[b] > score[best] || (score[b] == score[best] && near[b] < near[best])) best = b;
    for (int i = 0; i < 2; i++) {
        double K1 = gf_eval(&k1[i], ptx[0], pty[0]), K2 = k2[i], sg = 1.0;
        if (K2 == 0.0) {
            if (K1 < 0.0) sg = -1.0;                             /* linear: -K0 / K1 with K1 > 0 */
        } else if ((best >> i) & 1) {
            sg = -1.0;                                           /* negated: the - branch becomes + */
        }
        double sc = fabs(K1) + fabs(K2);
        if (!(sc > 1e-30)) sc = 1.0;
        sg /= sc;
        GfAff a = {k1[i].a * sg, k1[i].b * sg, k1[i].c * sg}, b = {k0[i].a * sg, k0[i].b * sg, k0[i].c * sg};
        s->q[2 * i] = a;
        s->q[2 * i + 1] = b;
        s->k[i] = (float)(K2 * sg);
    }
}

/* t43: gf_patch for a convex quad (gf_shape_convex: o its orientation, cx / cy its centre). The patch maps
 * each of its points from one (u, v), and the branch is known without the roots: with P the quadratic
 * in u above, P'(u) = 2 K2 u + K1 at the root is the patch's Jacobian there (cross(e + g v, f + g u)),
 * and the + branch is the root where P' > 0; for v it is minus the Jacobian. In a convex quad the
 * Jacobian has the orientation's sign all over. The same values as gf_patch's (work/t43/ft: every
 * dumped list and random quads), which looked for them with up to 9 points' square roots and
 * divisions: nearly half the set-up of a distorted quad */
static void gf_patch_convex(GfShape *s, const int16_t *x, const int16_t *y, double cx, double cy, double o)
{
    double ex = x[1] - x[0], ey = y[1] - y[0], fx = x[3] - x[0], fy = y[3] - y[0];
    double gx = x[0] - x[1] + x[2] - x[3], gy = y[0] - y[1] + y[2] - y[3];
    double axv = x[0], ayv = y[0], exf = ex * fy - ey * fx;
    double k2[2] = {ex * gy - ey * gx, fx * gy - fy * gx};
    GfAff k1[2] = {{-gy, gx, exf + axv * gy - ayv * gx}, {-gy, gx, -exf + axv * gy - ayv * gx}};
    GfAff k0[2] = {{-fy, fx, axv * fy - ayv * fx}, {-ey, ex, axv * ey - ayv * ex}};
    for (int i = 0; i < 2; i++) {
        double K1 = gf_eval(&k1[i], cx, cy), K2 = k2[i], sg = 1.0;
        if (K2 == 0.0 ? K1 < 0.0 : (i ? o > 0 : o < 0)) sg = -1.0;
        double sc = fabs(K1) + fabs(K2);
        if (!(sc > 1e-30)) sc = 1.0;
        sg /= sc;
        GfAff a = {k1[i].a * sg, k1[i].b * sg, k1[i].c * sg}, b = {k0[i].a * sg, k0[i].b * sg, k0[i].c * sg};
        s->q[2 * i] = a;
        s->q[2 * i + 1] = b;
        s->k[i] = (float)(K2 * sg);
    }
}

/* quad()'s line count n (at least one line per texture row, at most 1025 lines) and the longer of
 * the edges A-D, B-C (the pixel rows the lines span) */
static int gf_lines(const Vdp1Cmd *c, int *ngeom)
{
    const int16_t *x = c->x, *y = c->y;
    int lad = gf_linf(x[3] - x[0], y[3] - y[0]), lbc = gf_linf(x[2] - x[1], y[2] - y[1]);
    int n = lad > lbc ? lad : lbc;
    *ngeom = n;
    if (c->kind == VDP1_QUAD && c->th - 1 > n) n = c->th - 1;
    return n > 1024 ? 1024 : n;
}

/* Scale 1: v snapped to the software line seen on the pixel, i / n with i the last line landing
 * there (lines land on rows round(i ngeom / n) in a rectangle: the last on pixel row r is
 * ceil((r + 1/2) n / ngeom) - 1, i.e. ceil(v n + h) - 1, h = n / (2 ngeom) less a hair for the
 * exact quotients); the texture row and Gouraud's v then are the software's. k[2] = n, k[3] = h;
 * n = 0: not snapped (scale 2, lines, no height). */
static void gf_snap(GfShape *s, const Vdp1Cmd *c, int scale)
{
    int ngeom, n = gf_lines(c, &ngeom);
    if (scale > 1 || ngeom == 0 || n == 0) { s->k[2] = s->k[3] = 0.0f; return; }
    s->k[2] = (float)n;
    s->k[3] = (float)((0.5 * n - 0.25) / ngeom);
}

/* texel mapping of a textured command (atlas rectangle at ax, ay, stored flipped already).
 * Scale 1, as quad() / line(): column floor(k (tw - 1) / n) of a line's step k of n, row
 * round(i (th - 1) / n) of line i, v = i / n snapped (gf_snap); + a hair each: the exact
 * quotients sit on integers. Scale 2: the texture spans the pixel squares of the quad (the exact
 * shader's hi-res mapping), with the lengths of opposite edges averaged. Neither leaves the
 * texture for u, v in [0, 1]. */
static void gf_texmap(GfShape *s, const Vdp1Cmd *c, int scale, int ax, int ay)
{
    const int16_t *x = c->x, *y = c->y;
    int tw = c->tw, th = c->th;
    int lab = gf_linf(x[1] - x[0], y[1] - y[0]), ldc = gf_linf(x[2] - x[3], y[2] - y[3]);
    int lad = gf_linf(x[3] - x[0], y[3] - y[0]), lbc = gf_linf(x[2] - x[1], y[2] - y[1]);
    if (scale > 1) {
        double wl = 0.5 * (lab + ldc), hl = 0.5 * (lad + lbc);
        s->tex[0] = (float)(tw * wl / (wl + 1.0));
        s->tex[1] = (float)(0.5 * tw / (wl + 1.0) + ax);
        s->tex[2] = (float)(th * hl / (hl + 1.0));
        s->tex[3] = (float)(0.5 * th / (hl + 1.0) + ay);
    } else {
        int ngeom, nu = lab > ldc ? lab : ldc, n = gf_lines(c, &ngeom);
        s->tex[0] = (float)(tw - 1);
        s->tex[1] = (float)((nu > 0 ? 0.5 / nu : 0.5) + ax);
        s->tex[2] = (float)(th - 1);
        s->tex[3] = (float)(0.5 + (n > 0 ? 0.25 / n : 0.0) + ay);
    }
}

static inline long long gf_cross(long long ax, long long ay, long long bx, long long by) { return ax * by - ay * bx; }
static inline long long gf_orient(int px, int py, int qx, int qy, int rx, int ry)
{
    return gf_cross(qx - px, qy - py, rx - px, ry - py);
}
/* segments p1-p2 and q1-q2 cross at one point inside both */
static int gf_crossing(int p1x, int p1y, int p2x, int p2y, int q1x, int q1y, int q2x, int q2y, double *xx, double *xy)
{
    long long o1 = gf_orient(p1x, p1y, p2x, p2y, q1x, q1y), o2 = gf_orient(p1x, p1y, p2x, p2y, q2x, q2y);
    long long o3 = gf_orient(q1x, q1y, q2x, q2y, p1x, p1y), o4 = gf_orient(q1x, q1y, q2x, q2y, p2x, p2y);
    if (!o1 || !o2 || !o3 || !o4 || (o1 > 0) == (o2 > 0) || (o3 > 0) == (o4 > 0)) return 0;
    double t = (double)o3 / (double)(o3 - o4);
    *xx = p1x + t * (p2x - p1x);
    *xy = p1y + t * (p2y - p1y);
    return 1;
}

/* the edges of the quad's cycle A B C D: edge j goes from vertex j to j + 1; as the software makes
 * them: start, end, kind, and +1 when the cycle runs the same way */
static const int8_t gf_role[4][4] = {{0, 1, 0, 1}, {1, 2, 1, 1}, {3, 2, 0, -1}, {0, 3, 1, -1}};

typedef struct { int nv; double x[3], y[3]; int edge[3]; } GfTri;    /* edge: role 0-3, 4 diagonal */

/* a shape from a polygon (3 or 4 corners) of the quad: its edges' coverage, the patch's branch
 * at its centre. dxa..: the diagonal's ends for edge 4. 0 when it has no area. */
static int gf_shape_poly(GfShape *s, const Vdp1Cmd *c, int nv, const double *px, const double *py,
                         const int *edge, int dax, int day, int dbx, int dby)
{
    double a2 = 0, cx = 0, cy = 0;
    for (int i = 0; i < nv; i++) {
        int j = (i + 1) % nv;
        a2 += px[i] * py[j] - px[j] * py[i];
        cx += px[i];
        cy += py[i];
    }
    if (a2 == 0.0) return 0;
    double o = a2 > 0 ? 1.0 : -1.0;
    s->ncov = 0;
    for (int i = 0; i < nv; i++) {
        int r = edge[i];
        if (r >= 4) {
            /* the diagonal, traversed from px[i] to px[i + 1]: dax.. is that direction's start;
             * 4 ties in, 5 / 6 the shared diagonal of a blended command (gf_edge kinds 3 / 4) */
            gf_edge(&s->cov[s->ncov++], dax, day, dbx, dby, o, r - 2);
            continue;
        }
        int a = gf_role[r][0], b = gf_role[r][1];
        if (c->x[a] == c->x[b] && c->y[a] == c->y[b]) continue;  /* a collapsed edge */
        gf_edge(&s->cov[s->ncov++], c->x[a], c->y[a], c->x[b], c->y[b], o * gf_role[r][3], gf_role[r][2]);
    }
    /* sample points: the centre, then the corners and the edges' middles pulled a fifth inwards */
    double sx[9], sy[9];
    int ns = 0;
    cx /= nv;
    cy /= nv;
    sx[ns] = cx; sy[ns++] = cy;
    for (int i = 0; i < nv; i++) {
        int j = (i + 1) % nv;
        sx[ns] = cx + 0.8 * (px[i] - cx); sy[ns++] = cy + 0.8 * (py[i] - cy);
        sx[ns] = cx + 0.8 * (0.5 * (px[i] + px[j]) - cx); sy[ns++] = cy + 0.8 * (0.5 * (py[i] + py[j]) - cy);
    }
    int x[4] = {c->x[0], c->x[1], c->x[2], c->x[3]}, y[4] = {c->y[0], c->y[1], c->y[2], c->y[3]};
    gf_patch(s, x, y, sx, sy, ns);
    return 1;
}

/* gf_shape_poly for the whole of a convex quad (or one with two neighbouring corners in one place:
 * a triangle), o +1 / -1 its orientation (t43) */
static int gf_shape_convex(GfShape *s, const Vdp1Cmd *c, double o)
{
    const int16_t *x = c->x, *y = c->y;
    s->ncov = 0;
    for (int r = 0; r < 4; r++) {
        int a = gf_role[r][0], b = gf_role[r][1];
        if (x[a] == x[b] && y[a] == y[b]) continue;              /* a collapsed edge */
        gf_edge(&s->cov[s->ncov++], x[a], y[a], x[b], y[b], o * gf_role[r][3], gf_role[r][2]);
    }
    gf_patch_convex(s, x, y, (double)(x[0] + x[1] + x[2] + x[3]) / 4, (double)(y[0] + y[1] + y[2] + y[3]) / 4, o);
    return 1;
}

/* t50: the fold of a concave or self-crossing quad. The VDP1 draws lines from edge A-D to edge B-C
 * whatever the quad's outline is; where the quad folds over itself they reach past the outline and end
 * on a smooth curve (their envelope), which gives the Saturn's models their rounded notches. Until t49
 * only the outline's triangles were drawn: straight notches (issue 2 on GitHub).
 * The fold is where the patch's Jacobian J(u, v) = cross(e + g v, f + g u) is 0: a line in u, v that
 * leaves the patch through two of its edges, at p1 and p2. Its image is a parabola's arc from p1 to p2
 * that touches both edges there, i.e. the quadratic Bezier curve whose middle point is where those two
 * edges meet: r, the reflex corner, or the crossing. The dots between r and the arc have two (u, v), one
 * with each sign of J; the line drawn last shows, the one of larger v: js is its J's sign, known at r.
 * Drawn as a fan of triangles from r to points of the arc. shared: a blended command, no sample twice. */
#define GF_FOLD 8
#define GF_MAXSH (2 + GF_FOLD)
static int gf_curves = 1;                            /* gpu.c: config vdp1_curves */

/* the half-plane left (o +1) or right (-1) of the line s0 -> s1, m further out (in dots along the minor axis) */
static int gf_side(GfAff *f, const double *s0, const double *s1, double o, double m)
{
    double dx = s1[0] - s0[0], dy = s1[1] - s0[1], dmaj = fabs(dx) > fabs(dy) ? fabs(dx) : fabs(dy);
    if (dmaj < 1e-9) return 0;
    f->a = -o * dy / dmaj;
    f->b = o * dx / dmaj;
    f->c = -(f->a * s0[0] + f->b * s0[1]) + m;
    return 1;
}

static int gf_fold(GfShape *sh, const GfShape *b, const Vdp1Cmd *c, const double *r, const double *p1, const double *p2,
                   double js, int shared)
{
    double wx = fabs(p1[0] - 2.0 * r[0] + p2[0]), wy = fabs(p1[1] - 2.0 * r[1] + p2[1]);
    double bow = 0.25 * (wx > wy ? wx : wy);          /* from r to the middle of the arc */
    double area = (p1[0] - r[0]) * (p2[1] - r[1]) - (p1[1] - r[1]) * (p2[0] - r[0]), o = area > 0 ? 1.0 : -1.0;
    if (bow < 0.5 || area == 0.0) return 0;           /* the edges' own half dot covers it */
    int k = (int)ceil(sqrt(bow / 0.4)), n = 0;        /* bow / k^2: how far a chord is from the arc */
    if (k > GF_FOLD) k = GF_FOLD;
    double q0[2] = {p1[0], p1[1]};
    for (int i = 1; i <= k; i++) {
        double t = (double)i / k, t0 = (1 - t) * (1 - t), t1 = 2 * t * (1 - t), t2 = t * t;
        double q1[2] = {t0 * p1[0] + t1 * r[0] + t2 * p2[0], t0 * p1[1] + t1 * r[1] + t2 * p2[1]};
        GfShape *s = &sh[n];
        *s = *b;
        /* r - q0, q0 - q1 (the arc: a line covers half a dot past it), q1 - r */
        if (gf_side(&s->cov[0], r, q0, o, i == 1 ? (shared ? -0.5 : 0.5) : 0.0) && gf_side(&s->cov[1], q0, q1, o, 0.5) &&
            gf_side(&s->cov[2], q1, r, o, i == k ? (shared ? -0.5 : 0.5) : shared ? -1e-6 : 0.0)) {
            s->ncov = 3;
            gf_patch_convex(s, c->x, c->y, (r[0] + q0[0] + q1[0]) / 3, (r[1] + q0[1] + q1[1]) / 3, js);
            n++;
        }
        q0[0] = q1[0];
        q0[1] = q1[1];
    }
    return n;
}

/* J at (u, v) as J0 + Ju u + Jv v, and the patch's point there */
static void gf_jac(const Vdp1Cmd *c, double j[3])
{
    const int16_t *x = c->x, *y = c->y;
    double ex = x[1] - x[0], ey = y[1] - y[0], fx = x[3] - x[0], fy = y[3] - y[0];
    double gx = x[0] - x[1] + x[2] - x[3], gy = y[0] - y[1] + y[2] - y[3];
    j[0] = ex * fy - ey * fx;
    j[1] = ex * gy - ey * gx;
    j[2] = gx * fy - gy * fx;
}
static void gf_at(const Vdp1Cmd *c, double u, double v, double *p)
{
    p[0] = (1 - v) * ((1 - u) * c->x[0] + u * c->x[1]) + v * ((1 - u) * c->x[3] + u * c->x[2]);
    p[1] = (1 - v) * ((1 - u) * c->y[0] + u * c->y[1]) + v * ((1 - u) * c->y[3] + u * c->y[2]);
}

/* The shapes of command c (its texture at ax, ay in the atlas when textured): 0 to GF_MAXSH */
static int gf_shapes(const Vdp1Cmd *c, int scale, int ax, int ay, GfShape *sh)
{
    GfShape b;
    memset(&b, 0, sizeof b);
    int pm = c->pmod, ccm = (pm & 0x8000) ? 4 : (pm & 3);
    b.flags = (float)(((pm & 4) ? 1 : 0) + ((pm & 0x100) ? 2 : 0) + 4 * ccm);
    b.colr = c->kind == VDP1_QUAD ? -1.0f : (float)c->colr;
    if (pm & 4)
        for (int ch = 0; ch < 3; ch++) {
            int g[4];
            for (int k = 0; k < 4; k++) g[k] = ((c->gour[k] >> (5 * ch)) & 31) - 16;
            b.gc[ch][0] = (int16_t)g[0];
            b.gc[ch][1] = (int16_t)(g[1] - g[0]);
            b.gc[ch][2] = (int16_t)(g[3] - g[0]);
            b.gc[ch][3] = (int16_t)(g[0] - g[1] + g[2] - g[3]);
        }
    if (c->kind == VDP1_QUAD) gf_texmap(&b, c, scale, ax, ay);
    if (c->kind != VDP1_LINE) gf_snap(&b, c, scale);
    const int16_t *x = c->x, *y = c->y;

    if (c->kind == VDP1_LINE) {
        sh[0] = b;
        gf_line(&sh[0], x[0], y[0], x[1], y[1]);
        return 1;
    }
    if (x[0] == x[3] && x[1] == x[2] && y[0] == y[1] && y[2] == y[3]) {
        /* a rectangle (normal and scaled sprites): the box is the cover; u, v straight from x, y.
         * No width: one dot per line (u = 0); no height: the last line is seen (v = 1) */
        sh[0] = b;
        sh[0].ncov = 0;
        GfAff u = {0, 0, 0}, v = {0, 0, 1};
        if (x[1] != x[0]) { u.a = 1.0 / (x[1] - x[0]); u.c = -x[0] * u.a; }
        if (y[3] != y[0]) { v.b = 1.0 / (y[3] - y[0]); v.c = -y[0] * v.b; }
        gf_affine(&sh[0], u, v);
        return 1;
    }
    {   /* t43: most quads are convex: every corner turns the same way (or two neighbours are one place, a
         * triangle, and the other two do). None of the cases below is one of these: no crossing of
         * opposite edges, no fold, no reflex corner */
        int ex[4], ey[4], pos = 0, neg = 0, nil = 0;
        for (int i = 0; i < 4; i++) {
            ex[i] = x[(i + 1) & 3] - x[i];
            ey[i] = y[(i + 1) & 3] - y[i];
            nil += !(ex[i] | ey[i]);
        }
        for (int i = 0; i < 4; i++) {
            long long t = (long long)ex[i] * ey[(i + 1) & 3] - (long long)ey[i] * ex[(i + 1) & 3];
            pos += t > 0;
            neg += t < 0;
        }
        if (pos == 4 || neg == 4 || (nil == 1 && pos + neg == 2 && (!pos || !neg))) {
            sh[0] = b;
            return gf_shape_convex(&sh[0], c, pos ? 1.0 : -1.0);
        }
    }
    long long t1 = gf_orient(x[0], y[0], x[1], y[1], x[2], y[2]), t2 = gf_orient(x[0], y[0], x[1], y[1], x[3], y[3]);
    long long t3 = gf_orient(x[0], y[0], x[2], y[2], x[3], y[3]), t4 = gf_orient(x[1], y[1], x[2], y[2], x[3], y[3]);
    if (!t1 && !t2 && !t3 && !t4) {
        /* no area (all on one line): drawn as the line between the two corners furthest apart;
         * u, v projected on A-B and A-D (none: u = 0, v = 1 as for the rectangle) */
        int bi = 0, bj = 0, best = -1;
        for (int i = 0; i < 4; i++)
            for (int j = i + 1; j < 4; j++) {
                int d = gf_linf(x[j] - x[i], y[j] - y[i]);
                if (d > best) { best = d; bi = i; bj = j; }
            }
        sh[0] = b;
        gf_line(&sh[0], x[bi], y[bi], x[bj], y[bj]);
        double ex = x[1] - x[0], ey = y[1] - y[0], fx = x[3] - x[0], fy = y[3] - y[0];
        double ee = ex * ex + ey * ey, ff = fx * fx + fy * fy;
        GfAff u = {0, 0, 0}, v = {0, 0, 1};
        if (ee > 0) { u.a = ex / ee; u.b = ey / ee; u.c = -(x[0] * ex + y[0] * ey) / ee; }
        if (ff > 0) { v.a = fx / ff; v.b = fy / ff; v.c = -(x[0] * fx + y[0] * fy) / ff; }
        gf_affine(&sh[0], u, v);
        return 1;
    }
    double X, Y;
    int n = 0, shared = gpu_cmd_blend(c) == GPU_BLEND_HALF || gpu_cmd_blend(c) == GPU_BLEND_SHADOW;
    double jc[3] = {0, 0, 0};
    if (gf_curves) gf_jac(c, jc);
    if (gf_crossing(x[1], y[1], x[2], y[2], x[3], y[3], x[0], y[0], &X, &Y)) {
        /* B-C crosses D-A at X: the lines shrink to X and grow again: triangles A B X, X C D */
        double ax1[3] = {x[0], x[1], X}, ay1[3] = {y[0], y[1], Y};
        double ax2[3] = {X, x[2], x[3]}, ay2[3] = {Y, y[2], y[3]};
        int e1[3] = {0, 1, 3}, e2[3] = {1, 2, 3};
        if (gf_curves && jc[2] != 0.0) {
            /* the fold goes from A-D (u = 0) to B-C (u = 1); X is at v = a on A-D, at v = b on B-C */
            double v0 = -jc[0] / jc[2], v1 = -(jc[0] + jc[1]) / jc[2], r[2] = {X, Y}, p1[2], p2[2];
            double a = gf_linf(x[3] - x[0], y[3] - y[0]) == gf_iabs(x[3] - x[0]) ? (X - x[0]) / (x[3] - x[0]) : (Y - y[0]) / (y[3] - y[0]);
            double d = gf_linf(x[2] - x[1], y[2] - y[1]) == gf_iabs(x[2] - x[1]) ? (X - x[1]) / (x[2] - x[1]) : (Y - y[1]) / (y[2] - y[1]);
            if (v0 > 0 && v0 < 1 && v1 > 0 && v1 < 1) {
                gf_at(c, 0, v0, p1);
                gf_at(c, 1, v1, p2);
                n += gf_fold(&sh[n], &b, c, r, p1, p2, (a > d ? jc[0] + jc[2] * a : jc[0] + jc[1] + jc[2] * d) > 0 ? 1.0 : -1.0, shared);
            }
        }
        sh[n] = b; n += gf_shape_poly(&sh[n], c, 3, ax1, ay1, e1, 0, 0, 0, 0);
        sh[n] = b; n += gf_shape_poly(&sh[n], c, 3, ax2, ay2, e2, 0, 0, 0, 0);
        return n;
    }
    if (gf_crossing(x[0], y[0], x[1], y[1], x[2], y[2], x[3], y[3], &X, &Y)) {
        /* A-B crosses C-D at X: every line passes through X: triangles A X D, X B C */
        double ax1[3] = {x[0], X, x[3]}, ay1[3] = {y[0], Y, y[3]};
        double ax2[3] = {X, x[1], x[2]}, ay2[3] = {Y, y[1], y[2]};
        int e1[3] = {0, 2, 3}, e2[3] = {0, 1, 2};
        if (gf_curves && jc[1] != 0.0) {
            /* the fold goes from A-B (v = 0) to D-C (v = 1); X on D-C (the last line) at u = a */
            double u0 = -jc[0] / jc[1], u1 = -(jc[0] + jc[2]) / jc[1], r[2] = {X, Y}, p1[2], p2[2];
            double a = gf_linf(x[2] - x[3], y[2] - y[3]) == gf_iabs(x[2] - x[3]) ? (X - x[3]) / (x[2] - x[3]) : (Y - y[3]) / (y[2] - y[3]);
            if (u0 > 0 && u0 < 1 && u1 > 0 && u1 < 1) {
                gf_at(c, u0, 0, p1);
                gf_at(c, u1, 1, p2);
                n += gf_fold(&sh[n], &b, c, r, p1, p2, jc[0] + jc[1] * a + jc[2] > 0 ? 1.0 : -1.0, shared);
            }
        }
        sh[n] = b; n += gf_shape_poly(&sh[n], c, 3, ax1, ay1, e1, 0, 0, 0, 0);
        sh[n] = b; n += gf_shape_poly(&sh[n], c, 3, ax2, ay2, e2, 0, 0, 0, 0);
        return n;
    }
    if ((x[0] == x[2] && y[0] == y[2]) || (x[1] == x[3] && y[1] == y[3])) {
        /* folded (A == C or B == D; both: no area, handled above): the concave split below would
         * take the shared corner as the reflex one and cut along the diagonal A-C (B-D), which has
         * no length, and draw nothing, while the lines from A-D to B-C sweep most of triangle
         * A B D (A B C). Drawn as that triangle, its third side as a diagonal */
        int ac = x[0] == x[2] && y[0] == y[2], k = ac ? 3 : 2;
        double tx[3] = {x[0], x[1], x[k]}, ty[3] = {y[0], y[1], y[k]};
        int e[3] = {0, ac ? 4 : 1, ac ? 3 : 4};
        if (gf_curves) {
            /* the arc from B to D round A (A == C: the last line is D-C, v = 1 there), or from A to C
             * round B (B == D: the last line is D-C too): both sides of the fold are this region */
            double r[2] = {x[ac ? 0 : 1], y[ac ? 0 : 1]}, p1[2] = {x[ac ? 1 : 0], y[ac ? 1 : 0]}, p2[2] = {x[k], y[k]};
            double jl = ac ? jc[0] + jc[1] + jc[2] : jc[0] + jc[2];      /* J at C (1, 1), at D (0, 1) */
            n = gf_fold(sh, &b, c, r, p1, p2, jl > 0 ? 1.0 : -1.0, 0);
            if (n) return n;
        }
        sh[0] = b;
        return ac ? gf_shape_poly(&sh[0], c, 3, tx, ty, e, x[1], y[1], x[3], y[3])
                  : gf_shape_poly(&sh[0], c, 3, tx, ty, e, x[2], y[2], x[0], y[0]);
    }
    long long area2 = 0;
    for (int i = 0; i < 4; i++) area2 += gf_cross(x[i], y[i], x[(i + 1) & 3], y[(i + 1) & 3]);
    int reflex = -1;
    for (int i = 0; i < 4; i++) {
        int p = (i + 3) & 3, q = (i + 1) & 3;
        long long t = gf_cross(x[i] - x[p], y[i] - y[p], x[q] - x[i], y[q] - y[i]);
        if (area2 > 0 ? t < 0 : t > 0) reflex = i;
    }
    if (reflex < 0) {
        double px[4] = {x[0], x[1], x[2], x[3]}, py[4] = {y[0], y[1], y[2], y[3]};
        int e[4] = {0, 1, 2, 3};
        sh[0] = b;
        return gf_shape_poly(&sh[0], c, 4, px, py, e, 0, 0, 0, 0);
    }
    /* concave at vertex r: triangles r r+1 r+2 and r r+2 r+3, cut along the diagonal r - r+2. Both
     * cover the samples near the diagonal (an opaque command draws them twice, harmlessly); a
     * blended one would blend them twice, so its diagonal is cut exactly between the two */
    int r0 = reflex, r1 = (reflex + 1) & 3, r2 = (reflex + 2) & 3, r3 = (reflex + 3) & 3;
    if (gf_curves) {
        /* the fold cuts corner r off the patch: along its edge of constant v at u = us, along the other at v = vs.
         * At r itself the corner's own v is 1 (C, D: drawn last) or 0 (A, B: the rest of the quad is) */
        double ur = r0 == 1 || r0 == 2, vr = r0 >= 2, r[2] = {x[r0], y[r0]}, p1[2], p2[2];
        double us = jc[1] != 0.0 ? -(jc[0] + jc[2] * vr) / jc[1] : -1.0, vs = jc[2] != 0.0 ? -(jc[0] + jc[1] * ur) / jc[2] : -1.0;
        if (us > 0 && us < 1 && vs > 0 && vs < 1) {
            double jr = jc[0] + jc[1] * ur + jc[2] * vr;
            gf_at(c, us, vr, p1);
            gf_at(c, ur, vs, p2);
            n = gf_fold(sh, &b, c, r, p1, p2, (jr > 0) == (r0 >= 2) ? 1.0 : -1.0, shared);
        }
    }
    double ax1[3] = {x[r0], x[r1], x[r2]}, ay1[3] = {y[r0], y[r1], y[r2]};
    double ax2[3] = {x[r0], x[r2], x[r3]}, ay2[3] = {y[r0], y[r2], y[r3]};
    int e1[3] = {r0, r1, shared ? 5 : 4}, e2[3] = {shared ? 6 : 4, r2, r3};
    sh[n] = b; n += gf_shape_poly(&sh[n], c, 3, ax1, ay1, e1, x[r2], y[r2], x[r0], y[r0]);
    sh[n] = b; n += gf_shape_poly(&sh[n], c, 3, ax2, ay2, e2, x[r0], y[r0], x[r2], y[r2]);
    return n;
}

/* the box less an outside user clipping (drawn outside [x1, x2] x [y1, y2]): up to four boxes */
static int gf_boxes(const Vdp1Cmd *c, const GpuBox *b, GpuBox *o)
{
    if (!((c->pmod & 0x400) && ((c->pmod >> 9) & 1))) { o[0] = *b; return 1; }
    int ux0 = c->uclip[0], uy0 = c->uclip[1], ux1 = c->uclip[2] + 1, uy1 = c->uclip[3] + 1;
    int n = 0;
    GpuBox r = *b;
    if (r.y1 > uy0) r.y1 = uy0;                                  /* above */
    if (r.y0 < r.y1) o[n++] = r;
    r = *b;
    if (r.y0 < uy1) r.y0 = uy1;                                  /* below */
    if (r.y0 < r.y1) o[n++] = r;
    int my0 = b->y0 > uy0 ? b->y0 : uy0, my1 = b->y1 < uy1 ? b->y1 : uy1;
    if (my0 < my1) {
        r = *b; r.y0 = my0; r.y1 = my1;                          /* left, right */
        if (r.x1 > ux0) r.x1 = ux0;
        if (r.x0 < r.x1) o[n++] = r;
        r = *b; r.y0 = my0; r.y1 = my1;
        if (r.x0 < ux1) r.x0 = ux1;
        if (r.x0 < r.x1) o[n++] = r;
    }
    return n;
}

/* ---- the affine program (gpu.c, config vdp1_affine; fs_vdp1a_main) --------------------------------
 * Rectangles (normal and scaled sprites, polygons drawn as rectangles: 76-88 % of the fast mode's
 * fragments in the dumped lists) have u and v affine in x, y: K2 = 0 and K1 = 1 at every corner, K0
 * = -u, -v. The affine program takes u = -K0u, v = -K0v interpolated (the same corner values
 * negated: the same interpolation, negated exactly), skips the quadratics and leaves the rest of
 * fs_vdp1f_main as it is. Its u, v can differ from the quadratic's -K0 / K1 by a few units in the
 * last place (K1 interpolated, the formula's rounding), so the texel the two choose differs only
 * where the texel coordinate a w + b lands within such an error of an integer. A textured rectangle
 * goes to the affine program only when no sample of its box comes within GF_MARGIN of one (exact
 * integer arithmetic below), so that both programs take the same texel whatever their rounding:
 *   scale 1: u's coordinate ((tw - 1) un + 1) / (2W) never is an integer (margin 1 / (2W)); v is
 *            snapped (gf_snap) to i / n by ceil((2n vn + 2n - 1) / (4H)) (margin 1 / (4H)), then
 *            both compute the row from the same i / n; so W <= 512 and H <= 256 suffice;
 *   scale 2: tw (un + 2) / (4 (W + 1)) lands on integers for many scaled sprites (16 texels drawn
 *            4 dots wide: every sample sits on a texel edge): every sample column and row checked.
 * (un: 2S u W, the sample's u in units of 1 / (2 S W), clamped to [0, 1] as the shaders clamp.)
 * The other shapes (lines, parallelograms, distorted quads) and the rectangles that fail stay with
 * the general program. Untextured rectangles have no texel; their Gouraud (both programs: floor of
 * |value| + 2^-12) is checked by the host's fast_check like the rest. */
#define GF_MARGIN (1.0 / 1024.0)

#ifdef GPU_ENC_A
/* a texel (gpu_iface.h) in the pre-encoded atlas: gpu_shaders.h's encoding of its word (R G B =
 * 8 c + GPU_ENC_O, A = GPU_ENC_A with the MSB, else 0), alpha 255 when it is not drawn */
static inline uint32_t gf_enc_texel(uint32_t t)
{
    /* branch-free, so that GCC vectorizes the row loops (gpu.c) */
    uint32_t e = ((t << 3) & 0xF8u) | ((t << 6) & 0xF800u) | ((t << 9) & 0xF80000u) | (uint32_t)GPU_ENC_O * 0x010101u |
                 ((t >> 15) & 1u) * ((uint32_t)GPU_ENC_A << 24);
    uint32_t drawn = 0u - ((t >> 16) & 1u);           /* all ones when drawn */
    return (e & drawn) | (0xFF000000u & ~drawn);
}
#endif

static inline int gf_rect(const Vdp1Cmd *c)
{
    const int16_t *x = c->x, *y = c->y;
    return c->kind != VDP1_LINE && x[0] == x[3] && x[1] == x[2] && y[0] == y[1] && y[2] == y[3];
}

/* the smallest distance to an integer of tw (un + S) / (2 S (W + 1)) over the samples of [b0, b1)
 * (pixels; S samples each), u = un / (2 S W) clamped to [0, 1], for a rectangle edge from p0 to
 * p0 + d (d != 0): residues stepped exactly (no division per sample) */
static double gf_margin_s(int tw, int p0, int d, int b0, int b1, int S)
{
    int W = d < 0 ? -d : d, sg = d < 0 ? -1 : 1;
    long long Dn = 2LL * S * (W + 1), Du = 2LL * S * W;
    long long un0 = (long long)sg * (2LL * b0 * S + 1 - S - 2LL * S * p0);   /* sample b0 * S */
    long long step = 2LL * sg;                                              /* per sample */
    long long best = Dn;
    int nsamp = (b1 - b0) * S;
    long long r = 0;
    int have = 0;                                     /* r valid for an unclamped run */
    for (int k = 0; k < nsamp; k++) {
        long long un = un0 + step * k;
        if (un <= 0 || un >= Du) {                    /* clamped (and the ends): computed directly */
            long long uc = un <= 0 ? 0 : Du;
            long long rr = ((long long)tw * (uc + S)) % Dn;
            if (rr < 0) rr += Dn;
            long long d2 = rr < Dn - rr ? rr : Dn - rr;
            if (d2 < best) best = d2;
            have = 0;
            continue;
        }
        if (!have) {
            r = ((long long)tw * (un + S)) % Dn;
            if (r < 0) r += Dn;
            have = 1;
        } else {
            r += (long long)tw * step % Dn;
            if (r >= Dn) r -= Dn;
            if (r < 0) r += Dn;
        }
        long long d2 = r < Dn - r ? r : Dn - r;
        if (d2 < best) best = d2;
    }
    return (double)best / (double)Dn;
}

/* whether command c (box b of the plan) goes to the affine program at this scale */
static inline int gf_affine_ok(const Vdp1Cmd *c, const GpuBox *b, int scale)
{
    if (!gf_rect(c)) return 0;
    if (c->kind != VDP1_QUAD) return 1;
    int dx = c->x[1] - c->x[0], dy = c->y[3] - c->y[0];
    if (scale <= 1) return dx <= 512 && dx >= -512 && dy <= 256 && dy >= -256;
    if (dx && gf_margin_s(c->tw, c->x[0], dx, b->x0, b->x1, 2) < GF_MARGIN) return 0;
    if (dy && gf_margin_s(c->th, c->y[0], dy, b->y0, b->y1, 2) < GF_MARGIN) return 0;
    return 1;
}

/* Which commands of list l (plan: gpu_plan_cmds' of it) the affine program draws: the ones
 * gf_affine_ok accepts, in runs worth a draw call of their own. A run: consecutive commands that
 * draw, with one blend state, all accepted (commands that draw nothing do not end it); it goes to
 * the affine program when the boxes of its commands hold at least GF_AFF_RUN pixels at the scale,
 * else to the general program with the commands around it, which gives the same bytes for every
 * command (the host's fast_check compares both programs on every accepted command). A draw call at
 * every program switch made up to 53 draws of one dumped list out of small rectangles between other
 * shapes (5.3 a list in NiGHTS at scale 1, 1.7 before the affine program); with runs of at least
 * 2048 pixels the dumped lists take 1.8-3.0 draws a list (at most 18) and 99 % of the accepted
 * fragments stay with the affine program (work/gpu2/final/aff).
 * aff[i] (l->ncmd entries): 1 affine program, 0 general program (or nothing drawn). */
#define GF_AFF_RUN 2048
static inline void gf_affine_runs(const Vdp1List *l, const GpuPlanCmd *plan, int scale, uint8_t *aff)
{
    int n = l->ncmd;
    for (int i = 0; i < n; i++) aff[i] = plan[i].draw && gf_affine_ok(&l->cmd[i], &plan[i].box, scale);
    for (int i = 0; i < n;) {
        if (!aff[i]) { i++; continue; }
        int j = i, bl = plan[i].blend;
        long long px = 0;
        while (j < n && (!plan[j].draw || (aff[j] && plan[j].blend == bl))) {
            if (plan[j].draw) px += (long long)(plan[j].box.x1 - plan[j].box.x0) * (plan[j].box.y1 - plan[j].box.y0);
            j++;
        }
        if (px * scale * scale < GF_AFF_RUN)
            for (int k = i; k < j; k++) aff[k] = 0;
        i = j;
    }
}

/* t43: joining draw calls (gpu.c add_cmd_fast). A command has the cheapest program that draws it (its
 * class, gpu.c fcls: 1 - 4 or 0 any; nd: without discards), and a new draw call at every change of it
 * cost ~21 us of CPU each, 160 calls a picture in the busy scenes (test 40), many for a few dots. A
 * command and the batch before it can share a draw with a program that draws both: the class with
 * Gouraud also draws the one without (its offsets are 0), class 0 draws any, a program with the
 * discards draws what the one without them does. Taken when the dots that then go through a dearer
 * program are few: per dot, the discards ~70 ns of the GPU, the general program ~the same, Gouraud
 * ~10 ns (tests 26 / 30). The affine and the general layouts (aff) and the blend states never mix */
typedef struct { int blend, aff, cls, nd; long area; } GfBatch;     /* area: dots so far (boxes) */
#define GF_JOIN 200                                 /* dots of a dearer program worth a draw call */
static inline int gf_prog_cost(int cls, int nd) { return (cls == 0 ? 100 : (cls & 1) ? 0 : 15) + (nd ? 0 : 100); }   /* in 1/100 */
static inline int gf_join(GfBatch *b, int blend, int aff, int cls, int nd, long area)
{
    if (b->blend != blend || b->aff != aff) return 0;
    int jc = b->cls == cls ? cls : b->cls && cls && (b->cls - 1) >> 1 == (cls - 1) >> 1 ? (cls + 1) & ~1 : 0;
    int jn = b->nd && nd && jc, w = gf_prog_cost(jc, jn);
    long more = b->area * (w - gf_prog_cost(b->cls, b->nd)) + area * (w - gf_prog_cost(cls, nd));
    if (more > GF_JOIN * 100L) return 0;
    b->cls = jc;
    b->nd = jn;
    b->area += area;
    return 1;
}

/* Shape s inside box b (pixel edges [x0, x1) x [y0, y1)): the convex polygon where every coverage
 * function is >= -margin, with the attributes at its corners. Returns 0 (nothing) or 3..GF_MAXV
 * corners. gf_poly: margin 1/4 (a drawn sample has them >= 0, so none lies on its border: the
 * program's coverage test decides). t31: the programs without a discard (gpu.c, vdp1_nodiscard)
 * draw every sample of the polygon, so theirs is cut just outside the coverage functions' zero
 * (GF_ND_MARGIN): at scale 1 an edge's coverage at the samples is never within 1 / (2 dmaj) of 0 on
 * either side (odd multiples of it, or multiples of 2 of it with the ties moved by one); at scale 2
 * (samples a quarter dot from the centres) it steps by 1 / (4 dmaj) and can be 0 (a sample the test
 * takes): the cut at -1/8192 keeps those inside and every other value on its side, and the rasteriser
 * takes the same samples but where its own rounding of the corners (its sub-pixel precision) reaches
 * a sample that close: a dot more or less on a silhouette (the edges two commands share lie inside
 * the other command). Host check (work/t31/ndgeo_hook.c, every list of host runs): the exact cut
 * against the test, 0 samples differ at scale 1. Lines (gf_line: a band one dot wide) keep the test:
 * a dot more or less there is a gap. */
#define GF_ND_MARGIN (1.0 / 8192.0)
static int gf_poly_m(const GfShape *s, const GpuBox *b, GfVert *v, double margin)
{
    double pt[2][2][GF_MAXV + 2], d[GF_MAXV + 2];                /* the polygon (x, y) and the next one, in turns */
    double *px = pt[0][0], *py = pt[0][1], *tx = pt[1][0], *ty = pt[1][1];
    int n = 4;
    px[0] = b->x0 - 0.5; py[0] = b->y0 - 0.5;
    px[1] = b->x1 - 0.5; py[1] = b->y0 - 0.5;
    px[2] = b->x1 - 0.5; py[2] = b->y1 - 0.5;
    px[3] = b->x0 - 0.5; py[3] = b->y1 - 0.5;
    for (int k = 0; k < s->ncov && n >= 3; k++) {
        const GfAff *f = &s->cov[k];
        int m = 0, out = 0;
        for (int i = 0; i < n; i++) {                            /* t43: each corner's distance once */
            d[i] = gf_eval(f, px[i], py[i]) + margin;
            out |= d[i] < 0;
        }
        if (!out) continue;                                      /* nothing cut */
        for (int i = 0; i < n; i++) {
            int j = i + 1 < n ? i + 1 : 0;
            double di = d[i], dj = d[j];
            if (di >= 0) { tx[m] = px[i]; ty[m] = py[i]; m++; }
            /* t31: only where the sides differ strictly: a corner on the line (often with margin 0, the
             * box's corners at half dots) is kept once, not again as a crossing (copies of corners
             * filled the GF_MAXV places and cut the polygon short) */
            if (((di > 0 && dj < 0) || (di < 0 && dj > 0)) && m < GF_MAXV) {
                double t = di / (di - dj);
                tx[m] = px[i] + t * (px[j] - px[i]);
                ty[m] = py[i] + t * (py[j] - py[i]);
                m++;
            }
        }
        if (m > GF_MAXV) m = GF_MAXV;
        double *sx = px, *sy = py;
        px = tx; py = ty; tx = sx; ty = sy;
        n = m;
    }
    if (n < 3) return 0;
    for (int i = 0; i < n; i++) {
        GfVert *o = &v[i];
        o->pos[0] = (float)(px[i] + 0.5);
        o->pos[1] = (float)(py[i] + 0.5);
        o->pos[2] = s->colr;
        o->pos[3] = s->flags;
        for (int k = 0; k < 4; k++) {
            o->cov[k] = k < s->ncov ? (float)gf_eval(&s->cov[k], px[i], py[i]) : 1.0f;
            o->q[k] = (float)gf_eval(&s->q[k], px[i], py[i]);
        }
    }
    return n;
}
static inline int gf_poly(const GfShape *s, const GpuBox *b, GfVert *v) { return gf_poly_m(s, b, v, 0.25); }

#endif
