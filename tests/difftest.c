/* Differential test of the recompiled code against the interpreter (host build, WSL / Linux).
 *
 *   difftest FILES_DIR PRS_DIR [MODULE] [SEEDS]
 *
 * For every function of every module (or of MODULE), from the same random start state, runs
 *   A) the recompiled function (calls go to recompiled code, the interpreter for the rest)
 *   B) the interpreter alone
 * and compares the registers, the 2 MB of work RAM and the log of accesses to hardware registers.
 * Functions that do not finish within the cycle budget (waiting for hardware, endless loops) are
 * counted as skipped. Built by tests/build_difftest.sh with the generated code of one game.
 */
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sh2.h"
#include "modules.h"

#ifndef GAME_PREFIX
#define GAME_PREFIX n
#endif
#define CAT2(a, b) a##b
#define CAT(a, b) CAT2(a, b)
extern const GenModule CAT(GAME_PREFIX, _modules)[];
extern const int CAT(GAME_PREFIX, _module_count);
#define MODULES CAT(GAME_PREFIX, _modules)
#define MODULE_COUNT CAT(GAME_PREFIX, _module_count)

uint8_t *mem_page[65536];
static uint8_t hwram[0x100000], lwram[0x100000];
static uint8_t hw_snap[0x100000], lw_snap[0x100000];
static uint8_t hw_a[0x100000], lw_a[0x100000];

static const GenModule *resident;     /* overlay loaded in the test */
static sigjmp_buf abort_jb;
static int abort_reason;

/* ---- hardware log ---- */
#define LOG_MAX 4096
typedef struct { uint32_t a, v, kind; } LogEnt;
static LogEnt mlog[LOG_MAX];
static int nlog;
static LogEnt log_a[LOG_MAX];
static int nlog_a;

static uint32_t hwval(uint32_t a, int size)
{
    uint32_t h = a * 2654435761u;
    h ^= h >> 13;
    return size == 1 ? (h & 0xFF) : size == 2 ? (h & 0xFFFF) : h;
}

int main(int argc, char **argv);
static void runaway(uint32_t a, void *from);
static void logit(uint32_t a, uint32_t v, uint32_t kind)
{
    if (nlog > 1000000) runaway(a, __builtin_return_address(0));
    if (nlog >= LOG_MAX) memmove(mlog, mlog + 1, sizeof(LogEnt) * (LOG_MAX - 1));
    if (nlog < LOG_MAX || 1) { int i = nlog < LOG_MAX ? nlog : LOG_MAX - 1; mlog[i].a = a; mlog[i].v = v; mlog[i].kind = kind; }
    if (0) { mlog[nlog].a = a; mlog[nlog].v = v; mlog[nlog].kind = kind; }
    nlog++;
}

/* t33 (DIFFTEST_DIVU=1): the division unit (0xFFFFFF00-0xFFFFFF3F, onchip.c's) answers, so that code
 * projecting through it computes real values; else every hardware read is a hash of its address */
