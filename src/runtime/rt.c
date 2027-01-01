/* The runtime: dispatch to recompiled code, the scheduler (scan lines, interrupts), the slave.
 *
 * Time: the master's cycle budget is one scan line; rt_poll (called by the generated code at
 * backward branches and function entries once the budget is spent) advances the line, raises the
 * interrupts of that line (VBlank-IN / -OUT, timers), hands finished pictures to the host and
 * accepts interrupts the way the SH-2 does (SR / PC pushed, handler run, rte back).
 *
 * The slave CPU only ever runs the job loop at 0x06005F70: wait for SINIT (the master's write to
 * 0x21000000, see mem.c), run one queued job, signal the master with MINIT. That loop is done here
 * in C (slave_service), and the jobs run as recompiled code on the slave's context at the moment
 * the master signals, so both CPUs share one host thread with no locking. The jobs (the ground,
 * 3D models the master hands over, the slave's sort lists) are thus done when the master goes on:
 * its waits for MINIT end at once.
 */
#include <setjmp.h>
#include <stdlib.h>
#include <string.h>

#include "saturn.h"
#include "game.h"

SH2 cpu_master, cpu_slave;
uint64_t perf_acc[PERF_N];
int rt_sound_thread;      /* the host calls snd_run itself (paced by the audio output) */
int rt_async_video;       /* the host composes the picture in a thread of its own */
const GameConfig *game;

/* ---- modules -------------------------------------------------------------------------------- */
typedef struct Module {
    const GenModule *gm;
    sh2_fn *tab;              /* (addr - base) / 2 -> function */
    const GenFunc **func;     /* same index -> table entry (for the signature) */
} Module;

#define MAX_MODULES 32
static Module mods[MAX_MODULES];
static int nmods;
static Module *last_overlay;  /* the overlay that matched last */

void rt_register_modules(const GenModule *gm, int count)
{
    nmods = 0;
    for (int i = 0; i < count && nmods < MAX_MODULES; i++) {
        Module *m = &mods[nmods++];
        m->gm = &gm[i];
        m->tab = (sh2_fn *)calloc(gm[i].size / 2 + 1, sizeof(sh2_fn));
        m->func = (const GenFunc **)calloc(gm[i].size / 2 + 1, sizeof(GenFunc *));
        for (int pass = 0; pass < 2; pass++)          /* function entries first, then resume points */
            for (int k = 0; k < gm[i].count; k++) {
                const GenFunc *f = &gm[i].funcs[k];
                if ((int)f->resume != pass) continue;
                uint32_t o = (f->addr - gm[i].base) / 2;
                if (pass && m->tab[o]) continue;
                m->tab[o] = f->fn;
                m->func[o] = f;
            }
    }
    last_overlay = NULL;
}

static int resident(const GenFunc *f)
{
    uint8_t *p = mem_page[f->addr >> 16];
    if (!p) return 0;
    p += f->addr & 0xFFFF;
    if (be32(p) != f->sig[0] || be32(p + 4) != f->sig[1]) return 0;
    if (f->chk)
        for (const uint32_t *k = f->chk; *k; k += 2) {
            uint8_t *q = mem_page[k[0] >> 16];
            if (!q || be32(q + (k[0] & 0xFFFF)) != k[1]) return 0;
        }
    return 1;
}

static const GenFunc *lookup_in(Module *m, uint32_t a)
{
    if (a < m->gm->base || a >= m->gm->base + m->gm->size) return NULL;
    uint32_t o = (a - m->gm->base) / 2;
    if (!m->tab[o] || !resident(m->func[o])) return NULL;
    return m->func[o];
}

int rt_interpret_all;              /* development: run everything in the interpreter */
uint32_t rt_interp_lo, rt_interp_hi;   /* development: the functions with an entry in [lo, hi) interpreted */

static const GenFunc *lookup_entry(uint32_t a)
{
    if (rt_interpret_all) return NULL;
    a &= 0x07FFFFFFu;
    if (a >= rt_interp_lo && a < rt_interp_hi) return NULL;
    if (a < 0x06000000u || a >= 0x06100000u) return NULL;
    Module *mainm = &mods[0];
    if (a >= mainm->gm->base && a < mainm->gm->base + mainm->gm->size)
        return mainm->func[(a - mainm->gm->base) / 2];
    const GenFunc *f;
    if (last_overlay && (f = lookup_in(last_overlay, a))) return f;
    for (int i = 1; i < nmods; i++) {
        if (&mods[i] == last_overlay) continue;
        if ((f = lookup_in(&mods[i], a))) { last_overlay = &mods[i]; return f; }
    }
    return NULL;
}

sh2_fn rt_lookup(uint32_t a)
{
    const GenFunc *f = lookup_entry(a);
    return f ? f->fn : NULL;
}

/* code with no recompiled function: reported once per address, then interpreted */
#define MISS_MAX 4096
static uint32_t miss[MISS_MAX];
static int nmiss;
static FILE *missf;

