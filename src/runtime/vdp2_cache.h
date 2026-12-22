/* Phase 7, GPU plan R1 (vdp2_gpu=2): the backgrounds composed on the GPU from a cache of decoded
 * cells, instead of decoding every layer's dot from the VRAM for every picture (pass L of
 * vdp2_gpu.h) and composing from a 704 x 1280 layer target (pass C).
 *
 * GPU data (all RGBA8, nearest; the programs are vita/gpu_vdp2c_shaders.h):
 *   ATLAS  VDP2C_ATLAS_W x VDP2C_ATLAS_H: slots of 8 x 8 texels, each holding one 8 x 8 cell of a
 *          character as its dots' values (R = the dot, 0-15 or 0-255; G B A 0), already in the
 *          orientation it is shown in (a flipped cell is another slot). A 16 x 16 character is four
 *          8 x 8 cells. A slot is written once, when it is allocated, and never while the GPU may
 *          still read it: a character that changed is decoded into a new slot, and a slot is freed
 *          (or given to another cell) only VDP2C_AGE presents after the last picture that read it.
 *   MAP    VDP2C_MAP_W x VDP2C_MAP_H, VDP2C_NMAP sets: per active cell layer a region with one
 *          entry per 8 x 8 cell of the layer's whole map of planes (power-of-two sizes, placed on a
 *          grid of VDP2C_MAP_BLK x VDP2C_MAP_BLK entries). Entry: R, G = the slot's column and row
 *          (in cells), B = the colour RAM index of the cell's dot 0 / 16 (palette and colour RAM
 *          bank folded in: index = 16 B + dot < 2048), A = 255 when every dot of the cell is
 *          transparent (the programs then skip the atlas), else 0. The CPU keeps the master copy;
 *          a set is brought up to date by copying the rows changed since it was last written, and
 *          when nothing changed the last set is used again (no write at all).
 *   LINE   VDP2C_LINE_W x 256 (one set per picture, as vdp2_gpu.h's): row y = picture line y,
 *          u16 pairs (R * 256 + G, B * 256 + A):
 *            0, 1   window 0 / 1: x0, x1 on this line, clamped to w (1, 0: no dot inside)
 *            2      back screen colour (R G B, its offset applied)
 *            3 + 5n .. 7 + 5n   layer n (0-3 NBGn, 4 RBG0):
 *              cells, one add per dot: XI >> 3, XI & 7, YI >> 3, YI & 7 (bytes): the dot x is at
 *                     map (XI + x mod Mx, YI), Mx and the map height at most 2048 dots
 *                     (t42, u_bk.y = 1, an NBG with horizontal zoom: XI + floor((f + x z) / 256), f the
 *                     start's 1/256 dots and z the step, the next column: f, z >> 8, z & 255, 0)
 *              RBG0 with the general rotation maths: xa, xb (dots drawn); Xi, Yi; Si, Ti; Xf, Yf;
 *                     Sf >> 8, Sf & 255, Tf >> 8, Tf & 255 (vdp2_gpu.h's columns 8-12)
 *              bitmaps: start x in 1/256 dots (u24), then x step, map row (vdp2_gpu.h's 2n, 2n+1)
 *   CRAM   2048 x 1 and VRAM 512 x 256 as vdp2_gpu.h's (the VRAM only for bitmap pictures).
 * One program draws T1 (rows 0 ..) and T2 (rows 256 ..) of gpu_iface.h into the 704 x 512 plane
 * target, walking the priority positions front to back and stopping at the first dot that shows
 * (T2 goes on under it only when it has colour calculation); the colour RAM is read once, for the
 * dot found. "vdp2 cells" for cell pictures, "vdp2 bitmaps" for bitmap pictures (the movies).
 *
 * Every picture the map cells it reads (each cell layer's cells, line by line: a run of cells per
 * line, or the cells a rotated line crosses) are checked: an entry is still right when the pattern
 * name word it was made from is the same, the layer decodes as it did (colours, character size,
 * name format and supplement bits, colour RAM bank, transparency, region) and its slot's
 * character bytes have not changed since they were decoded (their 2 KB VRAM pages, from
 * vdp2_vram_compare). Otherwise the entry is made again with the integer decoding of
 * vdp2_render.c's tile_dot. Palette indices are cached, not colours: colour RAM animation costs
 * nothing here.
 *
 * Not covered (vdp2c_prepare returns 0 with why; the caller uses the vdp2_gpu=1 passes or the CPU):
 * 2048 / 32K / 16M colour cells, palette bitmaps, RBG0 bitmaps, cells and bitmaps in one picture,
 * maps that do not fit, a full atlas, per-dot rotation
 * coefficients (which vdp2_gpu_prepare sends to the CPU). The phase 7 census saw none of these
 * settings in either game; the counts are logged (vdp2c_stats).
 * Single-threaded: the video thread (it uses vdp2_render.c's state, as vdp2_gpu_prepare).
 */
