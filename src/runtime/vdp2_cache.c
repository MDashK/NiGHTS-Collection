/* Phase 7, GPU plan R1: the cell cache of the backgrounds (see vdp2_cache.h). Both builds: the
 * Vita's video thread (vita/gpu_vdp2.c) and the host's transcription check, which runs this code
 * over every picture and the programs' core in C against vdp2_render.c.
 *
 * Exactness: a map entry and its slot hold what tile_dot reads for every dot of that 8 x 8 cell
 * (the same integer decoding: pattern name address, character number, flips, palette, dot), and
 * an entry is used only after this picture checked it (cells read by the picture, t42: its group's gok):
 *   - its pattern name word equals the one now in the VRAM at the address tile_dot uses now;
 *   - its layer's signature (everything else the entry depends on) has not changed (epoch);
 *   - its slot is the same allocation (gen) and the slot's character bytes did not change since
 *     the slot was decoded (their VRAM pages unchanged since that compare: vdp2_vram_compare_snap).
 * GPU latency: a slot is written only when it is allocated; it is allocated from free slots only,
 * and a slot becomes free only VDP2C_AGE presents after the last picture that read it (used). A map
 * set is written only when it is the one used longest ago of the VDP2C_NMAP sets (each picture
 * reads one): at least VDP2C_NMAP - 1 >= VDP2C_AGE presents ago (checked; cfg.gpu_wait otherwise).
 */
#include <stdlib.h>
#include <string.h>

#include "tex_swizzle.h"
#include "vdp2_cache.h"
#include "vdp2_int.h"

#define NL 6                       /* NBG0-3, RBG0, t41: RBG0 above the picture's split (vdp2_int_rbg_top) */
#define GW (VDP2C_MAP_W / VDP2C_MAP_BLK)
#define GH (VDP2C_MAP_H / VDP2C_MAP_BLK)
#define HASH_BITS 15
#define NONE 0xFFFFu
#define KEEP 64                    /* presents a character not read any more keeps its slot (when room is short) */

const char *const vdp2c_why_text[VDP2C_NWHY] = {
    "RBG0 coefficients per dot", "cells of 2048 / 32K / 16M colours", "a palette or RBG0 bitmap", "cells and bitmaps together",
    "NBG cells with horizontal zoom", "the maps do not fit", "the cell atlas is full",
};

enum { S_FREE, S_LIVE, S_STALE };

typedef struct {
    uint32_t key;                  /* (cell address >> 5) | 256 colours << 14 | hf << 15 | vf << 16 */
    uint32_t seq;                  /* the VRAM compare its character was decoded at */
    uint32_t used;                 /* the last present that read it */
    uint32_t gen;                  /* allocations of this slot so far */
    uint32_t chk;                  /* the compare at which its pages were last found unchanged */
    uint16_t next;                 /* hash chain */
    uint8_t state;                 /* S_FREE, S_LIVE (in the hash), S_STALE (out of it, waits for the GPU) */
    uint8_t zero;                  /* all 64 dots 0 */
} Slot;

/* where a layer's pattern name words are (t26, the quick check of visit): its map's addresses */
typedef struct {
    uint32_t plane[16], page_bytes;
    int32_t pw, onew;
    uint32_t csh, plsh, plhsh, nplsh, nsh, mapmw, mapmh;
} ASig;

/* what a layer's entries depend on besides their pattern name word and slot */
typedef struct {
    int32_t colors, chsz, onew, cnsm, tp, ox, oy, mcw, mch;
    uint32_t sup, palbank;
} Sig;

typedef struct {
    int has;                       /* a region is placed */
    int ox, oy, mcw, mch;          /* the region, in entries */
    uint32_t epoch;                /* the entries made for the signature sig */
    Sig sig;
    ASig asig;                     /* its map's addresses, as of the compare achg */
    uint32_t achg;                 /* the compare at which they last changed (0: none seen yet) */
} Lay;

/* t31: what visit's quick way reads of a master map entry, in one place: they were separate arrays of
 * 1 MB, a cache miss each where the lines cross the map at random (test 26, NiGHTS' boss end, RBG0 by
 * the general maths: 5,300 cells visited a picture, the preparation 15 ms, about 2.8 us a cell). 16
 * bytes, aligned: two entries a line of the Cortex-A9's cache, so that the rows of cells the NBG layers
 * visit in order (play: 5,100 cells a picture) take as many lines as the separate arrays did (32 bytes
 * an entry took twice as many there). The slot, the pattern name word and the entry stay arrays
 * (mslot, mpn, mtex). */
typedef struct {
    uint32_t pad;
    uint32_t chk;                  /* the compare at which it was last checked in full (0: never) */
    uint32_t ep;                   /* the layer epoch it was made for */
    uint32_t gen;                  /* its slot's gen */
} Ment;

/* t42: groups of 32 cells side by side of the master map (a word of bits each) */
#define NGRP (VDP2C_MAP_W / 32 * VDP2C_MAP_H)

struct Vdp2Cache {
    Vdp2CConfig cfg;
    int nslot, sw;                 /* slots, slots per atlas row */
    Slot *slot;
    uint16_t *hash, *freel;
    int nfree;
    /* the master map (VDP2C_MAP_W x VDP2C_MAP_H): the entries, and per entry the pattern name word and
     * slot it was made from, and when it was made and checked (me, 16-byte aligned; me_raw its
     * allocation) */
    uint32_t *mtex, *mpn;
    uint16_t *mslot;
    Ment *me;
    void *me_raw;
    /* t36: the cells this picture's RBG0 lines read (general maths), one bit each by the layer's own
     * cell position (row cy: words cy * VDP2C_MAP_W / 32 ..), visited afterwards in map order (rbm_dirty:
     * bits may be left by a picture given up on the way) */
    uint32_t rbm[2][VDP2C_MAP_W / 32 * VDP2C_MAP_H];   /* [1]: t41, RBG0 above the split (slot 5) */
    int rbm_dirty;
    /* t42: what is known right without looking at the cells. Test 39's log: the preparation took 1.0 us
     * per cell checked (6,800 a picture in play, up to 24,300 with RBG0 by the general maths: 21 ms),
     * nearly all of them right already, and 20 us per map row copied for an entry or two of it. Per
     * group: the cells checked and still right (gok), those of them not empty (gne), the last present
     * that read it (guse: its slots' own `used` is brought up to date only when the group is dropped or
     * room is short), the VRAM pages its words and characters are in (gpg, 256 bits: a change of one
     * drops the group before the next picture reads it) and the stamp an entry last changed at (gst) */
    uint32_t gok[NGRP], gne[NGRP], guse[NGRP], gst[NGRP], gpg[VDP2G_PAGES / 32][NGRP];
    uint32_t gseq;                 /* the compare up to which changed pages have dropped their groups */
    unsigned grelay;               /* st.relayouts when the groups were last dropped for it */
    uint32_t vchg;                 /* the last compare at which any VRAM page changed */
    uint32_t row_stamp[VDP2C_MAP_H];   /* the stamp a row last changed at */
    uint32_t stamp;                /* cell pictures prepared */
    uint32_t stamp_changed;        /* the last stamp any entry changed at */
    struct { uint32_t stamp, used; int ever; } set[VDP2C_NMAP];
    int last_set;
    Lay lay[NL];
    uint32_t epoch_ctr;
    uint32_t present, vseq;        /* of the picture being prepared */
    unsigned pic_slots;            /* slots the picture being prepared reads */
    const Vdp2VramTrack *trk;
    const uint8_t *vram;
    Vdp2CStats st;
    int64_t rv[VDP2C_LINE_H][4];   /* RBG0 per line (vdp2_int_rbg_line) */
    int rk[VDP2C_LINE_H];
};