static int divu_on = -1;
static uint32_t dv_sr, dv_h, dv_l;
static int divu(uint32_t a, uint32_t *v, int wr)
{
    if (divu_on < 0) divu_on = getenv("DIFFTEST_DIVU") != NULL;
    if (!divu_on || (a & 0xFFFFFF00u) != 0xFFFFFF00u) return 0;
    uint32_t x = a & 0x3F;
    if (x >= 0x20) x -= 0x20;
    if (!wr) { *v = x == 0 ? dv_sr : x == 0x10 || x == 0x18 ? dv_h : dv_l; return 1; }
    if (x == 0x00) dv_sr = *v;
    else if (x == 0x10) dv_h = *v;
    else if (x == 0x04 || x == 0x14) {
        int64_t n = x == 0x04 ? (int64_t)(int32_t)*v : (int64_t)(((uint64_t)dv_h << 32) | *v);
        int32_t d = (int32_t)dv_sr;
        if (!d) { dv_l = n < 0 ? 0x80000000u : 0x7FFFFFFFu; return 1; }
        int64_t q = n / d, r = n % d;
        if (q > INT32_MAX || q < INT32_MIN) { dv_l = q < 0 ? 0x80000000u : 0x7FFFFFFFu; dv_h = (uint32_t)r; return 1; }
        dv_l = (uint32_t)q; dv_h = (uint32_t)r;
    }
    return 1;
}
/* with DIFFTEST_DIVU also the cache data array as RAM (0xC0000000, 4 KB, mem.c's cache_ram) */
static uint8_t cram4k[0x1000];
static int cache_ram_at(uint32_t a) { return divu_on > 0 && (a >> 29) == 6; }
uint32_t mmio_read8(SH2 *c, uint32_t a) { (void)c; if (cache_ram_at(a)) return cram4k[a & 0xFFF]; logit(a, 0, 1); return hwval(a, 1); }
uint32_t mmio_read16(SH2 *c, uint32_t a) { (void)c; if (cache_ram_at(a)) return (uint32_t)cram4k[a & 0xFFE] << 8 | cram4k[(a & 0xFFE) + 1]; logit(a, 0, 2); return hwval(a, 2); }
uint32_t mmio_read32(SH2 *c, uint32_t a)
{
    (void)c;
    uint32_t v;
    if (divu(a, &v, 0)) return v;
    if (cache_ram_at(a)) { const uint8_t *q = cram4k + (a & 0xFFC); return (uint32_t)q[0] << 24 | q[1] << 16 | q[2] << 8 | q[3]; }
    logit(a, 0, 4);
    return hwval(a, 4);
}
void mmio_write8(SH2 *c, uint32_t a, uint32_t v) { (void)c; if (cache_ram_at(a)) { cram4k[a & 0xFFF] = (uint8_t)v; return; } logit(a, v & 0xFF, 0x11); }
void mmio_write16(SH2 *c, uint32_t a, uint32_t v) { (void)c; if (cache_ram_at(a)) { cram4k[a & 0xFFE] = (uint8_t)(v >> 8); cram4k[(a & 0xFFE) + 1] = (uint8_t)v; return; } logit(a, v & 0xFFFF, 0x12); }
void mmio_write32(SH2 *c, uint32_t a, uint32_t v)
{
    (void)c;
    if (divu(a, &v, 1)) return;
    if (cache_ram_at(a)) { uint8_t *q = cram4k + (a & 0xFFC); q[0] = (uint8_t)(v >> 24); q[1] = (uint8_t)(v >> 16); q[2] = (uint8_t)(v >> 8); q[3] = (uint8_t)v; return; }
    logit(a, v, 0x14);
}

static SH2 *cur_cpu;
static void runaway(uint32_t a, void *from)
{
    printf("  RUNAWAY: %d hardware accesses, last %08X, from %p (main at %p), cycles %d\n", nlog, a, from,
           (void *)main, cur_cpu ? cur_cpu->cycles : 0);
    if (cur_cpu) {
        printf("    pc %08X pr %08X r15 %08X sr %08X\n", cur_cpu->pc, cur_cpu->pr, cur_cpu->r[15], sh2_get_sr(cur_cpu));
        for (int i = LOG_MAX - 12; i < LOG_MAX; i++) printf("    log %08X %08X %X\n", mlog[i].a, mlog[i].v, mlog[i].kind);
    }
    abort_reason = 6;
    siglongjmp(abort_jb, 1);
}

/* ---- runtime services ---- */
static sh2_fn find(const GenModule *m, uint32_t a)
{
    int lo = 0, hi = m->count - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (m->funcs[mid].addr == a) return m->funcs[mid].fn;
        if (m->funcs[mid].addr < a) lo = mid + 1; else hi = mid - 1;
    }
    return NULL;
}

/* DIFFTEST_INTERP=LO-HI (t32; build with DIFFTEST_CFLAGS=-DDCALL_CHECK for the direct calls too): in
 * the recompiled run, the functions with an entry in [LO, HI) interpreted: bisecting a mismatch */
uint32_t rt_interp_lo, rt_interp_hi;
sh2_fn rt_lookup(uint32_t a)
{
    if ((a & 0x07FFFFFFu) >= rt_interp_lo && (a & 0x07FFFFFFu) < rt_interp_hi) return NULL;
    a &= 0x1FFFFFFF;
    a |= (a & 0x0F000000) == 0x06000000 ? 0 : 0;
    if (resident && a >= resident->base && a < resident->base + resident->size)
        return find(resident, a);
    if (a >= MODULES[0].base && a < MODULES[0].base + MODULES[0].size)
        return find(&MODULES[0], a);
    return NULL;
}

