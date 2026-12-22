/* Headless test runner (WSL / Linux): runs a game for a number of frames, writes pictures as PPM and
 * presses buttons from a script. Not a PC version of the game: a development tool.
 *
 *   nights_host GAME DISC_DIR OUT_DIR [options]
 *     -frames N        stop after N frames (default 600)
 *     -shot N[@F]      write OUT_DIR/frameNNNNN.ppm every N frames (default 50), from frame F on
 *     -pad SCRIPT      "frame:buttons[,frame:buttons...]" buttons = letters S A B C X Y Z L R U D l r
 *                      (S Start, U/D/l/r = up/down/left/right on the D-pad) and digits 8 2 4 6 (the
 *                      analog stick pushed fully up/down/left/right, as the numeric keypad), held 6
 *                      frames. The D-pad leaves the stick centred, as on the Vita (smpc.c turns it
 *                      into the stick when the stick is centred).
 *     -log N           log level (0-2)
 *     -cd N            CD sectors per second (default 300)
 *     -seek 1          the drive's seek times (the Vita's cd_speed=1)
 *     -ws 1            widescreen in play (the Vita's widescreen=1)
 *     -diag N[,N...]   diagnostic captures (src/runtime/diag.h) of pictures N (the -shot numbering;
 *                      at least DIAG_REC_PICTURES + 1 apart) in OUT_DIR/diag/000, 001, ...: the
 *                      folder the Vita writes on L + R + SELECT, with the VDP1 events of the pictures
 *                      before (vdp1.bin). Without VDP1_GPU / LIST_CHECK the lists are recorded as
 *                      LIST_CHECK does (vdp1_gpu = 2: drawn in software too, the picture unchanged).
 *   nights_host replay CAPTURE_DIR OUT_DIR
 *                      draws a capture again with this machine's code and compares every file
 *                      (src/host/diag_replay.c): OUT_DIR/compare.txt
 *   env: VDP1_GPU=1      record the VDP1 lists (gpu_iface.h) instead of drawing; this host draws them
 *                        from the queue with the software renderer (vdp1_replay_list)
 *        LIST_CHECK=1    draw in software and record (vdp1_gpu = 2); the recorded lists are drawn
 *                        into frame buffers of their own, compared with the software ones at every
 *                        picture (VQ_FRAME)
 *        SPLIT_CHECK=1   (rt.c) the split composition + vdp2_merge_ref must equal vdp2_render
 *        VDP2GPU_CHECK=N (rt.c) every N-th picture's backgrounds drawn as the Vita's GPU does
 *                        (vdp2_gpu.c + the shaders' C transcription, linked in with HOST_EXTRA by
 *                        tests/build_host.sh) must give the same planes and picture
 *        NO_CDDA=1       CD audio tracks play (timing, log) at volume 0: audio.wav holds only the
 *                        SCSP's output, the sound effects without the music (tools/capture_sfx.sh)
 *        SOUND_DSP=0     the SCSP's effects DSP off (the Vita's sound_dsp=0, or 2 once it switched off)
 *        DEADLIST_CHECK=1  the Vita's dead-list elimination (gpu_plan.h's gpu_list_dead) over a
 *                        simulated backlog of the video thread: the events go through a delay
 *                        line (at most 4 lists, 3 pictures, a backlog that changes at random);
 *                        frame buffers drawn with every list and with the dead ones skipped must
 *                        be the same at every picture the Vita would show (DEADLIST lines)
 *        VRAMUP_CHECK=1  the Vita's VRAM upload by changed pages (vdp2_gpu.h's vdp2_vram_track)
 *                        into four simulated texture sets, pictures skipped at random: every set
 *                        written must equal the VRAM (VRAMUP lines)
 *        FBZERO_CHECK=1  gpu_plan.h's gpu_fbz_* (gpu.c's merge without its sprite pass) over the
 *                        queue: at every picture whose shown buffer it reports empty, that buffer
 *                        must hold word 0 wherever the merge reads; in the lists' frame buffers
 *                        and, with DEADLIST_CHECK, in the delay line's (dead lists skipped)
 *        MERGE_CHECK=N   (rt.c) every N-th picture's sprite merge done as the Vita's GPU does
 *                        (the merge programs' C transcription, linked in with HOST_EXTRA)
 *   With VDP1_GPU or LIST_CHECK, the Vita renderer's batching (gpu_plan.h) is run over the lists
 *   and its destination copies and render-target switches are logged every 500 pictures.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "saturn.h"
#include "diag.h"
#include "game.h"
#include "gpu_plan.h"
#include "vdp2_gpu.h"

static const char *disc_dir, *out_dir;
static int max_frames = 600, shot_every = 50, shot_from, log_from = -1;
static char pad_script[65536];
static int frame;

const char *host_data_path(void) { return out_dir; }
/* the host build composes synchronously. MOTION=1 (development, t42): one line per field, what the picture
 * shows: the VDP1 buffer on display (a change: a new picture) and its hash, NBG0's scroll, and the game's words
 * MOTION_AT=addr[,addr...] (hex, 32 bits each) */
void host_vblank(void)
{
    static int on = -1, n, last_db = -1, f;
    static uint32_t at[16];
    static FILE *mf;
    if (on < 0) {
        on = getenv("MOTION") != NULL;
        const char *a = getenv("MOTION_AT");
        while (a && *a && n < 16) { char *e; at[n++] = (uint32_t)strtoul(a, &e, 16); a = *e ? e + 1 : e; }
        if (on) { char q[600]; snprintf(q, sizeof q, "%s/motion.txt", host_data_path()); mf = fopen(q, "w"); if (!mf) on = 0; }
    }
    f++;
    if (!on) return;
    extern uint8_t vdp2_reg[];
    int db = vdp1_display_buf();
    const uint8_t *fb = vdp1_display_fb();
    uint32_t h = 2166136261u;
    for (int i = 0; i < 0x40000; i += 4) h = (h ^ *(const uint32_t *)(const void *)(fb + i)) * 16777619u;
    fprintf(mf, "%d %d %d %08X %08X %08X", f, db != last_db, sat->hwram[0xFFC00], h, be32(vdp2_reg + 0x70), be32(vdp2_reg + 0x74));
    for (int i = 0; i < n; i++) fprintf(mf, " %08X", be32(sat->hwram + (at[i] & 0xFFFFC)));
    fputc('\n', mf);
    last_db = db;
}
uint64_t host_time_us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u; }
const char *host_disc_path(void) { return disc_dir; }

