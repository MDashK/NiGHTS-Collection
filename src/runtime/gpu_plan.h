/* Phase 6: how the GPU renderer (vita/gpu.c) draws the commands of a VDP1 list. Shared with the
 * host build, which runs the same plan over the recorded lists to tell what a frame costs on the
 * Vita.
 *
 * Shadow, half-transparency and MON need the word already in the frame buffer.
 *
 * Fast mode (gpu_plan_cmds(..., 0)): the GPU's own blending does it (gpu.h's target encoding keeps
 * the MSB in the alpha channel): no command reads the target, nothing is copied. Commands are drawn
 * in order; one draw call holds a run of commands with the same blend state (gpu_cmd_blend).
 *
 * Exact mode (gpu_plan_cmds(..., 1), gpu_plan_list): the shader computes the word itself from the
 * destination word, read from a copy of the target (the target cannot be read while it is drawn
 * into). A copy costs two scenes (bind the copy's target, bind the frame buffer again), each
 * loading and storing a whole target, so it is made only when the copy no longer holds what such a
 * command would read there: when its box overlaps the box of a command drawn since the last copy
 * (any command, normal ones too: the GPU draws the commands of a batch in order, so only the copy
 * can be stale). The copy is a rectangle: the union of the boxes of the commands that read it
 * before the next copy (nothing in those boxes changed between the copy and their command, so
 * copying them early is the same). */
#ifndef GPU_PLAN_H
#define GPU_PLAN_H
#include "gpu_iface.h"

typedef struct { int x0, y0, x1, y1; } GpuBox;          /* pixel edges: [x0, x1) x [y0, y1) */

/* the fast mode's blend states (gpu.c sets the GL state of each) */
enum { GPU_BLEND_NONE = 0, GPU_BLEND_HALF = 1, GPU_BLEND_SHADOW = 2, GPU_BLEND_MON = 3 };

typedef struct {
    GpuBox box;           /* what the command is drawn as (valid when draw) */
    GpuBox rect;          /* copy: the rectangle to copy (the boxes of the commands it serves) */
    uint8_t draw;         /* the command draws something */
    uint8_t dst;          /* exact mode: it reads the destination word (from the copy) */
    uint8_t copy;         /* exact mode: make the copy again before drawing it */
    uint8_t blend;        /* fast mode: its blend state (GPU_BLEND_*) */
} GpuPlanCmd;

#define GPU_PLAN_SCAN 1024   /* boxes compared per reading command at most (more: a copy, to be safe) */

/* the rectangle a command is drawn as: its bounding box, clipped to the frame buffer, the system
 * clipping and an inside user clipping; 0 when that is empty (gpu.c's add_cmd uses the same) */
static inline int gpu_cmd_box(const Vdp1Cmd *c, GpuBox *b)
{
    int n = c->kind == VDP1_LINE ? 2 : 4;
    int x0 = c->x[0], x1 = c->x[0], y0 = c->y[0], y1 = c->y[0];
    for (int k = 1; k < n; k++) {
        if (c->x[k] < x0) x0 = c->x[k];
        if (c->x[k] > x1) x1 = c->x[k];
        if (c->y[k] < y0) y0 = c->y[k];
        if (c->y[k] > y1) y1 = c->y[k];
    }
    x1++;                                              /* pixel edges: [x0, x1) */
    y1++;
    int sx = c->sclip[0] > 511 ? 511 : c->sclip[0];
    int sy = c->sclip[1] > 255 ? 255 : c->sclip[1];
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > sx + 1) x1 = sx + 1;
    if (y1 > sy + 1) y1 = sy + 1;
    if ((c->pmod & 0x400) && !((c->pmod >> 9) & 1)) { /* drawn inside the user clipping only */
        if (x0 < c->uclip[0]) x0 = c->uclip[0];
        if (y0 < c->uclip[1]) y0 = c->uclip[1];
        if (x1 > c->uclip[2] + 1) x1 = c->uclip[2] + 1;
        if (y1 > c->uclip[3] + 1) y1 = c->uclip[3] + 1;
    }
    b->x0 = x0; b->y0 = y0; b->x1 = x1; b->y1 = y1;
    return x0 < x1 && y0 < y1;
}

/* MON, shadow or half-transparency: the command reads the frame buffer */
static inline int gpu_cmd_reads_dst(const Vdp1Cmd *c)
{
    int cc3 = c->pmod & 3;
    return (c->pmod & 0x8000) || cc3 == 1 || cc3 == 3;
}

/* the fast mode's blend state of a command: MON before the colour calculation, as plot() */
static inline int gpu_cmd_blend(const Vdp1Cmd *c)
{
    if (c->pmod & 0x8000) return GPU_BLEND_MON;
    switch (c->pmod & 3) {
    case 1: return GPU_BLEND_SHADOW;
    case 3: return GPU_BLEND_HALF;
    default: return GPU_BLEND_NONE;
    }
}

static inline int gpu_box_overlap(const GpuBox *a, const GpuBox *b)
{
    return a->x0 < b->x1 && b->x0 < a->x1 && a->y0 < b->y1 && b->y0 < a->y1;
}

