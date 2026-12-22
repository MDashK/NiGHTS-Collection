/* Diagnostic captures (development aid): everything one picture was made from, and what each
 * renderer made of it, written to a folder, so that a picture seen on the Vita can be drawn again
 * on the host (nights_host replay, src/host/diag_replay.c) and compared word for word.
 *
 * A capture folder (binary words are little-endian, as both platforms hold them in memory):
 *   snapshot.bin       DiagHeader + the Vdp2Snapshot the picture was made from (reg, vram, cram, fb)
 *   vdp1.bin           the two VDP1 frame buffers when recording started (DIAG_REC_PICTURES earlier) and
 *                      every erase / command list drawn since, in queue order: replaying the events
 *                      of the displayed buffer in software gives its contents (vdp1_replay_list).
 *                      When the recording is full, its oldest events are drawn in software into
 *                      those start buffers and dropped (DiagRec.folded): it keeps the newest ones
 *   cpu_fb.bin         the VDP1 frame buffer the CPU pictures below were merged with (512 x 256
 *                      big-endian words; which one: DiagHeader.fb_source)
 *   cpu_full.bin/.ppm  vdp2_render_snapshot of the snapshot with cpu_fb
 *   cpu_split1_t1.bin / _t2.bin / .ppm      vdp2_render_begin_split drawn by one worker; the PPM is
 *                      vdp2_merge_ref of them with cpu_fb
 *   cpu_splitband_*    the same drawn in bands by the platform's workers (the Vita: its helpers)
 *   shown_planes.bin   T1 / T2 the shown picture was merged from (704 x 512 words: T1 rows 0 ..,
 *                      T2 rows 256 ..; the Vita: the GPU's planes, or the CPU path's)
 *   shown_fb.bin       the VDP1 frame buffer the shown picture was merged with (the Vita: read
 *                      back from the GPU, top-left sub-pixel at polygon_scale 2)
 *   shown.bin/.ppm     the picture shown (the Vita: merged again by the GPU at scale 1)
 *   screen.ppm         the Vita only: the display's frame buffer (960 x 544) a little after the
 *                      capture's present: the picture as the player saw it (or the one before)
 *   prep_line.bin, prep_pic.bin   vdp2_gpu_prepare's line table and uniforms (DiagHeader.prep_ok)
 *   cache_line.bin, cache_pic.bin   the Vita, a picture drawn from the cell cache (DiagHeader.from_cache):
 *                      the cache programs' line table (VDP2C_LINE_W x h words) and Vdp2CPic (its map set
 *                      and uniforms) as vdp2c_prepare made them (not read by the replay)
 *   params.txt         the compositor's state of the picture: registers, layers, merge parameters,
 *                      rotation parameters A / B, every line's scroll / rotation / window / back set-up
 *                      (the same text on both platforms for the same snapshot: diff them)
 *   info.txt           settings, timings and the comparisons made on the platform itself
 */
#ifndef DIAG_H
#define DIAG_H
#include <stddef.h>
#include <stdint.h>

#include "saturn.h"
#include "vdp2_gpu.h"

#define DIAG_VERSION 1
/* the recording's room (a build may lower them to test diag_rec_event's folding) */
#ifndef DIAG_MAX_EVENTS
#define DIAG_MAX_EVENTS 48
#endif
#ifndef DIAG_MAX_CMDS
#define DIAG_MAX_CMDS 4096        /* the host saw at most 591 commands in a list */
#endif
#ifndef DIAG_MAX_TEXELS
#define DIAG_MAX_TEXELS (1 << 19) /* and 263,280 texels (in gameplay a list often has 190,000) */
#endif
#define DIAG_REC_PICTURES 3       /* VDP1 events are recorded over the pictures before the capture: the
                                   * displayed buffer's erase and lists are then in vdp1.bin (the games
                                   * draw at 25 or 50 fps) */
#define DIAG_PW 704               /* the plane / picture buffers: 704 x 256 words */
#define DIAG_PH 256