static FILE *wav;
static uint32_t wav_samples;

static void wav_close(void)
{
    if (!wav) return;
    uint8_t h[44];
    uint32_t data = wav_samples * 4;
    memcpy(h, "RIFF", 4); h[4] = (uint8_t)(data + 36); h[5] = (uint8_t)((data + 36) >> 8); h[6] = (uint8_t)((data + 36) >> 16); h[7] = (uint8_t)((data + 36) >> 24);
    memcpy(h + 8, "WAVEfmt ", 8);
    static const uint8_t fmt[20] = {16, 0, 0, 0, 1, 0, 2, 0, 0x44, 0xAC, 0, 0, 0x10, 0xB1, 2, 0, 4, 0, 16, 0};
    memcpy(h + 16, fmt, 20);
    memcpy(h + 36, "data", 4); h[40] = (uint8_t)data; h[41] = (uint8_t)(data >> 8); h[42] = (uint8_t)(data >> 16); h[43] = (uint8_t)(data >> 24);
    fseek(wav, 0, SEEK_SET);
    fwrite(h, 1, 44, wav);
    fclose(wav);
    wav = NULL;
}

void host_audio(const int16_t *s, int n)
{
    if (!wav) {
        char path[600];
        snprintf(path, sizeof path, "%s/audio.wav", out_dir);
        wav = fopen(path, "wb");
        if (!wav) return;
        uint8_t zero[44] = {0};
        fwrite(zero, 1, 44, wav);
    }
    fwrite(s, 4, (size_t)n, wav);
    wav_samples += (uint32_t)n;
}

static void dump(const char *name, const void *p, size_t n)
{
    char path[600];
    snprintf(path, sizeof path, "%s/%s", out_dir, name);
    FILE *f = fopen(path, "wb");
    if (f) { fwrite(p, 1, n, f); fclose(f); }
}

/* ---- the VDP1 queue's consumer (vdp1_gpu != 0): synchronous, called after every push ---------- */
static int list_check;
static uint8_t rfb[2][0x40000];         /* LIST_CHECK: the frame buffers drawn from the lists */

/* ---- diagnostic captures (-diag): diag.h ---------------------------------------------------- */
#define DIAG_AT_MAX 16
static int diag_at[DIAG_AT_MAX], diag_n, diag_seq;
static DiagBufs dg;
static DiagRec drec;
static int drec_ready;                  /* drec holds the lists of the picture about to be captured */
static Vdp2Snapshot dsnap;              /* its snapshot, taken at its VQ_FRAME (right after vdp2_render:
                                         * by host_frame the VDP1 may have erased the buffer on display) */
static int dsnap_pic, dsnap_buf;

static int diag_target(int picture)
{
    for (int i = 0; i < diag_n; i++) if (diag_at[i] == picture) return 1;
    return 0;
}

/* the consumer's VQ_FRAME of picture p (host_frame's number): recording starts DIAG_REC_PICTURES
 * before a capture (both frame buffers as the lists left them) and ends at the captured one */
static void diag_frame_event(int p, uint8_t (*fbs)[0x40000])
{
    if (diag_target(p)) {
        vdp2_snapshot(&dsnap);
        dsnap_pic = p;
        dsnap_buf = vdp1_display_buf();
    }
    if (drec.on && diag_target(p)) {
        drec.on = 0;
        drec_ready = 1;
    } else if (!drec.on && !drec_ready && diag_target(p + DIAG_REC_PICTURES)) {
        memcpy(drec.fb0[0], fbs[0], 0x40000);
        memcpy(drec.fb0[1], fbs[1], 0x40000);
        diag_rec_start(&drec);
    }
}

/* the host's "band" composition: bands of 16 lines out of order by the three workers (BAND_CHECK) */
static void diag_bands(const Vdp2Snapshot *s, uint32_t *t1, uint32_t *t2, MergeParams *mp)
{
    vdp2_render_begin_split(s, t1, t2, mp);
    if (!mp->display_on) return;
    int nb = (mp->h + 15) / 16;
    for (int i = 0; i < nb; i++) {
        int b = (i * 7) % nb;
        if (nb % 7 == 0) b = nb - 1 - i;
        vdp2_render_part(i % 3, b * 16, b * 16 + 16 < mp->h ? b * 16 + 16 : mp->h);
    }
}

/* picture `frame` was just shown as pix: a capture folder as the Vita writes it, the host's own
 * results standing for the Vita's GPU ones (shown planes = the split, shown fb = the snapshot's) */
