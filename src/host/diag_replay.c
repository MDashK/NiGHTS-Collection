/* Host replay of a diagnostic capture (src/runtime/diag.h): nights_host replay CAPTURE_DIR OUT_DIR
 *
 * The capture's snapshot is drawn again by this machine's code and every file the capturing
 * platform wrote is compared with what the host makes of the same input:
 *   - the VDP1 frame buffer replayed from vdp1.bin (vs the platform's software replay cpu_fb.bin and
 *     vs the frame buffer its renderer showed, shown_fb.bin);
 *   - vdp2_render_snapshot, the split planes in one go and in bands (vs cpu_full / cpu_split1 /
 *     cpu_splitband, all drawn from the same snapshot with the same cpu_fb);
 *   - the shown planes (the Vita's GPU or CPU path) vs the host's split, the shown picture vs the
 *     host's merge of its planes with shown_fb;
 *   - vdp2_gpu_prepare's line table and uniforms, and params.txt line by line;
 *   - with the shaders' C transcription linked in (HOST_EXTRA, see tests/build_host.sh), the GPU
 *     path drawn on this machine (its verdict is in OUT_DIR/log.txt).
 * OUT_DIR gets compare.txt (also printed), the host's own params.txt and pictures (host_*.ppm) and
 * difference maps (diff_*.ppm: differing dots magenta over a dimmed picture).
 * Exit status: 0 when the platform's VDP2 CPU and GPU results all equal the host's, 1 otherwise.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "diag.h"
#include "vdp2_int.h"

void vdp2gpu_host_check(const Vdp2Snapshot *s, const uint32_t *ref, int w, int h) __attribute__((weak));

#define PIC ((size_t)DIAG_PW * DIAG_PH)

static FILE *out_f;
static int n_bad;                      /* comparisons of VDP2 results that found differences */

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#include <stdarg.h>
static void say(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    if (out_f) {
        va_start(ap, fmt);
        vfprintf(out_f, fmt, ap);
        va_end(ap);
    }
}

static void report(const char *what, const DiagDiff *d, int counts)
{
    char t[400];
    diag_diff_text(d, t, sizeof t);
    say("%-58s %s\n", what, t);
    if (counts && d->n) n_bad++;
}

/* magenta where a and b differ (under mask), else a dimmed */
static void diff_ppm(const char *dir, const char *name, const uint32_t *a, int as, const uint32_t *b, int bs, int w, int h,
                     uint32_t mask)
{
    static uint32_t img[PIC];
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint32_t va = a[(size_t)y * as + x], vb = b[(size_t)y * bs + x];
            img[y * w + x] = ((va ^ vb) & mask) ? 0xFFFF00FFu : (va >> 2) & 0x3F3F3Fu;
        }
    diag_write_ppm(dir, name, img, w, h, w);
}

/* params.txt: the lines that differ */
static void compare_params(const char *a_path, const char *b_path)
{
    FILE *a = fopen(a_path, "r"), *b = fopen(b_path, "r");
    if (!a || !b) {
        say("params.txt: %s missing\n", a ? b_path : a_path);
        if (a) fclose(a);
        if (b) fclose(b);
        return;
    }
    static char la[8192], lb[8192];
    int line = 0, ndiff = 0, shown = 0;
    for (;;) {
        char *ra = fgets(la, sizeof la, a), *rb = fgets(lb, sizeof lb, b);
        if (!ra && !rb) break;
        line++;
        if (ra && rb && !strcmp(la, lb)) continue;
        ndiff++;
        if (shown++ < 6) {
            say("  params line %d differs:\n    capture: %s    host:    %s", line, ra ? la : "(end)\n", rb ? lb : "(end)\n");
        }
    }
    fclose(a);
    fclose(b);
    say("%-58s %d lines differ\n", "params.txt (capture vs host)", ndiff);
    if (ndiff) n_bad++;
}

static void counts(const char *what, const uint32_t *t1, int stride, int w, int h)
{
    int c[8], band[16];
    diag_layer_counts(t1, stride, w, h, c, band);
    say("%-14s T1 dots: NBG0 %d NBG1 %d NBG2 %d NBG3 %d RBG0 %d back %d; RBG0 per 16 lines:", what, c[0], c[1], c[2], c[3],
        c[4], c[5]);
    for (int i = 0; i < (h + 15) / 16 && i < 16; i++) say(" %d", band[i]);
    say("\n");
}

/* the split in bands, out of order, by the three workers (what the Vita's helpers do in time) */
static void bands(const Vdp2Snapshot *s, uint32_t *t1, uint32_t *t2, MergeParams *mp)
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