/* the head of snapshot.bin: 32-bit fields only (no padding on either platform) */
typedef struct DiagHeader {
    char magic[8];                /* "NVDIAG\0\0" */
    uint32_t version, header_bytes;
    uint32_t reg_bytes, vram_bytes, cram_bytes, fb_bytes;
    char game[8];
    int32_t platform;             /* 1 Vita (ARM), 2 host */
    int32_t picture;              /* pictures shown so far (the Vita's video thread / the host's frame) */
    int32_t frame;                /* rt_frame_count() */
    int32_t display_buf;          /* the VDP1 buffer on display (VQ_FRAME's buf) */
    int32_t vdp2_gpu, vdp1_exact, polygon_scale, helpers, gpu_check;   /* the settings (-1: n/a) */
    int32_t on_gpu;               /* the shown picture's backgrounds were drawn by the GPU */
    int32_t fb_source;            /* cpu_fb: 1 vdp1.bin replayed, 2 shown_fb (recording incomplete), 3 the snapshot's */
    int32_t rec_events, rec_lost; /* vdp1.bin: events recorded, events that did not fit */
    int32_t prep_ok;              /* vdp2_gpu_prepare returned 1 */
    int32_t sizeof_long, char_signed;
    int32_t shown_w, shown_h;     /* shown.bin's size */
    int32_t rec_folded;           /* vdp1.bin: the oldest events drawn into its start buffers (0 in older captures) */
    int32_t from_cache;           /* the Vita: the backgrounds drawn from the cell cache (vdp2_gpu=2; prep_* are then
                                   * diag's own passes L / C preparation; 0 in older captures) */
    int32_t reserved[3];
} DiagHeader;

/* ---- VDP1 recording (vdp1.bin) ----------------------------------------------------------------- */
typedef struct DiagEvent {
    int32_t type, buf, x1, y1, x2, y2, word;    /* VQ_ERASE / VQ_DRAW (gpu_iface.h) */
    int32_t ncmd, ntex, overflow;               /* VQ_DRAW: the list */
    int32_t cmd0, tex0;                         /* where its commands / texels are in DiagRec */
} DiagEvent;

typedef struct DiagRec {
    int on;                       /* recording */
    int nev, ncmd, ntex, lost;
    int lost_mask;                /* bit b: an event of frame buffer b did not fit (its replay is incomplete) */
    int folded;                   /* events drawn into fb0 to make room (diag_rec_event) */
    uint8_t *fb0[2];              /* both frame buffers when recording started (0x40000 bytes each) */
    DiagEvent ev[DIAG_MAX_EVENTS];
    Vdp1Cmd *cmd;                 /* DIAG_MAX_CMDS */
    uint32_t *tex;                /* DIAG_MAX_TEXELS */
} DiagRec;

/* recording starts: the caller has filled fb0[0] / fb0[1] with the buffers as they are now */
void diag_rec_start(DiagRec *r);
/* a VQ_ERASE / VQ_DRAW the renderer has just drawn (before vq_done: the list is copied). When it
 * does not fit, the oldest events are drawn into fb0 by the software renderer and dropped until it
 * does (a slow video thread gets several game frames of lists per picture: in gameplay a list can
 * hold 260,000 texels); only a list larger than the whole recording is lost */
void diag_rec_event(DiagRec *r, const VqEvent *e);
/* frame buffer buf in software: fb0[buf] and every recorded event of buf. 1, or 0 when events were lost */
int diag_rec_replay(const DiagRec *r, int buf, uint8_t *fb);
int diag_rec_write(const DiagRec *r, const char *path);
int diag_rec_read(DiagRec *r, const char *path);   /* r allocated by diag_alloc */

