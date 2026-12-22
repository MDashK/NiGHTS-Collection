/* Phase 6: the interface between the Saturn model (game thread) and a GPU renderer (video thread).
 *
 * VDP1: instead of rasterizing the command list into the frame buffer, vdp1.c records it as a list
 * of Vdp1Cmd (geometry, modes, clipping as they were when the command was read) plus the decoded
 * texels the commands use, and queues it. Erases and the VBlank picture are queued in the same
 * order, so the consumer (vita/gpu.c, or the host's software replay used for checks) sees exactly
 * the sequence the console would: erase, draw, picture, erase, ...
 * The registers the CPU reads back (EDSR, LOPR, COPR) and the sprite-end interrupt stay immediate:
 * the list is walked at once on the game thread, only the drawing is deferred.
 *
 * VDP2: the backgrounds are composed on the CPU without the sprite layer into two planes (T1, T2,
 * see vdp2_render_begin_split); the sprite layer is merged in afterwards (vdp2_merge_ref on the
 * host, a fragment shader on the Vita). The result must equal vdp2_render_snapshot bit for bit.
 */
#ifndef GPU_IFACE_H
#define GPU_IFACE_H
#include <stdint.h>

struct Vdp2Snapshot;      /* saturn.h; declared here so that this header can be included first */

/* ---- VDP1 command lists ------------------------------------------------------------------------ */
enum { VDP1_QUAD = 0, VDP1_POLY = 1, VDP1_LINE = 2 };

typedef struct Vdp1Cmd {
    int16_t x[4], y[4];   /* A B C D in frame-buffer pixels, local coordinates already added. The
                           * software renderer draws the quad as lines from edge A-D to edge B-C,
                           * endpoints included: vertices are pixel centres and the corner pixels
                           * are covered. Normal / scaled sprites are given as their four corners
                           * (A top-left, B top-right, C bottom-right, D bottom-left; inclusive).
                           * VDP1_LINE: from A to B (polylines are recorded as 4 lines). */
    uint8_t kind;         /* VDP1_QUAD (textured), VDP1_POLY (colour = colr), VDP1_LINE (colour = colr) */
    uint8_t flip;         /* bit 0: horizontal, bit 1: vertical (texture direction; texels are stored unflipped) */
    uint16_t pmod, colr;  /* as in the command table (PMOD: bits 0-2 colour calculation, 2 = Gouraud
                           * bit, 6 SPD, 7 ECD, 8 mesh, 9-10 user clip mode/enable, 15 MON) */
    uint16_t tw, th;      /* texture size in texels (VDP1_QUAD) */
    uint32_t tex;         /* VDP1_QUAD: index of the first texel in Vdp1List.texels (tw * th, row-major): the same
                           * in every list for a texture kept in the arena */
    uint16_t gour[4];     /* Gouraud colours of A B C D (raw RGB words) when pmod & 4 */
    int16_t sclip[2];     /* system clipping: x2, y2 (inclusive, the area starts at 0,0) */
    int16_t uclip[4];     /* user clipping: x1, y1, x2, y2 (inclusive) */
} Vdp1Cmd;

/* A texel: bits 0-15 the 16-bit word the VDP1 would write before colour calculation (colour bank or
 * look-up table already applied, as vdp1.c's texel() returns it), bit 16 set = draw this texel
 * (clear: transparent dot, end code, or from the row's second end code on, see vdp1.c's texel()).
 * Bits 17-31 zero.
 * In memory (little-endian) that is RGBA8 with R = low byte, G = high byte, B = 1 when drawn. */
/* The content hash of a decoded texture (w x h texels): vdp1.c stores it in the two words that follow
 * the texture's texels (the game thread decodes them anyway), and gpu.c's texture cache (tex_cache=1)
 * reads it there instead of hashing every texel on the video thread. */
#define VDP1_TEX_HASH_WORDS 2
static inline void vdp1_tex_hash(const uint32_t *t, int w, int h, uint32_t *ph1, uint32_t *ph2)
{
    uint32_t h1 = 2166136261u, h2 = 0x9E3779B9u ^ (uint32_t)(w * 4099 + h);
    for (int q = 0; q < w * h; q++) {
        h1 = (h1 ^ t[q]) * 16777619u;
        h2 = ((h2 << 5) | (h2 >> 27)) ^ (t[q] * 0x85EBCA6Bu);
    }
    *ph1 = h1;
    *ph2 = h2;
}

typedef struct Vdp1List {
    int buf;              /* the frame buffer drawn into: 0 or 1 (vdp1_cpu_fb when drawing started) */
    int ncmd, cap_cmd;
    Vdp1Cmd *cmd;
    int ntex;             /* words of texels[] this list uses (each different texture once, its hash words too) */
    int cap_tex;          /* texels[] ends here: every Vdp1Cmd.tex + tw * th is below */
    uint32_t *texels;     /* t43: the arena shared by all the lists (vdp1.c: a texture decoded once stays there
                           * for the next lists), not this list's own: vdp1_list_pack copies a list whole */
    int overflow;         /* commands dropped because cmd[] or texels[] was full */
    uint32_t serial;      /* t43: the list's number (vq_list_get): what the arena may write over (vq_done_before) */
} Vdp1List;

/* a list's commands into cmd[l->ncmd] and the texels they use into tex[l->ntex], the commands' tex
 * then counting from tex[0]; returns the words written (at most l->ntex). One thread at a time */