static void report_miss(uint32_t a)
{
    for (int i = 0; i < nmiss; i++) if (miss[i] == a) return;
    if (nmiss < MISS_MAX) miss[nmiss++] = a;
    if (!missf) {
        char path[512];
        snprintf(path, sizeof path, "%s/missing.txt", host_data_path());
        missf = fopen(path, "w");
    }
    const char *mod = "main";
    if (a >= 0x060A0000u) mod = last_overlay ? last_overlay->gm->name : "?";
    if (missf) { fprintf(missf, "%s %08X\n", mod, a); fflush(missf); }
    LOGI("interpreting %08X (no recompiled function)", a);
}

static int depth;
static unsigned n_unwind, n_interp;     /* since the last perf line: returns elsewhere, interpreted calls */

/* a call returned somewhere else than the instruction after it (reported once per pair): the
 * native frames return up to the caller that expects that address (see sh2.h), counted for the log */
void rt_ret_mismatch(SH2 *c, uint32_t expected)
{
    static uint32_t seen[256][2];
    static int n;
    n_unwind++;
    for (int i = 0; i < n; i++) if (seen[i][0] == expected && seen[i][1] == c->pc) return;
    if (n < 256) { seen[n][0] = expected; seen[n][1] = c->pc; n++; }
    rt_log("return mismatch: expected %08X, got %08X (r15 %08X pr %08X)", expected, c->pc, c->r[15], c->pr);
}

void rt_dispatch(SH2 *c, uint32_t target)
{
    if (bios_call(c, target)) return;
    const GenFunc *e = lookup_entry(target);
    if (++depth > 4000) {
        rt_log("FATAL: dispatch depth %d at %08X", depth, target);
        host_exit(3);
    }
    if (e) {
        if (e->resume) c->resume = target & 0x07FFFFFFu;
        e->fn(c);
    } else {
        if (rt_interpret_all) { }
        else if ((target & 0x07F00000u) == 0x06000000u || (target & 0x07F00000u) == 0x00200000u) report_miss(target & 0x07FFFFFFu);
        else rt_log("jump to %08X (not RAM), pr %08X", target, c->pr);
        c->pc = target;
        n_interp++;
        sh2_interp_function(c, 1);
    }
    depth--;
}

/* ---- time ----------------------------------------------------------------------------------- */
#define CYC_LINE 1820                   /* 28.4 MHz / 15.625 kHz (PAL), 28.6 MHz / 15.734 kHz (NTSC) */
#define PAL_LINES 313
#define NTSC_LINES 263

static uint64_t time_base;              /* cycles at the start of the current line */
static int line;                        /* current scan line */
static int frames;
static int vblank;

uint64_t rt_now(void) { return time_base + (uint64_t)(CYC_LINE - (cpu_master.cycles > CYC_LINE ? CYC_LINE : cpu_master.cycles)); }
int rt_frame_count(void) { return frames; }

static uint32_t picture[704 * 512];

#ifndef __vita__
/* development (BAND_CHECK=1): the picture drawn in bands of 16 lines by both workers, out of order,
 * as the Vita's two video threads do, must equal the picture drawn in one go */
static void band_check(const uint32_t *ref, int w, int h)
{
    static Vdp2Snapshot snap;
    static uint32_t pix[704 * 512];
    static int bad, checked;
    int w2, h2;
    vdp2_snapshot(&snap);
    vdp2_render_begin(&snap, pix, &w2, &h2);
    int nb = (h2 + 15) / 16;
    for (int i = 0; i < nb; i++) {
        int b = (i * 7) % nb;                             /* a scrambled order, both workers */
        if ((nb % 7) == 0) b = nb - 1 - i;
        vdp2_render_part(i & 1, b * 16, b * 16 + 16 < h2 ? b * 16 + 16 : h2);
    }
    checked++;
    if (w2 != w || h2 != h || memcmp(pix, ref, (size_t)w * h * 4)) {
        if (bad++ < 10) rt_log("BAND_CHECK: frame %d differs", frames);
    }
    if (checked % 500 == 0) rt_log("BAND_CHECK: %d pictures checked, %d differ", checked, bad);
    vdp2_render(pix, &w2, &h2);                           /* leave the renderer as it was */
}

/* development (SPLIT_CHECK=1): the picture composed without the sprite layer (T1 / T2, two workers)
 * and merged with the frame buffer by vdp2_merge_ref, as the Vita's GPU path does it, must equal
 * the picture drawn in one go */