/* ---- a capture ----------------------------------------------------------------------------------- */
typedef struct DiagBufs {
    Vdp2Snapshot *snap;           /* the snapshot with cpu_fb */
    uint8_t *cpu_fb;              /* 0x40000 bytes */
    uint8_t *shown_fb;            /* platform: the shown picture's frame buffer */
    uint32_t *shown;              /* platform: the shown picture, shown_w x shown_h (DIAG_PW x DIAG_PH words) */
    int shown_w, shown_h;
    uint32_t *planes;             /* platform: its T1 / T2, DIAG_PW x 512 words */
    uint32_t *full, *t1, *t2, *bt1, *bt2, *tmp;   /* DIAG_PW x DIAG_PH words each */
    uint8_t *line;                /* VDP2G_LINE_W x VDP2G_LINE_H x 4: the GPU preparation's line table */
    uint32_t *cram;               /* 2048 */
    Vdp2GpuPic *pic;
    int prep_have;                /* platform: line / pic hold this picture's preparation (else made here) */
    MergeParams *mp, *bmp;
} DiagBufs;

/* every buffer allocated once (DiagRec too, when r is not NULL): 0, or -1 when memory ran out */
int diag_alloc(DiagBufs *b, DiagRec *r);

/* The platform's band composition: s split into t1 / t2 the way its normal path draws a picture
 * (several workers); returns when every band is drawn and no worker writes them any more. */
typedef void (*DiagBandFn)(const Vdp2Snapshot *s, uint32_t *t1, uint32_t *t2, MergeParams *mp);

/* Fills the header's magic, version, sizes and the platform's type facts (the caller sets the rest). */
void diag_header_init(DiagHeader *h, const char *game, int platform);

/* Writes the capture folder dir (existing): s = the snapshot the picture was made from, rec = the
 * VDP1 recording (NULL: none), b = the shown data filled by the platform (shown, planes, shown_fb;
 * line / pic when prep_have). Draws the CPU pictures itself (not while the compositor's workers
 * draw: it uses their state). summary gets one line for the log. 0, or -1 when a file failed. */
int diag_capture(const char *dir, DiagHeader *h, const Vdp2Snapshot *s, DiagRec *rec, DiagBufs *b, DiagBandFn bands,
                 char *summary, size_t nsummary);

/* ---- helpers shared with the replay ------------------------------------------------------------- */
int diag_write_file(const char *dir, const char *name, const void *p, size_t n);
/* reads exactly n bytes; 0, or -1 (missing / short) */
int diag_read_file(const char *dir, const char *name, void *p, size_t n);
void diag_write_ppm(const char *dir, const char *name, const uint32_t *pix, int w, int h, int stride);
int diag_write_snapshot(const char *dir, const DiagHeader *h, const Vdp2Snapshot *s);
int diag_read_snapshot(const char *dir, DiagHeader *h, Vdp2Snapshot *s);
/* params.txt for snapshot s (uses the compositor's state, like vdp2_render_begin) */
int diag_write_params(const char *dir, const char *name, const Vdp2Snapshot *s);
/* vdp2_gpu_prepare's output in a fixed layout: w, h, display_on, nlayers, 5 x (n, bitmap, 52 floats),
 * 48 floats (DIAG_PIC_WORDS words) */
#define DIAG_PIC_WORDS (4 + 5 * (2 + 4 * VDP2G_NLU) + 4 * VDP2G_NCU)
void diag_pic_words(const Vdp2GpuPic *p, uint32_t *out);

/* words that differ between a (row stride as) and b (stride bs) over w x h, under mask */
typedef struct DiagDiff {
    int n;
    int band[16];                 /* per 16 lines (where on the picture) */
    int nfirst;
    int x[8], y[8];
    uint32_t a[8], b[8];
} DiagDiff;
void diag_diff(const uint32_t *a, int as, const uint32_t *b, int bs, int w, int h, uint32_t mask, DiagDiff *d);
/* frame buffers (512 x 256 big-endian words) */
void diag_diff_fb(const uint8_t *a, const uint8_t *b, DiagDiff *d);
/* "N differ (first at x,y: A / B; ...), per 16 lines: ..." */
void diag_diff_text(const DiagDiff *d, char *out, size_t n);
/* T1 of a plane: dots per layer (0-3 NBG, 4 RBG0, 5 back screen) and RBG0 dots per 16-line band */
void diag_layer_counts(const uint32_t *t1, int stride, int w, int h, int count[8], int rbg_band[16]);

#endif