static inline void gpu_box_add(GpuBox *a, const GpuBox *b)
{
    if (b->x0 < a->x0) a->x0 = b->x0;
    if (b->y0 < a->y0) a->y0 = b->y0;
    if (b->x1 > a->x1) a->x1 = b->x1;
    if (b->y1 > a->y1) a->y1 = b->y1;
}

/* fills p[0 .. ncmd - 1] for the exact mode (exact = 1: destination copies) or the fast mode (0:
 * none, the blend states). The copy is not kept from one list to the next (erases come between).
 * Returns the number of copies. */
static inline int gpu_plan_cmds(const Vdp1List *l, GpuPlanCmd *p, int exact)
{
    int copies = 0, last = -1, from = 0;   /* last: the command the copy was made for; from: the
                                            * first command drawn since the copy */
    GpuBox dirty = {0, 0, 0, 0};           /* union of the boxes drawn since the copy */
    int ndirty = 0;
    for (int i = 0; i < l->ncmd; i++) {
        const Vdp1Cmd *c = &l->cmd[i];
        GpuPlanCmd *q = &p[i];
        q->copy = 0;
        q->dst = 0;
        q->blend = (uint8_t)gpu_cmd_blend(c);
        q->draw = (uint8_t)(c->kind <= VDP1_LINE && gpu_cmd_box(c, &q->box));
        if (!q->draw || !exact) continue;
        if (gpu_cmd_reads_dst(c)) {
            int need = last < 0;
            if (!need && ndirty && gpu_box_overlap(&dirty, &q->box)) {
                int scanned = 0;
                for (int k = from; k < i && !need; k++) {
                    if (!p[k].draw) continue;
                    if (++scanned > GPU_PLAN_SCAN) need = 1;
                    else need = gpu_box_overlap(&p[k].box, &q->box);
                }
            }
            q->dst = 1;
            if (need) {
                q->copy = 1;
                q->rect = q->box;
                last = from = i;
                ndirty = 0;
                copies++;
            } else {
                gpu_box_add(&p[last].rect, &q->box);
            }
        }
        if (!ndirty++) dirty = q->box;
        else gpu_box_add(&dirty, &q->box);
    }
    return copies;
}

/* the exact mode's plan (the host's cost estimate calls this one) */
static inline int gpu_plan_list(const Vdp1List *l, GpuPlanCmd *p) { return gpu_plan_cmds(l, p, 1); }

/* ---- lists nobody sees (dead-list elimination: vita_main.c, the host's DEADLIST_CHECK) ----------
 * The union of the boxes a list's commands are drawn as (gpu_cmd_box): whatever either GPU mode
 * writes into the frame buffer for this list lies inside it (the fast mode cuts its polygons to
 * these boxes, the exact mode draws the boxes; destination copies go to another target). 0 when
 * the list draws nothing. */
static inline int gpu_list_box(const Vdp1List *l, GpuBox *u)
{
    int any = 0;
    for (int i = 0; i < l->ncmd; i++) {
        GpuBox b;
        if (l->cmd[i].kind > VDP1_LINE || !gpu_cmd_box(&l->cmd[i], &b)) continue;
        if (!any++) *u = b;
        else gpu_box_add(u, &b);
    }
    return any != 0;
}

/* Whether list l, just taken from the queue, will never be seen: next[0 .. n-1] are the events
 * queued after it, in order. It is dead when an erase of its buffer that covers its whole box
 * (gpu_list_box) comes before any picture that may show that buffer. The video thread skips a
 * picture when another one is queued after it (vq_pending_frames), so a picture of that buffer
 * with a later picture already in next[] is never shown; the last picture in next[] may be.
 * Everything such a list writes is erased before anything reads it: the merge reads only the
 * buffer of a shown picture; a later list's half-transparency, shadow or MON reads only the dots
 * it draws on, which the erase has reset; the CPU never reads the GPU's frame buffers in play
 * (gpu_check's comparison and diag captures read them at shown pictures only, where the shown
 * buffer is the same either way: the caller still keeps lists while a capture records). A list
 * that draws nothing is dead too (drawing it would change nothing). */
/* erase e (of list l's buffer) fills every dot l can draw (the rectangle as vdp1.c's fill_rect and
 * gpu.c's gpu_erase clamp it); a list that draws nothing is covered by any erase */
static inline int gpu_erase_covers(const VqEvent *e, const Vdp1List *l)
{
    GpuBox u;
    if (!gpu_list_box(l, &u)) return 1;
    int x1 = e->x1 < 0 ? 0 : e->x1, y1 = e->y1 < 0 ? 0 : e->y1;
    int x2 = e->x2 > 512 ? 512 : e->x2, y2 = e->y2 > 256 ? 256 : e->y2;
    return x1 <= u.x0 && y1 <= u.y0 && x2 >= u.x1 && y2 >= u.y1;
}