static void split_check(const uint32_t *ref, int w, int h)
{
    static Vdp2Snapshot snap;
    static uint32_t t1[704 * 512], t2[704 * 512], pix[704 * 512];
    static MergeParams mp;
    static int bad, checked;
    int w2, h2;
    vdp2_snapshot(&snap);
    vdp2_render_begin_split(&snap, t1, t2, &mp);
    vdp2_render_part(1, mp.h / 2, mp.h);
    vdp2_render_part(0, 0, mp.h / 2);
    vdp2_merge_ref(&mp, t1, t2, snap.fb, pix);
    checked++;
    if (mp.w != w || mp.h != h || memcmp(pix, ref, (size_t)w * h * 4)) {
        int n = 0, first = -1;
        if (mp.w == w && mp.h == h)
            for (int i = 0; i < w * h; i++) if (pix[i] != ref[i]) { if (first < 0) first = i; n++; }
        if (bad++ < 10) {
            if (first >= 0)
                rt_log("SPLIT_CHECK: frame %d differs: %d dots, first at %d,%d: %08X instead of %08X (T1 %08X T2 %08X fb %04X)",
                       frames, n, first % w, first / w, pix[first], ref[first], t1[first], t2[first],
                       (first % w) < 512 && first / w < 256 ? be16(snap.fb + ((first / w) * 512 + first % w) * 2) : 0);
            else
                rt_log("SPLIT_CHECK: frame %d differs: %dx%d instead of %dx%d", frames, mp.w, mp.h, w, h);
        }
    }
    if (checked % 500 == 0) rt_log("SPLIT_CHECK: %d pictures checked, %d differ", checked, bad);
    vdp2_render(pix, &w2, &h2);                           /* leave the renderer as it was */
}

/* development (VDP2GPU_CHECK=N): every N-th picture drawn again the way the Vita's GPU draws the
 * backgrounds (vdp2_gpu.c's preparation, then a C transcription of the shaders kept outside the
 * repository, linked in by tests/build_host.sh's HOST_EXTRA), which compares and logs */
void vdp2gpu_host_check(const Vdp2Snapshot *s, const uint32_t *ref, int w, int h) __attribute__((weak));
static void vdp2gpu_check(const uint32_t *ref, int w, int h)
{
    static Vdp2Snapshot snap;
    static uint32_t pix[704 * 512];
    static int every, n;
    int w2, h2;
    if (!every) {
        every = atoi(getenv("VDP2GPU_CHECK"));
        if (every < 1) every = 1;
        if (!vdp2gpu_host_check) rt_log("VDP2GPU_CHECK: the transcription is not linked in (HOST_EXTRA)");
    }
    if (!vdp2gpu_host_check || n++ % every) return;
    vdp2_snapshot(&snap);
    vdp2gpu_host_check(&snap, ref, w, h);
    vdp2_render(pix, &w2, &h2);                           /* leave the renderer as it was */
}

/* development (MERGE_CHECK=N): every N-th picture's sprite merge done again the way the Vita's GPU
 * does it (a C transcription of the merge programs kept outside the repository, linked in with
 * HOST_EXTRA), which compares with vdp2_merge_ref and logs */
void merge_host_check(const Vdp2Snapshot *s, const uint32_t *ref, int w, int h) __attribute__((weak));
static void merge_check(const uint32_t *ref, int w, int h)
{
    static Vdp2Snapshot snap;
    static uint32_t pix[704 * 512];
    static int every, n;
    int w2, h2;
    if (!every) {
        every = atoi(getenv("MERGE_CHECK"));
        if (every < 1) every = 1;
        if (!merge_host_check) rt_log("MERGE_CHECK: the transcription is not linked in (HOST_EXTRA)");
    }
    if (!merge_host_check || n++ % every) return;
    vdp2_snapshot(&snap);
    merge_host_check(&snap, ref, w, h);
    vdp2_render(pix, &w2, &h2);                           /* leave the renderer as it was */
}

/* development (HIDE_STAT=N, t28): every N-th picture, the share of its dots where a sprite dot is
 * surely on top without colour calculation (its priority >= every background dot's of the picture,
 * the sprite window lets it show): the dots whose backgrounds the GPU could skip */