static void diag_capture_host(const uint32_t *pix, int w, int h)
{
    Vdp2Snapshot *const snap = &dsnap;
    if (dsnap_pic != frame) { rt_log("diag: picture %d: no snapshot taken", frame); return; }
    char dir[700];
    snprintf(dir, sizeof dir, "%s/diag", out_dir);
    mkdir(dir, 0777);
    snprintf(dir, sizeof dir, "%s/diag/%03d", out_dir, diag_seq++);
    mkdir(dir, 0777);
    uint64_t t0 = host_time_us();
    DiagHeader hd;
    diag_header_init(&hd, game->id, 2);
    hd.picture = frame;
    hd.frame = rt_frame_count();
    hd.display_buf = dsnap_buf;
    hd.vdp2_gpu = 0; hd.vdp1_exact = -1; hd.polygon_scale = 1; hd.helpers = 0; hd.gpu_check = list_check;
    hd.on_gpu = 0;
    if (w > DIAG_PW) w = DIAG_PW;
    if (h > DIAG_PH) h = DIAG_PH;
    memcpy(dg.shown, pix, (size_t)w * h * 4);
    dg.shown_w = w;
    dg.shown_h = h;
    memcpy(dg.shown_fb, snap->fb, 0x40000);
    memset(dg.planes, 0, (size_t)DIAG_PW * 512 * 4);
    vdp2_render_begin_split(snap, dg.t1, dg.t2, dg.mp);
    if (dg.mp->display_on) {
        vdp2_render_part(0, 0, dg.mp->h);
        for (int y = 0; y < dg.mp->h; y++) {
            memcpy(dg.planes + (size_t)y * DIAG_PW, dg.t1 + (size_t)y * dg.mp->w, (size_t)dg.mp->w * 4);
            memcpy(dg.planes + (size_t)(256 + y) * DIAG_PW, dg.t2 + (size_t)y * dg.mp->w, (size_t)dg.mp->w * 4);
        }
    }
    dg.prep_have = 0;
    char sum[600];
    int r = diag_capture(dir, &hd, snap, drec_ready ? &drec : NULL, &dg, diag_bands, sum, sizeof sum);
    drec_ready = 0;
    rt_log("diag: wrote %s in %.0f ms%s: %s", dir, (host_time_us() - t0) / 1000.0, r ? " (with errors)" : "", sum);
    fprintf(stderr, "diag: wrote %s\n", dir);
}
static struct {
    unsigned long frames, bad_frames, bad_dots, lists, cmds, texels, overflow, erases;
    int max_cmds, max_texels;
} lc;

static void list_log(void)
{
    rt_log("LIST_CHECK: %lu pictures checked, %lu differ (%lu dots) | %lu lists, %.1f cmds and %.0f texels per list (max %d / %d), %lu dropped, %lu erases",
           lc.frames, lc.bad_frames, lc.bad_dots, lc.lists, lc.lists ? (double)lc.cmds / lc.lists : 0.0,
           lc.lists ? (double)lc.texels / lc.lists : 0.0, lc.max_cmds, lc.max_texels, lc.overflow, lc.erases);
}

static void list_compare(void)
{
    int bad = 0;
    lc.frames++;
    for (int b = 0; b < 2; b++) {
        const uint8_t *sw = sat->vdp1_fb[b];
        if (!memcmp(rfb[b], sw, sizeof rfb[b])) continue;
        int n = 0, first = -1;
        for (int i = 0; i < 0x40000; i += 2)
            if (rfb[b][i] != sw[i] || rfb[b][i + 1] != sw[i + 1]) { if (first < 0) first = i / 2; n++; }
        if (lc.bad_frames < 10)
            rt_log("LIST_CHECK: frame %d buffer %d: %d dots differ, first at %d,%d: %04X instead of %04X",
                   rt_frame_count(), b, n, first % 512, first / 512, be16(rfb[b] + first * 2), be16(sw + first * 2));
        lc.bad_dots += (unsigned long)n;
        memcpy(rfb[b], sw, sizeof rfb[b]);               /* start again from the same state */
        bad = 1;
    }
    lc.bad_frames += (unsigned long)bad;
    if (lc.frames % 500 == 0) list_log();
}

/* ---- what the lists would cost vita/gpu.c: destination copies and scenes (target binds) ----- */
enum { T_FB0, T_FB1, T_DST, T_MERGE, T_SCREEN, T_N };
static struct {
    GpuPlanCmd *plan;
    int cap, cur;
    int scenes, copies, old_copies, tscenes[T_N];            /* since the last picture */
    unsigned long frames, sum_scenes, sum_copies, sum_old;
    int worst_scenes, worst_copies, worst_old, worst_fb, worst_dst, worst_list;
} gp = {.cur = -1};

static void gp_bind(int t)
{
    if (gp.cur == t) return;
    gp.cur = t;
    gp.scenes++;
    gp.tscenes[t]++;
}

/* the rule gpu.c had before gpu_plan.h, for comparison: a copy per batch of reading commands,
 * a batch ended by a normal command, by overlapping reading commands, or at 64 of them */
static int gp_old_copies(const Vdp1List *l, const GpuPlanCmd *p)
{
    GpuBox box[64];
    int nb = 0, bdst = 0, dn = 0, copies = 0;
    for (int i = 0; i < l->ncmd; i++) {
        if (!p[i].draw) continue;
        if (p[i].dst) {
            if (nb && !bdst) nb = 0;
            int clash = dn == 64 || nb == 4096;
            for (int k = 0; k < dn && !clash; k++) clash = gpu_box_overlap(&box[k], &p[i].box);
            if (clash) { copies++; nb = 0; dn = 0; }
            box[dn++] = p[i].box;
            bdst = 1;
        } else {
            if (nb && (bdst || nb == 4096)) { if (bdst) copies++; nb = 0; dn = 0; }
            bdst = 0;
        }
        nb++;
    }
    return copies + (nb && bdst);
}

static void gp_draw(const Vdp1List *l)
{
    if (l->ncmd > gp.cap) {
        GpuPlanCmd *np = realloc(gp.plan, sizeof *gp.plan * (size_t)l->ncmd);
        if (!np) return;
        gp.plan = np;
        gp.cap = l->ncmd;
    }
    int fb = l->buf & 1 ? T_FB1 : T_FB0;
    gp_bind(fb);
    int n = gpu_plan_list(l, gp.plan);
    for (int i = 0; i < l->ncmd; i++)
        if (gp.plan[i].copy) { gp_bind(T_DST); gp_bind(fb); }
    gp.copies += n;
    if (n > gp.worst_list) gp.worst_list = n;
    gp.old_copies += gp_old_copies(l, gp.plan);
}