static inline uint32_t vr8(const Vdp2Cache *c, uint32_t a) { return c->vram[a & 0x7FFFF]; }
static inline uint32_t vr16(const Vdp2Cache *c, uint32_t a)
{
    a &= 0x7FFFE;
    return (uint32_t)(c->vram[a] << 8 | c->vram[a + 1]);
}
static inline uint32_t vr32(const Vdp2Cache *c, uint32_t a) { return vr16(c, a) << 16 | vr16(c, a + 2); }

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

static inline uint32_t hash_of(uint32_t key) { return (key * 2654435761u) >> (32 - HASH_BITS); }

Vdp2Cache *vdp2c_create(const Vdp2CConfig *cfg)
{
    Vdp2Cache *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    c->cfg = *cfg;
    c->sw = VDP2C_ATLAS_W / 8;
    int all = (VDP2C_ATLAS_W / 8) * (VDP2C_ATLAS_H / 8);
    c->nslot = cfg->max_slots > 0 && cfg->max_slots < all ? cfg->max_slots : all;
    size_t me = (size_t)VDP2C_MAP_W * VDP2C_MAP_H;
    c->slot = calloc((size_t)c->nslot, sizeof *c->slot);
    c->hash = malloc(sizeof *c->hash << HASH_BITS);
    c->freel = malloc(sizeof *c->freel * (size_t)c->nslot);
    c->mtex = calloc(me, 4);
    c->mpn = calloc(me, 4);
    c->mslot = calloc(me, 2);
    c->me_raw = calloc(me + 1, sizeof(Ment));
    c->me = c->me_raw ? (Ment *)(((uintptr_t)c->me_raw + 15) & ~(uintptr_t)15) : NULL;
    if (!c->slot || !c->hash || !c->freel || !c->mtex || !c->mpn || !c->mslot || !c->me) {
        vdp2c_destroy(c);
        return NULL;
    }
    memset(c->hash, 0xFF, sizeof *c->hash << HASH_BITS);
    for (int i = c->nslot - 1; i >= 0; i--) c->freel[c->nfree++] = (uint16_t)i;
    c->last_set = -1;
    memset(c->mtex, 0xFF, me * 4);   /* t42: no entry's word: the first one made is always copied into the sets */
    return c;
}

void vdp2c_destroy(Vdp2Cache *c)
{
    if (!c) return;
    free(c->slot); free(c->hash); free(c->freel);
    free(c->mtex); free(c->mpn); free(c->mslot); free(c->me_raw);
    free(c);
}

const Vdp2CStats *vdp2c_stats(const Vdp2Cache *c) { return &c->st; }

/* ---- slots ------------------------------------------------------------------------------------ */
static void unlink_slot(Vdp2Cache *c, int id)
{
    uint16_t *p = &c->hash[hash_of(c->slot[id].key)];
    while (*p != NONE && *p != id) p = &c->slot[*p].next;
    if (*p == id) *p = c->slot[id].next;
}

static void free_slot(Vdp2Cache *c, int id)
{
    Slot *sl = &c->slot[id];
    if (sl->state == S_LIVE) { unlink_slot(c, id); c->st.live--; }
    sl->state = S_FREE;
    c->freel[c->nfree++] = (uint16_t)id;
}

/* the slot's character still holds what was decoded: none of its VRAM pages changed since */
static int slot_ok(Vdp2Cache *c, int id)
{
    Slot *sl = &c->slot[id];
    if (sl->chk == c->vseq) return 1;
    uint32_t a = (sl->key & 0x3FFF) << 5, n = (sl->key >> 14) & 1 ? 64 : 32;
    uint32_t p0 = a / VDP2G_PAGE, p1 = ((a + n - 1) & 0x7FFFF) / VDP2G_PAGE;
    if (c->trk->page_seq[p0] > sl->seq || c->trk->page_seq[p1] > sl->seq) {
        unlink_slot(c, id);        /* stale: freed once the GPU cannot read it any more */
        sl->state = S_STALE;
        c->st.live--;
        return 0;
    }
    sl->chk = c->vseq;
    return 1;
}

/* the live slot of key (its character unchanged), or -1 */
static int lookup(Vdp2Cache *c, uint32_t key)
{
    for (uint16_t i = c->hash[hash_of(key)]; i != NONE; i = c->slot[i].next)
        if (c->slot[i].key == key) return slot_ok(c, i) ? i : -1;
    return -1;
}

/* t42: the slots of a group's cells marked as read when the group was last (guse) */
static void grp_used(Vdp2Cache *c, int g)
{
    for (uint32_t m = c->gok[g]; m; m &= m - 1) {
        Slot *sl = &c->slot[c->mslot[g * 32 + __builtin_ctz(m)]];
        if ((int32_t)(c->guse[g] - sl->used) > 0) sl->used = c->guse[g];
    }
}

/* its cells are checked one by one again when they are read next */
static void grp_drop(Vdp2Cache *c, int g)
{
    if (!c->gok[g]) return;
    grp_used(c, g);
    c->gok[g] = c->gne[g] = 0;
    for (int w = 0; w < VDP2G_PAGES / 32; w++) c->gpg[w][g] = 0;
    c->st.gdrops++;
}

static void grp_drop_all(Vdp2Cache *c)
{
    for (int g = 0; g < NGRP; g++) grp_drop(c, g);
}

/* a layer's map region (its entries' signature or its map's addresses changed) */
static void grp_drop_lay(Vdp2Cache *c, const Lay *ly)
{
    for (int r = ly->oy; r < ly->oy + ly->mch && r < VDP2C_MAP_H; r++)
        for (int x = ly->ox >> 5; x < (ly->ox + ly->mcw + 31) >> 5 && x < VDP2C_MAP_W / 32; x++) grp_drop(c, r * (VDP2C_MAP_W / 32) + x);
}

/* the groups with a word or a character in a VRAM page that changed since they were checked */
static void grp_changed(Vdp2Cache *c)
{
    uint32_t chg[VDP2G_PAGES / 32] = {0};
    for (int p = 0; p < VDP2G_PAGES; p++)
        if (c->trk->page_seq[p] > c->gseq) chg[p >> 5] |= 1u << (p & 31);
    c->gseq = c->vseq;
    for (int w = 0; w < VDP2G_PAGES / 32; w++) {
        if (!chg[w]) continue;
        const uint32_t *pg = c->gpg[w];
        for (int g = 0; g < NGRP; g++)
            if (pg[g] & chg[w]) grp_drop(c, g);
    }
}

/* free slots: stale ones the GPU is done with; then, when room is short, characters not read for
 * KEEP presents, then any not read in the last VDP2C_AGE presents */
static void reclaim(Vdp2Cache *c)
{
    unsigned P = c->present;
    c->st.reclaims++;
    /* t42: the slots' `used` up to date; a group kept was read in the last VDP2C_AGE presents, so that
     * none of its slots is freed below */
    for (int g = 0; g < NGRP; g++) {
        if (!c->gok[g]) continue;
        if (P - c->guse[g] >= VDP2C_AGE) grp_drop(c, g);
        else grp_used(c, g);
    }
    for (int i = 0; i < c->nslot; i++)
        if (c->slot[i].state == S_STALE && P - c->slot[i].used >= VDP2C_AGE) free_slot(c, i);
    if (c->nfree >= c->nslot / 8) return;
    for (int i = 0; i < c->nslot; i++)
        if (c->slot[i].state == S_LIVE && P - c->slot[i].used >= KEEP) { free_slot(c, i); c->st.evicted++; }
    if (c->nfree >= c->nslot / 16) return;
    for (int i = 0; i < c->nslot; i++)
        if (c->slot[i].state == S_LIVE && P - c->slot[i].used >= VDP2C_AGE) { free_slot(c, i); c->st.evicted++; }
}

