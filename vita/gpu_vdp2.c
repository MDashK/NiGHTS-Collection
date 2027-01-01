/* Phase 7: the VDP2 backgrounds drawn by vitaGL (see gpu_vdp2.h, src/runtime/vdp2_gpu.h for the
 * data, gpu_vdp2_shaders.h for the programs).
 *
 * vdp2_gpu=1, passes L / C: two scenes per picture: pass L draws every active layer into its band
 * of LAY (704 x 1280, band n = rows 256n ..), pass C reads LAY and writes T1 / T2 into PL
 * (704 x 512), which gpu_present then merges with the sprite layer exactly as it merges the CPU's
 * planes. The CPU writes three textures per picture (VRAM 512 KB, LINE 16 KB, CRAM 8 KB) in sets
 * that rotate like gpu.c's: a set is written again only NSETS pictures later, when the GPU (at most
 * three presents behind) is done with it. LAY and PL are single targets: the GPU runs the scenes
 * in order.
 * vdp2_gpu=2 (GPU plan R1, src/runtime/vdp2_cache.h): one scene: "vdp2 cells T1" and "vdp2 cells
 * T2" (or "vdp2 bitmaps" for the movies) write T1 / T2 into PL from the cell cache: the atlas and
 * the map sets (written by vdp2c_prepare: never while the GPU may read them), the set's LINE2
 * (32 x 256), colour RAM and (bitmaps) VRAM. A picture the cache does not cover is drawn by passes
 * L / C (LAY is made at the first such picture, logged) or on the CPU, as vita_main.c decides.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <psp2/kernel/processmgr.h>
#include <vitaGL.h>

#include "gpu.h"
#include "gpu_int.h"
#include "gpu_vdp2.h"
#include "gpu_vdp2c_shaders.h"
#include "gpu_pklut.h"

void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#define NSETS 4
#define LAY_W 704
#define LAY_H 1280
#define PL_W 704
#define PL_H 512

static struct {
    GLuint vram, line, cram, line2, pkl;
    uint32_t *mv, *ml, *mc, *ml2, *mpk;
} sets[NSETS];
static int set_cur = -1, ready;

static GLuint lay_tex, lay_fbo, pl_tex, pl_fbo;
static GLuint prog[4];                       /* vdp2 cell, vdp2 bitmap, vdp2 T1, vdp2 T2 */
static GLint loc_l[2][VDP2G_NLU], loc_ltex[2][3], loc_c[2][VDP2G_NCU], loc_ctex[2][2];
static int have_planes;
static uint64_t lut_us;                       /* t25: the decode tables built (gpu_pklut.h): time, count */
static unsigned lut_n;
static int time_next;                        /* gpu_vdp2_time: the next compose is timed */

/* vdp2_gpu=2: the cache programs (vdp2 cells T1, vdp2 cells T2, vdp2 bitmaps), their uniforms and
 * samplers (u_line, u_map, u_atlas, u_cramt, u_vram), the atlas, the map sets, the cache */
typedef struct {
    GLuint p;
    GLint u[VDP2C_NU], s[5], t1, fb, lut, hs, lv, lu;
} CProg;
static CProg cprog[3];
/* the line parameters read through varyings (vdp2_line_vary=1, gpu_vdp2c_shaders.h vs_vdp2c): the
 * vertex program places them, the reads need no computed coordinate (test 16: 3% faster than the
 * general programs reading them the other way). With gpu_timing the specialised T2 programs of the
 * game's pictures are also built reading T1 (t2prog: vdp2_t2_read's way, the sprite test off), and a
 * timed picture that uses one is drawn that way too; T1 and T2 are timed apart */
int gpu_vdp2_line_vary = 1;
static CProg t2prog[VDP2C_NSPEC];
static int t2built[VDP2C_NSPEC];
/* "vdp2 cells T12" (vdp2_fused=1, gpu.h gpu_vdp2_fused): T1 and T2 in one walk, packed (gpu_unpack.h),
 * one program per vdp2c_fspec_list entry (the last the general one); the T1 / T2 programs then only
 * for the bitmaps and, with gpu_timing, to time a picture both ways */
static CProg fprog[VDP2C_NFSPEC];
static int fbuilt[VDP2C_NFSPEC];
static unsigned fpics[VDP2C_NFSPEC + 1];
static int cache_swz;                        /* the cache's atlas and maps are swizzled (tex_swizzle) */
/* the specialised cells programs (gpu_vdp2c_shaders.h vdp2c_spec_list; vdp2_spec=0: none), T1 / T2,
 * and the pictures each program drew since the last gpu_vdp2_log (index VDP2C_NSPEC: the general) */
int gpu_vdp2_spec = 1;
static CProg sprog[2][VDP2C_NSPEC];
static int sbuilt[2][VDP2C_NSPEC];
static unsigned spics[2][VDP2C_NSPEC + 1];
/* T2 from T1 (vdp2_t2_read=1, gpu_vdp2c_shaders.h's t1_cc): "vdp2 cells T2" walks the layers only
 * where T1's dot has colour calculation. It reads T1 from the planes, so T1 is drawn in a scene of
 * its own: a dot drawn into brk_fbo (8 x 8) between them ends it (vitaGL ends a scene when the
 * target changes) */
int gpu_vdp2_t2_read = 0;
static GLuint brk_tex, brk_fbo;
/* the sprite test of "vdp2 cells T1" (vdp2_sprite_skip=1, gpu_vdp2c_shaders.h's spr_hide): the next
 * compose's frame buffer and word table (gpu_vdp2_hide; u_hs.x = 0: none) */
int gpu_vdp2_sprite_skip = 0;
static struct { int on; GLuint fb, lut; float hs[4]; } hide;
/* t28 (config vdp2_hide=1): the dots a sprite covers are not walked. Before "vdp2 cells T12", a short
 * program ("vdp2 hide") reads per dot the frame buffer's word and the merge's word table (as
 * vdp2_sprite_skip's spr_hide does) and, where the sprite dot is on top for sure (its priority at least
 * every position's of the picture, no colour calculation), writes the packed texel of the back screen
 * with the sprite allowed (0, 40, 0, 104: what the walk writes where no layer shows) and the depth
 * buffer of the planes target; the walk is drawn with the depth test, so the GPU drops those dots
 * before it runs the program for them (the Vita's GPU sorts out hidden dots first). The merge makes of
 * that texel the sprite dot alone, as it would of the true one (the sprite on top, no colour
 * calculation: T1 / T2 are not read; the host's HIDE_STAT check, rt.c, merges both ways). Host runs
 * of play: 32-97% of a picture covered so (Spring Valley's flight); the walk was 12.5 ms of the
 * GPU's 34 per picture (test 23). Only at polygon_scale=1, in low resolution, without a sprite window */
