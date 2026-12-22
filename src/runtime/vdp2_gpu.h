/* Phase 7: the VDP2 backgrounds drawn by the GPU (vita/gpu_vdp2.c). The CPU only prepares a
 * picture: per-line values (scroll, rotation, windows, back screen) in a small table, the colour
 * table, and the uniforms of each draw; the GPU reads the VRAM snapshot as it is.
 *
 * GPU data of a picture (all RGBA8 textures, texel = 4 bytes R G B A):
 *   VRAM  512 x 256: the 512 KB of Vdp2Snapshot.vram unchanged (texel i = bytes 4i .. 4i + 3)
 *   CRAM  2048 x 1:  cram_rgb of vdp2_render.c (0xFFBBGGRR words = R G B FF)
 *   LINE  16 x 256:  row y = picture line y; u16 pairs are (R * 256 + G, B * 256 + A),
 *                    u24 = R * 65536 + G * 256 + B:
 *         2n, n = 0..3  NBGn start x in 1/256 dots (u24)
 *         2n + 1        NBGn x step in 1/256 dots, map row (already wrapped to the map / bitmap)
 *         8             RBG0 dots drawn: first, last (first > last: none)
 *         9             RBG0 integer X, Y of dot 0 modulo the map size
 *         10            RBG0 integer X, Y steps per dot modulo the map size
 *         11            RBG0 X, Y fractions of dot 0 (16 bits)
 *         12            RBG0 X, Y step fractions as bytes: X >> 8, X & 255, Y >> 8, Y & 255
 *         13            back screen colour (R G B, its offset applied)
 *         14, 15        window 0 / 1: x0, x1 on this line (x0 = 1, x1 = 0 above / below it)
 * Pass L draws each active layer into band n (rows 256n ..) of a 704 x 1280 target (colour with the
 * layer's offset, alpha = opaque); pass C writes T1 / T2 of gpu_iface.h into a 704 x 512 target
 * (T1 rows 0 .., T2 rows 256 ..), which gpu_present merges with the sprite layer.
 * The shaders are vita/gpu_vdp2_shaders.h; every value they compute is an integer below 2^24.
 */
#ifndef VDP2_GPU_H
#define VDP2_GPU_H
#include <stdint.h>

#include "saturn.h"

#define VDP2G_LINE_W 16
#define VDP2G_LINE_H 256
#define VDP2G_NLU 13              /* vec4 uniforms of a layer draw: u_l0 .. u_l12 */
#define VDP2G_NCU 12              /* vec4 uniforms of the compose pass: u_p0 .. u_p4, u_w0 .. u_w4, u_spr, u_sprw */

typedef struct Vdp2GpuLayer {
    int n;                        /* 0-3 NBG0-3, 4 RBG0 (also its band in the layer target) */
    int bitmap;                   /* its program: 0 cells, 1 bitmap */
    float u[VDP2G_NLU][4];        /* u_l0 .. u_l12, see vdp2_gpu.c */
} Vdp2GpuLayer;

typedef struct Vdp2GpuPic {
    int w, h, display_on;
    int nlayers;
    Vdp2GpuLayer layer[5];
    float cu[VDP2G_NCU][4];       /* u_p0 .. u_p4 (priority order), u_w0 .. u_w4, u_spr, u_sprw */
    const char *why;              /* vdp2_gpu_prepare returned 0: why the CPU must draw it */
} Vdp2GpuPic;

/* Prepares the picture of snapshot s: pic, the LINE table (line: 16 x 256 x 4 bytes; rows 0 .. h-1
 * written), the CRAM texture (cram: 2048 words; one memcpy, may be texture memory) and the sprite
 * merge's parameters. Returns 1 when the GPU can draw it, 0 when it must be composed on the CPU
 * (pic->why). Uses vdp2_render.c's state (not while its workers draw). */
int vdp2_gpu_prepare(const Vdp2Snapshot *s, Vdp2GpuPic *pic, uint8_t *line, uint32_t *cram, MergeParams *mp);

/* The VRAM texture of a set (gpu_vdp2.h's GpuVdp2Up.vram) written again only where it is stale
 * (vita_main.c; config vram_pages): the 2 KB pages of the snapshot's VRAM that changed since that
 * set was last brought up to date. A mirror of the VRAM as last compared tells which pages changed
 * at which compare; a set is identified by its texture memory (set_id) and remembers the compare it
 * was last written at. Exact as long as nothing else writes a set's texture: a page that did not
 * change since then holds what the snapshot holds. */
#define VDP2G_PAGE 2048
#define VDP2G_PAGES (0x80000 / VDP2G_PAGE)
#define VDP2G_TRACK_SETS 8
typedef struct Vdp2VramTrack {
    uint8_t mirror[0x80000];                 /* the VRAM at the last compare */
    uint32_t page_seq[VDP2G_PAGES];          /* the compare each page last changed at */
    uint32_t vseq[VDP2G_PAGES];              /* t43: the snapshot page numbers (Vdp2Snapshot.vseq) of the mirror's pages */
    int tracked;                             /* 1: vseq is right */
    unsigned long looked;                    /* pages compared so far (log) */
    uint32_t seq;                            /* compares so far */
    const void *set_id[VDP2G_TRACK_SETS];
    uint32_t set_seq[VDP2G_TRACK_SETS];      /* the compare that set is up to date with */
    int nsets;
} Vdp2VramTrack;

/* t zeroed before the first call. Compares vram with the mirror and returns the pages set set_id
 * must be written with (their numbers in pages[], at most VDP2G_PAGES); all of them the first time
 * a set is seen (or when more than VDP2G_TRACK_SETS sets turn up). The caller copies those pages of
 * vram into the set; the set then counts as up to date. vdp2_vram_track = vdp2_vram_compare, then
 * vdp2_vram_set_pages. */
int vdp2_vram_track(Vdp2VramTrack *t, const uint8_t *vram, const void *set_id, uint16_t *pages);
/* the compare alone: page_seq[p] = the new t->seq for every page of vram that differs from the
 * mirror (the mirror then holds vram); returns t->seq. The cell cache (vdp2_cache.h) tells from it
 * which decoded characters are stale. */
uint32_t vdp2_vram_compare(Vdp2VramTrack *t, const uint8_t *vram);
/* t43: the same for a snapshot: with its page numbers (saturn.h) only the pages whose number is not
 * the mirror's are compared */
struct Vdp2Snapshot;
uint32_t vdp2_vram_compare_snap(Vdp2VramTrack *t, const struct Vdp2Snapshot *s);
/* the pages set set_id must be written with to hold the VRAM of the last compare (as
 * vdp2_vram_track, without comparing again) */
int vdp2_vram_set_pages(Vdp2VramTrack *t, const void *set_id, uint16_t *pages);

/* shared with the cell cache's preparation (vdp2_cache.c): a window control byte as the shaders'
 * (q, p) (see vdp2_gpu.c), and RBG0's dots on a line that its screen-over mode does not make
 * transparent (xa > xb: none) for v = vdp2_int_rbg_line's values */
void vdp2_gpu_win_decode(uint32_t wb, float q[4], float *p);
struct Vdp2Layer;
void vdp2_gpu_rbg_range(const struct Vdp2Layer *l, const int64_t v[4], int w, int *xa, int *xb);

#endif