/* a new slot holding the cell of key decoded (dots as shown: flips applied); -1: atlas full */
static int slot_new(Vdp2Cache *c, uint32_t key)
{
    if (!c->nfree) reclaim(c);
    if (!c->nfree) return -1;
    int id = c->freel[--c->nfree];
    Slot *sl = &c->slot[id];
    sl->key = key;
    sl->seq = sl->chk = c->vseq;
    sl->used = c->present;
    c->pic_slots++;
    sl->gen++;
    sl->state = S_LIVE;
    uint32_t h = hash_of(key);
    sl->next = c->hash[h];
    c->hash[h] = (uint16_t)id;
    if (++c->st.live > c->st.live_max) c->st.live_max = c->st.live;
    c->st.decoded++;
    /* tile_dot's dot of an 8 x 8 cell at a: 16 colours a nibble (high first), 256 a byte */
    uint32_t a = (key & 0x3FFF) << 5;
    int c256 = (key >> 14) & 1, hf = (key >> 15) & 1, vf = (key >> 16) & 1;
    uint32_t *dst = c->cfg.atlas + (size_t)(id / c->sw) * 8 * VDP2C_ATLAS_W + (size_t)(id % c->sw) * 8;
    uint32_t blk[64];              /* swizzled: the 8 x 8 block in its order, written at once */
    uint32_t any = 0;
    for (int j = 0; j < 8; j++) {
        uint32_t px[8];
        uint32_t sy = (uint32_t)(vf ? 7 - j : j);
        for (int i = 0; i < 8; i++) {
            uint32_t sx = (uint32_t)(hf ? 7 - i : i), dv;
            if (c256) dv = vr8(c, a + sy * 8 + sx);
            else {
                uint32_t b = vr8(c, a + sy * 4 + (sx >> 1));
                dv = (sx & 1) ? b & 15 : b >> 4;
            }
            px[i] = dv;
            any |= dv;
            blk[tex_swz8((uint32_t)i, (uint32_t)j)] = dv;
        }
        if (!c->cfg.swizzled) memcpy(dst + (size_t)j * VDP2C_ATLAS_W, px, sizeof px);   /* one write per row: texture memory */
    }
    if (c->cfg.swizzled) memcpy(c->cfg.atlas + ((size_t)tex_swz((uint32_t)(id % c->sw), (uint32_t)(id / c->sw)) << 6), blk, sizeof blk);
    sl->zero = !any;
    return id;
}

/* ---- map entries ---------------------------------------------------------------------------- */
/* map cell (cx, cy) of layer n (8 x 8 dots, within its map of planes): checked, made again when it
 * is not right any more. -1: no slot for it (atlas full) */
static int visit(Vdp2Cache *c, int n, const Vdp2Layer *l, uint32_t cx, uint32_t cy)
{
    const Lay *ly = &c->lay[n];
    size_t t = (size_t)(ly->oy + (int)cy) * VDP2C_MAP_W + (size_t)(ly->ox + (int)cx);
    Ment *e = &c->me[t];
    c->st.cells++;
    /* t26: checked in full at compare k = e->chk, with no VRAM page changed since (vchg <= k) and
     * the layer's map at the same addresses (achg <= k): its pattern name word is the one checked
     * then, and its slot's character pages are unchanged since (slot_ok held at k); the slot is
     * still that allocation unless it was freed or found stale since (state, gen). In play the VDP2
     * VRAM hardly changes: most of the ~9000 cells a picture reads (test 22) take this way. */
    uint32_t k = e->chk;
    int fresh = k && k >= ly->achg && e->ep == ly->epoch;
    if (fresh && k >= c->vchg) {
        Slot *sl = &c->slot[c->mslot[t]];
        if (sl->state == S_LIVE && sl->gen == e->gen) {
            if (sl->used != c->present) { sl->used = c->present; c->pic_slots++; }
            c->st.quick++;
            return 0;
        }
    }
    /* tile_dot: the pattern name of the character holding map dot (x, y) */
    uint32_t x = cx << 3, y = cy << 3, csh = l->csh;
    uint32_t pl = ((y >> l->plhsh) << l->nplsh) + (x >> l->plsh);
    uint32_t ix = x & ((1u << l->plsh) - 1), iy = y & ((1u << l->plhsh) - 1);
    uint32_t page = ((iy >> 9) << (l->pw == 2)) + (ix >> 9);
    uint32_t pna = l->plane[pl] + page * l->page_bytes + ((((iy & 511) >> csh) << (9 - csh)) + ((ix & 511) >> csh)) * (1u << l->nsh);
    /* t35 (test 31, NiGHTS' boss: 6,200-8,600 cells checked a picture, 130-1,200 of them without
     * reading VRAM, prepare 11-15 ms): some VRAM page changed since k (the game rewrites a page or two
     * every picture there), but not the one holding this cell's pattern name word: the word is the
     * one checked at k (the map at the same addresses since, achg <= k); the slot's character pages
     * are slot_ok's to check. Then known right without reading the word. */
    if (fresh && c->trk->page_seq[(pna & 0x7FFFFu) / VDP2G_PAGE] <= k) {
        int id = c->mslot[t];
        Slot *sl = &c->slot[id];
        if (sl->state == S_LIVE && sl->gen == e->gen && slot_ok(c, id)) {
            if (sl->used != c->present) { sl->used = c->present; c->pic_slots++; }
            e->chk = c->vseq;
            c->st.quick++;
            c->st.quick_page++;
            return 0;
        }
    }
    uint32_t pn = l->onew ? vr16(c, pna) : vr32(c, pna);
    if (e->ep == ly->epoch && c->mpn[t] == pn) {
        int id = c->mslot[t];
        Slot *sl = &c->slot[id];
        if (sl->state == S_LIVE && sl->gen == e->gen && slot_ok(c, id)) {
            if (sl->used != c->present) { sl->used = c->present; c->pic_slots++; }
            e->chk = c->vseq;
            return 0;
        }
    }
    uint32_t cn, pal, hf = 0, vf = 0;
    if (l->onew) {
        if (l->cnsm) {
            cn = l->chsz == 1 ? ((l->sup & 0x1C) << 10) | (pn & 0xFFF) : ((l->sup & 0x10) << 10) | ((pn & 0xFFF) << 2) | (l->sup & 3);
        } else {
            cn = l->chsz == 1 ? ((l->sup & 0x1F) << 10) | (pn & 0x3FF) : ((l->sup & 0x1C) << 10) | ((pn & 0x3FF) << 2) | (l->sup & 3);
            vf = (pn >> 11) & 1;
            hf = (pn >> 10) & 1;
        }
        pal = l->colors == 16 ? ((pn >> 12) & 15) | (((l->sup >> 5) & 7) << 4) : ((pn >> 12) & 7) << 4;
    } else {
        cn = pn & 0x7FFF;
        vf = pn >> 31;
        hf = (pn >> 30) & 1;
        pal = (pn >> 16) & 0x7F;
    }
    uint32_t cell = cn * 0x20u;
    if (l->chsz == 2) {
        /* the 8 x 8 quarter shown here: tile_dot's ((iny >> 3) * 2 + (inx >> 3)) * bpc after the flips */
        uint32_t qx = (cx & 1) ^ hf, qy = (cy & 1) ^ vf;
        cell += (qy * 2 + qx) * (l->colors == 16 ? 0x20u : 0x40u);
    }
    uint32_t key = ((cell & 0x7FFFF) >> 5) | (uint32_t)(l->colors == 256) << 14 | hf << 15 | vf << 16;
    int id = lookup(c, key);
    if (id < 0) id = slot_new(c, key);
    if (id < 0) return -1;
    Slot *sl = &c->slot[id];
    if (sl->used != c->present) { sl->used = c->present; c->pic_slots++; }
    /* dot_color: index = palette base + dot, + the bank, wrapped to the colour RAM (the dot never
     * carries past the base: 16 / 256 colours) */
    uint32_t base = l->colors == 16 ? pal << 4 : (pal & 0x70) << 4;
    base = ((base + (l->palbank << 8)) & 0x7FF) >> 4;
    uint32_t word = (uint32_t)(id % c->sw) | (uint32_t)(id / c->sw) << 8 | base << 16 | (sl->zero && !l->tp ? 0xFF000000u : 0u);
    if (c->mtex[t] != word) {
        c->mtex[t] = word;
        c->gst[t >> 5] = c->stamp;
        c->row_stamp[t / VDP2C_MAP_W] = c->stamp;
        c->stamp_changed = c->stamp;
    }
    c->mpn[t] = pn;
    e->ep = ly->epoch;
    c->mslot[t] = (uint16_t)id;
    e->gen = sl->gen;
    e->chk = c->vseq;
    c->st.remade++;
    return 0;
}