int gpu_vdp2_hide_on = 0;                   /* t29: off by default (test 24: the GPU drew the dots anyway; +0.8 / +3 ms) */
static GLuint dh_prog, dh_rb;
static GLint dh_ufb, dh_ulut, dh_uhs, dh_uhp;
static int dh_ok;
static struct { int on; GLuint fb, lut; float hs[4]; } dh;
static unsigned dh_pics;                     /* pictures drawn with it since the last gpu_vdp2_log */
static GLuint atlas_tex, cmap_tex[VDP2C_NMAP];
static Vdp2Cache *cache;
/* since the last gpu_vdp2_log: prepare time of all pictures, and of those with RBG0 by the general
 * rotation maths (their cells walked line by line: the CPU cost grows with the cells they read) */
static struct { uint64_t prep_us, prep_max_us, rot_us, rot_max_us; unsigned pics, rot; } cst;

static const char *const attrs[] = {"a_xy", "a_uv"};

/* the cache's rewrite of a set the GPU may still read (never expected: vdp2_cache.c) */
static void wait_gpu(void)
{
    rt_log("gpu: VDP2 cache: waiting for the GPU before a map set is written");
    glFinish();
}

/* a cache program (k: 0 T1, 1 T2, 2 bitmaps) of specialisation spec with the features of the
 * configuration; 0 when it did not build (logged) */
static int build_cprog(CProg *c, int k, unsigned spec, const char *name, int vary, int t2r)
{
    static char src[24576];
    static const char *const un[VDP2C_NU] = {
        "u_a0", "u_a1", "u_a2", "u_a3", "u_a4", "u_b0", "u_b1", "u_b2", "u_b3", "u_b4", "u_c0", "u_c1", "u_c2", "u_c3", "u_c4",
        "u_w0", "u_w1", "u_w2", "u_w3", "u_w4", "u_o0", "u_o1", "u_o2", "u_o3", "u_o4", "u_g0", "u_sprw", "u_g1", "u_g2"};
    static const char *const sn[5] = {"u_line", "u_map", "u_atlas", "u_cramt", "u_vram"};
    unsigned feat = (gpu_vdp2_sprite_skip ? 1u : 0u) | (t2r ? 2u : 0u) | (vary ? 4u : 0u);
    memset(c, 0, sizeof *c);
    if (!vdp2c_fs_source(k, spec, feat, src, sizeof src)) { rt_log("gpu: %s: source too long", name); return 0; }
    c->p = gpu_int_build(vary ? vs_vdp2c : vs_vdp2, src, attrs, 2, name);
    if (!c->p) return 0;
    for (int i = 0; i < VDP2C_NU; i++) c->u[i] = glGetUniformLocation(c->p, un[i]);
    for (int i = 0; i < 5; i++) c->s[i] = glGetUniformLocation(c->p, sn[i]);
    c->t1 = glGetUniformLocation(c->p, "u_t1");
    c->fb = glGetUniformLocation(c->p, "u_fb");
    c->lut = glGetUniformLocation(c->p, "u_lut");
    c->hs = glGetUniformLocation(c->p, "u_hs");
    c->lv = glGetUniformLocation(c->p, "u_lv");
    c->lu = glGetUniformLocation(c->p, "u_lu");
    return 1;
}

/* "vdp2 cells T12" of specialisation spec: 0 when it did not build (logged) */
static int build_fprog(CProg *c, unsigned spec, const char *name)
{
    static char src[24576];
    static const char *const un[VDP2C_NU] = {
        "u_a0", "u_a1", "u_a2", "u_a3", "u_a4", "u_b0", "u_b1", "u_b2", "u_b3", "u_b4", "u_c0", "u_c1", "u_c2", "u_c3", "u_c4",
        "u_w0", "u_w1", "u_w2", "u_w3", "u_w4", "u_o0", "u_o1", "u_o2", "u_o3", "u_o4", "u_g0", "u_sprw", "u_g1", "u_g2"};
    static const char *const sn[5] = {"u_line", "u_map", "u_atlas", "u_cramt", "u_vram"};
    memset(c, 0, sizeof *c);
    if (!vdp2c_fs_fused_source(spec, gpu_vdp2_line_vary, src, sizeof src)) { rt_log("gpu: %s: source too long", name); return 0; }
    c->p = gpu_int_build(gpu_vdp2_line_vary ? vs_vdp2c : vs_vdp2, src, attrs, 2, name);
    if (!c->p) return 0;
    for (int i = 0; i < VDP2C_NU; i++) c->u[i] = glGetUniformLocation(c->p, un[i]);
    for (int i = 0; i < 5; i++) c->s[i] = glGetUniformLocation(c->p, sn[i]);
    c->t1 = c->fb = c->lut = c->hs = -1;
    c->lv = glGetUniformLocation(c->p, "u_lv");
    c->lu = glGetUniformLocation(c->p, "u_lu");
    return 1;
}