static int depth;
static int is_resume(uint32_t a)
{
    const GenModule *ms[2] = {resident, &MODULES[0]};
    a &= 0x1FFFFFFF;
    for (int k = 0; k < 2; k++) {
        const GenModule *m = ms[k];
        if (!m || a < m->base || a >= m->base + m->size) continue;
        for (int i = 0; i < m->count; i++) if (m->funcs[i].addr == a) return (int)m->funcs[i].resume;
    }
    return 0;
}
void rt_dispatch(SH2 *c, uint32_t target)
{
    if (++depth > 2000) { abort_reason = 4; siglongjmp(abort_jb, 1); }
    sh2_fn fn = rt_lookup(target);
    if (fn) { if (is_resume(target)) c->resume = target & 0x07FFFFFFu; fn(c); }
    else { c->pc = target; sh2_interp_function(c, 1); }
    depth--;
}

void rt_poll(SH2 *c)
{
    if (c->cycles <= 0) { abort_reason = 1; siglongjmp(abort_jb, 1); }
}
void rt_ret_mismatch(SH2 *c, uint32_t expected) { (void)c; (void)expected; }
void rt_sleep(SH2 *c) { (void)c; abort_reason = 2; siglongjmp(abort_jb, 1); }
void rt_trapa(SH2 *c, uint32_t imm) { (void)c; (void)imm; abort_reason = 2; siglongjmp(abort_jb, 1); }
void rt_illegal(SH2 *c, uint32_t a) { (void)c; (void)a; abort_reason = 3; siglongjmp(abort_jb, 1); }

/* ---- setup ---- */
static void map(void)
{
    memset(mem_page, 0, sizeof mem_page);
    for (int region = 0; region < 2; region++) {
        uint32_t cache = region ? 0x20000000u : 0;
        for (uint32_t p = 0; p < 16; p++) {
            mem_page[((cache | 0x00200000u) >> 16) + p] = lwram + p * 0x10000;
            for (uint32_t mir = 0; mir < 0x01000000u; mir += 0x00100000u)
                mem_page[((cache | 0x06000000u | mir) >> 16) + p] = hwram + p * 0x10000;
        }
    }
}

static int load(const char *path, uint8_t *dst, uint32_t max)
{
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); return -1; }
    int n = (int)fread(dst, 1, max, f);
    fclose(f);
    return n;
}

static uint32_t rng = 1;
static uint32_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }

static void init_state(SH2 *c, uint32_t seed)
{
    memset(c, 0, sizeof *c);
    rng = seed * 2246822519u + 1;
    for (int i = 0; i < 16; i++) c->r[i] = rnd() & 0xFC;
    for (int i = 4; i < 8; i++) c->r[i] = 0x00210000u + (rnd() & 0x7FFFC);
    c->r[8] = 0x00280000u + (rnd() & 0x3FFFC);
    c->r[14] = 0x00290000u + (rnd() & 0x3FFFC);
    c->r[15] = 0x060FFC00u;
    c->t = rnd() & 1;
    c->gbr = getenv("DIFFTEST_GBR") ? (uint32_t)strtoul(getenv("DIFFTEST_GBR"), NULL, 16) : 0x060FFC00u - 0x400;
    c->vbr = 0x06000000u;
    c->pr = 0x0DEAD000u;
    c->mach = rnd(); c->macl = rnd();
    c->cycles = 300000;
}

static const char *cur_mod;
static uint32_t cur_fn;
static int cur_native, crashes, cur_resume;

static char *stack_top;
static void on_segv(int sig, siginfo_t *si, void *uc)
{
    (void)sig; (void)uc;
    char here;
    crashes++;
    if (crashes <= 20)
        printf("  CRASH (SIGSEGV) %s %08X %s: address %p, stack used %ld KB\n", cur_mod, cur_fn,
               cur_native ? "recompiled" : "interpreter", si->si_addr, (long)(stack_top - &here) / 1024);
    abort_reason = 5;
    siglongjmp(abort_jb, 1);
}