static inline int gpu_list_dead(const Vdp1List *l, const VqEvent *next, int n)
{
    GpuBox u;
    if (!gpu_list_box(l, &u)) return 1;
    int frames = 0;
    for (int i = 0; i < n; i++) frames += next[i].type == VQ_FRAME;
    for (int i = 0; i < n; i++) {
        const VqEvent *e = &next[i];
        if (e->type == VQ_FRAME) {
            frames--;                                  /* pictures queued after this one */
            if ((e->buf & 1) == (l->buf & 1) && (frames == 0 || e->keep)) return 0;   /* it may be shown */
        } else if (e->type == VQ_ERASE && (e->buf & 1) == (l->buf & 1)) {
            if (gpu_erase_covers(e, l)) return 1;
        }
    }
    return 0;
}

/* A list that is not dead but that no picture queued now shows: the last picture queued shows the
 * other buffer (the ones before it are skipped). Test 17: when the GPU falls behind (play: ~17 of
 * the game's 25 pictures a second shown) each skipped picture's list was drawn anyway, 1.3-1.5
 * lists per picture shown (a list is 10-16 ms of GPU). The video thread holds such a list back
 * (vdp1_hold=1, vita_main.c) and draws it before the first event that needs it: a picture it shows
 * of that buffer, another list into it, or an erase of it that does not cover the list (one that
 * does drops it: never drawn). Exact either way (host DEADLIST_CHECK). */
static inline int gpu_list_hold(const Vdp1List *l, const VqEvent *next, int n)
{
    int last = -1;
    for (int i = 0; i < n; i++)
        if (next[i].type == VQ_FRAME) {
            last = i;
            if (next[i].keep && (next[i].buf & 1) == (l->buf & 1)) return 0;   /* t43: shown whatever follows */
        }
    return last >= 0 && (next[last].buf & 1) != (l->buf & 1);
}

/* Where a frame buffer may hold anything but word 0 (the merge's no-sprite variant, gpu.c): a box
 * [x1, x2) x [y1, y2) outside which every dot is word 0 (dirty = 0: the whole buffer is word 0).
 * The renderer starts with its targets cleared to word 0 (gpu_fbz_reset). A list that draws
 * anything adds its box (gpu_list_box: everything either GPU mode writes for it lies inside); an
 * erase with another word adds its rectangle; an erase with word 0 that covers the box leaves
 * nothing (the erase clamped as gpu_erase does). The tracker follows what is drawn into the GPU's
 * target: lists the video thread skips as dead are not drawn there and not reported. */
typedef struct { int dirty, x1, y1, x2, y2; } GpuFbZero;

static inline void gpu_fbz_reset(GpuFbZero *z) { z->dirty = 0; z->x1 = z->y1 = z->x2 = z->y2 = 0; }

static inline void gpu_fbz_add(GpuFbZero *z, int x1, int y1, int x2, int y2)
{
    if (!z->dirty) {
        z->dirty = 1;
        z->x1 = x1; z->y1 = y1; z->x2 = x2; z->y2 = y2;
        return;
    }
    if (x1 < z->x1) z->x1 = x1;
    if (y1 < z->y1) z->y1 = y1;
    if (x2 > z->x2) z->x2 = x2;
    if (y2 > z->y2) z->y2 = y2;
}

static inline void gpu_fbz_erase(GpuFbZero *z, int x1, int y1, int x2, int y2, uint16_t word)
{
    if (x1 < 0) x1 = 0;
    if (y1 < 0) y1 = 0;
    if (x2 > 512) x2 = 512;
    if (y2 > 256) y2 = 256;
    if (x1 >= x2 || y1 >= y2) return;                  /* nothing erased (gpu_erase returns too) */
    if (word) gpu_fbz_add(z, x1, y1, x2, y2);
    else if (z->dirty && x1 <= z->x1 && y1 <= z->y1 && x2 >= z->x2 && y2 >= z->y2) z->dirty = 0;
}

static inline void gpu_fbz_draw(GpuFbZero *z, const Vdp1List *l)
{
    GpuBox u;
    if (gpu_list_box(l, &u)) gpu_fbz_add(z, u.x0, u.y0, u.x1, u.y1);
}

/* whether the merge of a w x h picture reads only word 0 in this buffer (it reads x < 512, y < 256) */
static inline int gpu_fbz_empty(const GpuFbZero *z, int w, int h)
{
    return !z->dirty || z->x2 <= 0 || z->y2 <= 0 || z->x1 >= (w < 512 ? w : 512) || z->y1 >= (h < 256 ? h : 256);
}

/* fast mode: the draw calls a planned list needs at least (one per run of drawn commands with one
 * blend state; gpu.c also starts a new one when its vertex arrays or the texture atlas are full) */
static inline int gpu_plan_runs(const Vdp1List *l, const GpuPlanCmd *p)
{
    int runs = 0, st = -1;
    for (int i = 0; i < l->ncmd; i++) {
        if (!p[i].draw) continue;
        if (p[i].blend != st) runs++;
        st = p[i].blend;
    }
    return runs;
}

#endif