int diag_replay(const char *cap, const char *out)
{
    static DiagBufs hb;                 /* the host's results */
    static DiagRec rec;
    static Vdp2Snapshot s, s2;
    static uint8_t v_cpu_fb[0x40000], v_shown_fb[0x40000], h_fb[0x40000];
    static uint32_t v_full[PIC], v_t1[PIC], v_t2[PIC], v_bt1[PIC], v_bt2[PIC], v_planes[PIC * 2], v_shown[PIC];
    static uint32_t v_pic[DIAG_PIC_WORDS], h_pic[DIAG_PIC_WORDS];
    static uint8_t v_line[VDP2G_LINE_W * VDP2G_LINE_H * 4];
    static MergeParams pmp;
    DiagHeader h;
    char path[1024], path2[1024];

    if (diag_alloc(&hb, &rec)) { fprintf(stderr, "replay: no memory\n"); return 2; }
    if (diag_read_snapshot(cap, &h, &s)) { fprintf(stderr, "replay: %s/snapshot.bin missing or not a capture\n", cap); return 2; }
    snprintf(path, sizeof path, "%s/compare.txt", out);
    out_f = fopen(path, "w");
    say("capture %s: game %s, platform %s (long %d bits, plain char %s), picture %d, game frame %d, display buffer %d\n", cap,
        h.game, h.platform == 1 ? "Vita" : h.platform == 2 ? "host" : "?", h.sizeof_long * 8, h.char_signed ? "signed" : "unsigned",
        h.picture, h.frame, h.display_buf);
    say("settings: vdp2_gpu %d vdp1_exact %d polygon_scale %d helpers %d gpu_check %d; backgrounds of this picture on the %s%s; "
        "VDP1 recording %d events (%d older ones folded into its start), %d lost; cpu_fb from %s\n", h.vdp2_gpu, h.vdp1_exact,
        h.polygon_scale, h.helpers, h.gpu_check, h.on_gpu ? "GPU" : "CPU", h.on_gpu && h.from_cache ? " (from the cell cache)" : "",
        h.rec_events, h.rec_folded, h.rec_lost,
        h.fb_source == 1 ? "the software replay" : h.fb_source == 2 ? "the shown fb" : "the snapshot");

    /* ---- the VDP1 frame buffer ---- */
    int have_cpu_fb = !diag_read_file(cap, "cpu_fb.bin", v_cpu_fb, sizeof v_cpu_fb);
    int have_shown_fb = !diag_read_file(cap, "shown_fb.bin", v_shown_fb, sizeof v_shown_fb);
    if (!have_cpu_fb) memcpy(v_cpu_fb, s.fb, sizeof v_cpu_fb);
    snprintf(path, sizeof path, "%s/vdp1.bin", cap);
    if (!diag_rec_read(&rec, path)) {
        int complete = diag_rec_replay(&rec, h.display_buf, h_fb);
        DiagDiff d;
        say("vdp1.bin: %d events, %d commands, %d texels%s\n", rec.nev, rec.ncmd, rec.ntex,
            complete ? "" : " (incomplete: events were lost)");
        if (h.fb_source == 1) {
            diag_diff_fb(h_fb, v_cpu_fb, &d);
            report("VDP1 software replay: host vs capture (cpu_fb)", &d, 0);
        }
        if (have_shown_fb) {
            diag_diff_fb(h_fb, v_shown_fb, &d);
            report("VDP1: host software replay vs shown fb (GPU on the Vita)", &d, 0);
        }
    } else {
        say("vdp1.bin: none\n");
    }

    /* ---- the host's pictures of the same snapshot (fb = the capture's cpu_fb) ---- */
    memcpy(&s2, &s, sizeof s);
    memcpy(s2.fb, v_cpu_fb, sizeof s2.fb);
    int w = 0, hh = 0;
    memset(hb.full, 0, PIC * 4);
    memset(hb.t1, 0, PIC * 4); memset(hb.t2, 0, PIC * 4);
    memset(hb.bt1, 0, PIC * 4); memset(hb.bt2, 0, PIC * 4);
    vdp2_render_snapshot(&s2, hb.full, &w, &hh);
    vdp2_render_begin_split(&s2, hb.t1, hb.t2, hb.mp);
    if (hb.mp->display_on) vdp2_render_part(0, 0, hb.mp->h);
    bands(&s2, hb.bt1, hb.bt2, hb.bmp);
    memset(hb.line, 0, (size_t)VDP2G_LINE_W * VDP2G_LINE_H * 4);
    int prep_ok = vdp2_gpu_prepare(&s, hb.pic, hb.line, hb.cram, &pmp);
    diag_pic_words(hb.pic, h_pic);
    diag_write_params(out, "params.txt", &s);
    int mw = hb.mp->display_on ? hb.mp->w : 0, mh = hb.mp->display_on ? hb.mp->h : 0;
    say("host: picture %dx%d, split %dx%d (display %s), GPU preparation %s\n", w, hh, hb.mp->w, hb.mp->h,
        hb.mp->display_on ? "on" : "off", prep_ok ? "ok" : "falls back to the CPU");
    diag_write_ppm(out, "host_full.ppm", hb.full, w, hh, w);
    if (mw) diag_write_ppm(out, "host_split_t2.ppm", hb.t2, mw, mh, mw);
    {   /* each background layer alone (VDP2_MASK, vdp2_render.c), no sprites: which layer draws what */
        static const char *const names[5] = {"nbg0", "nbg1", "nbg2", "nbg3", "rbg0"};
        for (int n = 0; n < 5; n++) {
            char mask[8], name[40];
            int lw, lh;
            snprintf(mask, sizeof mask, "%d", 1 << n);
            setenv("VDP2_MASK", mask, 1);
            vdp2_render_snapshot(&s2, hb.tmp, &lw, &lh);
            snprintf(name, sizeof name, "host_layer_%s.ppm", names[n]);
            diag_write_ppm(out, name, hb.tmp, lw, lh, lw);
        }
        unsetenv("VDP2_MASK");
    }
    {
        DiagDiff d;
        diag_diff(hb.bt1, mw, hb.t1, mw, mw, mh, 0xFFFFFFFFu, &d);
        report("host self-check: bands vs one worker T1", &d, 1);
        diag_diff(hb.bt2, mw, hb.t2, mw, mw, mh, 0xFFFFFFFFu, &d);
        report("host self-check: bands vs one worker T2", &d, 1);
        if (mw) {
            vdp2_merge_ref(hb.mp, hb.t1, hb.t2, v_cpu_fb, hb.tmp);
            diag_write_ppm(out, "host_split.ppm", hb.tmp, mw, mh, mw);
            diag_diff(hb.tmp, mw, hb.full, w, mw, mh, 0xFFFFFFFFu, &d);
            report("host self-check: split merged vs full", &d, 1);
        }
    }

    /* ---- the capture's CPU results vs the host's ---- */
    size_t np = (size_t)w * (size_t)hh * 4, ns = (size_t)mw * (size_t)mh * 4;
    DiagDiff d;
    if (!diag_read_file(cap, "cpu_full.bin", v_full, np)) {
        diag_diff(v_full, w, hb.full, w, w, hh, 0xFFFFFFFFu, &d);
        report("cpu_full: capture vs host vdp2_render_snapshot", &d, 1);
        if (d.n) diff_ppm(out, "diff_cpu_full.ppm", v_full, w, hb.full, w, w, hh, 0xFFFFFFFFu);
    } else say("cpu_full.bin: missing or not %dx%d\n", w, hh);
    if (ns && !diag_read_file(cap, "cpu_split1_t1.bin", v_t1, ns) && !diag_read_file(cap, "cpu_split1_t2.bin", v_t2, ns)) {
        diag_diff(v_t1, mw, hb.t1, mw, mw, mh, 0xFFFFFFFFu, &d);
        report("cpu_split1 T1: capture vs host", &d, 1);
        diag_diff(v_t2, mw, hb.t2, mw, mw, mh, 0xFFFFFFFFu, &d);
        report("cpu_split1 T2: capture vs host", &d, 1);
        counts("capture split1", v_t1, mw, mw, mh);
    } else if (ns) say("cpu_split1_t1/t2.bin: missing or not %dx%d\n", mw, mh);
    if (ns && !diag_read_file(cap, "cpu_splitband_t1.bin", v_bt1, ns) && !diag_read_file(cap, "cpu_splitband_t2.bin", v_bt2, ns)) {
        diag_diff(v_bt1, mw, hb.t1, mw, mw, mh, 0xFFFFFFFFu, &d);
        report("cpu_splitband T1 (platform's workers): capture vs host", &d, 1);
        if (d.n) diff_ppm(out, "diff_splitband_t1.ppm", v_bt1, mw, hb.t1, mw, mw, mh, 0xFFFFFFFFu);
        diag_diff(v_bt2, mw, hb.t2, mw, mw, mh, 0xFFFFFFFFu, &d);
        report("cpu_splitband T2 (platform's workers): capture vs host", &d, 1);
        counts("capture bands", v_bt1, mw, mw, mh);
    }
    counts("host split", hb.t1, mw, mw, mh);

    /* ---- what was shown ---- */
    if (ns && !diag_read_file(cap, "shown_planes.bin", v_planes, PIC * 4 * 2)) {
        diag_diff(v_planes, DIAG_PW, hb.t1, mw, mw, mh, 0xFFFFFFFFu, &d);
        report(h.on_gpu ? "shown planes T1 (GPU): capture vs host split" : "shown planes T1 (CPU bands): capture vs host split", &d, 1);
        if (d.n) diff_ppm(out, "diff_shown_t1.ppm", v_planes, DIAG_PW, hb.t1, mw, mw, mh, 0xFFFFFFFFu);
        diag_diff(v_planes + (size_t)256 * DIAG_PW, DIAG_PW, hb.t2, mw, mw, mh, 0xFFFFFFFFu, &d);
        report(h.on_gpu ? "shown planes T2 (GPU): capture vs host split" : "shown planes T2 (CPU bands): capture vs host split", &d, 1);
        counts("shown planes", v_planes, DIAG_PW, mw, mh);
        diag_write_ppm(out, "capture_shown_t1.ppm", v_planes, mw, mh, DIAG_PW);
        diag_write_ppm(out, "capture_shown_t2.ppm", v_planes + (size_t)256 * DIAG_PW, mw, mh, DIAG_PW);
        diag_diff(v_planes + (size_t)256 * DIAG_PW, DIAG_PW, hb.t2, mw, mw, mh, 0xFFFFFFFFu, &d);
        if (d.n) diff_ppm(out, "diff_shown_t2.ppm", v_planes + (size_t)256 * DIAG_PW, DIAG_PW, hb.t2, mw, mw, mh, 0xFFFFFFFFu);
    }
    if (h.shown_w > 0 && h.shown_h > 0 && h.shown_w <= DIAG_PW && h.shown_h <= DIAG_PH &&
        !diag_read_file(cap, "shown.bin", v_shown, (size_t)h.shown_w * (size_t)h.shown_h * 4)) {
        if (h.shown_w == mw && h.shown_h == mh && have_shown_fb) {
            vdp2_merge_ref(hb.mp, hb.t1, hb.t2, v_shown_fb, hb.tmp);
            diag_diff(v_shown, mw, hb.tmp, mw, mw, mh, 0xFFFFFFu, &d);
            report("shown picture: capture vs host merge(host split, shown fb)", &d, 1);
            if (d.n) diff_ppm(out, "diff_shown.ppm", v_shown, mw, hb.tmp, mw, mw, mh, 0xFFFFFFu);
            diag_write_ppm(out, "host_shown_fb.ppm", hb.tmp, mw, mh, mw);
        } else {
            say("shown picture %dx%d: not the host split's %dx%d\n", h.shown_w, h.shown_h, mw, mh);
        }
        if (h.shown_w == w && h.shown_h == hh) {
            diag_diff(v_shown, w, hb.full, w, w, hh, 0xFFFFFFu, &d);
            report("shown picture: capture vs host full (cpu_fb)", &d, 0);
        }
    }

    /* ---- the GPU path's preparation and the compositor's state ---- */
    if (!diag_read_file(cap, "prep_line.bin", v_line, sizeof v_line)) {
        diag_diff((const uint32_t *)v_line, VDP2G_LINE_W, (const uint32_t *)hb.line, VDP2G_LINE_W, VDP2G_LINE_W,
                  hb.pic->display_on ? hb.pic->h : 0, 0xFFFFFFFFu, &d);
        report(h.prep_ok ? "prep line table: capture vs host" : "prep line table (capture: fell back): capture vs host", &d, 1);
    }
    if (!diag_read_file(cap, "prep_pic.bin", v_pic, sizeof v_pic)) {
        diag_diff(v_pic, DIAG_PIC_WORDS, h_pic, DIAG_PIC_WORDS, DIAG_PIC_WORDS, 1, 0xFFFFFFFFu, &d);
        report("prep uniforms: capture vs host", &d, 1);
    }
    snprintf(path, sizeof path, "%s/params.txt", cap);
    snprintf(path2, sizeof path2, "%s/params.txt", out);
    compare_params(path, path2);

    if (vdp2gpu_host_check && hb.mp->display_on) {
        say("GPU passes transcribed in C on the host: see %s/log.txt (VDP2GPU_CHECK lines; no line = no difference)\n", out);
        vdp2gpu_host_check(&s2, hb.full, w, hh);
    }
    say("result: %s\n", n_bad ? "DIFFERENCES (see above)" : "the capture's VDP2 results equal the host's");
    if (out_f) fclose(out_f);
    return n_bad ? 1 : 0;
}