static void hide_stat(void)
{
    static Vdp2Snapshot snap;
    static uint32_t t1[704 * 256], t2[704 * 256];
    static MergeParams mp;
    static int every, n;
    static double s_tot, s_top, s_hide;
    if (!every) { every = atoi(getenv("HIDE_STAT")); if (every < 1) every = 1; }
    if (n++ % every) return;
    vdp2_snapshot(&snap);
    vdp2_render_begin_split(&snap, t1, t2, &mp);
    if (!mp.display_on) return;
    vdp2_render_part(0, 0, mp.h);
    int w = mp.w, h = mp.h, pmax = 0;
    for (int i = 0; i < w * h; i++) {
        int p1 = (int)((t1[i] >> 24) & 7), p2 = (int)((t2[i] >> 24) & 7);
        if (((t1[i] >> 28) & 7) != 5 && p1 > pmax) pmax = p1;
        if (p2 > pmax) pmax = p2;
    }
    unsigned top = 0, hide = 0;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int i = y * w + x;
            if (!(t2[i] >> 31) || (x >> mp.spr_half) >= 512) continue;
            const uint8_t *q = snap.fb + (y * 512 + (x >> mp.spr_half)) * 2;
            uint32_t sp = (uint32_t)(q[0] << 8 | q[1]), sc = 0;
            int pri = 0;
            if (!sp) continue;
            if ((sp & 0x8000) && mp.spclmd) { sc = 1; pri = mp.rgb_sprite_prio; }
            else {
                int pr, dc;
                switch (mp.sptype) {
                case 0: pr = (sp >> 14) & 3; dc = sp & 0x7FF; break;
                case 1: pr = (sp >> 13) & 7; dc = sp & 0x7FF; break;
                case 2: pr = (sp >> 14) & 1; dc = sp & 0x7FF; break;
                case 3: pr = (sp >> 13) & 3; dc = sp & 0x7FF; break;
                case 4: pr = (sp >> 13) & 3; dc = sp & 0x3FF; break;
                case 5: pr = (sp >> 12) & 7; dc = sp & 0x7FF; break;
                case 6: pr = (sp >> 12) & 7; dc = sp & 0x3FF; break;
                default: pr = (sp >> 12) & 7; dc = sp & 0x1FF; break;
                }
                sc = dc != 0;
                pri = mp.sp_prio[pr];
            }
            if (!sc || !pri) continue;
            if (mp.sp_cc_en && vdp2_sprite_cc(mp.sp_cc_cond, mp.sp_cc_num, pri, sp)) continue;
            if (pri >= (int)((t1[i] >> 24) & 7)) top++;
            if (pri >= pmax) hide++;
        }
    {   /* the merge must not change when those dots' T1 / T2 are what the GPU's hide pass leaves there
         * (the packed texel 0, 40, 0, 104: the back screen with priority 0, no colour calculation, the
         * sprite allowed): vdp2_merge_ref of both, compared */
        static uint32_t h1[704 * 256], h2[704 * 256], o1[704 * 256], o2[704 * 256];
        static unsigned bad, pics;
        memcpy(h1, t1, sizeof(uint32_t) * (size_t)(w * h));
        memcpy(h2, t2, sizeof(uint32_t) * (size_t)(w * h));
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                int i = y * w + x;
                if (!(t2[i] >> 31) || (x >> mp.spr_half) >= 512) continue;
                const uint8_t *q = snap.fb + (y * 512 + (x >> mp.spr_half)) * 2;
                uint32_t sp = (uint32_t)(q[0] << 8 | q[1]);
                if (!sp) continue;
                int pri, dc = 1;
                if ((sp & 0x8000) && mp.spclmd) pri = mp.rgb_sprite_prio;
                else {
                    int pr;
                    switch (mp.sptype) {
                    case 0: pr = (sp >> 14) & 3; dc = sp & 0x7FF; break;
                    case 1: pr = (sp >> 13) & 7; dc = sp & 0x7FF; break;
                    case 2: pr = (sp >> 14) & 1; dc = sp & 0x7FF; break;
                    case 3: pr = (sp >> 13) & 3; dc = sp & 0x7FF; break;
                    case 4: pr = (sp >> 13) & 3; dc = sp & 0x3FF; break;
                    case 5: pr = (sp >> 12) & 7; dc = sp & 0x7FF; break;
                    case 6: pr = (sp >> 12) & 7; dc = sp & 0x3FF; break;
                    default: pr = (sp >> 12) & 7; dc = sp & 0x1FF; break;
                    }
                    pri = mp.sp_prio[pr];
                }
                if (!dc || !pri || pri < (pmax > 1 ? pmax : 1)) continue;
                if (mp.sp_cc_en && vdp2_sprite_cc(mp.sp_cc_cond, mp.sp_cc_num, pri, sp)) continue;
                h1[i] = (h1[i] & 0xFFFFFFu) | 5u << 28;     /* the back screen: priority 0, no CC */
                h2[i] = (h2[i] & 0xFFFFFFu) | 1u << 31;     /* priority 0, the sprite allowed */
            }
        vdp2_merge_ref(&mp, t1, t2, snap.fb, o1);
        vdp2_merge_ref(&mp, h1, h2, snap.fb, o2);
        unsigned d = 0;
        for (int i = 0; i < w * h; i++) d += (o1[i] & 0xFFFFFFu) != (o2[i] & 0xFFFFFFu);
        pics++;
        if (d) bad++;
        if (d && bad <= 8) rt_log("HIDE_STAT frame %d: the merge with the hidden dots DIFFERS in %u dots", rt_frame_count(), d);
        if (n % (every * 25) == 1) rt_log("HIDE_STAT: merge with the hidden dots: %u of %u pictures differ", bad, pics);
    }
    {
        static uint32_t pix[704 * 512];
        int w2, h2;
        vdp2_render(pix, &w2, &h2);                       /* leave the renderer as it was */
    }
    s_tot += (double)w * h;
    s_top += top;
    s_hide += hide;
    if (n % (every * 25) == 1)
        rt_log("HIDE_STAT frame %d: %dx%d, backgrounds' top priority %d: sprite on top without CC %.1f%%, of them hideable "
               "(priority >= the top) %.1f%% of the picture; so far %.1f%% / %.1f%%", rt_frame_count(), w, h, pmax,
               100.0 * top / (w * h), 100.0 * hide / (w * h), 100.0 * s_top / s_tot, 100.0 * s_hide / s_tot);
}
#endif