/* t42: the cells m (bits) of the 32 from cx0 on of map row cy of layer n: those not known right
 * are checked (visit). The group's index, or -1: atlas full */
static int visit_group(Vdp2Cache *c, int n, const Vdp2Layer *l, uint32_t cx0, uint32_t cy, uint32_t m)
{
    const Lay *ly = &c->lay[n];
    int g = (ly->oy + (int)cy) * (VDP2C_MAP_W / 32) + (int)(((uint32_t)ly->ox + cx0) >> 5);
    c->st.gcells += (unsigned)__builtin_popcount(m);
    c->guse[g] = c->present;
    for (uint32_t todo = m & ~c->gok[g]; todo; todo &= todo - 1) {
        uint32_t i = (uint32_t)__builtin_ctz(todo), cx = cx0 + i;
        if (visit(c, n, l, cx, cy) < 0) return -1;
        size_t t = (size_t)g * 32 + i;
        /* the pages it depends on: its pattern name word's (visit's address) and its character's */
        uint32_t x = cx << 3, y = cy << 3, csh = l->csh;
        uint32_t pl = ((y >> l->plhsh) << l->nplsh) + (x >> l->plsh);
        uint32_t ix = x & ((1u << l->plsh) - 1), iy = y & ((1u << l->plhsh) - 1);
        uint32_t page = ((iy >> 9) << (l->pw == 2)) + (ix >> 9);
        uint32_t pna = l->plane[pl] + page * l->page_bytes + ((((iy & 511) >> csh) << (9 - csh)) + ((ix & 511) >> csh)) * (1u << l->nsh);
        uint32_t key = c->slot[c->mslot[t]].key, a = (key & 0x3FFF) << 5, len = (key >> 14) & 1 ? 64 : 32;
        uint32_t p[3] = {(pna & 0x7FFFFu) / VDP2G_PAGE, a / VDP2G_PAGE, ((a + len - 1) & 0x7FFFF) / VDP2G_PAGE};
        for (int k = 0; k < 3; k++) c->gpg[p[k] >> 5][g] |= 1u << (p[k] & 31);
        if ((c->mtex[t] >> 24) != 0xFF) c->gne[g] |= 1u << i;
        c->gok[g] |= 1u << i;
    }
    return g;
}

/* ---- regions ---------------------------------------------------------------------------------- */
static int fits(const uint8_t occ[GH][GW], int bx, int by, int bw, int bh)
{
    for (int j = by; j < by + bh; j++)
        for (int i = bx; i < bx + bw; i++)
            if (occ[j][i]) return 0;
    return 1;
}

static void mark(uint8_t occ[GH][GW], const Lay *ly, uint8_t v)
{
    int bx = ly->ox / VDP2C_MAP_BLK, by = ly->oy / VDP2C_MAP_BLK;
    int bw = (ly->mcw + VDP2C_MAP_BLK - 1) / VDP2C_MAP_BLK, bh = (ly->mch + VDP2C_MAP_BLK - 1) / VDP2C_MAP_BLK;
    for (int j = by; j < by + bh; j++)
        for (int i = bx; i < bx + bw; i++) occ[j][i] = v;
}

/* a free place for a region of mcw x mch entries, aligned to its own size in blocks */
static int find_place(const uint8_t occ[GH][GW], int mcw, int mch, int *ox, int *oy)
{
    int bw = (mcw + VDP2C_MAP_BLK - 1) / VDP2C_MAP_BLK, bh = (mch + VDP2C_MAP_BLK - 1) / VDP2C_MAP_BLK;
    if (bw > GW || bh > GH) return 0;
    for (int by = 0; by + bh <= GH; by += bh)
        for (int bx = 0; bx + bw <= GW; bx += bw)
            if (fits(occ, bx, by, bw, bh)) {
                *ox = bx * VDP2C_MAP_BLK;
                *oy = by * VDP2C_MAP_BLK;
                return 1;
            }
    return 0;
}

/* regions for the active cell layers (need[n]): a layer keeps its region while its map size stays;
 * regions of layers switched off stay reserved while there is room (no new decoding when a layer
 * comes back); when a region cannot be found, everything is placed again. 0: they do not fit */
static int place_regions(Vdp2Cache *c, const Vdp2Layer *L, const int need[NL])
{
    uint8_t occ[GH][GW];
    int mcw[NL] = {0}, mch[NL] = {0};
    for (int n = 0; n < NL; n++)
        if (need[n]) {
            mcw[n] = (int)((L[n].mapmw + 1) >> 3);
            mch[n] = (int)((L[n].mapmh + 1) >> 3);
            if (mcw[n] > VDP2C_MAP_W || mch[n] > VDP2C_MAP_H) return 0;
            if (c->lay[n].has && (c->lay[n].mcw != mcw[n] || c->lay[n].mch != mch[n])) c->lay[n].has = 0;
        }
    for (int pass = 0; pass < 3; pass++) {
        memset(occ, 0, sizeof occ);
        if (pass == 1)
            for (int n = 0; n < NL; n++)
                if (!need[n]) c->lay[n].has = 0;       /* reserved regions given up */
        if (pass == 2)
            for (int n = 0; n < NL; n++) c->lay[n].has = 0;   /* everything placed again */
        for (int n = 0; n < NL; n++)
            if (c->lay[n].has) mark(occ, &c->lay[n], 1);
        int ok = 1;
        /* the largest first */
        for (int k = 0; k < NL && ok; k++) {
            int best = -1;
            for (int n = 0; n < NL; n++)
                if (need[n] && !c->lay[n].has && (best < 0 || mcw[n] * mch[n] > mcw[best] * mch[best])) best = n;
            if (best < 0) break;
            Lay *ly = &c->lay[best];
            if (!find_place(occ, mcw[best], mch[best], &ly->ox, &ly->oy)) { ok = 0; break; }
            ly->mcw = mcw[best];
            ly->mch = mch[best];
            ly->has = 1;
            mark(occ, ly, 1);
            c->st.relayouts++;
        }
        if (ok) return 1;
    }
    for (int n = 0; n < NL; n++) c->lay[n].has = 0;
    return 0;
}