static void gp_picture(void)
{
    gp_bind(T_MERGE);
    gp_bind(T_SCREEN);
    gp.cur = -1;                                         /* the swap ends the screen's scene */
    gp.frames++;
    gp.sum_scenes += (unsigned long)gp.scenes;
    gp.sum_copies += (unsigned long)gp.copies;
    gp.sum_old += (unsigned long)gp.old_copies;
    if (gp.scenes > gp.worst_scenes) gp.worst_scenes = gp.scenes;
    if (gp.copies > gp.worst_copies) gp.worst_copies = gp.copies;
    if (gp.old_copies > gp.worst_old) gp.worst_old = gp.old_copies;
    for (int t = T_FB0; t <= T_FB1; t++)
        if (gp.tscenes[t] > gp.worst_fb) gp.worst_fb = gp.tscenes[t];
    if (gp.tscenes[T_DST] > gp.worst_dst) gp.worst_dst = gp.tscenes[T_DST];
    gp.scenes = gp.copies = gp.old_copies = 0;
    memset(gp.tscenes, 0, sizeof gp.tscenes);
    if (gp.frames % 500 == 0)
        rt_log("GPU plan: %lu pictures: %.2f destination copies per picture (worst %d, %d in one list; the old batching %.2f, worst %d), "
               "%.2f scenes per picture (worst %d), scenes of one frame-buffer target per picture worst %d, of the copy target %d",
               gp.frames, (double)gp.sum_copies / gp.frames, gp.worst_copies, gp.worst_list, (double)gp.sum_old / gp.frames,
               gp.worst_old, (double)gp.sum_scenes / gp.frames, gp.worst_scenes, gp.worst_fb, gp.worst_dst);
}

/* ---- DEADLIST_CHECK: gpu_list_dead over a simulated backlog --------------------------------------
 * The synchronous consumer drains the queue at once, so the events are copied into a delay line
 * that plays the Vita's queue: the producer may be ahead by at most 4 lists (VQ_LISTS) and 3
 * pictures (vita_main.c's NSNAP: a 4th is dropped, never queued); the line is drained down to a
 * backlog of 0 to 3 pictures that changes at random at each picture. Each event leaving the line
 * is what the video thread pops: a list is tested against the events still in the line, then drawn
 * into xfb always and into dfb unless dead; a picture with no other picture in the line behind it
 * is one the Vita shows: its buffer must be the same in dfb and xfb (all of it). */
#define DL_MAX 64
static struct { VqEvent e; Vdp1List l; } dl[DL_MAX];
static int dead_check, dl_n, dl_frames, dl_lists, dl_lag;
static uint32_t dl_rng = 0x1234567u;
static uint8_t dfb[2][0x40000], xfb[2][0x40000];
static struct { unsigned long lists, dead, empty, pictures, shown, dropped, bad, bad_dots, held, held_drawn, held_dropped; } dc;

/* ---- FBZERO_CHECK: gpu_plan.h's tracker of frame buffers holding word 0 -------------------------- */
static int fbz_check;
static GpuFbZero fbz[2][2];                   /* [0]: the queue's events, [1]: the delay line's (dead lists skipped) */
static struct { unsigned long pictures, empty, bad; } fzc[2];

static void fbz_log(void)
{
    for (int k = 0; k < 2; k++)
        if (fzc[k].pictures)
            rt_log("FBZERO_CHECK (%s): %lu pictures, %lu with the shown buffer reported empty, %lu of them not empty",
                   k ? "dead lists skipped" : "every list", fzc[k].pictures, fzc[k].empty, fzc[k].bad);
}

/* picture of buffer fb shown now: the tracker's word checked against the buffer itself */
static void fbz_frame(int k, int b, const uint8_t *fb)
{
    extern uint8_t vdp2_reg[];
    uint32_t tvmd = be16(vdp2_reg);
    int hres = (int)(tvmd & 7), vres = (int)((tvmd >> 4) & 3);
    int w = hres == 1 ? 352 : hres == 2 ? 640 : hres == 3 ? 704 : 320, h = vres == 0 ? 224 : vres == 1 ? 240 : 256;
    fzc[k].pictures++;
    if (!gpu_fbz_empty(&fbz[k][b], w, h)) return;
    fzc[k].empty++;
    for (int y = 0; y < (h < 256 ? h : 256); y++)
        for (int x = 0; x < (w < 512 ? w : 512); x++)
            if (fb[(y * 512 + x) * 2] | fb[(y * 512 + x) * 2 + 1]) {
                if (fzc[k].bad++ < 10) rt_log("FBZERO_CHECK: frame %d, buffer %d reported empty, word %04X at %d,%d", rt_frame_count(), b,
                                              be16(fb + (y * 512 + x) * 2), x, y);
                return;
            }
}

/* the lists held back as vita_main.c holds them (gpu_plan.h's gpu_list_hold; DEADLIST_HOLD=0: none):
 * drawn into dfb only when a shown picture, a list or a smaller erase of their buffer needs them */
static struct { int on; Vdp1List l; } dh[2];
static int dl_hold = -1;
/* t36: the erases vita_main.c keeps back (with the lists held back) until their buffer is drawn into
 * or shown, applied to dfb in their order then (xfb takes them at once) */
#define DL_PEND 4
static VqEvent dpe[2][DL_PEND];
static int dpe_n[2];
static unsigned long dpe_kept;
static void dpe_flush(int b)
{
    for (int i = 0; i < dpe_n[b]; i++) {
        vdp1_replay_erase(&dpe[b][i], dfb[b]);
        if (fbz_check) gpu_fbz_erase(&fbz[1][b], dpe[b][i].x1, dpe[b][i].y1, dpe[b][i].x2, dpe[b][i].y2, dpe[b][i].word);
    }
    dpe_n[b] = 0;
}
static void dh_draw(int b)
{
    if (!dh[b].on) return;
    dpe_flush(b);
    vdp1_replay_list(&dh[b].l, dfb[b]);
    if (fbz_check) gpu_fbz_draw(&fbz[1][b], &dh[b].l);
    free(dh[b].l.cmd);
    free(dh[b].l.texels);
    dh[b].on = 0;
    dc.held_drawn++;
}