static void advance_line(void)
{
    time_base += CYC_LINE;
    cpu_master.cycles += CYC_LINE;
    line++;
    int total = vdp2_pal() ? PAL_LINES : NTSC_LINES;
    int vis = vdp2_lines();
    if (line >= total) {
        line = 0;
        vblank = 0;
        vdp2_set_status(0, 0, 0);
        scu_raise(SCU_VBLANK_OUT);
        vdp1_vblank_out();
    } else if (line == vis) {
        vblank = 1;
        vdp2_set_status(1, 0, line);
        scu_raise(SCU_VBLANK_IN);
        vdp1_vblank_in();
#ifdef LOAD_TRACE
        {   /* work/t7: what the master does field by field (frames LT_FROM .. LT_TO of the environment) */
            extern int lt_taken[0x80];
            static int from = -1, to;
            if (from < 0) { const char *e = getenv("LT_FROM"); from = e ? atoi(e) : 0; e = getenv("LT_TO"); to = e ? atoi(e) : 1 << 30; }
            int fr = rt_frame_count();
            if (fr >= from && fr <= to) {
                char b[200];
                int k = 0;
                for (int v = 0; v < 0x80; v++)
                    if (lt_taken[v] && k < 150) k += snprintf(b + k, sizeof b - (size_t)k, " %02X:%d", v, lt_taken[v]);
                b[k] = 0;
                extern uint32_t scu_reg_lt(int o);
                {   /* code addresses on the master's stack: the calls it is inside */
                    char cs[400];
                    int q = 0;
                    for (uint32_t a = cpu_master.r[15]; a < 0x06002000u && q < 380; a += 4) {
                        uint32_t v = RD32(&cpu_master, a);
                        if (v >= 0x06004000u && v < 0x06100000u && !(v & 1)) q += snprintf(cs + q, sizeof cs - (size_t)q, " %08X", v);
                    }
                    cs[q] = 0;
                    rt_log("LT stack r15 %08X:%s", cpu_master.r[15], cs);
                }
                rt_log("LT slave vbr %08X imask %u v41 %08X v43 %08X v64 %08X pc %08X", cpu_slave.vbr, (unsigned)cpu_slave.imask,
                       RD32(&cpu_slave, cpu_slave.vbr + 0x41 * 4), RD32(&cpu_slave, cpu_slave.vbr + 0x43 * 4),
                       RD32(&cpu_slave, cpu_slave.vbr + 0x64 * 4), cpu_slave.pc);
                rt_log("LT frame %d pc %08X pr %08X imask %u ims %04X t0c %X t1s %X t1md %X taken%s", fr, cpu_master.pc,
                       cpu_master.pr, (unsigned)cpu_master.imask, (unsigned)scu_ims(), (unsigned)scu_reg_lt(0x90),
                       (unsigned)scu_reg_lt(0x94), (unsigned)scu_reg_lt(0x98), b);
            }
            memset(lt_taken, 0, sizeof lt_taken);
        }
#endif
        int w = 0, h = 0;
        uint64_t t0 = host_time_us();
        if (rt_async_video) {
            /* the host copies the state and composes it elsewhere; with vdp1_gpu != 0 it also queues
             * the picture itself there: vq_push_frame(vdp1_display_buf(), its snapshot) */
            host_vblank();
#ifndef __vita__
        } else if (getenv("MOTION")) {                 /* development (t42): what moves per field, no picture made */
            host_vblank();
#endif
        } else {
            vdp2_render(picture, &w, &h);
            /* a synchronous host: its queue consumer (checks, replay) sees the picture here */
            if (vdp1_gpu) vq_push_frame(vdp1_display_buf(), NULL);
        }
#ifndef __vita__
        if (getenv("BAND_CHECK")) band_check(picture, w, h);
        if (getenv("SPLIT_CHECK")) split_check(picture, w, h);
        if (getenv("VDP2GPU_CHECK")) vdp2gpu_check(picture, w, h);
        if (getenv("MERGE_CHECK")) merge_check(picture, w, h);
        if (getenv("HIDE_STAT")) hide_stat();
        { extern uint8_t vdp2_reg[]; CENSUS(census_vdp2_frame(vdp2_reg)); }
#endif
        perf_acc[PERF_VDP2] += host_time_us() - t0;
        frames++;
        vdp1_after_picture();
        {
            static uint64_t last, interp_count0;
            uint64_t now = host_time_us();
            if (last) perf_acc[PERF_TOTAL] += now - last;
            last = now;
            if (frames % 250 == 0) {
                /* vdp1 and vdp2 hold the waits for the video thread (a free list or queue slot);
                 * vdp2 the snapshot and the pacing sleep (the Vita's host_vblank) */
                rt_log("perf (ms/frame over 250 frames): total %.2f  vdp2 %.2f  vdp1 %.2f  sound %.2f  cpu+rest %.2f"
                       " | snapshot %.2f  pacing sleep %.2f  waiting for the video thread %.2f | %u returns elsewhere, %u interpreted calls,"
                       " %.0f instructions interpreted per frame",
                       perf_acc[PERF_TOTAL] / 250000.0, perf_acc[PERF_VDP2] / 250000.0, perf_acc[PERF_VDP1] / 250000.0,
                       perf_acc[PERF_SOUND] / 250000.0,
                       (double)(perf_acc[PERF_TOTAL] - perf_acc[PERF_VDP2] - perf_acc[PERF_VDP1] - perf_acc[PERF_SOUND]) / 250000.0,
                       perf_acc[PERF_SNAP] / 250000.0, perf_acc[PERF_PACE] / 250000.0, perf_acc[PERF_WAIT] / 250000.0,
                       n_unwind, n_interp, (double)(sh2_interp_count - interp_count0) / 250.0);
                {   /* t43: the textures kept between lists (vdp1.c) */
                    unsigned long tx[6];
                    vdp1_tex_stats(tx);
                    if (tx[0]) rt_log("vdp1 textures per frame: %.1f asked, %.1f found, %.1f checked again, %.1f moved, %.1f decoded (%.0f texels)",
                                      tx[0] / 250.0, tx[1] / 250.0, tx[2] / 250.0, tx[3] / 250.0, tx[4] / 250.0, tx[5] / 250.0);
                }
                interp_count0 = sh2_interp_count;
                for (int i = 0; i < PERF_N; i++) perf_acc[i] = 0;
                n_unwind = n_interp = 0;
            }
        }
        if (!rt_async_video) host_frame(picture, w, h);
    } else {
        vdp2_set_status(vblank, 0, line);
    }
    if (line < vis) scu_raise(SCU_HBLANK_IN);
    scu_line(line, vis);
    cdb_tick(CYC_LINE);
    /* sound: 44100 / 15625 = 2.8224 samples per line, 44100 / 15734 at 60 Hz (unless the host runs it
     * in a thread of its own) */
    if (rt_sound_thread) return;
    static int frac;
    static int16_t abuf[2 * 8];
    const int line_hz = vdp2_pal() ? 15625 : 15734;
    frac += 44100;
    int n = frac / line_hz;
    frac -= n * line_hz;
    uint64_t ts = host_time_us();
    snd_run(n, abuf);
    cdda_mix(abuf, n);
    perf_acc[PERF_SOUND] += host_time_us() - ts;
    host_audio(abuf, n);
}