/* ---- the picture ------------------------------------------------------------------------------ */
static int give_up(Vdp2CPic *pic, Vdp2Cache *c, int why)
{
    pic->why = why;
    c->st.why[why]++;
    return 0;
}

int vdp2c_prepare(Vdp2Cache *c, const Vdp2Snapshot *s, Vdp2VramTrack *trk, unsigned present, Vdp2CPic *pic, uint8_t *line,
                  uint32_t *cram, MergeParams *mp)
{
    vdp2_int_setup(s);
    const Vdp2Frame *F = vdp2_int_frame();
    /* t41: slot 5 = RBG0 above the split (its own map region, its own uniforms: pic->u2) */
    static Vdp2Layer LL[NL];
    int split = 0;
    memcpy(LL, vdp2_int_layers(), 5 * sizeof *LL);
    LL[5] = *vdp2_int_rbg_top(&split);
    const Vdp2Layer *L = LL;
    vdp2_int_merge_params(mp);
    memset(pic, 0, sizeof *pic);
    pic->w = F->w;
    pic->h = F->h;
    pic->display_on = !F->off;
    pic->map_set = c->last_set < 0 ? 0 : c->last_set;
    if (F->off) return 1;
    int w = F->w, h = F->h;
    uint64_t tc = host_time_us();
    c->vseq = vdp2_vram_compare_snap(trk, s);
    c->st.compare_us += host_time_us() - tc;
    c->vchg = 0;                   /* the newest change of any page (this compare's or an earlier one's) */
    for (int p = 0; p < VDP2G_PAGES; p++)
        if (trk->page_seq[p] > c->vchg) c->vchg = trk->page_seq[p];
    c->trk = trk;
    c->vram = s->vram;
    c->present = present;
    c->pic_slots = 0;
    grp_changed(c);                /* t42 */

    /* what the picture holds */
    int act[NL], nact = vdp2_int_order(act), ncell = 0, nbmp = 0, need[NL] = {0};
    for (int i = 0; i < nact; i++) {
        const Vdp2Layer *l = &L[act[i]];
        if (l->bitmap) {
            if (act[i] == 4 || (l->colors != 0x1000000 && l->colors != 32768)) return give_up(pic, c, VDP2C_WHY_BITMAP);
            nbmp++;
        } else {
            if (l->colors != 16 && l->colors != 256) return give_up(pic, c, VDP2C_WHY_COLORS);
            need[act[i]] = 1;
            ncell++;
        }
    }
    if (ncell && nbmp) return give_up(pic, c, VDP2C_WHY_MIXED);
    if (!need[4] || split >= h) split = 0;
    if (split) {
        if (L[5].bitmap) return give_up(pic, c, VDP2C_WHY_BITMAP);
        if (L[5].colors != 16 && L[5].colors != 256) return give_up(pic, c, VDP2C_WHY_COLORS);
        need[5] = 1;
    }
    int rbg = need[4], rgen = 0;
    if (rbg) {
        /* one add per dot when every line steps exactly one map dot in X and none in Y over the
         * whole line (NiGHTS' gameplay), else the general maths */
        for (int y = 0; y < h; y++) {
            const Vdp2Layer *l = &L[y < split ? 5 : 4];
            c->rk[y] = vdp2_int_rbg_line(y, c->rv[y]);
            if (c->rk[y] < 0) return give_up(pic, c, VDP2C_WHY_COEF);
            if (c->rk[y] == 0 || c->rv[y][2] != 65536 || c->rv[y][3] != 0) { rgen = 1; continue; }
            int xa, xb;
            vdp2_gpu_rbg_range(l, c->rv[y], w, &xa, &xb);
            if (xa != 0 || xb != w - 1) rgen = 1;
        }
        for (int k = 4; k <= (split ? 5 : 4); k++)   /* a map column / row would not fit a byte */
            if (((L[k].mapmw + 1) >> 3) > 256 || ((L[k].mapmh + 1) >> 3) > 256) rgen = 1;
    }
    pic->rot = rgen;
    /* t42: an NBG with horizontal zoom (test 39: a boss of NiGHTS zooms NBG1 in one picture of four: until
     * now passes L / C, the GPU at 42-48 ms a picture on average there) */
    int zoom[NL] = {0};
    for (int n = 0; n < 4; n++)
        if (need[n])
            for (int y = 0; y < h && !zoom[n]; y++) {
                int sx, zx;
                uint32_t ay;
                vdp2_int_nbg_line(n, y, &sx, &zx, &ay);
                if (zx < 0 || zx > 0xFFFF) return give_up(pic, c, VDP2C_WHY_ZOOM);
                if (zx != 256) zoom[n] = pic->zoom = 1;
            }
    int placed = !ncell || place_regions(c, L, need);
    if (c->grelay != c->st.relayouts) {            /* t42: regions moved: another layer's cells there now */
        c->grelay = c->st.relayouts;
        grp_drop_all(c);
    }
    if (!placed) return give_up(pic, c, VDP2C_WHY_MAP);
    for (int n = 0; n < NL; n++) {
        if (!need[n]) continue;
        const Vdp2Layer *l = &L[n];
        Lay *ly = &c->lay[n];
        Sig sg;
        memset(&sg, 0, sizeof sg);
        sg.colors = l->colors; sg.chsz = l->chsz; sg.onew = l->onew; sg.cnsm = l->cnsm; sg.tp = l->tp;
        sg.ox = ly->ox; sg.oy = ly->oy; sg.mcw = ly->mcw; sg.mch = ly->mch;
        sg.sup = l->sup; sg.palbank = l->palbank;
        if (!ly->epoch || memcmp(&sg, &ly->sig, sizeof sg)) {
            ly->sig = sg;
            ly->epoch = ++c->epoch_ctr;
            grp_drop_lay(c, ly);
        }
        ASig as;
        memset(&as, 0, sizeof as);
        memcpy(as.plane, l->plane, sizeof as.plane);
        as.page_bytes = l->page_bytes; as.pw = l->pw; as.onew = l->onew;
        as.csh = l->csh; as.plsh = l->plsh; as.plhsh = l->plhsh; as.nplsh = l->nplsh; as.nsh = l->nsh;
        as.mapmw = l->mapmw; as.mapmh = l->mapmh;
        if (!ly->achg || memcmp(&as, &ly->asig, sizeof as)) {
            ly->asig = as;
            ly->achg = c->vseq;
            grp_drop_lay(c, ly);
        }
    }
    c->stamp++;
    memcpy(cram, vdp2_int_cram(), 2048 * 4);

    /* the line table, and the map cells each line reads; column 28: per priority position 0-3, 255
     * when every map cell the line reads of that layer is empty (A = 255: all its dots transparent),
     * so the programs skip the layer on the line without reading its line data or map */
    int last_cy[NL], last_c0[NL], last_c1[NL], last_empty[NL];
    for (int n = 0; n < NL; n++) last_cy[n] = last_c0[n] = last_c1[n] = -1, last_empty[n] = 0;
    /* t29: a cells NBG empty on every line, windows with no dot inside on any line (see below the
     * loop); le: each cells NBG's empty flag per line, written into column 28 once the positions are
     * known */
    int all_empty[NL], win_any = 0;
    static uint8_t le[NL][256];
    for (int n = 0; n < NL; n++) all_empty[n] = n < 4 && !L[n].bitmap;
    if (rgen) {
        if (c->rbm_dirty) memset(c->rbm, 0, sizeof c->rbm);
        c->rbm_dirty = 1;
    }
    pic->split = split;
    for (int y = 0; y < h; y++) {
        uint8_t *row = line + (size_t)y * VDP2C_LINE_W * 4;
        memset(row, 0, VDP2C_LINE_W * 4);
        int wr[2][4];
        vdp2_int_windows(y, wr);
        for (int k = 0; k < 2; k++) {
            int in_y = y >= wr[k][2] && y <= wr[k][3];
            /* x0, x1 clamped to w (the same tests on dots 0 .. w-1), 1, 0 when no dot is inside: the
             * programs read them unrounded (off by < 0.38 below 705) and test inside as
             * (x + 0.5 - x0) (x1 + 0.5 - x) > 0, which needs x0 <= x1 + 1 */
            uint32_t x0 = in_y ? (uint32_t)wr[k][0] : 1u, x1 = in_y ? (uint32_t)wr[k][1] : 0u;
            if (x0 > (uint32_t)w) x0 = (uint32_t)w;
            if (x1 > (uint32_t)w) x1 = (uint32_t)w;
            if (x0 > x1) { x0 = 1; x1 = 0; }
            if (x0 <= x1) win_any = 1;
            put16(row + 4 * k, x0, x1);
        }
        uint32_t back = vdp2_int_back(y);
        row[8] = (uint8_t)back; row[9] = (uint8_t)(back >> 8); row[10] = (uint8_t)(back >> 16);
        for (int i = 0; i < nact; i++) {
            int n = act[i], cn = n == 4 && y < split ? 5 : n;   /* t41: cn, the cache slot (RBG0's columns either way) */
            const Vdp2Layer *l = &L[cn];
            uint8_t *b = row + 4 * (3 + 5 * n);
            uint32_t XI, YI;
            int zx = 256, xf = 0;
            if (n < 4) {
                int sx;
                uint32_t ay;
                vdp2_int_nbg_line(n, y, &sx, &zx, &ay);
                if (l->bitmap) {
                    put24(b, (uint32_t)sx & 0xFFFFFF);
                    put16(b + 4, (uint32_t)zx, ay & ((uint32_t)l->bmh - 1));
                    continue;
                }
                XI = ((uint32_t)sx >> 8) & l->mapmw;       /* zx = 256: map x = (sx >> 8) + x */
                YI = ay & l->mapmh;
                if (zoom[n]) {                             /* t42: (sx >> 8) + (((sx & 255) + x zx) >> 8) */
                    xf = sx & 255;
                    b[4] = (uint8_t)xf; b[5] = (uint8_t)(zx >> 8); b[6] = (uint8_t)zx; b[7] = 0;
                }
            } else if (!rgen) {
                XI = (uint32_t)(c->rv[y][0] >> 16) & l->mapmw;   /* X + 65536 x, Y */
                YI = (uint32_t)(c->rv[y][1] >> 16) & l->mapmh;
            } else {
                /* vdp2_gpu.c's columns 8-12: X + x dX = 65536 (Xi + Si x) + Xf + Sf x, the integer
                 * parts modulo the map */
                const int64_t *v = c->rv[y];
                int xa = 1, xb = 0;
                if (c->rk[y] > 0) {
                    int64_t mw = (int64_t)l->mapmw + 1, mh = (int64_t)l->mapmh + 1;
                    vdp2_gpu_rbg_range(l, v, w, &xa, &xb);
                    put16(b + 4, (uint32_t)((v[0] >> 16) & (mw - 1)), (uint32_t)((v[1] >> 16) & (mh - 1)));
                    put16(b + 8, (uint32_t)((v[2] >> 16) & (mw - 1)), (uint32_t)((v[3] >> 16) & (mh - 1)));
                    put16(b + 12, (uint32_t)(v[0] & 0xFFFF), (uint32_t)(v[1] & 0xFFFF));
                    b[16] = (uint8_t)(v[2] >> 8); b[17] = (uint8_t)v[2];
                    b[18] = (uint8_t)(v[3] >> 8); b[19] = (uint8_t)v[3];
                    /* the cells the line crosses (rbg_dot's map positions of dots xa .. xb): the
                     * cell of a dot is ((X >> 16) & (mw - 1)) >> 3 = (X >> 19) & (mw / 8 - 1), which
                     * depends only on the low 32 bits of X (mw a power of two <= 4096: the regions
                     * placed above), so the walk adds in uint32 (mod 2^32: the low bits of the int64
                     * sums) and looks at the masks only where X >> 19 or Y >> 19 changes; the same
                     * cells as dot by dot in int64, about half the work per dot on a 32-bit CPU */
                    uint32_t X = (uint32_t)(v[0] + (int64_t)xa * v[2]), Y = (uint32_t)(v[1] + (int64_t)xa * v[3]);
                    uint32_t dx = (uint32_t)v[2], dy = (uint32_t)v[3], mx = (uint32_t)(mw >> 3) - 1, my = (uint32_t)(mh >> 3) - 1;
                    uint32_t px = X >> 19, py = Y >> 19;
                    /* t36: the cells only marked here (a bit in rbm, 32 KB) and visited after the lines
                     * in map order. Test 32, NiGHTS' boss end: 17,800 cells a picture, prepare 21 ms
                     * (at most 36): visited in the lines' order, each cell read its map entry (a 4 MB
                     * table: rows 8 KB apart) and slot at random, cache and TLB misses each; in map order
                     * neighbouring cells share their lines */
                    uint32_t *bm = c->rbm[cn == 5];
#define MARK(cx_, cy_) do { uint32_t mc_ = (cx_) & mx; \
        bm[((cy_) & my) * (VDP2C_MAP_W / 32) + (mc_ >> 5)] |= 1u << (mc_ & 31); } while (0)
                    /* t42: a dot of every st looked at (and the last one), st dots at most one cell apart
                     * in X and in Y: the dots between are in the cells of the two, or, when both
                     * changed, in the two that share a side with each (a few marked that no dot reads) */
                    int64_t adx = v[2] < 0 ? -v[2] : v[2], ady = v[3] < 0 ? -v[3] : v[3], ad = adx > ady ? adx : ady;
                    int st = ad <= 1 << 16 ? 8 : ad <= 1 << 17 ? 4 : ad <= 1 << 18 ? 2 : 1;
                    uint32_t sdx = dx * (uint32_t)st, sdy = dy * (uint32_t)st;
                    if (xa <= xb) MARK(px, py);
                    for (int x = xa; x < xb;) {
                        if (xb - x >= st) { x += st; X += sdx; Y += sdy; }
                        else { X += dx * (uint32_t)(xb - x); Y += dy * (uint32_t)(xb - x); x = xb; }
                        uint32_t ux = X >> 19, uy = Y >> 19;
                        if (ux == px && uy == py) continue;
                        MARK(ux, uy);
                        if (ux != px && uy != py && st > 1) { MARK(px, uy); MARK(ux, py); }
                        px = ux;
                        py = uy;
                    }
#undef MARK
                }
                put16(b, (uint32_t)xa, (uint32_t)xb);
                continue;
            }
            /* the line's first map cell column and the dot in it, its map cell row and dot row (bytes: the
             * map is at most 256 cells wide and high here) */
            b[0] = (uint8_t)(XI >> 3); b[1] = (uint8_t)(XI & 7);
            b[2] = (uint8_t)(YI >> 3); b[3] = (uint8_t)(YI & 7);
            /* the run of cells of map row YI >> 3 that dots 0 .. w-1 read (fewer than a row holds) */
            int cy = (int)(YI >> 3), c0 = (int)(XI >> 3), c1 = (int)((XI + (uint32_t)w - 1) >> 3);
            if (zoom[n]) {                                 /* t42: up to the whole row */
                c1 = (int)((XI + (((uint32_t)xf + (uint32_t)(w - 1) * (uint32_t)zx) >> 8)) >> 3);
                if (c1 - c0 >= c->lay[cn].mcw) { c0 = 0; c1 = c->lay[cn].mcw - 1; }
            }
            if (cy != last_cy[cn] || c0 != last_c0[cn] || c1 != last_c1[cn]) {
                last_cy[cn] = cy; last_c0[cn] = c0; last_c1[cn] = c1;
                uint32_t mask = (uint32_t)c->lay[cn].mcw - 1;
                int empty = 1;
                for (int k = c0; k <= c1;) {            /* t42: by groups of 32 */
                    uint32_t cx = (uint32_t)k & mask, i = cx & 31;
                    int n1 = 32 - (int)i;
                    if (n1 > c1 - k + 1) n1 = c1 - k + 1;
                    uint32_t m = (n1 == 32 ? ~0u : (1u << n1) - 1) << i;
                    int g = visit_group(c, cn, l, cx - i, (uint32_t)cy, m);
                    if (g < 0) return give_up(pic, c, VDP2C_WHY_ATLAS);
                    if (c->gne[g] & m) empty = 0;
                    k += n1;
                }
                last_empty[cn] = empty;
            }
            if (n < 4) {
                le[n][y] = (uint8_t)last_empty[n];
                if (!last_empty[n]) all_empty[n] = 0;
            }
        }
    }
    for (int sl = 4; rgen && sl <= (split ? 5 : 4); sl++) {
        /* t36: RBG0's cells the lines marked, by map row and column (each bit cleared as it is visited);
         * t41: slot 5's too (above the split) */
        uint64_t tv = host_time_us();
        const Lay *ly = &c->lay[sl];
        int wpr = (ly->mcw + 31) >> 5;
        for (int cy = 0; cy < ly->mch; cy++) {
            uint32_t *wd = c->rbm[sl == 5] + (size_t)cy * (VDP2C_MAP_W / 32);
            for (int k = 0; k < wpr; k++) {
                uint32_t b = wd[k];
                if (!b) continue;
                wd[k] = 0;
                c->st.rot_steps += (unsigned)__builtin_popcount(b);
                if (visit_group(c, sl, &L[sl], (uint32_t)k * 32, (uint32_t)cy, b) < 0) return give_up(pic, c, VDP2C_WHY_ATLAS);
            }
        }
        if (sl == (split ? 5 : 4)) c->rbm_dirty = 0;
        c->st.rot_visit_us += host_time_us() - tv;
    }