#ifndef VDP2_CACHE_H
#define VDP2_CACHE_H
#include <stdint.h>

#include "saturn.h"
#include "vdp2_gpu.h"

#define VDP2C_LINE_W 32
#define VDP2C_LINE_H 256
#define VDP2C_MAP_W 512
#define VDP2C_MAP_H 512
#define VDP2C_MAP_BLK 128
#define VDP2C_ATLAS_W 1024
#define VDP2C_ATLAS_H 1024
#define VDP2C_NMAP 4
/* presents before the CPU may rewrite what the GPU read: gpu.c's AGE (a host check build may give
 * a smaller one to see that its latency check catches what that breaks) */
#ifndef VDP2C_AGE
#define VDP2C_AGE 3
#endif

/* the programs' vec4 uniforms (vita/gpu_vdp2c_shaders.h), per priority position k = 0 .. 4:
 *   u_ak  kind (0 none, 1 cells, one add per dot; 2 RBG0 cells, general maths; 3 bitmap 16M;
 *         4 bitmap 32K), LINE u of the layer's first column, T1 meta byte (priority + 8 * colour
 *         calculation + 16 * layer), priority
 *   u_bk  cells: map width in cells (Mx / 8), horizontal zoom (t42: 1, else 0), map u of the region's first column, dot 0 opaque
 *         (TPON);
 *         bitmaps: width, first VRAM texel, dots, 1 / dots
 *   u_ck  cells: 0, 1 / (Mx / 8), map v of the region's first row; w: colour calculation
 *   u_wk  window q, u_ok: colour offset R G B (0 when off), window p (vdp2_gpu_win_decode)
 * and u_g0 = (0, the dots the sprite covers (512, 1024 hi-res, 0 off), sprite window p, a layer has colour
 * calculation), u_sprw = its q,
 * u_g1 = (RBG0 general maths on, LINE u of RBG0's first column, Mx, 1 / Mx), u_g2 = (My, 1 / My,
 * windows 0 / 1 read by the programs: a layer or the sprite has a window, 0) */
enum { VDP2C_U_A = 0, VDP2C_U_B = 5, VDP2C_U_C = 10, VDP2C_U_W = 15, VDP2C_U_O = 20, VDP2C_U_G0 = 25, VDP2C_U_SPRW = 26,
       VDP2C_U_G1 = 27, VDP2C_U_G2 = 28, VDP2C_NU = 29 };

/* why a picture is not drawn from the cache */
enum { VDP2C_WHY_COEF, VDP2C_WHY_COLORS, VDP2C_WHY_BITMAP, VDP2C_WHY_MIXED, VDP2C_WHY_ZOOM, VDP2C_WHY_MAP, VDP2C_WHY_ATLAS,
       VDP2C_NWHY };
extern const char *const vdp2c_why_text[VDP2C_NWHY];

typedef struct Vdp2CPic {
    int w, h, display_on;
    int bitmaps;                  /* the program: 0 "vdp2 cells", 1 "vdp2 bitmaps" (needs the VRAM texture) */
    int map_set;                  /* cells: the map set to read */
    float u[VDP2C_NU][4];
    int why;                      /* vdp2c_prepare returned 0: VDP2C_WHY_* */
    int rot;                      /* RBG0 by the general rotation maths (its cells found line by line, dot by dot) */
    int zoom;                     /* t42: an NBG with horizontal zoom (programs with bit 6) */
    int split;                    /* t41: lines 0 .. split - 1 drawn with u2 (RBG0 as the picture started), 0: none */
    float u2[VDP2C_NU][4];
} Vdp2CPic;