/* ---- interrupts ----------------------------------------------------------------------------- */
#ifdef LOAD_TRACE
int lt_taken[0x80];
/* writes to the game mode word (0x060FFC00): who makes them */
void lt_watch(SH2 *c, uint32_t a, uint32_t v, int size)
{
    char cs[300];
    int q = 0;
    for (uint32_t s = c->r[15]; s < (c->id ? 0x06001000u : 0x06002000u) && q < 280; s += 4) {
        uint32_t w = RD32(c, s);
        if (w >= 0x06004000u && w < 0x06100000u && !(w & 1)) q += snprintf(cs + q, sizeof cs - (size_t)q, " %08X", w);
    }
    cs[q] = 0;
    rt_log("LT mode write %08X = %X (size %d) frame %d cpu %d pr %08X stack%s", a, v, size, rt_frame_count(), c->id, c->pr, cs);
    if ((a & 3) == 0 && size == 1 && c->pr == 0x0600D20Au) {
        /* a task: the runner pushed its node + 16 before calling node->func (node + 12) */
        for (uint32_t s = c->r[15]; s < 0x06002000u; s += 4)
            if (RD32(c, s) == 0x0600D20Au) {
                uint32_t node = RD32(c, s + 4) - 16;
                rt_log("LT   task node %08X func %08X data %08X %08X %08X %08X", node, RD32(c, node + 12), RD32(c, node + 16),
                       RD32(c, node + 20), RD32(c, node + 24), RD32(c, node + 28));
                break;
            }
    }
}
#endif
#define HLE_SCU_WRAPPER 0x00000600u      /* vector table entries of the BIOS's SCU interrupt wrapper */
#define HLE_RETURN      0x00000FF0u      /* return address of handlers called by the wrapper */