#ifndef __vita__
    {   /* EMPTY_STAT (host, t29): how often a picture has a layer that is empty on every line (its
         * position could leave the program) and windows with no dot inside on any line */
        static int on = -1;
        static unsigned pics, with_empty, by_layer[NL], winused, winnone, npos[6];
        if (on < 0) on = getenv("EMPTY_STAT") != NULL;
        if (on && ncell && !rgen) {
            pics++;
            int any = 0, real = 0;
            for (int i = 0; i < nact; i++) {
                int n = act[i];
                if (n < 4 && all_empty[n]) { any = 1; by_layer[n]++; } else real++;
            }
            with_empty += any;
            npos[real < 6 ? real : 5]++;
            int uses = (F->wctl[5] & 0x0A) != 0;
            for (int i = 0; i < nact; i++) uses |= (F->wctl[act[i]] & 0x0A) != 0;
            winused += uses;
            winnone += uses && !win_any;
            if (pics % 250 == 0)
                rt_log("EMPTY_STAT: %u pictures (cells): %u with a layer empty on every line (NBG0 %u NBG1 %u NBG2 %u NBG3 %u); "
                       "positions really used 1:%u 2:%u 3:%u 4:%u 5:%u; windows used %u, of them %u with no dot inside",
                       pics, with_empty, by_layer[0], by_layer[1], by_layer[2], by_layer[3], npos[1], npos[2], npos[3], npos[4],
                       npos[5], winused, winnone);
        }
    }