/* the cache programs, textures and the cache; 0, or -1 (logged: the caller stays at passes L / C) */
static int init_cache(void)
{
    static const char *const names[3] = {"vdp2 cells T1", "vdp2 cells T2", "vdp2 bitmaps"};
    static const char *const vnames[3] = {"vdp2 cells T1 (lines by varyings)", "vdp2 cells T2 (lines by varyings)",
                                          "vdp2 bitmaps (lines by varyings)"};
    for (int k = 0; k < 3; k++)
        if (!build_cprog(&cprog[k], k, k < 2 ? VDP2C_SP_ALL | VDP2C_SP_ZOOM : VDP2C_SP_ALL, gpu_vdp2_line_vary ? vnames[k] : names[k], gpu_vdp2_line_vary, k == 1 && gpu_vdp2_t2_read)) return -1;
    if (gpu_vdp2_sprite_skip && (cprog[0].fb == -1 || cprog[0].lut == -1 || cprog[0].hs == -1)) {
        rt_log("gpu: the sprite test of T1 off (u_fb %d, u_lut %d, u_hs %d)", (int)cprog[0].fb, (int)cprog[0].lut, (int)cprog[0].hs);
        gpu_vdp2_sprite_skip = 0;
    }
    if (gpu_vdp2_t2_read) {
        brk_tex = gpu_int_make_tex(8, 8, NULL);
        brk_fbo = brk_tex ? gpu_int_make_fbo(brk_tex) : 0;
    }
    if (gpu_vdp2_t2_read && (cprog[1].t1 == -1 || !brk_fbo)) {
        rt_log("gpu: T2 from T1 off (u_t1 %d, target %u)", (int)cprog[1].t1, brk_fbo);
        gpu_vdp2_t2_read = 0;
    }
    /* "vdp2 cells T12" (vdp2_fused=1, the packed planes' merge built: gpu.c) */
    int nf = 0;
    for (int i = 0; i < VDP2C_NFSPEC && gpu_vdp2_fused; i++) {
        unsigned sp = vdp2c_fspec_list[i];
        if (!gpu_vdp2_spec && sp != VDP2C_SP_ALL) continue;
        char name[80];
        if (sp == VDP2C_SP_ALL) snprintf(name, sizeof name, "vdp2 cells T12");
        else snprintf(name, sizeof name, "vdp2 cells T12 (%u positions%s%s%s%s)", sp & 7u, sp & 8u ? ", windows" : "",
                      sp & 16u ? ", RBG0 maths" : "", sp & 32u ? "" : ", no colour calculation", sp & VDP2C_SP_ZOOM ? ", zoom" : "");
        fbuilt[i] = build_fprog(&fprog[i], sp, name);
        nf += fbuilt[i];
    }
    if (gpu_vdp2_fused && !fbuilt[VDP2C_NFSPEC - 1]) {
        rt_log("gpu: \"vdp2 cells T12\" did not build: T1 and T2 apart (vdp2_fused=0)");
        gpu_vdp2_fused = 0;
    }
    /* t28: "vdp2 hide" and the planes target's depth buffer (vdp2_hide=1) */
    if (gpu_vdp2_fused && gpu_vdp2_hide_on) {
        dh_prog = gpu_int_build(vs_vdp2, fs_vdp2_hide, attrs, 2, "vdp2 hide (the dots sprites cover)");
        if (dh_prog) {
            dh_ufb = glGetUniformLocation(dh_prog, "u_fb");
            dh_ulut = glGetUniformLocation(dh_prog, "u_lut");
            dh_uhs = glGetUniformLocation(dh_prog, "u_hs");
            dh_uhp = glGetUniformLocation(dh_prog, "u_hp");
            glGenRenderbuffers(1, &dh_rb);
            glBindRenderbuffer(GL_RENDERBUFFER, dh_rb);
            glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, PL_W, PL_H);
            glBindFramebuffer(GL_FRAMEBUFFER, pl_fbo);
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, dh_rb);
            int complete = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
            gpu_int_unbind();
            dh_ok = complete && dh_ufb != -1 && dh_ulut != -1 && dh_uhs != -1 && dh_uhp != -1;
        }
        rt_log("gpu: the dots sprites cover %s (vdp2_hide=1)", dh_ok ? "skipped by the depth test" :
               dh_prog ? "walked: the planes target got no depth buffer" : "walked: \"vdp2 hide\" did not build");
    }
    /* the specialised T1 / T2 programs (built after the features settled: the same ones as the
     * general): without vdp2_fused, or with gpu_timing to time the pictures both ways */
    for (int t = 0; t < 2 && gpu_vdp2_spec && (!gpu_vdp2_fused || gpu_timing); t++)
        for (int i = 0; i < VDP2C_NSPEC; i++) {
            unsigned sp = vdp2c_spec_list[t][i];
            if (!sp) continue;
            char name[64];
            snprintf(name, sizeof name, "vdp2 cells %s (%u positions%s%s%s)", t ? "T2" : "T1", sp & 7u, sp & 8u ? ", windows" : "",
                     sp & 16u ? ", RBG0 maths" : "", t && !(sp & 32u) ? ", no colour calculation" : "");
            sbuilt[t][i] = build_cprog(&sprog[t][i], t, sp, name, gpu_vdp2_line_vary, t == 1 && gpu_vdp2_t2_read);
        }
    /* the comparison (gpu_timing): the game's T2 programs (4 and 5 positions with colour
     * calculation) reading T1, when that is not already the way; their scene break */
    if (gpu_timing && gpu_vdp2_spec && !gpu_vdp2_t2_read && !gpu_vdp2_fused)
        for (int i = 0; i < VDP2C_NSPEC; i++) {
            unsigned sp = vdp2c_spec_list[1][i];
            if ((sp & 7u) < 4u || !(sp & 32u)) continue;
            char name[64];
            snprintf(name, sizeof name, "vdp2 cells T2 (%u positions, reading T1)", sp & 7u);
            t2built[i] = build_cprog(&t2prog[i], 1, sp, name, gpu_vdp2_line_vary, 1) && t2prog[i].t1 != -1;
        }
    if ((gpu_vdp2_t2_read || gpu_timing) && !brk_fbo) {
        brk_tex = gpu_int_make_tex(8, 8, NULL);
        brk_fbo = brk_tex ? gpu_int_make_fbo(brk_tex) : 0;
    }
    Vdp2CConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    atlas_tex = gpu_int_make_tex(VDP2C_ATLAS_W, VDP2C_ATLAS_H, &cfg.atlas);
    for (int k = 0; k < VDP2C_NMAP; k++) cmap_tex[k] = gpu_int_make_tex(VDP2C_MAP_W, VDP2C_MAP_H, &cfg.map[k]);
    int ok = cfg.atlas != NULL;
    for (int k = 0; k < VDP2C_NMAP; k++) ok &= cfg.map[k] != NULL;
    for (int i = 0; i < NSETS; i++) {
        sets[i].line2 = gpu_int_make_tex(VDP2C_LINE_W, VDP2C_LINE_H, &sets[i].ml2);
        ok &= sets[i].ml2 != NULL;
        /* t25: the packed planes' decode table (gpu_pklut.h); without it, T1 and T2 apart */
        if (gpu_vdp2_fused && !sets[i].pkl) {
            sets[i].pkl = gpu_int_make_tex(PK_LUT_W, PK_LUT_H, &sets[i].mpk);
            if (!sets[i].mpk) {
                rt_log("gpu: no memory for the decode table of the packed planes: vdp2_fused=0");
                gpu_vdp2_fused = 0;
            }
        }
    }
    if (!ok) { rt_log("gpu: no memory for the VDP2 cache textures"); return -1; }
    if (gpu_tex_swizzle) {
        /* the atlas and the map sets swizzled (vdp2_cache.c writes them in that order) */
        int sw = gpu_int_tex_layout(atlas_tex, 1) == 0;
        for (int k = 0; k < VDP2C_NMAP && sw; k++) sw = gpu_int_tex_layout(cmap_tex[k], 1) == 0;
        if (!sw) {
            gpu_int_tex_layout(atlas_tex, 0);
            for (int k = 0; k < VDP2C_NMAP; k++) gpu_int_tex_layout(cmap_tex[k], 0);
            rt_log("gpu: the VDP2 cache's textures could not be made swizzled: linear");
        }
        cfg.swizzled = sw;
    }
    cache_swz = cfg.swizzled;
    cfg.gpu_wait = wait_gpu;
    cache = vdp2c_create(&cfg);
    if (!cache) { rt_log("gpu: no memory for the VDP2 cache"); return -1; }
    return 0;
}