static void dl_log(void)
{
    rt_log("DEADLIST_CHECK: %lu lists, %lu dead (skipped; %lu of them draw nothing), %lu held back (%lu drawn later, %lu never "
           "drawn), %lu erases kept back (t36) | %lu pictures queued (%lu dropped as NSNAP would), %lu shown and compared, %lu differ (%lu dots)",
           dc.lists, dc.dead, dc.empty, dc.held, dc.held_drawn, dc.held_dropped, dpe_kept, dc.pictures, dc.dropped, dc.shown, dc.bad,
           dc.bad_dots);
}

static void dl_pop(void)
{
    if (!dl_n) return;
    VqEvent e = dl[0].e;
    Vdp1List l = dl[0].l;
    memmove(&dl[0], &dl[1], sizeof dl[0] * (size_t)(dl_n - 1));
    dl_n--;
    static VqEvent next[DL_MAX];
    int b = e.buf & 1;
    switch (e.type) {
    case VQ_DRAW: {
        dl_lists--;
        if (dl_hold < 0) dl_hold = !getenv("DEADLIST_HOLD") || atoi(getenv("DEADLIST_HOLD")) != 0;
        dh_draw(b);                                    /* a list held back under this one: drawn first */
        for (int i = 0; i < dl_n; i++) next[i] = dl[i].e;
        GpuBox u;
        int dead = gpu_list_dead(&l, next, dl_n);
        dc.lists++;
        vdp1_replay_list(&l, xfb[b]);
        if (dead) {
            dc.dead++;
            dc.empty += !gpu_list_box(&l, &u);
        } else if (dl_hold && gpu_list_hold(&l, next, dl_n)) {
            dh[b].on = 1;
            dh[b].l = l;
            dc.held++;
            break;                                     /* kept: freed when drawn or dropped */
        } else {
            dpe_flush(b);
            vdp1_replay_list(&l, dfb[b]);
            if (fbz_check) gpu_fbz_draw(&fbz[1][b], &l);
        }
        free(l.cmd);
        free(l.texels);
        break;
    }
    case VQ_ERASE:
        if (dh[b].on) {
            if (gpu_erase_covers(&e, &dh[b].l)) {      /* erased over: never drawn */
                free(dh[b].l.cmd);
                free(dh[b].l.texels);
                dh[b].on = 0;
                dc.held_dropped++;
            } else {
                dh_draw(b);
            }
        }
        vdp1_replay_erase(&e, xfb[b]);
        if (dl_hold > 0) {
            if (dpe_n[b] == DL_PEND) dpe_flush(b);
            dpe[b][dpe_n[b]++] = e;
            dpe_kept++;
        } else {
            dpe_flush(b);
            vdp1_replay_erase(&e, dfb[b]);
            if (fbz_check) gpu_fbz_erase(&fbz[1][b], e.x1, e.y1, e.x2, e.y2, e.word);
        }
        break;
    case VQ_FRAME:
        dl_frames--;
        if (dl_frames && !e.keep) break;             /* a newer picture is queued: skipped (t43: but not a kept one) */
        dh_draw(b);                                    /* shown: a list held back for its buffer drawn first */
        dpe_flush(b);                                  /* and the erases kept back */
        dc.shown++;
        if (fbz_check) fbz_frame(1, b, dfb[b]);
        if (memcmp(dfb[b], xfb[b], sizeof dfb[b])) {
            int n = 0, first = -1;
            for (int i = 0; i < 0x40000; i += 2)
                if (dfb[b][i] != xfb[b][i] || dfb[b][i + 1] != xfb[b][i + 1]) { if (first < 0) first = i / 2; n++; }
            if (dc.bad < 10)
                rt_log("DEADLIST_CHECK: frame %d, shown buffer %d: %d dots differ, first at %d,%d", rt_frame_count(), b, n,
                       first % 512, first / 512);
            dc.bad++;
            dc.bad_dots += (unsigned long)n;
            memcpy(dfb[b], xfb[b], sizeof dfb[b]);       /* start again from the same state */
        }
        break;
    }
}

static void dl_push(const VqEvent *e)
{
    if (e->type == VQ_FRAME) {
        if (dl_frames >= 3) { dc.dropped++; return; }
        if (++dc.pictures % 500 == 0) dl_log();
        dl_rng = dl_rng * 1103515245u + 12345u;
        unsigned r = (dl_rng >> 16) & 7;               /* backlog: 0 1/8, 1 1/8, 2 1/4, 3 1/2 */
        dl_lag = r == 0 ? 0 : r == 1 ? 1 : r < 4 ? 2 : 3;
    }
    const int keep = e->type == VQ_FRAME && (dc.pictures / 40 & 1);     /* t43: 40 pictures kept, 40 not, ... */
    if (e->type == VQ_DRAW)
        while (dl_lists + dh[0].on + dh[1].on >= 4 && dl_n > 0) dl_pop();   /* VQ_LISTS, held lists included */
    while (dl_n >= DL_MAX - 1) dl_pop();
    dl[dl_n].e = *e;
    dl[dl_n].e.keep = keep;
    memset(&dl[dl_n].l, 0, sizeof dl[dl_n].l);
    if (e->type == VQ_DRAW) {
        const Vdp1List *s = e->list;
        Vdp1List *c = &dl[dl_n].l;
        c->buf = s->buf;
        c->ncmd = c->cap_cmd = s->ncmd;
        c->overflow = s->overflow;
        c->cmd = malloc(sizeof(Vdp1Cmd) * (size_t)(s->ncmd ? s->ncmd : 1));
        c->texels = malloc(4 * (size_t)(s->ntex ? s->ntex : 1));
        if (!c->cmd || !c->texels) { fprintf(stderr, "DEADLIST_CHECK: no memory\n"); exit(2); }
        c->ntex = c->cap_tex = vdp1_list_pack(s, c->cmd, c->texels);
        dl[dl_n].e.list = c;
        dl_lists++;
    }
    if (e->type == VQ_FRAME) dl_frames++;
    dl_n++;
    while (dl_frames > dl_lag) dl_pop();
}