#endif

    /* t29: positions the programs need not walk (their cost follows the positions compiled: 5 with
     * windows 428 instructions, 4 351; test 24's walk 10.5-12.5 ms of the GPU's ~34 per picture).
     * (1) No window has a dot inside on any line (host EMPTY_STAT: every picture of NiGHTS' play that
     * had windows, the game's "(0, 0)" windows): every window test answers the same for every dot, so a
     * layer shows wherever it has a dot (its window is left out) or nowhere (it is left out). (2) A
     * cells NBG empty on every line (the map cells its lines read have no opaque dot; NiGHTS' NBG2 in
     * most pictures of play) shows nowhere: left out. The positions after one left out move up (their
     * order stays the priority order); column 28 gets the empty lines of the positions as they end up.
     * Exact: the host's VDP2C_CHECK compares every picture with vdp2_render.c's planes */
    int fold = !win_any;
    {
        int k = 0;
        for (int i = 0; i < nact; i++) {
            int n = act[i], keep = !all_empty[n];
            if (keep && fold && (F->wctl[n] & 0x0A)) {
                float q[4], wp;
                vdp2_gpu_win_decode(F->wctl[n], q, &wp);
                keep = wp + (1.0f - 2.0f * wp) * q[0] * q[2] > 0.5f;
            }
            if (keep) act[k++] = n;
        }
        if (k < nact) c->st.dropped += (unsigned)(nact - k);
        nact = k;
    }
    for (int y = 0; y < h; y++) {
        uint8_t *row = line + (size_t)y * VDP2C_LINE_W * 4;
        for (int i = 0; i < nact && i < 4; i++)
            if (act[i] < 4 && !L[act[i]].bitmap && le[act[i]][y]) row[4 * 28 + i] = 255;
    }

    /* the map set: the last one when no entry changed since it was written, else the one used
     * longest ago, brought up to date */
    if (ncell) {
        int sidx = c->last_set;
        if (sidx >= 0 && c->stamp_changed <= c->set[sidx].stamp) {
            c->st.reused++;
        } else {
            sidx = 0;
            for (int k = 1; k < VDP2C_NMAP; k++)
                if (!c->set[k].ever || (c->set[sidx].ever && c->set[k].used < c->set[sidx].used)) sidx = k;
            if (c->set[sidx].ever && present - c->set[sidx].used < VDP2C_AGE) {
                c->st.waits++;
                if (c->cfg.gpu_wait) c->cfg.gpu_wait();
            }
            uint32_t since = c->set[sidx].stamp;
            for (int r = 0; r < VDP2C_MAP_H; r++)
                if (c->row_stamp[r] > since) {
                    /* t42: only the groups of 32 entries with a change since */
                    const uint32_t *src = c->mtex + (size_t)r * VDP2C_MAP_W;
                    const uint32_t *gs = c->gst + (size_t)r * (VDP2C_MAP_W / 32), ry = tex_spread((uint32_t)r);
                    uint32_t *m = c->cfg.map[sidx];
                    for (uint32_t x0 = 0; x0 < VDP2C_MAP_W; x0 += 32) {
                        if (gs[x0 >> 5] <= since) continue;
                        if (c->cfg.swizzled) for (uint32_t x = x0; x < x0 + 32; x++) m[(tex_spread(x) << 1) | ry] = src[x];
                        else memcpy(m + (size_t)r * VDP2C_MAP_W + x0, src + x0, 32 * 4);
                    }
                    c->st.rows++;
                }
            c->set[sidx].stamp = c->stamp;
            c->set[sidx].ever = 1;
        }
        c->set[sidx].used = present;
        c->last_set = sidx;
        pic->map_set = sidx;
    }

    /* the uniforms */
    pic->bitmaps = nbmp > 0;
    for (int i = 0; i < nact; i++) {
        int n = act[i];
        const Vdp2Layer *l = &L[n];
        float kind = l->bitmap ? (l->colors == 32768 ? 4.0f : 3.0f) : n == 4 && rgen ? 2.0f : 1.0f;
        set4(pic->u[VDP2C_U_A + i], kind, ((float)(3 + 5 * n) + 0.5f) / VDP2C_LINE_W, (float)(l->prio + 8 * l->cc_en + 16 * n),
             (float)l->prio);
        if (l->bitmap) {
            float size = (float)(l->bmw * l->bmh);
            set4(pic->u[VDP2C_U_B + i], (float)l->bmw, (float)((l->bmaddr & 0x7FFFF) >> 2), size, 1.0f / size);
            /* x: TPON (t29, "vdp2 bitmaps"' vc_bmp: a dot with its MSB clear is a colour then, as in
             * Christmas NiGHTS' "Christmas Presents"; it was transparent until t28) */
            set4(pic->u[VDP2C_U_C + i], (float)l->tp, 0.0f, 0.0f, (float)l->cc_en);
        } else {
            const Lay *ly = &c->lay[n];
            set4(pic->u[VDP2C_U_B + i], (float)ly->mcw, (float)zoom[n], ((float)ly->ox + 0.5f) / VDP2C_MAP_W, (float)l->tp);
            set4(pic->u[VDP2C_U_C + i], 0.0f, 1.0f / (float)ly->mcw, ((float)ly->oy + 0.5f) / VDP2C_MAP_H, (float)l->cc_en);
        }
        float p;
        vdp2_gpu_win_decode(fold ? 0u : F->wctl[n], pic->u[VDP2C_U_W + i], &p);   /* t29: folded: none */
        float *o = pic->u[VDP2C_U_O + i];
        if (l->coff_en) set4(o, (float)F->coff[l->coff_sel][0], (float)F->coff[l->coff_sel][1], (float)F->coff[l->coff_sel][2], p);
        else set4(o, 0.0f, 0.0f, 0.0f, p);
    }
    float p;
    vdp2_gpu_win_decode(F->wctl[5], pic->u[VDP2C_U_SPRW], &p);
    /* t29, windows folded (above): the sprite's window shows it everywhere (none) or nowhere (no
     * frame-buffer dot: u_g0.y = 0, as without sprites) */
    int spr_off = 0;
    if (fold && (F->wctl[5] & 0x0A)) {
        spr_off = p + (1.0f - 2.0f * p) * pic->u[VDP2C_U_SPRW][0] * pic->u[VDP2C_U_SPRW][2] < 0.5f;
        vdp2_gpu_win_decode(0u, pic->u[VDP2C_U_SPRW], &p);
    }
    /* T2 is the back screen everywhere without a layer that has colour calculation; the windows are
     * read only when a layer or the sprite uses one */
    int anycc = 0, anywin = (F->wctl[5] & 0x0A) != 0;
    for (int i = 0; i < nact; i++) {
        anycc |= L[act[i]].cc_en;
        anywin |= (F->wctl[act[i]] & 0x0A) != 0;
    }
    if (split) anycc |= L[5].cc_en;                  /* t41: one program for both parts */
    if (fold) anywin = 0;
    set4(pic->u[VDP2C_U_G0], 0.0f, F->no_sprites || spr_off ? 0.0f : F->spr_half ? 1024.0f : 512.0f, p, anycc ? 1.0f : 0.0f);
    if (rgen) {
        float mx = (float)(L[4].mapmw + 1), my = (float)(L[4].mapmh + 1);
        set4(pic->u[VDP2C_U_G1], 1.0f, ((float)(3 + 5 * 4) + 0.5f) / VDP2C_LINE_W, mx, 1.0f / mx);
        set4(pic->u[VDP2C_U_G2], my, 1.0f / my, 0.0f, 0.0f);
    }
    pic->u[VDP2C_U_G2][2] = anywin ? 1.0f : 0.0f;
    if (split) {
        /* t41: the lines above the split: the same uniforms but RBG0's, from slot 5 (its layer as the
         * picture started, its map region) */
        memcpy(pic->u2, pic->u, sizeof pic->u2);
        const Vdp2Layer *l = &L[5];
        const Lay *ly = &c->lay[5];
        for (int i = 0; i < nact; i++) {
            if (act[i] != 4) continue;
            set4(pic->u2[VDP2C_U_A + i], rgen ? 2.0f : 1.0f, ((float)(3 + 5 * 4) + 0.5f) / VDP2C_LINE_W,
                 (float)(l->prio + 8 * l->cc_en + 16 * 4), (float)l->prio);
            set4(pic->u2[VDP2C_U_B + i], (float)ly->mcw, 0.0f, ((float)ly->ox + 0.5f) / VDP2C_MAP_W, (float)l->tp);
            set4(pic->u2[VDP2C_U_C + i], 0.0f, 0.0f, ((float)ly->oy + 0.5f) / VDP2C_MAP_H, (float)l->cc_en);
            float *o = pic->u2[VDP2C_U_O + i], wp = o[3];
            if (l->coff_en) set4(o, (float)F->coff[l->coff_sel][0], (float)F->coff[l->coff_sel][1], (float)F->coff[l->coff_sel][2], wp);
            else set4(o, 0.0f, 0.0f, 0.0f, wp);
        }
        if (rgen) {
            float mx = (float)(l->mapmw + 1), my = (float)(l->mapmh + 1);
            set4(pic->u2[VDP2C_U_G1], 1.0f, ((float)(3 + 5 * 4) + 0.5f) / VDP2C_LINE_W, mx, 1.0f / mx);
            pic->u2[VDP2C_U_G2][0] = my;
            pic->u2[VDP2C_U_G2][1] = 1.0f / my;
        }
        c->st.split_pics++;
    }
    if (c->pic_slots > c->st.pic_slots_max) c->st.pic_slots_max = c->pic_slots;
    c->st.pics++;
    c->st.zoom_pics += (unsigned)pic->zoom;
    c->st.rot_pics += (unsigned)rgen;
    return 1;
}