int gpu_vdp2_init(int mode)
{
    static char src[24576];
    static const char *const names[4] = {"vdp2 cell", "vdp2 bitmap", "vdp2 T1", "vdp2 T2"};
    for (int k = 0; k < 4; k++) {
        if (!vdp2_fs_source(k, src, sizeof src)) { rt_log("gpu: %s: source too long", names[k]); return -1; }
        prog[k] = gpu_int_build(vs_vdp2, src, attrs, 2, names[k]);
        if (!prog[k]) return -1;
    }
    for (int k = 0; k < 2; k++) {
        for (int i = 0; i < VDP2G_NLU; i++) {
            char name[16];
            snprintf(name, sizeof name, "u_l%d", i);
            loc_l[k][i] = glGetUniformLocation(prog[k], name);
        }
        loc_ltex[k][0] = glGetUniformLocation(prog[k], "u_vram");
        loc_ltex[k][1] = glGetUniformLocation(prog[k], "u_cramt");
        loc_ltex[k][2] = glGetUniformLocation(prog[k], "u_line");
    }
    static const char *const cn[VDP2G_NCU] = {"u_p0", "u_p1", "u_p2", "u_p3", "u_p4", "u_w0",
                                              "u_w1", "u_w2", "u_w3", "u_w4", "u_spr", "u_sprw"};
    for (int k = 0; k < 2; k++) {
        for (int i = 0; i < VDP2G_NCU; i++) loc_c[k][i] = glGetUniformLocation(prog[2 + k], cn[i]);
        loc_ctex[k][0] = glGetUniformLocation(prog[2 + k], "u_line");
        loc_ctex[k][1] = glGetUniformLocation(prog[2 + k], "u_lay");
    }

    pl_tex = gpu_int_make_tex(PL_W, PL_H, NULL);
    pl_fbo = gpu_int_make_fbo(pl_tex);
    for (int i = 0; i < NSETS; i++) {
        sets[i].vram = gpu_int_make_tex(512, 256, &sets[i].mv);
        sets[i].line = gpu_int_make_tex(VDP2G_LINE_W, VDP2G_LINE_H, &sets[i].ml);
        sets[i].cram = gpu_int_make_tex(2048, 1, &sets[i].mc);
        if (!sets[i].mv || !sets[i].ml || !sets[i].mc) { rt_log("gpu: no memory for the VDP2 textures"); return -1; }
    }
    if (mode == 2 && init_cache() < 0) {
        rt_log("gpu: the VDP2 cache did not start: backgrounds by passes L / C (vdp2_gpu=1)");
        cache = NULL;
        mode = 1;
    }
    if (mode != 2) {
        /* vdp2_gpu=2 makes it at the first picture passes L / C draw (gpu_vdp2_compose) */
        lay_tex = gpu_int_make_tex(LAY_W, LAY_H, NULL);
        lay_fbo = gpu_int_make_fbo(lay_tex);
    }
    set_cur = -1;
    ready = 1;
    if (mode == 2)
        rt_log("gpu: VDP2 backgrounds on the GPU from the cell cache (atlas %d x %d, %d map sets of %d x %d, planes %d x %d)",
               VDP2C_ATLAS_W, VDP2C_ATLAS_H, VDP2C_NMAP, VDP2C_MAP_W, VDP2C_MAP_H, PL_W, PL_H);
    else
        rt_log("gpu: VDP2 backgrounds on the GPU (layers %d x %d, planes %d x %d)", LAY_W, LAY_H, PL_W, PL_H);
    return mode;
}

void gpu_vdp2_upload(GpuVdp2Up *up)
{
    set_cur = (set_cur + 1) % NSETS;
    up->vram = (uint8_t *)sets[set_cur].mv;
    up->line = (uint8_t *)sets[set_cur].ml;
    up->cram = sets[set_cur].mc;
    up->line2 = (uint8_t *)sets[set_cur].ml2;
}

static void bind_tex(int unit, GLuint tex, GLint loc)
{
    glActiveTexture(GL_TEXTURE0 + unit);
    glBindTexture(GL_TEXTURE_2D, tex);
    if (loc != -1) glUniform1i(loc, unit);
}

void gpu_vdp2_time(void) { time_next = 1; }

/* timing: wait until the GPU has drawn everything so far into the bound target (a 1-dot read) */
static uint64_t gpu_done_us(void)
{
    uint32_t px;
    glFinish();
    glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, &px);
    return sceKernelGetProcessTimeWide();
}

void gpu_vdp2_compose(const Vdp2GpuPic *pic)
{
    if (!ready || set_cur < 0) return;
    gpu_int_flush();
    int w = pic->w < 1 ? 1 : pic->w > 704 ? 704 : pic->w;
    int h = pic->h < 1 ? 1 : pic->h > 256 ? 256 : pic->h;
    int timed = time_next && pic->display_on;
    uint64_t t0 = 0, t1 = 0, t2 = 0;
    time_next = 0;
    if (pic->display_on && !gpu_vdp2_passes_ready()) return;   /* (the caller asked gpu_vdp2_passes_ready first) */
    if (timed) {
        /* the work queued before (VDP1 lists) finished first: then the passes alone are timed */
        t0 = gpu_done_us();
    }
    if (pic->display_on) {
        /* pass L: each layer in its band; x, y = the picture dot (v_uv = its edges) */
        gpu_int_bind_target(lay_fbo, LAY_W, LAY_H);
        int cur = -1;
        for (int i = 0; i < pic->nlayers; i++) {
            const Vdp2GpuLayer *g = &pic->layer[i];
            int k = g->bitmap ? 1 : 0;
            if (k != cur) {
                glUseProgram(prog[k]);
                bind_tex(0, sets[set_cur].vram, loc_ltex[k][0]);
                bind_tex(1, sets[set_cur].cram, loc_ltex[k][1]);
                bind_tex(2, sets[set_cur].line, loc_ltex[k][2]);
                glActiveTexture(GL_TEXTURE0);
                cur = k;
            }
            for (int u = 0; u < VDP2G_NLU; u++)
                if (loc_l[k][u] != -1) glUniform4fv(loc_l[k][u], 1, g->u[u]);
            float y0 = (float)(256 * g->n), y1 = y0 + (float)h;
            gpu_int_draw_rect(-1.0f, y0 / 640.0f - 1.0f, (float)w / 352.0f - 1.0f, y1 / 640.0f - 1.0f,
                              0.0f, 0.0f, (float)w, (float)h);
        }
        if (timed) t1 = gpu_done_us();
        /* pass C: T1 in rows 0 .. h-1, T2 in rows 256 .. 256+h-1 (one program each, one scene) */
        gpu_int_bind_target(pl_fbo, PL_W, PL_H);
        for (int k = 0; k < 2; k++) {
            glUseProgram(prog[2 + k]);
            bind_tex(0, sets[set_cur].line, loc_ctex[k][0]);
            bind_tex(1, lay_tex, loc_ctex[k][1]);
            glActiveTexture(GL_TEXTURE0);
            for (int u = 0; u < VDP2G_NCU; u++)
                if (loc_c[k][u] != -1) glUniform4fv(loc_c[k][u], 1, pic->cu[u]);
            float y0 = (float)(256 * k);
            gpu_int_draw_rect(-1.0f, y0 / 256.0f - 1.0f, (float)w / 352.0f - 1.0f, (y0 + (float)h) / 256.0f - 1.0f, 0.0f, y0,
                              (float)w, y0 + (float)h);
        }
        if (timed) {
            t2 = gpu_done_us();
            rt_log("gpu: VDP2 passes of one %d x %d picture: layers %.2f ms (%d), compose %.2f ms", w, h, (t1 - t0) / 1e3,
                   pic->nlayers, (t2 - t1) / 1e3);
            gpu_int_time_merge();
        }
    }
    gpu_int_planes_texture(pl_tex, w, h);
    have_planes = 1;
}