/* ---- VRAMUP_CHECK: vdp2_vram_track over four simulated texture sets ------------------------------ */
static int vramup_check;
static Vdp2VramTrack *vt;
static uint8_t *vsets[4];
static int vset_cur;
static struct { unsigned long pictures, skipped, written, pages, bad; } vc;

static void vramup_log(void)
{
    rt_log("VRAMUP_CHECK: %lu pictures, %lu skipped (as the video thread would), %lu sets written with %.2f pages of 2 KB "
           "per picture (of %d), %lu differ from the VRAM",
           vc.pictures, vc.skipped, vc.written, vc.written ? (double)vc.pages / vc.written : 0.0, VDP2G_PAGES, vc.bad);
}

static void vramup_frame(void)
{
    static uint32_t rng = 0x9E3779B9u;
    static uint16_t pages[VDP2G_PAGES];
    extern uint8_t vdp2_reg[];
    if (!vt) {
        vt = calloc(1, sizeof *vt);
        for (int i = 0; i < 4; i++) vsets[i] = malloc(0x80000);
        if (!vt || !vsets[0] || !vsets[1] || !vsets[2] || !vsets[3]) { fprintf(stderr, "VRAMUP_CHECK: no memory\n"); exit(2); }
        for (int i = 0; i < 4; i++) memset(vsets[i], 0xA5, 0x80000);   /* garbage, as fresh texture memory */
    }
    vc.pictures++;
    rng = rng * 1103515245u + 12345u;
    if (((rng >> 16) % 3) == 0) { vc.skipped++; return; }
    vset_cur = (vset_cur + 1) % 4;                       /* gpu_vdp2_upload: the next set */
    if (!(be16(vdp2_reg) & 0x8000)) return;              /* display off: the set is not written */
    int n = vdp2_vram_track(vt, sat->vdp2_vram, vsets[vset_cur], pages);
    for (int i = 0; i < n; i++)
        memcpy(vsets[vset_cur] + (size_t)pages[i] * VDP2G_PAGE, sat->vdp2_vram + (size_t)pages[i] * VDP2G_PAGE, VDP2G_PAGE);
    vc.written++;
    vc.pages += (unsigned long)n;
    if (memcmp(vsets[vset_cur], sat->vdp2_vram, 0x80000)) {
        if (vc.bad < 10) rt_log("VRAMUP_CHECK: frame %d: the set written differs from the VRAM", rt_frame_count());
        vc.bad++;
    }
}

/* development (LIST_CHECK): every list against a transcription kept outside the repository and linked in
 * with HOST_EXTRA (e.g. the fast mode's VDP1 programs, work/gpu2/s1/fastcmp_hook.c), given the frame
 * buffer the list starts on (big-endian words) */
void vdp1_list_host_check(const Vdp1List *l, const uint8_t *fb) __attribute__((weak));

static void vq_consume(void)
{
    VqEvent e;
    while (vq_pop(&e, 0)) {
        if (dead_check) dl_push(&e);                     /* before vq_done: the list is copied */
        /* VDP1_GPU=1: the lists are the only drawing, into the real frame buffers; checks draw
         * into buffers of their own */
        uint8_t *fb = vdp1_gpu == 1 ? sat->vdp1_fb[e.buf & 1] : rfb[e.buf & 1];
        switch (e.type) {
        case VQ_DRAW:
            lc.lists++;
            lc.cmds += (unsigned long)e.list->ncmd;
            lc.texels += (unsigned long)e.list->ntex;
            lc.overflow += (unsigned long)e.list->overflow;
            if (e.list->ncmd > lc.max_cmds) lc.max_cmds = e.list->ncmd;
            if (e.list->ntex > lc.max_texels) lc.max_texels = e.list->ntex;
            gp_draw(e.list);
            if (list_check && vdp1_list_host_check) vdp1_list_host_check(e.list, fb);
            vdp1_replay_list(e.list, fb);
            if (fbz_check) gpu_fbz_draw(&fbz[0][e.buf & 1], e.list);
            if (drec.on) diag_rec_event(&drec, &e);
            vq_done(&e);
            break;
        case VQ_ERASE:
            lc.erases++;
            gp_bind(e.buf & 1 ? T_FB1 : T_FB0);
            vdp1_replay_erase(&e, fb);
            if (fbz_check) gpu_fbz_erase(&fbz[0][e.buf & 1], e.x1, e.y1, e.x2, e.y2, e.word);
            if (drec.on) diag_rec_event(&drec, &e);
            break;
        case VQ_FRAME:
            gp_picture();
            if (diag_n) diag_frame_event(rt_frame_count() + 1, vdp1_gpu == 1 ? sat->vdp1_fb : rfb);
            if (fbz_check) fbz_frame(0, e.buf & 1, fb);
            if (list_check) list_compare();
            if (vramup_check) vramup_frame();
            break;
        }
    }
}

static void write_ppm(const uint32_t *pix, int w, int h);
static void layer_shots(void)
{
    /* development: one picture per VDP2 layer of the last state (OUT/layer_N.ppm) */
    static uint32_t pix[704 * 512];
    static const char *masks[] = {"0x01", "0x02", "0x04", "0x08", "0x10", "0x20", "0x3F"};
    if (!getenv("LAYER_SHOTS")) return;
    for (int i = 0; i < 7; i++) {
        int w, h;
        setenv("VDP2_MASK", masks[i], 1);
        vdp2_render(pix, &w, &h);
        frame = 90000 + i;
        write_ppm(pix, w, h);
    }
    unsetenv("VDP2_MASK");
}