typedef struct Vdp2CStats {
    unsigned pics;                /* pictures prepared for the cache programs (display on) */
    unsigned why[VDP2C_NWHY];     /* pictures not drawn from the cache, per reason */
    unsigned cells;               /* map cells checked (each cell once per picture) */
    unsigned zoom_pics;           /* t42: pictures with an NBG zoomed horizontally */
    unsigned gcells;              /* t42: map cells the lines read, by groups (cells: those of them that had to be checked) */
    unsigned gdrops;              /* t42: groups dropped (a page they depend on changed, their layer moved, not read for long) */
    unsigned quick;               /* of them, known right without reading VRAM (t26: nothing they depend on changed) */
    unsigned quick_page;          /* of those, by the page of their pattern name word alone (t35: other pages changed) */
    unsigned dropped;              /* t29: positions left out (a layer empty on every line, or hidden by folded windows) */
    unsigned remade;              /* map entries made again */
    unsigned decoded;             /* slots decoded (8 x 8 texels written into the atlas) */
    unsigned rows;                /* map rows copied into a set */
    unsigned reused;              /* pictures that read the last map set again */
    unsigned relayouts;           /* layers given a new region */
    unsigned reclaims, evicted;   /* atlas reclaim rounds, slots of live characters given up */
    unsigned waits;               /* writes that had to wait for the GPU (never expected) */
    unsigned live, live_max;      /* slots holding a character */
    unsigned pic_slots_max;       /* the most slots one picture read */
    unsigned rot_pics;            /* pictures with RBG0 by the general rotation maths (Vdp2CPic.rot) */
    unsigned rot_steps;           /* the cells their lines read (t36: each once, visited in map order after the lines) */
    uint64_t rot_visit_us;        /* t36: those visits (host_time_us; the lines' walk that marks them is apart) */
    unsigned split_pics;          /* t41: pictures with RBG0 changed while drawn (two uniform sets) */
    uint64_t compare_us;          /* in vdp2_vram_compare (part of vdp2c_prepare), host_time_us */
} Vdp2CStats;

typedef struct Vdp2CConfig {
    uint32_t *atlas;              /* VDP2C_ATLAS_W x VDP2C_ATLAS_H texels (rows of VDP2C_ATLAS_W) */
    uint32_t *map[VDP2C_NMAP];    /* VDP2C_MAP_W x VDP2C_MAP_H texels each */
    int max_slots;                /* 0: all of the atlas; fewer (host stress checks): a smaller atlas */
    void (*gpu_wait)(void);       /* waits until the GPU drew everything (a set still read is rewritten: never expected) */
    int swizzled;                 /* atlas and maps in GXM's swizzled order (tex_swizzle.h), else rows */
} Vdp2CConfig;

typedef struct Vdp2Cache Vdp2Cache;

/* the cache over the given texture memory (zeroed, as vitaGL makes it); NULL: no memory */
Vdp2Cache *vdp2c_create(const Vdp2CConfig *cfg);
void vdp2c_destroy(Vdp2Cache *c);

/* Prepares snapshot s for the cache programs: compares its VRAM in t (vdp2_vram_compare: a VRAM
 * texture set is then brought up to date with vdp2_vram_set_pages), writes the line table (line:
 * VDP2C_LINE_W x VDP2C_LINE_H x 4 bytes, rows 0 .. h-1; cached memory, copied by the caller), the
 * colour RAM (cram: 2048 words), the merge parameters, new slots into the atlas and the map set
 * the picture reads (pic->map_set). present: the number of the present that will show the picture
 * (gpu.c's g_present before it; increasing). Returns 1 (pic ready; display off: nothing to draw) or
 * 0 (pic->why: draw it another way; nothing the GPU may still read was touched). */
int vdp2c_prepare(Vdp2Cache *c, const Vdp2Snapshot *s, Vdp2VramTrack *t, unsigned present, Vdp2CPic *pic, uint8_t *line,
                  uint32_t *cram, MergeParams *mp);

/* counters since the cache was made */
const Vdp2CStats *vdp2c_stats(const Vdp2Cache *c);

/* host stress checks: n random invalidations (live characters treated as changed, map entries
 * forgotten); the next pictures decode them again into new slots */
void vdp2c_stress(Vdp2Cache *c, uint32_t seed, int n);

#endif