/* ---- vdp2_gpu=2 ---------------------------------------------------------------------------------- */
int gpu_vdp2_cache_prepare(const Vdp2Snapshot *s, Vdp2VramTrack *t, Vdp2CPic *pic, uint8_t *line, uint32_t *cram, MergeParams *mp)
{
    if (!cache) {
        memset(pic, 0, sizeof *pic);
        pic->why = VDP2C_WHY_ATLAS;
        return 0;
    }
    uint64_t t0 = sceKernelGetProcessTimeWide();
    int r = vdp2c_prepare(cache, s, t, gpu_int_presents(), pic, line, cram, mp);
    uint64_t dt = sceKernelGetProcessTimeWide() - t0;
    if (r && pic->display_on) {
        cst.pics++;
        cst.prep_us += dt;
        if (dt > cst.prep_max_us) cst.prep_max_us = dt;
        if (pic->rot) {
            cst.rot++;
            cst.rot_us += dt;
            if (dt > cst.rot_max_us) cst.rot_max_us = dt;
        }
    }
    return r;
}

/* passes L / C can draw: their layer target exists. vdp2_gpu=2 makes it here, at the first picture
 * that needs them (3.6 MB, cleared by vitaGL on the CPU: logged); 0 when it cannot be made (logged
 * once: such pictures go to the CPU) */
int gpu_vdp2_passes_ready(void)
{
    static int failed;
    if (lay_tex) return 1;
    if (failed || !ready) return 0;
    uint32_t *mem = NULL;
    uint64_t t0 = sceKernelGetProcessTimeWide();
    gpu_int_flush();
    lay_tex = gpu_int_make_tex(LAY_W, LAY_H, &mem);
    lay_fbo = gpu_int_make_fbo(lay_tex);
    if (!mem || glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        rt_log("gpu: no layer target %d x %d for passes L / C (no memory): their pictures go to the CPU", LAY_W, LAY_H);
        gpu_int_unbind();
        glDeleteFramebuffers(1, &lay_fbo);
        glDeleteTextures(1, &lay_tex);
        lay_tex = lay_fbo = 0;
        failed = 1;
        return 0;
    }
    rt_log("gpu: layer target %d x %d made for passes L / C (%.1f ms)", LAY_W, LAY_H, (sceKernelGetProcessTimeWide() - t0) / 1e3);
    return 1;
}

void gpu_vdp2_hide(int buf, const MergeParams *mp)
{
    hide.on = gpu_vdp2_sprite_skip && cache && gpu_int_merge_hide(buf, mp, &hide.fb, &hide.lut, hide.hs);
    /* t28 (vdp2_hide): the frame buffer and the word table of the picture, at polygon_scale=1 in low
     * resolution (a picture dot is a frame-buffer dot) */
    dh.on = gpu_vdp2_hide_on && gpu_vdp2_fused && cache && !mp->spr_half && mp->w <= 512 && gpu_int_merge_hide(buf, mp, &dh.fb, &dh.lut, dh.hs) &&
            dh.hs[0] == 1.0f;
}

/* t28: the priority from which a sprite dot without colour calculation is surely on top in this
 * picture (its highest position priority, 1 at least), or 0 when the dots it covers may not be skipped:
 * vdp2_hide off, polygon_scale 2, a hi-res picture, no sprites, a sprite window */
static float spr_pmax(const Vdp2CPic *pic)
{
    const float *sw = pic->u[VDP2C_U_SPRW], *g0 = pic->u[VDP2C_U_G0];
    if (g0[1] != 512.0f || g0[2] != 0.0f || sw[0] != 1.0f || sw[1] != 0.0f || sw[2] != 1.0f || sw[3] != 0.0f)
        return 0.0f;
    float pmax = 1.0f;
    for (int i = 0; i < 5; i++)
        if (pic->u[VDP2C_U_A + i][0] > 0.5f && pic->u[VDP2C_U_A + i][3] > pmax) pmax = pic->u[VDP2C_U_A + i][3];
    return pmax;
}
static float spr_p2(const Vdp2CPic *pic)
{
    float a = 0.0f, b = 0.0f;
    for (int i = 0; i < 5; i++) {
        float p = pic->u[VDP2C_U_A + i][0] > 0.5f ? pic->u[VDP2C_U_A + i][3] : 0.0f;
        if (p > a) b = a, a = p;
        else if (p > b) b = p;
    }
    return b;
}
static float hide_pmax(const Vdp2CPic *pic) { return dh.on ? spr_pmax(pic) : 0.0f; }

/* t28: "vdp2 hide" into the planes target (bound), its depth test set for the walk drawn next: 1, or
 * 0 when this picture does not allow it (hide_pmax 0) or the planes target has no depth buffer */