void host_exit(int code)
{
    layer_shots();
    census_dump();
    if (vdp1_gpu) list_log();
    if (dead_check) dl_log();
    if (vramup_check) vramup_log();
    if (fbz_check) fbz_log();
    extern uint8_t vdp2_reg[];
    wav_close();
    dump("vdp2_reg.bin", vdp2_reg, 0x200);
    dump("vdp2_vram.bin", sat->vdp2_vram, sizeof sat->vdp2_vram);
    dump("vdp2_cram.bin", sat->vdp2_cram, sizeof sat->vdp2_cram);
    dump("vdp1_vram.bin", sat->vdp1_vram, sizeof sat->vdp1_vram);
    dump("vdp1_fb.bin", vdp1_display_fb(), 0x40000);
    dump("hwram.bin", sat->hwram, sizeof sat->hwram);
    dump("lwram.bin", sat->lwram, sizeof sat->lwram);
    {
        extern int rt_profile;
        extern void rt_profile_dump(FILE *);
        char path[600];
        snprintf(path, sizeof path, "%s/profile.txt", out_dir);
        FILE *pf = rt_profile ? fopen(path, "w") : NULL;
        if (pf) { rt_profile_dump(pf); fclose(pf); }
    }
    {   /* t37: the games' DMA transfer tables (sh2_interp.c rt_dmatab_len) */
        extern int rt_dmatab_max[2];
        extern unsigned rt_dmatab_capped[2];
        extern unsigned rt_sort_far;
        rt_log("DMA transfer tables (t37): at most %d / %d entries, entries replaced at the 85th place %u / %u; polygons past the "
               "depth lists' 512 buckets, dropped (t40) %u",
               rt_dmatab_max[0] / 12 + 1, rt_dmatab_max[1] / 12 + 1, rt_dmatab_capped[0], rt_dmatab_capped[1], rt_sort_far);
    }
    {   /* t43: the sound commands (snd_saturn.cpp) */
        unsigned sc[6];
        snd_cmd_stats(sc);
        rt_log("sound commands (t43) %u: %u sounds started, %u refused by the driver, %u notes, %u of them on a voice still loud; effects the game itself did not play, their channel busy (t44) %u",
               sc[0], sc[1], sc[2], sc[3], sc[4], sc[5]);
        if (getenv("SND_DUMP")) snd_cmd_dump();
    }
    rt_log("the game's rhythm (t44): fields it took for each of its pictures: 1 %u, 2 %u, 3 %u, 4 %u, 5 or more %u",
           vdp1_change_hist[1], vdp1_change_hist[2], vdp1_change_hist[3], vdp1_change_hist[4], vdp1_change_hist[5]);
    rt_log("exit %d after %d frames", code, frame);
    fprintf(stderr, "exit %d after %d frames (see %s/log.txt)\n", code, frame, out_dir);
    exit(code);
}

static void write_ppm(const uint32_t *pix, int w, int h)
{
    char path[600];
    snprintf(path, sizeof path, "%s/frame%05d.ppm", out_dir, frame);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (int i = 0; i < w * h; i++) {
        uint8_t rgb[3] = {(uint8_t)pix[i], (uint8_t)(pix[i] >> 8), (uint8_t)(pix[i] >> 16)};
        fwrite(rgb, 1, 3, f);
    }
    fclose(f);
}

/* POKE="F0-F1:address=byte,..." (hex but the frames): bytes of the high work RAM held at a value from
 * frame F0 to F1, to reach a state without playing to it (t43: the ending movies) */
static void poke_now(void)
{
    static const char *p0;
    static int looked;
    if (!looked) { looked = 1; p0 = getenv("POKE"); }
    for (const char *p = p0; p && *p;) {
        int f0, f1;
        unsigned a, v;
        if (sscanf(p, "%d-%d:%x=%x", &f0, &f1, &a, &v) == 4 && frame >= f0 && frame <= f1) ((a & 0x07F00000u) == 0x00200000u ? sat->lwram : sat->hwram)[a & 0xFFFFF] = (uint8_t)v;
        p = strchr(p, ',');
        if (p) p++;
    }
}

void host_frame(const uint32_t *pix, int w, int h)
{
    frame++;
    poke_now();
    if (frame == log_from) log_level = 2;
    if (shot_every && frame >= shot_from && frame % shot_every == 0) write_ppm(pix, w, h);
    if (diag_n && diag_target(frame)) diag_capture_host(pix, w, h);
    if (frame % 50 == 0) {
        extern uint8_t vdp2_reg[];
        extern uint32_t cdb_debug_fad(void);
        fprintf(stderr, "frame %d: pc %08X pr %08X r15 %08X mode %02X tvmd %04X bgon %04X loads %u q %u/%u cd %u\n", frame, cpu_master.pc, cpu_master.pr, cpu_master.r[15],
                sat->hwram[game->slave_gbr & 0xFFFFF], be16(vdp2_reg), be16(vdp2_reg + 0x20), be32(sat->hwram + 0x65054),
                be32(sat->hwram + 0x67240), be32(sat->hwram + 0x67244), cdb_debug_fad());
    }
    if (frame >= max_frames) host_exit(0);
}

/* what the pad script holds at this frame: the buttons (host_pad's bits) and in *stick the analog
 * stick's directions (bit 0 up, 1 down, 2 left, 3 right). "F:keys" holds keys for frames F .. F+5,
 * "F+N:keys" for frames F .. F+N-1 */