/* ---- host stress checks ----------------------------------------------------------------------- */
void vdp2c_stress(Vdp2Cache *c, uint32_t seed, int n)
{
    uint32_t r = seed ? seed : 1u;
    /* t42: a slot or an entry is changed here behind the groups' back: half the calls drop them all
     * (every cell checked by itself), the others only those that hold what was changed */
    static uint8_t hit[VDP2C_ATLAS_W / 8 * (VDP2C_ATLAS_H / 8)];
    int all = r & 2;
    if (all) grp_drop_all(c);
    memset(hit, 0, sizeof hit);
    for (int k = 0; k < n; k++) {
        r ^= r << 13; r ^= r >> 17; r ^= r << 5;
        if (r & 1) {
            int id = (int)((r >> 1) % (uint32_t)c->nslot);
            Slot *sl = &c->slot[id];
            if (sl->state == S_LIVE) {
                hit[id] = 1;
                unlink_slot(c, id);        /* as if its character had changed */
                sl->state = S_STALE;
                c->st.live--;
            }
        } else {
            uint32_t t = (r >> 1) % ((uint32_t)VDP2C_MAP_W * VDP2C_MAP_H);
            grp_drop(c, (int)(t >> 5));
            c->me[t].ep = 0;               /* an entry forgotten */
        }
    }
    for (int g = 0; g < NGRP; g++)
        for (uint32_t m = c->gok[g]; m; m &= m - 1)
            if (hit[c->mslot[g * 32 + __builtin_ctz(m)]]) { grp_drop(c, g); break; }
}