static int draw_hide(const Vdp2CPic *pic, int w, int h)
{
    float pmax = hide_pmax(pic);
    if (pmax <= 0.0f || !dh_ok) return 0;
    glEnable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);
    glDepthFunc(GL_ALWAYS);
    glClearDepthf(1.0f);
    glClear(GL_DEPTH_BUFFER_BIT);
    glUseProgram(dh_prog);
    bind_tex(0, dh.fb, dh_ufb);
    bind_tex(1, dh.lut, dh_ulut);
    glActiveTexture(GL_TEXTURE0);
    glUniform4fv(dh_uhs, 1, dh.hs);
    const float hp[4] = {pmax, 0.0f, 0.0f, 0.0f};
    glUniform4fv(dh_uhp, 1, hp);
    gpu_int_draw_rect(-1.0f, -1.0f, (float)w / 352.0f - 1.0f, (float)h / 256.0f - 1.0f, 0.0f, 0.0f, (float)w, (float)h);
    glDepthFunc(GL_LESS);                             /* the walk: only where the hide pass wrote nothing */
    glDepthMask(GL_FALSE);
    dh_pics++;
    return 1;
}

static void draw_hide_end(void)
{
    glDisable(GL_DEPTH_TEST);
    glDepthFunc(GL_ALWAYS);
}

/* T1 in rows 0 .. h-1, T2 in rows 256 .. 256+h-1 with the programs p1 (cells T1, or bitmaps for both
 * planes) and p2 (cells T2): every program the same uniforms and textures; u_lv / u_lu (lines by
 * varyings) per rectangle: its first row and the LINE columns of the positions */
/* the uniforms of one program from U (pic->u, or t41's pic->u2 above the split) */
static void cprog_uniforms(const Vdp2CPic *pic, const float (*U)[4], const CProg *cp, int k, int t2r)
{
    for (int u = 0; u < VDP2C_NU; u++)
        if (cp->u[u] != -1) glUniform4fv(cp->u[u], 1, U[u]);
    if (cp->lu != -1) {
        float lu[4] = {U[VDP2C_U_A][1], U[VDP2C_U_A + 1][1], U[VDP2C_U_A + 2][1], U[VDP2C_U_A + 3][1]};
        glUniform4fv(cp->lu, 1, lu);
    }
    if (k == 1 && t2r) {
        /* u_g0.x: 1 reads T1 (its texture on unit 5), 0 walks every dot */
        float g0[4] = {1.0f, U[VDP2C_U_G0][1], U[VDP2C_U_G0][2], U[VDP2C_U_G0][3]};
        if (cp->u[VDP2C_U_G0] != -1) glUniform4fv(cp->u[VDP2C_U_G0], 1, g0);
    }
    (void)pic;
}