static int take_interrupt(SH2 *c)
{
    int level, vec;
    if (c != &cpu_master) return 0;
    int src = scu_pending(&level, &vec);
    if (src < 0 || level <= (int)c->imask) return 0;
    scu_ack(src);
#ifdef LOAD_TRACE
    { extern int lt_taken[0x80]; lt_taken[vec & 0x7F]++; }
#endif
    uint32_t resume = c->pc;
    uint32_t entry = RD32(c, c->vbr + (uint32_t)vec * 4);
    uint32_t handler;
    LOGV("interrupt %02X level %d at %08X", vec, level, resume);
    if (entry == HLE_SCU_WRAPPER + (uint32_t)vec * 4) {
        /* BIOS wrapper: the handler is an ordinary function; registers saved around it */
        if (!bios_scu_handler(vec, &handler) || handler == 0) return 1;
        uint32_t save[16], mach = c->mach, macl = c->macl, pr = c->pr, gbr = c->gbr, t = c->t;
        uint32_t sr = sh2_get_sr(c);
        memcpy(save, c->r, sizeof save);
        c->r[15] -= 8;
        WR32(c, c->r[15] + 4, sr);
        WR32(c, c->r[15], resume);
        c->imask = (uint32_t)level;
        c->pr = HLE_RETURN;
        rt_dispatch(c, handler);
        memcpy(c->r, save, sizeof save);
        c->mach = mach; c->macl = macl; c->pr = pr; c->gbr = gbr;
        sh2_set_sr(c, sr);
        c->t = t;
        c->pc = resume;
        return 1;
    }
    handler = sh2_exception(c, (uint32_t)vec, resume);
    c->imask = (uint32_t)level;
    rt_dispatch(c, handler);           /* returns with rte: c->pc = resume, SR restored */
    return 1;
}

/* development: where the master spends its time (one sample per rt_poll) */
int rt_profile;
static uint32_t prof_pc[1 << 16];
static uint32_t prof_n[1 << 16];

static void profile_sample(uint32_t pc)
{
    uint32_t h = (pc >> 1) & 0xFFFF;
    for (int i = 0; i < 16; i++, h = (h + 1) & 0xFFFF) {
        if (prof_pc[h] == pc || !prof_pc[h]) { prof_pc[h] = pc; prof_n[h]++; return; }
    }
}

void rt_profile_dump(FILE *f)
{
    for (int i = 0; i < (1 << 16); i++)
        if (prof_n[i]) fprintf(f, "%08X %u\n", prof_pc[i], prof_n[i]);
}

void rt_poll(SH2 *c)
{
    if (c != &cpu_master) {             /* a slave job: no time, no interrupts */
        c->cycles = 1 << 20;
        return;
    }
#ifdef LOAD_TRACE
    if (rt_profile) {
        static int from = -1, to;
        if (from < 0) { const char *e = getenv("LT_FROM"); from = e ? atoi(e) : 0; e = getenv("LT_TO"); to = e ? atoi(e) : 1 << 30; }
        if (rt_frame_count() >= from && rt_frame_count() <= to) profile_sample(c->pc);
    }
#else
    if (rt_profile) profile_sample(c->pc);
#endif
    while (c->cycles <= 0) advance_line();
    c->irq_pending = 0;
    take_interrupt(c);
}

void rt_sleep(SH2 *c)
{
    uint32_t pc = c->pc;
    for (int i = 0; i < PAL_LINES * 4; i++) {
        c->cycles = 0;
        advance_line();
        if (take_interrupt(c)) break;
    }
    c->pc = pc;
}

void rt_trapa(SH2 *c, uint32_t imm)
{
    uint32_t ret = c->pc;
    uint32_t handler = sh2_exception(c, imm, ret);
    rt_log("TRAPA #%u -> %08X", imm, handler);
    rt_dispatch(c, handler);
}

void rt_illegal(SH2 *c, uint32_t a)
{
    rt_log("FATAL: illegal instruction / address error at %08X (cpu %d, pr %08X)", a, c->id, c->pr);
    for (int i = 0; i < 16; i += 8)
        rt_log("  r%-2d %08X %08X %08X %08X %08X %08X %08X %08X", i, c->r[i], c->r[i + 1], c->r[i + 2], c->r[i + 3],
               c->r[i + 4], c->r[i + 5], c->r[i + 6], c->r[i + 7]);
    host_exit(4);
}

/* ---- the slave ------------------------------------------------------------------------------ */
static int slave_on;

static void slave_job(uint32_t fn, uint32_t r3)
{
    SH2 *s = &cpu_slave;
#ifdef LOAD_TRACE
    {
        static int from = -1, to;
        if (from < 0) { const char *e = getenv("LT_FROM"); from = e ? atoi(e) : 0; e = getenv("LT_TO"); to = e ? atoi(e) : 1 << 30; }
        if (rt_frame_count() >= from && rt_frame_count() <= to)
            rt_log("LT slavejob %08X frame %d master pc %08X pr %08X", fn, rt_frame_count(), cpu_master.pc, cpu_master.pr);
    }
#endif
    s->r[15] = game->slave_stack;
    s->r[3] = r3;
    s->r[8] = fn;
    s->gbr = game->slave_gbr;
    s->pr = HLE_RETURN;
    s->cycles = 1 << 20;
    WR32(s, game->slave_gbr + 40, fn);
    rt_dispatch(s, fn);
}