int vdp1_list_pack(const Vdp1List *l, Vdp1Cmd *cmd, uint32_t *tex);

/* ---- the queue (game thread -> renderer) ------------------------------------------------------- */
enum { VQ_DRAW = 1, VQ_ERASE = 2, VQ_FRAME = 3 };

typedef struct VqEvent {
    int type;
    int buf;              /* VQ_DRAW / VQ_ERASE: the frame buffer; VQ_FRAME: the buffer on display */
    Vdp1List *list;       /* VQ_DRAW */
    int x1, y1, x2, y2;   /* VQ_ERASE: x in [x1, x2), y in [y1, y2) */
    uint16_t word;        /* VQ_ERASE: the erase word (EWDR) */
    void *user;           /* VQ_FRAME: what the host gave vq_push_frame (its VDP2 snapshot) */
    int keep;             /* VQ_FRAME: shown even when newer pictures are queued (t43; else then skipped) */
} VqEvent;

/* 0: software VDP1 (default, the host build); 1: lists go to the queue, nothing is rasterized on
 * the CPU; 2: both (check mode: the frame buffers are drawn in software too). Set before rt_init. */
extern int vdp1_gpu;

void vq_push_frame(int display_buf, void *user);   /* game thread, at VBlank-in */
void vq_push_frame_keep(int display_buf, void *user, int keep);
int vq_pop(VqEvent *e, int wait_us);               /* consumer: 1 = an event (wait_us < 0: wait forever) */
void vq_done(VqEvent *e);                          /* consumer: a VQ_DRAW's list may be reused */
int vq_pending_frames(void);                       /* VQ_FRAME events queued and not popped yet */
/* consumer: copies of the events queued now (not popped), oldest first, at most max (a peeked
 * VQ_DRAW is still queued: it is given back with vq_done only after vq_pop) */
int vq_peek(VqEvent *out, int max);

/* ---- VDP2 without the sprite layer --------------------------------------------------------------- */
/* Per pixel of the picture (w x h, the VDP2's resolution), two words:
 *   T1: the top background dot: bits 0-23 colour (as vdp2_render's output: 0xBBGGRR, colour offset
 *       of its layer already applied), bits 24-26 its priority (0 = the back screen), bit 27 its
 *       colour calculation enable, bits 28-30 the layer (0-3 NBG0-3, 4 RBG0, 5 back screen).
 *   T2: the next background dot under it (or the back screen): bits 0-23 colour (offset applied),
 *       bits 24-26 priority; bit 31 = the sprite layer's own window lets the sprite show here.
 * When the display is off, MergeParams.display_on = 0 and the planes are not written. */
typedef struct MergeParams {
    int w, h, hires, display_on;
    int spr_half;                    /* hi-res picture (640 / 704 dots) with the VDP1 frame buffer at 16 bits a
                                      * dot (512 wide): each frame-buffer dot is two dots of the picture */
    int ws;                          /* widescreen: the margin each side (0: a 4:3 picture) */
    int sptype, spclmd;              /* SPCTL type and colour mode (MSB set = RGB when spclmd) */
    uint8_t sp_prio[8];              /* priority of each sprite priority-bits value (PRISA-PRISD) */
    uint8_t sp_ratio[8];             /* ratio of each colour-calc-bits value (CCRSA-CCRSD) */
    uint8_t layer_ratio[6];          /* colour-calculation ratio of each background layer (T1 bits 28-30) */
    int sp_cc_en;                    /* sprite colour calculation (CCCTL bit 6) */
    int sp_cc_cond, sp_cc_num;       /* SPCTL SPCCCS / SPCCN: the sprite dots it applies to (vdp2_sprite_cc):
                                      * priority <= num (0), == num (1), >= num (2), MSB set (3) */
    int sp_coff;                     /* sprite colour offset: 0 none, 1 offset A, 2 offset B */
    int16_t coff[2][3];              /* colour offsets A and B (R, G, B, -256..255) */
    int add_mode;                    /* CCCTL bit 8: add instead of ratio */
    int rgb_sprite_prio;             /* priority of RGB sprite dots (PRISA bits 0-2) */
    uint32_t cram[4096];             /* indexed by the sprite dot code dc alone (0..0x7FF, after the sptype
                                      * mask): cram[dc] = cram_color(dc + colour RAM offset), i.e. the
                                      * offset (SPCAOS) is folded in here; entries past 0x7FF unused */
} MergeParams;

/* the same compositor, writing T1 / T2 instead of a picture; then vdp2_render_part as usual */
void vdp2_render_begin_split(const struct Vdp2Snapshot *s, uint32_t *t1, uint32_t *t2, MergeParams *mp);

/* the sprite merge on the CPU: fb = the VDP1 frame buffer on display (512 x 256 big-endian words);
 * out = the picture, equal to vdp2_render_snapshot's */
void vdp2_merge_ref(const MergeParams *mp, const uint32_t *t1, const uint32_t *t2, const uint8_t *fb, uint32_t *out);

/* whether a sprite dot of priority pri (word sp) takes part in the sprite colour calculation under
 * SPCTL's condition cond / num (MergeParams.sp_cc_cond / sp_cc_num) */
int vdp2_sprite_cc(int cond, int num, int pri, uint32_t sp);

#endif