static void draw_planes(const Vdp2CPic *pic, int w, int h, const CProg *p1, const CProg *p2, int t2r, int mask)
{
    gpu_int_bind_target(pl_fbo, PL_W, PL_H);
    t2r = t2r && !pic->bitmaps;
    /* t41: lines 0 .. split - 1 with pic->u2 (RBG0 as the picture started: NiGHTS' boss ceilings), the
     * others with pic->u: two rectangles, the same program */
    int sp = !pic->bitmaps && pic->split > 0 && pic->split < h ? pic->split : 0;
    for (int p = 0; p < 2; p++) {
        if (!((mask >> p) & 1)) continue;
        int k = pic->bitmaps ? 2 : p;
        const CProg *cp = p ? p2 : p1;
        if (p == 1 && t2r) {
            /* T1's scene ends: a dot into brk_fbo (with T1's program), then the planes again */
            gpu_int_bind_target(brk_fbo, 8, 8);
            gpu_int_draw_rect(-1.0f, -1.0f, -0.75f, -0.75f, 0.0f, 0.0f, 1.0f, 1.0f);
            gpu_int_bind_target(pl_fbo, PL_W, PL_H);
        }
        int rebind = p == 0 || k != 2 || !(mask & 1);
        if (rebind) {
            glUseProgram(cp->p);
            bind_tex(0, sets[set_cur].line2, cp->s[0]);
            bind_tex(1, cmap_tex[pic->map_set & (VDP2C_NMAP - 1)], cp->s[1]);
            bind_tex(2, atlas_tex, cp->s[2]);
            bind_tex(3, sets[set_cur].cram, cp->s[3]);
            bind_tex(4, sets[set_cur].vram, cp->s[4]);
            glActiveTexture(GL_TEXTURE0);
            if (k == 0 && cp->hs != -1) {
                /* u_hs.x: the polygon scale with the sprite test (the frame buffer on unit 6, the
                 * word table on 7), 0 without */
                static const float none[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                glUniform4fv(cp->hs, 1, hide.on ? hide.hs : none);
                if (hide.on) {
                    bind_tex(6, hide.fb, cp->fb);
                    bind_tex(7, hide.lut, cp->lut);
                    glActiveTexture(GL_TEXTURE0);
                }
            }
            if (k == 1 && t2r) {
                bind_tex(5, pl_tex, cp->t1);
                glActiveTexture(GL_TEXTURE0);
            }
        }
        float y0 = (float)(256 * p);
        for (int part = sp ? 0 : 1; part < 2; part++) {
            const float (*U)[4] = part == 0 ? pic->u2 : pic->u;
            float ya = part == 0 ? 0.0f : (float)sp, yb = part == 0 ? (float)sp : (float)h;
            if (rebind || sp) cprog_uniforms(pic, U, cp, k, t2r);
            if (cp->lv != -1) {
                float lv[4] = {y0, U[VDP2C_U_A + 4][1], 0.0f, 0.0f};
                glUniform4fv(cp->lv, 1, lv);
            }
            gpu_int_draw_rect(-1.0f, (y0 + ya) / 256.0f - 1.0f, (float)w / 352.0f - 1.0f, (y0 + yb) / 256.0f - 1.0f, 0.0f, y0 + ya,
                              (float)w, y0 + yb);
        }
    }
}

void gpu_vdp2_compose_cache(const Vdp2CPic *pic)
{
    if (!ready || set_cur < 0 || !cache) return;
    gpu_int_flush();
    int w = pic->w < 1 ? 1 : pic->w > 704 ? 704 : pic->w;
    int h = pic->h < 1 ? 1 : pic->h > 256 ? 256 : pic->h;
    int timed = time_next && pic->display_on;
    time_next = 0;
    if (pic->display_on) {
        /* the programs: cells the specialised ones that cover the picture (else the general),
         * bitmaps "vdp2 bitmaps" for both planes (it tells the plane by the row) */
        unsigned spec = vdp2c_spec_of((const float (*)[4])pic->u);
        const CProg *pp[2] = {&cprog[pic->bitmaps ? 2 : 0], &cprog[pic->bitmaps ? 2 : 1]};
        int si[2] = {-1, -1};
        for (int k = 0; k < 2 && !pic->bitmaps; k++) {
            si[k] = gpu_vdp2_spec ? vdp2c_spec_pick(k, spec, sbuilt[k]) : -1;
            if (si[k] >= 0) pp[k] = &sprog[k][si[k]];
            spics[k][si[k] >= 0 ? si[k] : VDP2C_NSPEC]++;
        }
        /* timed: the VDP1 lists before it done first, so that the scenes alone are timed; cells
         * with a T2 program that also exists reading T1 (t2prog) drawn that way first; then T1 and
         * T2 apart (each its own scene: the GPU waited for in between), the planes the picture's */
        int fi = gpu_vdp2_fused && !pic->bitmaps ? vdp2c_fspec_pick(spec, fbuilt) : -1;
        if (!pic->bitmaps && gpu_vdp2_fused) fpics[fi >= 0 ? fi : VDP2C_NFSPEC]++;
        if (fi >= 0) {
            /* one walk: the packed planes in rows 0 .. h-1 (timed: T1 and T2 apart first, then the
             * walk, its planes the picture's) */
            if (timed) {
                uint64_t t0 = gpu_done_us(), t1 = t0;
                if (si[0] >= 0 && si[1] >= 0) {
                    draw_planes(pic, w, h, pp[0], pp[1], 0, 3);
                    t1 = gpu_done_us();
                }
                /* t35: the general walk on the same picture first, when a specialised one draws it */
                char gw[64] = "";
                uint64_t tap = t1;                  /* the end of T1 and T2 apart */
                if (fi != VDP2C_NFSPEC - 1 && fbuilt[VDP2C_NFSPEC - 1]) {
                    draw_planes(pic, w, h, &fprog[VDP2C_NFSPEC - 1], NULL, 0, 1);
                    uint64_t tg = gpu_done_us();
                    snprintf(gw, sizeof gw, "; by the general walk %.2f ms", (tg - t1) / 1e3);
                    t1 = tg;
                }
                draw_planes(pic, w, h, &fprog[fi], NULL, 0, 1);
                uint64_t t2 = gpu_done_us(), t3 = t2;
                /* t28: the walk again after "vdp2 hide" (its planes the picture's) */
                gpu_int_bind_target(pl_fbo, PL_W, PL_H);
                int dhid = draw_hide(pic, w, h);
                if (dhid) {
                    draw_planes(pic, w, h, &fprog[fi], NULL, 0, 1);
                    draw_hide_end();
                    t3 = gpu_done_us();
                }
                char cmp[160] = "", hid[96] = "";
                if (tap != t0) snprintf(cmp, sizeof cmp, "; T1 and T2 apart (programs %02x / %02x): %.2f ms", vdp2c_spec_list[0][si[0]],
                                        vdp2c_spec_list[1][si[1]], (tap - t0) / 1e3);
                if (dhid) snprintf(hid, sizeof hid, "; with the dots sprites cover skipped (vdp2_hide): %.2f ms", (t3 - t2) / 1e3);
                if (gw[0]) snprintf(cmp + strlen(cmp), sizeof cmp - strlen(cmp), "%s", gw);
                rt_log("gpu: VDP2 from the cell cache, one %d x %d picture (cells, one walk: program %02x, lines %s%s): %.2f ms%s%s", w, h,
                       vdp2c_fspec_list[fi], gpu_vdp2_line_vary ? "by varyings" : "read by the program",
                       cache_swz ? ", textures swizzled" : "", (t2 - t1) / 1e3, hid, cmp);
                gpu_int_time_merge();
            } else {
                gpu_int_bind_target(pl_fbo, PL_W, PL_H);
                int dhid = draw_hide(pic, w, h);
                draw_planes(pic, w, h, &fprog[fi], NULL, 0, 1);
                if (dhid) draw_hide_end();
            }
            GpuPacked pk;
            pk.vcram = sets[set_cur].cram;
            pk.vlut = sets[set_cur].pkl;
            pk.vline = sets[set_cur].line2;
            for (int k = 0; k < 4; k++) {
                pk.pm[k] = pic->u[VDP2C_U_A + k][2];
                pk.pp[k] = pic->u[VDP2C_U_A + k][3];
            }
            pk.pm4[0] = pic->u[VDP2C_U_A + 4][2];
            pk.pm4[1] = pic->u[VDP2C_U_A + 4][3];
            pk.pm4[2] = pk.pm4[3] = 0.0f;
            for (int k = 0; k < 5; k++)
                for (int c = 0; c < 4; c++) pk.po[k][c] = pic->u[VDP2C_U_O + k][c];
            {   /* t25: the decode table, from this set's colour RAM (written by the prepare) */
                const float meta[5] = {pk.pm[0], pk.pm[1], pk.pm[2], pk.pm[3], pk.pm4[0]};
                const float prio[5] = {pk.pp[0], pk.pp[1], pk.pp[2], pk.pp[3], pk.pm4[1]};
                uint64_t tl = sceKernelGetProcessTimeWide();
                pk_lut_build(sets[set_cur].mpk, sets[set_cur].mc, pk.po, meta, prio);
                lut_us += sceKernelGetProcessTimeWide() - tl;
                lut_n++;
            }
            pk.spr_pmax = spr_pmax(pic);
            pk.spr_p2 = spr_p2(pic);
            pk.hide_pmax = hide_pmax(pic);              /* t28: the merge's own hide (vdp2_hide) */
            gpu_int_planes_packed(pl_tex, w, h, &pk);
            have_planes = 1;
            hide.on = 0;
            return;
        }
        if (timed) {
            uint64_t t0 = gpu_done_us(), tr = 0;
            int ri = si[1] >= 0 && t2built[si[1]] ? si[1] : -1;
            if (ri >= 0) {
                draw_planes(pic, w, h, pp[0], &t2prog[ri], 1, 3);
                tr = gpu_done_us();
            }
            uint64_t ta = tr ? tr : t0;
            /* t35: a specialised program against the general one on the same picture (the general
             * first, the picture's planes the specialised ones' after) */
            char gen[96] = "";
            if (!pic->bitmaps && (si[0] >= 0 || si[1] >= 0)) {
                draw_planes(pic, w, h, &cprog[0], &cprog[1], gpu_vdp2_t2_read, 1);
                uint64_t g1 = gpu_done_us();
                draw_planes(pic, w, h, &cprog[0], &cprog[1], gpu_vdp2_t2_read, 2);
                uint64_t g2 = gpu_done_us();
                snprintf(gen, sizeof gen, "; by the general programs T1 %.2f ms, T2 %.2f ms", (g1 - ta) / 1e3, (g2 - g1) / 1e3);
                ta = g2;
            }
            draw_planes(pic, w, h, pp[0], pp[1], gpu_vdp2_t2_read, 1);
            uint64_t t1 = gpu_done_us();
            draw_planes(pic, w, h, pp[0], pp[1], gpu_vdp2_t2_read, 2);
            uint64_t t2 = gpu_done_us();
            char cmp[256] = "";
            if (tr) snprintf(cmp, sizeof cmp, "; with T2 reading T1 (a scene each): %.2f ms", (tr - t0) / 1e3);
            if (gen[0]) snprintf(cmp + strlen(cmp), sizeof cmp - strlen(cmp), "%s", gen);
            rt_log("gpu: VDP2 from the cell cache, one %d x %d picture (%s, programs %02x / %02x, lines %s%s): T1 %.2f ms, T2 %.2f ms "
                   "(each a scene of its own)%s", w, h, pic->bitmaps ? "bitmaps" : "cells",
                   si[0] >= 0 ? vdp2c_spec_list[0][si[0]] : VDP2C_SP_ALL, si[1] >= 0 ? vdp2c_spec_list[1][si[1]] : VDP2C_SP_ALL,
                   gpu_vdp2_line_vary ? "by varyings" : "read by the program", cache_swz ? ", textures swizzled" : "",
                   (t1 - ta) / 1e3, (t2 - t1) / 1e3, cmp);
            gpu_int_time_merge();
        } else {
            draw_planes(pic, w, h, pp[0], pp[1], gpu_vdp2_t2_read, 3);
        }
    }
    gpu_int_planes_texture(pl_tex, w, h);
    have_planes = 1;
    hide.on = 0;
}

void gpu_vdp2_log(int pictures)
{
    static Vdp2CStats s0;
    if (!cache) return;
    const Vdp2CStats *s = vdp2c_stats(cache);
    unsigned n = s->pics - s0.pics, fb = 0;
    char why[400];
    int k = 0;
    why[0] = 0;
    for (int i = 0; i < VDP2C_NWHY; i++) {
        unsigned d = s->why[i] - s0.why[i];
        fb += d;
        if (d && k < (int)sizeof why - 80) k += snprintf(why + k, sizeof why - (size_t)k, "%s%u %s", k ? ", " : "", d, vdp2c_why_text[i]);
    }
    double pn = n ? (double)n : 1.0;
    rt_log("vdp2 cache: %u of %d pictures from the cache (%u not: %s); per picture: prepare %.2f ms (at most %.2f; of it the VRAM "
           "compare %.2f ms), %.0f map cells read, %.0f of them checked (the others known right by groups of 32, t42; %.1f groups dropped), (%.0f without reading the VRAM, %.0f of them by their own page, t35), %.1f entries made, %.1f cells decoded, %.1f map rows copied, %.2f positions left out (t29); %u pictures read the last "
           "map set again; %u slots in use (at most %u of %d; one picture read at most %u), %u reclaims, %u evicted, %u GPU waits",
           n, pictures, fb, fb ? why : "-", cst.prep_us / pn / 1e3, cst.prep_max_us / 1e3, (double)(s->compare_us - s0.compare_us) / pn / 1e3,
           (s->gcells - s0.gcells) / pn, (s->cells - s0.cells) / pn, (s->gdrops - s0.gdrops) / pn, (s->quick - s0.quick) / pn, (s->quick_page - s0.quick_page) / pn, (s->remade - s0.remade) / pn, (s->decoded - s0.decoded) / pn, (s->rows - s0.rows) / pn, (s->dropped - s0.dropped) / pn,
           s->reused - s0.reused, s->live, s->live_max, (VDP2C_ATLAS_W / 8) * (VDP2C_ATLAS_H / 8), s->pic_slots_max,
           s->reclaims - s0.reclaims, s->evicted - s0.evicted, s->waits - s0.waits);
    if (s->split_pics != s0.split_pics)
        rt_log("vdp2 cache: %u of them with RBG0 changed while drawn (t41: the lines above the change by the registers the "
               "picture started with: NiGHTS' boss ceilings)", s->split_pics - s0.split_pics);
    if (s->zoom_pics != s0.zoom_pics)
        rt_log("vdp2 cache: %u of them with an NBG zoomed horizontally (t42: until t41 drawn by passes L / C)", s->zoom_pics - s0.zoom_pics);
    if (cst.rot)
        rt_log("vdp2 cache: %u of them with RBG0 by the general rotation maths: prepare %.2f ms (at most %.2f), %.0f cells visited "
               "per picture, in map order (t36) in %.2f ms", cst.rot, cst.rot_us / (cst.rot * 1e3), cst.rot_max_us / 1e3,
               (s->rot_steps - s0.rot_steps) / (double)cst.rot, (double)(s->rot_visit_us - s0.rot_visit_us) / (cst.rot * 1e3));
    if (gpu_vdp2_spec) {
        char b[2][160];
        for (int t = 0; t < 2; t++) {
            int m = snprintf(b[t], sizeof b[t], "%u general", spics[t][VDP2C_NSPEC]);
            for (int i = 0; i < VDP2C_NSPEC; i++)
                if (sbuilt[t][i] && m < (int)sizeof b[t] - 24) m += snprintf(b[t] + m, sizeof b[t] - (size_t)m, ", %u by %02x", spics[t][i], vdp2c_spec_list[t][i]);
        }
        rt_log("vdp2 cache: programs: T1 %s; T2 %s", b[0], b[1]);
        memset(spics, 0, sizeof spics);
    }
    if (gpu_vdp2_fused) {
        char b[400];
        int m = snprintf(b, sizeof b, "%u by T1 and T2", fpics[VDP2C_NFSPEC]);
        for (int i = 0; i < VDP2C_NFSPEC; i++)
            if (fbuilt[i] && m < (int)sizeof b - 24) m += snprintf(b + m, sizeof b - (size_t)m, ", %u by %02x", fpics[i], vdp2c_fspec_list[i]);
        rt_log("vdp2 cache: one walk (vdp2 cells T12): %s; decode tables %.3f ms each; %u with the dots sprites cover skipped "
               "(vdp2_hide)", b, lut_n ? lut_us / (lut_n * 1e3) : 0.0, dh_pics);
        dh_pics = 0;
        lut_us = 0;
        lut_n = 0;
        memset(fpics, 0, sizeof fpics);
    }
    s0 = *s;
    memset(&cst, 0, sizeof cst);
}

int gpu_read_planes(uint32_t *out)
{
    if (!ready || !have_planes) return 0;
    gpu_int_flush();
    gpu_int_bind_target(pl_fbo, PL_W, PL_H);
    glFinish();
    glReadPixels(0, 0, PL_W, PL_H, GL_RGBA, GL_UNSIGNED_BYTE, out);
    return 1;
}