static void slave_service(void)
{
    SH2 *s = &cpu_slave;
    uint32_t g = game->slave_gbr;
    /* the wait ended (ICF set): idle counter */
    uint32_t idle = RD32(s, game->slave_idle);
    WR32(s, game->slave_idle, (int32_t)idle < 0 ? 0 : idle + 1);
    onchip_write(s, 0xFFFFFE11, 0, 1);
    for (;;) {
        uint32_t wr = RD8(s, g + 44), rd = RD8(s, g + 45);
        if (wr != rd) {
            WR8(s, g + 45, (rd + 1) & 7);
            uint32_t e = game->slave_queue + rd * 8;
            slave_job(RD32(s, e), e + 4);
        } else {
            int32_t flag = (int16_t)RD16(s, g + 54);
            if (flag != 0) {
                uint32_t src = flag < 0 ? game->slave_job_a : game->slave_job_b;
                uint32_t fn = RD32(s, src);
                for (int i = 0; i < 17; i++) WR32(s, game->slave_job_args + 4 * i, RD32(s, src + 4 + 4 * i));
                WR8(s, g + (flag < 0 ? 54 : 55), 0);
                slave_job(fn, game->slave_job_args);
            }
        }
        WR32(s, g + 40, 0);
        if (!(onchip_read(s, 0xFFFFFE11, 1) & 0x80)) break;
    }
    onchip_write(s, 0xFFFFFE11, 0, 1);
    onchip_frt_input(&cpu_master);       /* MINIT */
}

void rt_slave_on(int on)
{
    if (on && !slave_on) {
        SH2 *s = &cpu_slave;
        s->vbr = 0x06000400u;
        s->imask = 15;
        uint32_t g = game->slave_gbr;
        WR16(s, g + 54, 0);
        WR8(s, g + 44, 0);
        WR8(s, g + 45, 0);
        onchip_write(s, 0xFFFFFE11, 0, 1);
        onchip_frt_input(&cpu_master);   /* MINIT: "ready" */
        LOGI("slave started (entry %08X)", RD32(&cpu_master, 0x06000250));
    }
    slave_on = on;
}

void rt_slave_signal(void)
{
    if (slave_on) slave_service();
}

/* ---- boot ----------------------------------------------------------------------------------- */
void rt_init(void)
{
    mem_init();
    memset(&cpu_master, 0, sizeof cpu_master);
    memset(&cpu_slave, 0, sizeof cpu_slave);
    cpu_slave.id = 1;
    onchip_reset(&cpu_master);
    onchip_reset(&cpu_slave);
    scu_reset();
    smpc_reset();
    vdp1_reset();
    vdp2_reset();
    scsp_reset();
    cdb_reset();
    bios_init();
    rt_register_modules(game->modules, *game->module_count);
    {
        extern uint32_t rt_slave_room_at;
        rt_slave_room_at = game->slave_gbr + 74;   /* sh2_interp.c rt_slave_full */
    }
    time_base = 0;
    line = 0;
    frames = 0;
    slave_on = 0;
}

void rt_run(void)
{
    SH2 *c = &cpu_master;
    /* the 1st read file is loaded by the BIOS; the CD block reads it for us */
    char path[600];
    snprintf(path, sizeof path, "%s/files/0NIGHTS", host_disc_path());
    FILE *f = fopen(path, "rb");
    if (!f) { rt_log("FATAL: %s missing", path); host_exit(2); return; }
    size_t n = fread(sat->hwram + (game->entry - 0x06000000u), 1, 0x100000 - (game->entry - 0x06000000u), f);
    fclose(f);
    LOGI("%s: 0NIGHTS %u bytes at %08X", game->id, (unsigned)n, game->entry);
    {
        char img[600], toc[600];
        snprintf(img, sizeof img, "%s/data.img", host_disc_path());
        snprintf(toc, sizeof toc, "%s/toc.txt", host_disc_path());
        cdb_open(img, toc);
    }
    c->r[15] = 0x06002000u;
    c->vbr = 0x06000000u;
    c->imask = 15;
    c->pr = 0;
    c->cycles = CYC_LINE;
    c->pc = game->entry;
    /* the top level: whatever the guest returns to that no native frame expected is run from here,
     * with an empty native stack (see the contract in sh2.h) */
    for (;;) {
        rt_dispatch(c, c->pc);
        if (c->pc == 0) break;
        LOGV("top level: continuing at %08X", c->pc);
    }
    rt_log("the game's main function returned (pc %08X)", c->pc);
}