static int run(SH2 *c, sh2_fn fn, uint32_t entry, int native)
{
    nlog = 0;
    depth = 0;
    abort_reason = 0;
    cur_fn = entry;
    cur_native = native;
    cur_cpu = c;
    char top;
    stack_top = &top;
    if (sigsetjmp(abort_jb, 1)) return abort_reason;
    if (native) { if (cur_resume) c->resume = entry; fn(c); }
    else { c->pc = entry; sh2_interp_function(c, 0); }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 3) { fprintf(stderr, "usage: difftest FILES_DIR PRS_DIR [MODULE] [SEEDS]\n"); return 2; }
    const char *only = argc > 3 ? argv[3] : NULL;
    int seeds = argc > 4 ? atoi(argv[4]) : 3;
    if (getenv("DIFFTEST_INTERP")) sscanf(getenv("DIFFTEST_INTERP"), "%x-%x", &rt_interp_lo, &rt_interp_hi);
    char path[1024];
    map();
    static char altstack[1 << 16];
    stack_t ss = {.ss_sp = altstack, .ss_size = sizeof altstack, .ss_flags = 0};
    sigaltstack(&ss, NULL);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_segv;
    sa.sa_flags = SA_ONSTACK | SA_NODEFER | SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL);
    int total = 0, ok = 0, skipped = 0, bad = 0;
    /* DIFFTEST_WSJOB=FN,ARG,WS (t33, with DIFFTEST_RAM): the slave job FN (its argument ARG in r3, the
     * slave's stack and GBR) run twice by the recompiled code on that RAM, with the widescreen culling
     * margin 0 and WS (gen.h rt_ws_x): the bytes of work RAM the margin changes, by 64-byte block */
    /* DIFFTEST_WSALL=WS (t33, with DIFFTEST_RAM, DIFFTEST_DIVU): every function of the module run by the
     * recompiled code twice from the same start, margin 0 and WS: the ones whose RAM or registers differ */
    if (getenv("DIFFTEST_WSALL")) {
        extern int32_t rt_ws_x;
        divu_on = getenv("DIFFTEST_DIVU") != NULL;
        int ws = atoi(getenv("DIFFTEST_WSALL"));
        char *d = strdup(getenv("DIFFTEST_RAM")), *cm = strchr(d, ',');
        if (!cm) return 2;
        *cm = 0;
        if (load(d, hwram, sizeof hwram) < 0 || load(cm + 1, lwram, sizeof lwram) < 0) return 1;
        memcpy(hw_snap, hwram, sizeof hwram);
        memcpy(lw_snap, lwram, sizeof lwram);
        const GenModule *m = &MODULES[0];
        int nfound = 0;
        const char *onlyfn = getenv("DIFFTEST_FN");
        for (int fi = 0; fi < m->count; fi++) {
            if (m->funcs[fi].resume) continue;
            if (onlyfn && m->funcs[fi].addr != (uint32_t)strtoul(onlyfn, NULL, 16)) continue;
            for (int sd = 0; sd < seeds; sd++) {
                SH2 a, b;
                init_state(&a, fi * 131 + sd);
                a.gbr = 0x060FFC00u;
                b = a;
                memcpy(hwram, hw_snap, sizeof hwram); memcpy(lwram, lw_snap, sizeof lwram); memset(cram4k, 0, sizeof cram4k); dv_sr = dv_h = dv_l = 0;
                rt_ws_x = 0;
                int ra = run(&a, m->funcs[fi].fn, m->funcs[fi].addr, 1);
                memcpy(hw_a, hwram, sizeof hwram); memcpy(lw_a, lwram, sizeof lwram);
                memcpy(hwram, hw_snap, sizeof hwram); memcpy(lwram, lw_snap, sizeof lwram); memset(cram4k, 0, sizeof cram4k); dv_sr = dv_h = dv_l = 0;
                rt_ws_x = ws;
                int rb = run(&b, m->funcs[fi].fn, m->funcs[fi].addr, 1);
                if (ra || rb) continue;
                long nd = 0;
                uint32_t first = 0;
                for (uint32_t o = 0; o < sizeof hwram; o++) if (hw_a[o] != hwram[o]) { if (!nd) first = 0x06000000u + o; nd++; }
                for (uint32_t o = 0; o < sizeof lwram; o++) if (lw_a[o] != lwram[o]) { if (!nd) first = 0x00200000u + o; nd++; }
                int rd = memcmp(a.r, b.r, sizeof a.r) != 0;
                if (nd || rd) {
                    nfound++;
                    printf("  %08X seed %d: %ld bytes of RAM differ (first %08X)%s\n", m->funcs[fi].addr, sd, nd, first, rd ? ", registers differ" : "");
                    break;
                }
            }
        }
        printf("%d functions depend on the margin\n", nfound);
        return 0;
    }
    if (getenv("DIFFTEST_WSJOB")) {
        extern int32_t rt_ws_x;
        divu_on = getenv("DIFFTEST_DIVU") != NULL;
        uint32_t fn_a = 0, arg = 0;
        int ws = 59;
        sscanf(getenv("DIFFTEST_WSJOB"), "%x,%x,%d", &fn_a, &arg, &ws);
        if (load(getenv("DIFFTEST_RAM") ? strtok(strdup(getenv("DIFFTEST_RAM")), ",") : "", hwram, sizeof hwram) < 0) return 1;
        { char *d = strdup(getenv("DIFFTEST_RAM")); char *cm = strchr(d, ','); if (!cm || load(cm + 1, lwram, sizeof lwram) < 0) return 1; }
        memcpy(hw_snap, hwram, sizeof hwram);
        memcpy(lw_snap, lwram, sizeof lwram);
        sh2_fn fn = rt_lookup(fn_a);
        if (!fn) { printf("no recompiled function at %08X\n", fn_a); return 1; }
        for (int pass = 0; pass < 2; pass++) {
            SH2 j;
            memset(&j, 0, sizeof j);
            j.id = 1;
            j.r[3] = arg; j.r[8] = fn_a; j.r[15] = 0x06001000u; j.gbr = 0x260FFC00u; j.pr = 0x0DEAD000u;
            j.cycles = 1 << 30;
            memcpy(hwram, hw_snap, sizeof hwram); memcpy(lwram, lw_snap, sizeof lwram);
            memset(cram4k, 0, sizeof cram4k); dv_sr = dv_h = dv_l = 0;
            rt_ws_x = pass ? ws : 0;
            int r = run(&j, fn, fn_a, 1);
            printf("pass %d (margin %d): reason %d, hardware accesses %d, r0 %08X\n", pass, rt_ws_x, r, nlog, j.r[0]);
            if (!pass) { memcpy(hw_a, hwram, sizeof hwram); memcpy(lw_a, lwram, sizeof lwram); }
        }
        for (int k = 0; k < 2; k++) {
            const uint8_t *x = k ? lw_a : hw_a, *y = k ? lwram : hwram;
            uint32_t base = k ? 0x00200000u : 0x06000000u;
            long nd = 0;
            for (uint32_t o = 0; o < 0x100000; o += 64) {
                int d = 0;
                for (int i = 0; i < 64; i++) d += x[o + i] != y[o + i];
                if (d) {
                    nd += d;
                    for (int i = 0; i < 64; i++)
                        if (x[o + i] != y[o + i]) printf("  %08X: %02X -> %02X\n", base + o + i, x[o + i], y[o + i]);
                    printf("  %08X: %2d bytes differ:", base + o, d);
                    for (int i = 0; i < 16; i += 4) printf(" %02X%02X%02X%02X/%02X%02X%02X%02X", x[o+i], x[o+i+1], x[o+i+2], x[o+i+3], y[o+i], y[o+i+1], y[o+i+2], y[o+i+3]);
                    printf("\n");
                }
            }
            printf("%s: %ld bytes differ\n", k ? "low work RAM" : "high work RAM", nd);
        }
        return 0;
    }
    for (int mi = 0; mi < MODULE_COUNT; mi++) {
        const GenModule *m = &MODULES[mi];
        if (only && strcmp(only, m->name)) continue;
        cur_mod = m->name;
        memset(hwram, 0, sizeof hwram);
        memset(lwram, 0, sizeof lwram);
        snprintf(path, sizeof path, "%s/0NIGHTS", argv[1]);
        if (load(path, hwram + 0x4000, 0xFC000) < 0) return 1;
        resident = NULL;
        if (mi > 0) {
            snprintf(path, sizeof path, "%s/%s.bin", argv[2], m->name);
            if (load(path, hwram + (m->base - 0x06000000u), 0x100000 - (m->base - 0x06000000u)) < 0) return 1;
            resident = m;
        }
        for (uint32_t i = 0; i < sizeof lwram; i++) lwram[i] = (uint8_t)(i * 7 + (i >> 9));
        /* DIFFTEST_RAM=HW,LW (t32): the work RAM of a moment of play (e.g. a Mednafen save state's,
         * work/t32), code as the game has rewritten it included: the functions take the paths that
         * moment's data leads them to (with DIFFTEST_GBR, the game's GBR) */
        if (getenv("DIFFTEST_RAM")) {
            char hp[1024], *comma;
            snprintf(hp, sizeof hp, "%s", getenv("DIFFTEST_RAM"));
            comma = strchr(hp, ',');
            if (!comma) { fprintf(stderr, "DIFFTEST_RAM=HW,LW\n"); return 2; }
            *comma = 0;
            if (load(hp, hwram, sizeof hwram) < 0 || load(comma + 1, lwram, sizeof lwram) < 0) return 1;
        }
        memcpy(hw_snap, hwram, sizeof hwram);
        memcpy(lw_snap, lwram, sizeof lwram);
        int mok = 0, mskip = 0, mbad = 0;
        const char *onlyfn = getenv("DIFFTEST_FN");
        for (int fi = 0; fi < m->count; fi++) {
            if (onlyfn && m->funcs[fi].addr != (uint32_t)strtoul(onlyfn, NULL, 16)) continue;
            for (int s = 0; s < seeds; s++) {
                SH2 a, b;
                total++;
                init_state(&a, fi * 131 + s);
                b = a;
                memcpy(hwram, hw_snap, sizeof hwram); memcpy(lwram, lw_snap, sizeof lwram);
                cur_resume = (int)m->funcs[fi].resume;
                int ra = run(&a, m->funcs[fi].fn, m->funcs[fi].addr, 1);
                if (onlyfn)
                    printf("  seed %d native: reason %d, cycles left %d, hw accesses %d, pc %08X\n", s, ra, a.cycles, nlog, a.pc);
                memcpy(hw_a, hwram, sizeof hwram); memcpy(lw_a, lwram, sizeof lwram);
                nlog_a = nlog; memcpy(log_a, mlog, sizeof(LogEnt) * (nlog < LOG_MAX ? nlog : LOG_MAX));
                memcpy(hwram, hw_snap, sizeof hwram); memcpy(lwram, lw_snap, sizeof lwram);
                int rb = run(&b, NULL, m->funcs[fi].addr, 0);
                if (ra || rb) { skipped++; mskip++; continue; }
                const char *why = NULL;
                if (memcmp(a.r, b.r, sizeof a.r)) why = "registers";
                else if (a.t != b.t || a.pc != b.pc || a.pr != b.pr || a.gbr != b.gbr || a.mach != b.mach ||
                         a.macl != b.macl || a.q != b.q || a.m != b.m) why = "control registers";
                else if (memcmp(hw_a, hwram, sizeof hwram)) why = "high work RAM";
                else if (memcmp(lw_a, lwram, sizeof lwram)) why = "low work RAM";
                else if (nlog_a != nlog || memcmp(log_a, mlog, sizeof(LogEnt) * (nlog < LOG_MAX ? nlog : LOG_MAX)))
                    why = "hardware accesses";
                if (why) {
                    bad++; mbad++;
                    if (mbad <= 10) {
                        printf("  MISMATCH %s %08X seed %d: %s\n", m->name, m->funcs[fi].addr, s, why);
                        if (why[0] == 'r' || why[0] == 'c')
                            for (int r = 0; r < 16; r++)
                                if (a.r[r] != b.r[r]) printf("     r%d native %08X interp %08X\n", r, a.r[r], b.r[r]);
                        if (why[0] == 'c')
                            printf("     t %u/%u pc %08X/%08X pr %08X/%08X\n", a.t, b.t, a.pc, b.pc, a.pr, b.pr);
                        if (why[0] == 'h' && why[1] == 'i')
                            for (uint32_t o = 0; o < sizeof hwram; o++)
                                if (hw_a[o] != hwram[o]) { printf("     first diff at %08X\n", 0x06000000u + o); break; }
                    }
                } else { ok++; mok++; }
            }
        }
        printf("%-9s %5d functions: %6d ok %6d skipped %5d mismatches\n", m->name, m->count, mok, mskip, mbad);
    }
    printf("total %d runs: %d ok, %d skipped (budget / hardware wait / trap), %d mismatches, %d crashes\n",
           total, ok, skipped, bad, crashes);
    return bad || crashes ? 1 : 0;
}