static uint32_t script_now(uint32_t *stick)
{
    static const char keys[] = "rlDUSACBRXYZL";   /* bit 15 down to 3 */
    static const char sticks[] = "8246";          /* up, down, left, right */
    uint32_t bits = 0, st = 0;
    const char *p = pad_script;
    while (*p) {
        int f = atoi(p), len = 6;
        const char *c = strchr(p, ':');
        if (!c) break;
        const char *plus = strchr(p, '+');
        if (plus && plus < c) len = atoi(plus + 1);
        c++;
        const char *end = strchr(c, ',');
        size_t n = end ? (size_t)(end - c) : strlen(c);
        if (frame >= f && frame < f + len)
            for (size_t i = 0; i < n; i++) {
                const char *k = c[i] ? strchr(keys, c[i]) : NULL, *s = c[i] ? strchr(sticks, c[i]) : NULL;
                if (k) bits |= 1u << (15 - (k - keys));
                if (s) st |= 1u << (s - sticks);
            }
        if (!end) break;
        p = end + 1;
    }
    *stick = st;
    return bits;
}

int host_pad_analog(int *x, int *y, int *l, int *r)
{
    /* the stick from the script's digits (full deflection), 128 = centred; the triggers L / R */
    uint32_t st, b = script_now(&st);
    *x = (st & 8) ? 255 : (st & 4) ? 0 : 128;
    *y = (st & 2) ? 255 : (st & 1) ? 0 : 128;
    *l = (b & (1u << 3)) ? 255 : 0;
    *r = (b & (1u << 7)) ? 255 : 0;
    return getenv("DIGITAL_PAD") == NULL;
}

uint32_t host_pad(void)
{
    uint32_t st;
    return script_now(&st);
}

int diag_replay(const char *cap, const char *out);   /* diag_replay.c */

int main(int argc, char **argv)
{
    if (argc == 4 && !strcmp(argv[1], "replay")) {
        out_dir = argv[3];
        mkdir(out_dir, 0777);
        mem_init();
        return diag_replay(argv[2], argv[3]);
    }
    if (argc < 4) {
        fprintf(stderr, "usage: %s GAME DISC_DIR OUT_DIR [-frames N] [-shot N] [-pad SCRIPT] [-log N] [-cd N] [-diag N,...]\n"
                        "       %s replay CAPTURE_DIR OUT_DIR\n", argv[0], argv[0]);
        return 2;
    }
    extern int cd_sectors_per_second;
    const char *g = argv[1];
    disc_dir = argv[2];
    out_dir = argv[3];
    for (int i = 4; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "-frames")) max_frames = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "-shot")) {
            const char *at = strchr(argv[i + 1], '@');
            shot_every = atoi(argv[i + 1]);
            shot_from = at ? atoi(at + 1) : 0;
        }
        else if (!strcmp(argv[i], "-pad")) snprintf(pad_script, sizeof pad_script, "%s", argv[i + 1]);
        else if (!strcmp(argv[i], "-log")) log_level = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "-cd")) cd_sectors_per_second = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "-seek")) { extern int cd_seek; cd_seek = atoi(argv[i + 1]); }
        else if (!strcmp(argv[i], "-ws")) vdp1_ws = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "-logfrom")) log_from = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "-prof")) { extern int rt_profile; rt_profile = atoi(argv[i + 1]); }
        else if (!strcmp(argv[i], "-interp")) { extern int rt_interpret_all; rt_interpret_all = atoi(argv[i + 1]); }
        else if (!strcmp(argv[i], "-interp_range")) {   /* LO-HI (hex): the functions with an entry there interpreted */
            extern uint32_t rt_interp_lo, rt_interp_hi;
            sscanf(argv[i + 1], "%x-%x", &rt_interp_lo, &rt_interp_hi);
        }
        else if (!strcmp(argv[i], "-diag"))
            for (const char *p = argv[i + 1]; *p && diag_n < DIAG_AT_MAX; p = strchr(p, ',') ? strchr(p, ',') + 1 : "")
                diag_at[diag_n++] = atoi(p);
    }
    if (diag_n && diag_alloc(&dg, &drec)) { fprintf(stderr, "-diag: no memory\n"); return 2; }
#ifdef GAME_XMAS
    game = &game_xmas;
#elif defined(GAME_NIGHTSU)
    game = &game_nightsu;
#elif defined(GAME_XMASU)
    game = &game_xmasu;
#else
    game = &game_nights;
#endif
    if (strcmp(g, game->id)) { fprintf(stderr, "this build runs %s\n", game->id); return 2; }
    if (getenv("LIST_CHECK")) { vdp1_gpu = 2; list_check = 1; }
    else if (getenv("VDP1_GPU")) vdp1_gpu = atoi(getenv("VDP1_GPU"));
    if (diag_n && !vdp1_gpu) vdp1_gpu = 2;  /* the queue's VQ_FRAME is where a capture's snapshot is taken */
    dead_check = getenv("DEADLIST_CHECK") && atoi(getenv("DEADLIST_CHECK"));
    vramup_check = getenv("VRAMUP_CHECK") && atoi(getenv("VRAMUP_CHECK"));
    fbz_check = getenv("FBZERO_CHECK") && atoi(getenv("FBZERO_CHECK"));
    for (int k = 0; k < 2; k++) { gpu_fbz_reset(&fbz[k][0]); gpu_fbz_reset(&fbz[k][1]); }
    if ((dead_check || vramup_check || fbz_check) && !vdp1_gpu) vdp1_gpu = 2;   /* they run in the queue's consumer */
    if (vdp1_gpu) vq_set_sync_consumer(vq_consume);
    if (getenv("NO_CDDA")) {
        /* volume 0 rather than not playing: the CD block still sees the tracks run and end as usual */
        extern void cdda_set_volume(int v);
        cdda_set_volume(0);
    }
    rt_init();
    if (getenv("SOUND_DSP")) snd_set_dsp(atoi(getenv("SOUND_DSP")));   /* as the Vita's sound_dsp=0 / 1 */
    if (getenv("SND_IDLE")) snd_set_idle(atoi(getenv("SND_IDLE")));    /* as the Vita's sound_idle=0 / 1 */
    rt_run();
    host_exit(1);
    return 1;
}
