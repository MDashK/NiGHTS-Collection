/* Phase 6: the vitaGL renderer (see gpu.h for the calls, gpu_iface.h for the data).
 *
 * VDP1 on the GPU. Each frame buffer is an RGBA8 render target holding the words in the encoding
 * of gpu_shaders.h (8 x each 5-bit channel + 1 in R G B, the MSB as alpha 128), cleared to word 0.
 * A command is drawn as its bounding rectangle (clipped on the CPU) and the fragment shader
 * (gpu_shaders.h) decides per pixel what vdp1.c's quad() / line() / plot() would have written there:
 *   - lines: the exact Bresenham of line(), solved per pixel;
 *   - quads and polygons: the bilinear patch A B C D is inverted at the pixel centre ((u, v) along
 *     A-B and A-D); pixels outside it but within 0.5 (L1) of an edge are covered too, which is
 *     what the software's inclusive edge lines cover. v picks the line the software would have
 *     drawn last on that row (several lines per row when the texture has more rows than the quad),
 *     u the texel along it, v the texture row, with the integer stepping of line() / quad();
 *   - then Gouraud, half-luminance, mesh, clipping and MON as plot() does, with its integer maths.
 * Shadow, half-transparency and MON need the destination word: the shader reads it from a copy of
 * the target in a second texture (the target cannot be read while drawn into). gpu_plan.h decides
 * where the copy must be made again (a reading command overlaps something drawn since the last
 * copy) and which rectangle; between copies every command joins one batch, drawn in order.
 * That is the exact mode (config vdp1_exact=1, and always in check mode): its shader searches the
 * software's lines per pixel and is heavy. The fast mode (vdp1_exact=0, the default) draws each
 * command as one or two convex polygons cut down to its cover (gpu_vdp1_fast.h works them out per
 * command on the CPU); the fragment shader (fs_vdp1f_main) gets affine coverage tests and the
 * patch's (u, v) as interpolated quadratic coefficients, so it does one coverage test, two
 * quadratics, one texel and plot()'s maths: the software's gaps are filled, texels and Gouraud
 * steps differ from the software at a few percent of the pixels of distorted quads (rectangles,
 * lines and the colour modes are exact at scale 1). Its textures are stored flipped already.
 * The fast mode never reads the target: half-transparency, shadow and MON are the fixed-function
 * blend of the draw (flush_fast; the encoding puts the MSB in the destination alpha), so there are
 * no copies and a list is one scene; a draw call holds a run of commands with one blend state
 * (gpu_plan.h). Half-transparency stacked on half-transparency may come out one 5-bit step off
 * (the blend keeps the half step the Saturn drops; gpu_shaders.h).
 * Texels: each list's texture rectangles are packed into an atlas (RGBA8, the texels as
 * gpu_iface.h stores them, or in the fast mode with vdp1_affine=1 already in the target encoding:
 * gpu_vdp1_fast.h's gf_enc_texel), written by the CPU through vglGetTexDataPointer. A list goes on
 * packing into the atlas the lists before it used (only into its free part, which the GPU has never
 * read) and the
 * next atlas is started when it is full. The NATLAS atlases are all made once, at gpu_init, and
 * taken in turn (the next one is the one used longest ago); one is rewritten only AGE presents after
 * its last use (the GPU runs at most that far behind: vitaGL's swap chain has three buffers, two
 * swaps pending at most). When the next one is still that recent (every atlas filled within the last
 * AGE presents), next_atlas waits for the GPU (glFinish: everything drawn so far is done, so no
 * atlas is read any more) and logs it: no texture is made or deleted while playing (each new
 * texture cost a 4 MB memset on the CPU, and vitaGL's 1 s wait when its memory runs out).
 * (atlas_pool=0: a fresh texture instead of the wait, as before the pool.)
 * Affine program (fast mode, vdp1_affine=1, gpu_vdp1_fast.h's gf_affine_ok / gf_affine_runs):
 * rectangles, in runs of at least GF_AFF_RUN pixels, are drawn by fs_vdp1a_main (no quadratics,
 * fewer attributes), the other shapes by fs_vdp1f_main_enc; a draw call holds a run of commands
 * with one blend state and one program.
 *
 * VDP2 merge (merge_table=1, the default; gpu_merge.h): two passes. Pass LO draws the picture
 * without the sprite layer at the picture's resolution into the LO target (from the planes T1 / T2:
 * the GPU's own (gpu_vdp2.c) or the CPU's, through vglGetTexDataPointer as well, four sets in
 * rotation), with what the next pass needs per dot in its alpha. Pass HI, at the frame buffers'
 * resolution, decodes the frame buffer's word with a table built on the CPU (1024 x 64, rebuilt only
 * when the sprite registers it depends on change; NLUT sets), takes the sprite's colour from the
 * colour table (the colour RAM, written per picture, and the RGB words), and copies LO wherever
 * there is no sprite dot. Its output goes into a w * scale x h * scale target, which is then drawn
 * on the screen like vita_main.c did with vita2d, or straight into the screen (merge_direct=1 with
 * filter=0 at scale 2: one scene and the copy less). When the frame buffer on display is known to
 * hold only word 0 where the merge reads (gpu_plan.h's gpu_fbz_*: the box of what was drawn since
 * the last erase with word 0 that covered it lies outside; the movies), pass HI is not run: LO is
 * the picture (merge_skip=1).
 * merge_table=0: today's single merge program (fs_merge) with its tables (a 2048 x 1 colour RAM and
 * an 8 x 1 texture, four sets).
 */
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <psp2/display.h>
#include <psp2/gxm.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <vitaGL.h>

#include "gpu.h"
#include "gpu_auto.h"
#include "gpu_int.h"
#include "gpu_merge.h"
#include "gpu_msaa.h"
#include "gpu_plan.h"
#include "gpu_shaders.h"
#include "gpu_vdp1_fast.h"
#include "tex_swizzle.h"
#include "font8x8.h"

void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#define FBW 512
#define FBH 256
/* t26: two atlases of 2048 x 2048 (32 MB) instead of six of 1024 x 1024 (24 MB). The texture cache
 * (tex_cache=1) finds a list's textures only in the current atlas: each new atlas took every
 * texture of the next picture again (test 22 in play: a new atlas every 8 pictures, 60000 texels
 * copied per picture, 5 ms of the video thread); four times the room fills about eight times less
 * often. A texture's place y / 8 goes to the programs as 32 (y / 8) + flags, now up to 8191: the
 * Vita's interpolation leaves it at most 0.125 off, rounded away (gpu_shaders.h c2) */
#define ATLAS_W 2048
#define ATLAS_H 2048
#define NATLAS 2
#define NSETS 4
#define MAX_BATCH 4096             /* commands per draw call (4 vertices each, 16-bit indices) */
#define CRAM_W 2048
#define AGE 3                      /* presents before the CPU may rewrite what the GPU read */
#define TEX_HASH 4096
#define NLUT 4                     /* sets of the merge's word table (gpu_merge.h) */

/* g_scale: what the frame buffer in use (drawn into, or merged) is drawn at, 1 or 2 (use_scale); g_max:
 * config polygon_scale. t48: with polygon_scale=2 each frame buffer has a target of either scale and
 * takes the other one at an erase (scale_auto, gpu_auto.h: gpu_erase); every program and set-up of the
 * fast mode exists for both. g_ms (config vdp1_msaa): the targets of scale 2 are multisampled (gpu_msaa.h):
 * 512 x 256 pixels of 2 x 2 words, a program run per pixel. What programs work out is then as at scale 1
 * (shade_scale), only the polygons' edges are at scale 2, always cut exactly (no coverage test) */
static int g_scale = 1, g_max = 1, g_ms, g_filter = 1, g_ready, g_exact;
int gpu_vdp1_msaa = 1, gpu_scale_auto = 0, gpu_merge_rgb = 1, gpu_merge_plain = 1;
static unsigned over_n;            /* t51: of them, the ones with a layer over the sprites (gm_over) */
static unsigned plain_n;           /* pictures gm_plain serves, and the part of them in the palette words' box (the log) */
static double plain_area;
static int multisampled(void) { return g_ms && g_scale == 2; }
static int shade_scale(void) { return multisampled() ? 1 : g_scale; }
static unsigned g_present;         /* presents so far (starts at AGE: nothing is "recent") */

/* config keys (gpu.h) */
int gpu_vdp1_affine = 1, gpu_screen_bars = 1, gpu_atlas_pool = 1, gpu_timing = 1;
int gpu_merge_table = 1, gpu_merge_direct = 1, gpu_merge_skip = 1;

/* config tex_swizzle (gpu.h): the VDP1 atlases and the VDP2 cache's atlas and map sets are read as GXM
 * swizzled textures (tex_swizzle.h), written in that order */
int gpu_tex_swizzle = 1;

/* ---- GL helpers ------------------------------------------------------------------------------- */
/* texture tex (square, a power of two) read from now on as swizzled (swz = 1) or linear (0): the
 * same memory, point sampling, clamped; 0, or -1 when it cannot be (it stays as it was) */
static int tex_layout(GLuint tex, int swz)
{
    glBindTexture(GL_TEXTURE_2D, tex);
    SceGxmTexture *g = vglGetGxmTexture(GL_TEXTURE_2D);
    if (!g) return -1;
    void *d = sceGxmTextureGetData(g);
    SceGxmTextureFormat f = sceGxmTextureGetFormat(g);
    unsigned w = sceGxmTextureGetWidth(g), h = sceGxmTextureGetHeight(g), m = sceGxmTextureGetMipmapCount(g);
    if (!d || w != h || (w & (w - 1)) != 0) return -1;
    int r = swz ? sceGxmTextureInitSwizzled(g, d, f, w, h, m) : sceGxmTextureInitLinear(g, d, f, w, h, m);
    if (r < 0) {
        rt_log("gpu: sceGxmTextureInit%s %u x %u: %08X", swz ? "Swizzled" : "Linear", w, h, (unsigned)r);
        return -1;
    }
    sceGxmTextureSetMinFilter(g, SCE_GXM_TEXTURE_FILTER_POINT);
    sceGxmTextureSetMagFilter(g, SCE_GXM_TEXTURE_FILTER_POINT);
    sceGxmTextureSetMipFilter(g, SCE_GXM_TEXTURE_MIP_FILTER_DISABLED);
    sceGxmTextureSetUAddrMode(g, SCE_GXM_TEXTURE_ADDR_CLAMP);
    sceGxmTextureSetVAddrMode(g, SCE_GXM_TEXTURE_ADDR_CLAMP);
    return 0;
}

static GLuint make_tex(int w, int h, int linear, uint32_t **mem)
{
    GLuint t;
    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, linear ? GL_LINEAR : GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, linear ? GL_LINEAR : GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    if (mem) *mem = (uint32_t *)vglGetTexDataPointer(GL_TEXTURE_2D);
    return t;
}

static GLuint make_fbo(GLuint tex)
{
    GLuint f;
    glGenFramebuffers(1, &f);
    glBindFramebuffer(GL_FRAMEBUFFER, f);
    gpu_msaa_bind(0);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) rt_log("gpu: frame buffer object incomplete");
    return f;
}

static GLuint cur_fbo = ~0u;

/* statistics, logged every STAT_EVERY presents: scenes (target binds), destination copies (exact
 * mode), draws (of them with a blend state: fast mode) */
#define STAT_EVERY 500
static struct {
    unsigned scenes, copies, draws, blend_draws, worst_scenes, worst_copies, sum_scenes, sum_copies, sum_draws, sum_blend;
} st;

static void bind_target(GLuint fbo, int w, int h)
{
    /* vitaGL ends the scene when the target changes: only switch when it does */
    if (fbo != cur_fbo) {
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        cur_fbo = fbo;
        st.scenes++;
    }
    gpu_msaa_bind(fbo);
    glViewport(0, 0, w, h);
}

/* timing: the GPU has drawn everything so far (a 1-dot read of the bound target after glFinish,
 * as gpu_vdp2.c's gpu_done_us) */
static uint64_t gpu_done_now(void)
{
    uint32_t px;
    glFinish();
    glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, &px);
    return sceKernelGetProcessTimeWide();
}

/* Compiled shaders are kept in SHADER_CACHE: on the Vita the runtime compiler needs ~20 s for each
 * of the VDP1 programs. A file is named after a hash of the source, so a changed shader is compiled
 * again; a cached one that does not link is thrown away and compiled. */
#define SHADER_CACHE "ux0:data/NightsCollection/shader_cache"
#define SHADER_BIN_MAX (512 * 1024)

static uint64_t fnv64(const char *s)
{
    uint64_t h = 0xCBF29CE484222325ull;
    for (; *s; s++) h = (h ^ (uint8_t)*s) * 0x100000001B3ull;
    return h;
}

static void cache_path(char *path, size_t n, const char *src, int frag)
{
    snprintf(path, n, SHADER_CACHE "/%c%016llX.gxp", frag ? 'f' : 'v', (unsigned long long)fnv64(src));
}

/* a shader from the cache (1) or compiled from its source (0) */
static int load_shader(GLuint sh, const char *src, int frag)
{
    char path[160];
    cache_path(path, sizeof path, src, frag);
    FILE *fp = fopen(path, "rb");
    if (fp) {
        static uint8_t buf[SHADER_BIN_MAX];
        size_t len = fread(buf, 1, sizeof buf, fp);
        fclose(fp);
        if (len > 0 && len < sizeof buf) {
            glShaderBinary(1, &sh, 0, buf, (GLsizei)len);
            return 1;
        }
    }
    glShaderSource(sh, 1, &src, NULL);
    glCompileShader(sh);
    return 0;
}

static void save_shader(GLuint sh, const char *src, int frag)
{
    static uint8_t buf[SHADER_BIN_MAX];
    GLsizei len = 0;
    vglGetShaderBinary(sh, (GLsizei)sizeof buf, &len, buf);
    if (len <= 0 || len >= (GLsizei)sizeof buf) return;
    char path[160], tmp[170];
    cache_path(path, sizeof path, src, frag);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    sceIoMkdir(SHADER_CACHE, 0777);
    FILE *fp = fopen(tmp, "wb");
    if (!fp) return;
    int ok = fwrite(buf, 1, (size_t)len, fp) == (size_t)len;
    if (fclose(fp) != 0) ok = 0;
    if (ok) { sceIoRemove(path); ok = sceIoRename(tmp, path) >= 0; }
    if (!ok) sceIoRemove(tmp);
}

static void forget_shader(const char *src, int frag)
{
    char path[160];
    cache_path(path, sizeof path, src, frag);
    sceIoRemove(path);
}

static GLuint build(const char *vs, const char *fs, const char *const *attrs, int nattr, const char *name);

/* The progress screen while programs are compiled (the first start, or the first after an update:
 * ~80 s with the default settings, the screen black before test 18): before each program that is
 * not in the cache, "Preparing the graphics: N%" (programs built or loaded so far of BP_TOTAL, the
 * number a start with the default settings builds, + BP_TOTAL2 with polygon_scale=2; 99% at most), drawn with the copy program (built
 * second, so from the third program on) and the launcher's 8x8 font */
#define BP_TOTAL 38                 /* t25: + 8 VDP1 programs by class */
#define BP_TOTAL2 24                /* t48: the ones of scale 2 */
static int bp_done;
static GLuint bp_font;
static GLuint p_copy_bp(void);
static void draw_rect(float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1);
static int shader_cached(const char *src, int frag)
{
    char path[160];
    SceIoStat st;
    cache_path(path, sizeof path, src, frag);
    return sceIoGetstat(path, &st) >= 0;
}

/* text s centred on screen row y (pixels from the top), each font pixel sc x sc screen pixels */
static void bp_text(float y, int sc, const char *s)
{
    float w = (float)strlen(s) * 8.0f * (float)sc, x = (float)(int)((960.0f - w) / 2.0f);
    for (const char *c = s; *c; c++, x += 8.0f * (float)sc) {
        int ch = (unsigned char)*c;
        if (ch < 32 || ch > 127) ch = '?';
        float u0 = (float)(ch % 16) * 8.0f / 128.0f, v0 = (float)(ch / 16) * 8.0f / 64.0f;
        float x0 = x / 480.0f - 1.0f, x1 = (x + 8.0f * (float)sc) / 480.0f - 1.0f;
        float y0 = 1.0f - y / 272.0f, y1 = 1.0f - (y + 8.0f * (float)sc) / 272.0f;
        draw_rect(x0, y0, x1, y1, u0, v0, u0 + 8.0f / 128.0f, v0 + 8.0f / 64.0f);
    }
}

static unsigned swaps;                                 /* (below, disp_cb) */
static void build_progress(void)
{
    GLuint pc = p_copy_bp();
    if (!pc) return;
    if (!bp_font) {
        /* glyph c in cell (c % 16, c / 16) of 128 x 64: white on black, opaque */
        static uint32_t px[128 * 64];
        for (int c = 32; c < 128; c++)
            for (int y = 0; y < 8; y++)
                for (int x = 0; x < 8; x++)
                    px[((c / 16) * 8 + y) * 128 + (c % 16) * 8 + x] = (font8x8_basic[c - 32][y] >> x & 1) ? 0xFFFFFFFFu : 0xFF000000u;
        glGenTextures(1, &bp_font);
        glBindTexture(GL_TEXTURE_2D, bp_font);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 128, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    int pct = bp_done * 100 / (BP_TOTAL + (g_max > 1 ? BP_TOTAL2 : 0));
    if (pct > 99) pct = 99;
    char l1[64];
    snprintf(l1, sizeof l1, "Preparing the graphics: %d%%", pct);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    gpu_msaa_bind(0);
    cur_fbo = ~0u;
    glViewport(0, 0, 960, 544);
    glDisable(GL_BLEND);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glUseProgram(pc);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, bp_font);
    glUniform1i(glGetUniformLocation(pc, "u_src"), 0);
    bp_text(232.0f, 3, l1);
    bp_text(290.0f, 2, "Only at the first start after installing:");
    bp_text(316.0f, 2, "about a minute and a half.");
    vglSwapBuffers(GL_FALSE);
    swaps++;                                           /* as many as the callbacks (disp_cb) */
}

static GLuint build_once(const char *vs, const char *fs, const char *const *attrs, int nattr, const char *name, int *cached)
{
    if (!shader_cached(fs, 1) || !shader_cached(vs, 0)) build_progress();
    uint64_t t0 = sceKernelGetProcessTimeWide();
    GLuint v = glCreateShader(GL_VERTEX_SHADER), f = glCreateShader(GL_FRAGMENT_SHADER);
    int cv = load_shader(v, vs, 0), cf = load_shader(f, fs, 1);
    *cached = cv || cf;
    GLuint p = glCreateProgram();
    glAttachShader(p, v);
    glAttachShader(p, f);
    for (int i = 0; i < nattr; i++) glBindAttribLocation(p, (GLuint)i, attrs[i]);
    glLinkProgram(p);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024];
        GLsizei n = 0;
        glGetShaderInfoLog(f, sizeof log - 1, &n, log);
        log[n > 0 ? n : 0] = 0;
        rt_log("gpu: program %s did not build: %s", name, log);
        glGetProgramInfoLog(p, sizeof log - 1, &n, log);
        log[n > 0 ? n : 0] = 0;
        rt_log("gpu: %s", log);
        glDeleteProgram(p);
        glDeleteShader(v);
        glDeleteShader(f);
        if (cv) forget_shader(vs, 0);
        if (cf) forget_shader(fs, 1);
        return 0;
    }
    if (!cv) save_shader(v, vs, 0);
    if (!cf) save_shader(f, fs, 1);
    rt_log("gpu: program %s %s in %.2f s", name, cv && cf ? "loaded from the cache" : "built",
           (double)(sceKernelGetProcessTimeWide() - t0) / 1e6);
    return p;
}

static GLuint build(const char *vs, const char *fs, const char *const *attrs, int nattr, const char *name)
{
    int cached = 0;
    GLuint p = build_once(vs, fs, attrs, nattr, name, &cached);
    if (!p && cached) {                      /* a bad cache file: compile from the source */
        rt_log("gpu: cached %s did not link, compiling it", name);
        p = build_once(vs, fs, attrs, nattr, name, &cached);
    }
    bp_done++;
    return p;
}

/* the simple passes: a rectangle in NDC with (u, v) at its corners */
static void draw_rect(float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1)
{
    float xy[8] = {x0, y0, x1, y0, x0, y1, x1, y1};
    float uv[8] = {u0, v0, u1, v0, u0, v1, u1, v1};
    for (int i = 2; i < 9; i++) glDisableVertexAttribArray((GLuint)i);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, xy);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 0, uv);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

/* ---- programs --------------------------------------------------------------------------------- */
static GLuint p_fill, p_copy, p_vdp1, p_vdp1_dst, p_merge, p_mlo, p_mhi;
static GLuint p_copy_bp(void) { return p_copy; }
static GLint u_fill_color, u_copy_src;
static GLuint p_fill_ms;                     /* p_fill for a multisampled target (a program is used on one kind) */
static GLint u_fill_ms_color;
/* t48: pass HI at scale 2 with the short way for RGB sprite dots (gpu_merge.h merge_core_hi_rgb), packed planes */
static struct { GLuint p; GLint tex[5], geo, vgeo, coff, lw0, lw1, rgb; } mhr;
static GLint u_v_atlas[2], u_v_info[2], u_v_dest, u_v_dinfo;
static GLint u_m_pl, u_m_fb, u_m_cram, u_m_par, u_m_dec, u_m_dec2, u_m_cc, u_m_coff, u_m_geo;
/* the two-pass merge (gpu_merge.h): pass LO's, pass HI's (textures pl lo fb lut col, then uniforms) */
/* the two merge programs' uniforms: [0] the planes as T1 / T2 texels, [1] packed by "vdp2 cells T12"
 * (vdp2_fused=1, gpu_unpack.h), whose decoder has more (PkLoc) */
typedef struct { GLint vcram, vline, pm, pp, pm4, po[5], lut; } PkLoc;
static GLint u_ml_pl, u_ml_lw0, u_ml_lw1;
static GLint u_mh_tex[5], u_mh_geo, u_mh_coff, u_mh_lw0, u_mh_lw1, u_mh_vgeo;
static GLuint p_mlo_pk, p_mhi_pk;
static GLint u_mlk_pl, u_mlk_lw0, u_mlk_lw1;
static GLint u_mhk_tex[5], u_mhk_geo, u_mhk_coff, u_mhk_lw0, u_mhk_lw1, u_mhk_vgeo;
/* t50: pass HI for a frame buffer of word 0 and RGB words only (gpu_merge.h merge_core_hi_plain) */
static struct { GLuint p; GLint lo, fb, vgeo, coff; } mhp;
/* t51: the same under one see-through layer: pass OV into its own target, then pass HI with it (gm_over) */
static struct { GLuint p; GLint pl, lw0, lw1, ov; } mov;
static struct { GLuint p; GLint lo, ov, fb, vgeo, coff; } mho;
static GLuint ov_tex, ov_fbo;
static PkLoc pkl_lo, pkl_hi, pkl_hr, pkl_ov;
/* merge_one (t26): passes LO and HI as one program (gpu_merge.h gm_fs_source_one): its textures
 * (pl fb lut col), uniforms and decoder */
int gpu_merge_one = 1;
static GLuint p_mone;
static GLint u_mok_tex[4], u_mok_geo, u_mok_vgeo, u_mok_coff, u_mok_lw0, u_mok_lw1;
static PkLoc pkl_one;
/* t53: the same for RGB sprites on top ([0], gm_plain) or under one layer ([1], gm_over): gm_fs_source_one_short */
static struct { GLuint p; GLint pl, fb, vgeo, coff, lw0, lw1, ov; PkLoc pk; } mos[2];
/* t28 (vdp2_hide, gpu_vdp2.h): before the merge in one pass, "merge hide" (gpu_merge.h) writes the dots
 * a sprite surely covers (the sprite dot's colour with its offset) and the merge target's depth buffer:
 * the merge program is not run there (the GPU drops those dots first). The planes' walk skips the same
 * dots (gpu_vdp2.c "vdp2 hide"); test 23 in play: the merge 9.7 ms, the walk 12.5 of the 34 ms */
extern int gpu_vdp2_hide_on;                  /* gpu_vdp2.c (config vdp2_hide) */
static GLuint p_mhide, mh_rb, mh_rb_fbo;
static int mh_rb_w, mh_rb_h, mh_rb_ok;
static GLint u_mhd_fb, u_mhd_lut, u_mhd_col, u_mhd_geo, u_mhd_coff, u_mhd_hp;
static unsigned mh_pics;
/* config merge_vary (gpu.h): the merge passes' first reads through varyings (gpu_merge.h) */
int gpu_merge_vary = 1;
/* config vdp2_fused (gpu.h): the backgrounds' T1 and T2 in one walk, packed (gpu_vdp2.c, gpu_unpack.h) */
int gpu_vdp2_fused = 1;

static void pk_locs(GLuint p, PkLoc *l)
{
    l->vcram = glGetUniformLocation(p, "u_vcram");
    l->lut = glGetUniformLocation(p, "u_pkl");
    l->vline = glGetUniformLocation(p, "u_vline");
    l->pm = glGetUniformLocation(p, "u_pm");
    l->pp = glGetUniformLocation(p, "u_pp");
    l->pm4 = glGetUniformLocation(p, "u_pm4");
    static const char *const on[5] = {"u_po0", "u_po1", "u_po2", "u_po3", "u_po4"};
    for (int i = 0; i < 5; i++) l->po[i] = glGetUniformLocation(p, on[i]);
}

static const char *const attrs_simple[] = {"a_xy", "a_uv"};
static const char *const attrs_vdp1[] = {"a_pos", "a_ab", "a_cd", "a_tex", "a_mode", "a_flags", "a_gour", "a_clip", "a_sclip"};

/* the fast mode's programs (gpu_vdp1_fast.h): they never read the target. FP_RAW fs_vdp1f_main
 * (texels as gpu_iface.h stores them: vdp1_affine=0), with vdp1_affine=1 FP_ENC fs_vdp1f_main_enc
 * (the same on the pre-encoded atlas) and FP_AFF fs_vdp1a_main (rectangles) */
enum { FP_RAW, FP_ENC, FP_AFF, FP_ENC_S, FP_AFF_S = FP_ENC_S + 4, FP_N = FP_AFF_S + 4 };   /* + class - 1 */
typedef struct { GLuint p; GLint atlas, info; } FastProg;
static FastProg fps[2][FP_N];                /* [scale - 1] */
static const char *const attrs_vdp1f[] = {"a_pos", "a_cov", "a_q", "a_k", "a_tex", "a_gr", "a_gg", "a_gb"};
static const char *const attrs_vdp1a[] = {"a_pos", "a_uv", "a_tex", "a_gr", "a_gg", "a_gb"};

/* gpu_timing: a timed list (fast mode) is drawn twice more into a scratch target of the frame
 * buffer's size with the same polygons and blend states and these programs (vs_vdp1f's attributes,
 * every command by the general layout): the coverage test and a constant colour, then the constant
 * colour alone. The three times tell how much of the list's GPU time is its programs */
static GLuint p_flat[2], flat_texs[2], flat_fbos[2];    /* the scratch targets: [scale - 1] */
/* during those draws (t20: three more first, every command by the general layout too): 1 / 2
 * p_flat[flat_run - 1]; 3 the general program; 4 the general program without its texel read
 * (p_nofetch: a constant texel, the texel's place still worked out); 5 the general program with
 * the atlas read in the other layout (garbage texels: what the layout costs) */
static int flat_run;
static GLuint p_nofetch;
static GLint nf_atlas, nf_info;
static const char fs_vdp1_flat_cov[] =
    "precision highp float;\n"
    "varying vec4 v_pos;\n"
    "varying vec4 v_cov;\n"
    "void main()\n"
    "{\n"
    "    if (min(min(v_cov.x, v_cov.y), min(v_cov.z, v_cov.w)) < 0.0) discard;\n"
    "    gl_FragColor = vec4(0.5, 0.5, 0.5, 0.5 + 0.0 * v_pos.z);\n"
    "}\n";
static const char fs_vdp1_flat[] =
    "precision highp float;\n"
    "varying vec4 v_pos;\n"
    "void main()\n"
    "{\n"
    "    gl_FragColor = vec4(0.5, 0.5, 0.5, 0.5 + 0.0 * v_pos.z);\n"
    "}\n";

/* config vdp1_exact (gpu.h) */
int gpu_vdp1_exact;

/* config vdp1_spec (t25): the fast programs by class of command (fs_vdp1f_spec / fs_vdp1a_spec) */
int gpu_vdp1_spec = 1;

/* config vdp1_nodiscard (t31): the commands of a class that are not blended and whose texture has no
 * transparent texel (or that have no texture) drawn by the class programs without their discards
 * (fpn): test 26 timed a NiGHTS list at 16.7 ms on the GPU as drawn and 8.0 ms with no discard at
 * all. The rectangles' polygons are their boxes (the same samples); the other shapes' are cut at
 * the coverage functions' zero (gf_poly_m, GF_ND_MARGIN) instead of being tested per sample (lines
 * keep the test). The
 * dumped lists: 48 % (NiGHTS) and 58 % (Christmas) of the drawn area, 2-3 more draws a list. */
int gpu_vdp1_nd = 1;
static unsigned nd_cmds, nd_area_cmds;   /* commands drawn without a discard / of a class (the log) */

/* VDP1_S1 of the fast programs (gpu_shaders.h FS_VDP1F_TC): the scale they are built for */
static const char *vdp1_s1_def(void) { return shade_scale() > 1 ? "#define VDP1_S1 false\n" : "#define VDP1_S1 true\n"; }

/* t29 (gpu_timing): the programs by class again with every discard taken out (the coverage test and
 * the transparent texels then draw), for the timed list's scratch draws (flat_run 7): what the
 * discards cost. Test 24: a list of 460 commands over 128,000 dots took 16.6 ms on the GPU, about five
 * times what its 90 instructions a dot take in the backgrounds' programs (on this GPU a discarding
 * draw holds up the ones after it on the same tiles until it is shaded) */
static FastProg fpns[2][FP_N];
static int build_fast(int k);
static void build_fast_nd(int k)
{
    static char src[24576];
    if (fpns[g_scale - 1][k].p || !fps[g_scale - 1][k].p) return;
    int aff = k >= FP_AFF_S;
    const char *main_src = aff ? fs_vdp1a_spec[k - FP_AFF_S] : fs_vdp1f_spec[k - FP_ENC_S];
    int n = snprintf(src, sizeof src, "%s%s%s", vdp1_s1_def(), aff ? fs_vdp1a_head : fs_vdp1f_head, main_src);
    if (n < 0 || n >= (int)sizeof src) return;
    for (char *d = strstr(src, "discard;"); d; d = strstr(d, "discard;")) memcpy(d, "{}      ", 8);
    char name[80];
    snprintf(name, sizeof name, "vdp1 no discard (class %d%s)%s", aff ? k - FP_AFF_S + 1 : k - FP_ENC_S + 1, aff ? ", affine" : "",
             g_scale > 1 ? " at scale 2" : "");
    fpns[g_scale - 1][k].p = aff ? build(vs_vdp1a, src, attrs_vdp1a, 6, name) : build(vs_vdp1f, src, attrs_vdp1f, 8, name);
    if (!fpns[g_scale - 1][k].p) return;
    fpns[g_scale - 1][k].atlas = glGetUniformLocation(fpns[g_scale - 1][k].p, "u_atlas");
    fpns[g_scale - 1][k].info = glGetUniformLocation(fpns[g_scale - 1][k].p, "u_info");
}

/* a multisampled target: the polygons are cut at the coverage functions' zero (add_cmd_fast), their test
 * is taken out (at a pixel's middle it would be wrong for its samples) */
static void drop_cov(char *src)
{
    char *d = strstr(src, FS_VDP1F_COV);
    if (d) memset(d, ' ', sizeof FS_VDP1F_COV - 2);
}

static int build_fast(int k)
{
    static char src[24576];
    static const char *const nm[FP_N] = {"vdp1 fast", "vdp1 fast (encoded atlas)", "vdp1 affine",
        "vdp1 fast textured", "vdp1 fast textured Gouraud", "vdp1 fast polygon", "vdp1 fast polygon Gouraud",
        "vdp1 affine textured", "vdp1 affine textured Gouraud", "vdp1 affine polygon", "vdp1 affine polygon Gouraud"};
    if (fps[g_scale - 1][k].p) return 0;
    int aff = k == FP_AFF || k >= FP_AFF_S;
    const char *main_src = k == FP_AFF ? fs_vdp1a_main : k >= FP_AFF_S ? fs_vdp1a_spec[k - FP_AFF_S]
                         : k >= FP_ENC_S ? fs_vdp1f_spec[k - FP_ENC_S] : k == FP_ENC ? fs_vdp1f_main_enc : fs_vdp1f_main;
    int n = snprintf(src, sizeof src, "%s%s%s", vdp1_s1_def(), aff ? fs_vdp1a_head : fs_vdp1f_head, main_src);
    if (n < 0 || n >= (int)sizeof src) { rt_log("gpu: program %s: source too long", nm[k]); return -1; }
    if (multisampled()) drop_cov(src);
    char name[80];
    snprintf(name, sizeof name, "%s%s", nm[k], g_scale > 1 ? " at scale 2" : "");
    fps[g_scale - 1][k].p = aff ? build(vs_vdp1a, src, attrs_vdp1a, 6, name) : build(vs_vdp1f, src, attrs_vdp1f, 8, name);
    if (!fps[g_scale - 1][k].p) return -1;
    fps[g_scale - 1][k].atlas = glGetUniformLocation(fps[g_scale - 1][k].p, "u_atlas");
    fps[g_scale - 1][k].info = glGetUniformLocation(fps[g_scale - 1][k].p, "u_info");
    return 0;
}

/* The VDP1 programs of one mode, built once: only the mode in use is compiled (each exact program
 * takes ~17 s on the Vita the first time). Exact: one without and one with the destination copy;
 * fast: one, or the two of vdp1_affine=1 (when they do not build: the one, vdp1_affine=0).
 * 0, or -1 when one did not build. */
static int build_vdp1(int exact)
{
    static char src[24576];
    if (!exact) {
        if (gpu_timing && !p_flat[0]) {
            p_flat[0] = build(vs_vdp1f, fs_vdp1_flat_cov, attrs_vdp1f, 8, "vdp1 timing (coverage, constant colour)");
            p_flat[1] = p_flat[0] ? build(vs_vdp1f, fs_vdp1_flat, attrs_vdp1f, 8, "vdp1 timing (constant colour)") : 0;
        }
        if (gpu_timing && gpu_vdp1_affine && !p_nofetch) {
            static char src[24576];
            static const char from[] = "        vec4 te = texture2D(u_atlas, (tc + vec2(0.5, 0.5)) * u_info.xy);\n";
            static const char to[] = "        vec4 te = vec4(0.5, 0.5, 0.5, 0.0) + vec4(tc * 0.0, 0.0, 0.0);\n";
            int n = snprintf(src, sizeof src, "%s%s%s", vdp1_s1_def(), fs_vdp1f_head, fs_vdp1f_main_enc);
            char *at = n > 0 && n < (int)sizeof src ? strstr(src, from) : NULL;
            if (at && n - (int)strlen(from) + (int)strlen(to) < (int)sizeof src) {
                memmove(at + strlen(to), at + strlen(from), strlen(at + strlen(from)) + 1);
                memcpy(at, to, strlen(to));
                p_nofetch = build(vs_vdp1f, src, attrs_vdp1f, 8, "vdp1 timing (no texel read)");
                nf_atlas = p_nofetch ? glGetUniformLocation(p_nofetch, "u_atlas") : -1;
                nf_info = p_nofetch ? glGetUniformLocation(p_nofetch, "u_info") : -1;
            } else {
                rt_log("gpu: vdp1 timing (no texel read): the texel read not found in the program");
            }
        }
        if (gpu_vdp1_affine) {
            if (build_fast(FP_ENC) == 0 && build_fast(FP_AFF) == 0) {
                for (int k = FP_ENC_S; k < FP_N && gpu_vdp1_spec; k++)
                    if (build_fast(k) != 0) {
                        rt_log("gpu: the VDP1 programs by class did not build: vdp1_spec=0");
                        gpu_vdp1_spec = 0;
                    }
                /* t29 (timing), t31 (vdp1_nodiscard: the affine colour-word classes have no discard
                 * anyway, their programs serve) */
                for (int k = FP_ENC_S; k < FP_N && gpu_vdp1_spec && (gpu_timing || gpu_vdp1_nd); k++)
                    if (gpu_timing || k < FP_AFF_S + 2) build_fast_nd(k);
                for (int k = FP_ENC_S; k < FP_AFF_S + 2 && gpu_vdp1_spec && gpu_vdp1_nd; k++)
                    if (!fpns[g_scale - 1][k].p) {
                        rt_log("gpu: the VDP1 programs without discards did not build: vdp1_nodiscard=0");
                        gpu_vdp1_nd = 0;
                    }
                return 0;
            }
            rt_log("gpu: the affine VDP1 programs did not build: vdp1_affine=0");
            gpu_vdp1_affine = 0;
        }
        return build_fast(FP_RAW);
    }
    const char *nm[2] = {"vdp1", "vdp1 (destination)"};
    GLuint *pp[2] = {&p_vdp1, &p_vdp1_dst};
    for (int k = 0; k < 2; k++) {
        if (*pp[k]) continue;
        int n = snprintf(src, sizeof src, "%s%s%s", fs_vdp1_head, k ? fs_vdp1_dst : fs_vdp1_nodst, fs_vdp1_main);
        if (n < 0 || n >= (int)sizeof src) { rt_log("gpu: program %s: source too long", nm[k]); return -1; }
        *pp[k] = build(vs_vdp1, src, attrs_vdp1, 9, nm[k]);
        if (!*pp[k]) return -1;
        u_v_atlas[k] = glGetUniformLocation(*pp[k], "u_atlas");
        u_v_info[k] = glGetUniformLocation(*pp[k], "u_info");
        if (k) {
            u_v_dest = glGetUniformLocation(*pp[k], "u_dest");
            u_v_dinfo = glGetUniformLocation(*pp[k], "u_dinfo");
        }
    }
    return 0;
}

/* t48: the fast mode's programs for scale 2 (g_max; the ones of scale 1 are there): 1, or 0 when one did
 * not build (the settings stay as they are for scale 1) */
static int build_vdp1_2(void)
{
    int aff = gpu_vdp1_affine, spec = gpu_vdp1_spec, nd = gpu_vdp1_nd;
    g_scale = 2;
    int ok = build_vdp1(0) == 0 && gpu_vdp1_affine == aff && gpu_vdp1_spec == spec && gpu_vdp1_nd == nd;
    g_scale = 1;
    gpu_vdp1_affine = aff;
    gpu_vdp1_spec = spec;
    gpu_vdp1_nd = nd;
    return ok;
}

static void free_vdp1_2(void)
{
    for (int k = 0; k < FP_N; k++) {
        if (fps[1][k].p) glDeleteProgram(fps[1][k].p);
        if (fpns[1][k].p) glDeleteProgram(fpns[1][k].p);
        fps[1][k].p = fpns[1][k].p = 0;
    }
}

/* the two merge programs of gpu_merge.h (merge_table=1); 0, or -1 when one did not build */
static int build_merge2(void)
{
    static char src[16384];
    static const char *const nm[2][2] = {{"merge lo", "merge hi"}, {"merge lo (first reads by varyings)", "merge hi (first reads by varyings)"}};
    GLuint *pp[2] = {&p_mlo, &p_mhi};
    int vary = gpu_merge_vary != 0;
    for (int k = 0; k < 2; k++) {
        if (*pp[k]) continue;
        if (!gm_fs_source(k, vary, 0, src, sizeof src)) { rt_log("gpu: program %s: source too long", nm[vary][k]); return -1; }
        *pp[k] = build(vary ? (k ? vs_mhi_vary : vs_mlo_vary) : vs_simple, src, attrs_simple, 2, nm[vary][k]);
        if (!*pp[k]) return -1;
    }
    u_ml_pl = glGetUniformLocation(p_mlo, "u_pl");
    u_ml_lw0 = glGetUniformLocation(p_mlo, "u_lw0");
    u_ml_lw1 = glGetUniformLocation(p_mlo, "u_lw1");
    static const char *const tn[5] = {"u_pl", "u_lo", "u_fb", "u_lut", "u_col"};
    for (int i = 0; i < 5; i++) u_mh_tex[i] = glGetUniformLocation(p_mhi, tn[i]);
    u_mh_geo = glGetUniformLocation(p_mhi, "u_geo");
    u_mh_vgeo = glGetUniformLocation(p_mhi, "u_vgeo");
    u_mh_coff = glGetUniformLocation(p_mhi, "u_coff");
    u_mh_lw0 = glGetUniformLocation(p_mhi, "u_lw0");
    u_mh_lw1 = glGetUniformLocation(p_mhi, "u_lw1");
    /* the packed planes' programs (vdp2_fused=1): when they do not build, the backgrounds stay in
     * two programs (gpu_vdp2.c asks gpu_int_packed_ok) */
    static const char *const nk[2][2] = {{"merge lo (packed planes)", "merge hi (packed planes)"},
                                         {"merge lo (packed planes, first reads by varyings)", "merge hi (packed planes, first reads by varyings)"}};
    GLuint *pk[2] = {&p_mlo_pk, &p_mhi_pk};
    for (int k = 0; k < 2 && gpu_vdp2_fused; k++) {
        if (*pk[k]) continue;
        if (!gm_fs_source(k, vary, 1, src, sizeof src)) { rt_log("gpu: program %s: source too long", nk[vary][k]); break; }
        *pk[k] = build(vary ? (k ? vs_mhi_vary : vs_mlo_vary) : vs_simple, src, attrs_simple, 2, nk[vary][k]);
        if (!*pk[k]) break;
    }
    if (gpu_vdp2_fused && (!p_mlo_pk || !p_mhi_pk)) {
        rt_log("gpu: the packed planes' merge did not build: vdp2_fused=0");
        gpu_vdp2_fused = 0;
    }
    if (p_mlo_pk) {
        u_mlk_pl = glGetUniformLocation(p_mlo_pk, "u_pl");
        u_mlk_lw0 = glGetUniformLocation(p_mlo_pk, "u_lw0");
        u_mlk_lw1 = glGetUniformLocation(p_mlo_pk, "u_lw1");
        pk_locs(p_mlo_pk, &pkl_lo);
    }
    /* the fused program (merge_one): at scale 1 with the packed planes and the reads by varyings */
    if (gpu_merge_one && !p_mone && g_scale == 1 && vary && p_mlo_pk && p_mhi_pk) {
        static const char nm1[] = "merge in one pass (packed planes, first reads by varyings)";
        if (gm_fs_source_one(src, sizeof src)) p_mone = build(vs_mone_vary, src, attrs_simple, 2, nm1);
        else rt_log("gpu: program %s: source too long", nm1);
        if (p_mone) {
            static const char *const t1n[4] = {"u_pl", "u_fb", "u_lut", "u_col"};
            for (int i = 0; i < 4; i++) u_mok_tex[i] = glGetUniformLocation(p_mone, t1n[i]);
            u_mok_geo = glGetUniformLocation(p_mone, "u_geo");
            u_mok_vgeo = glGetUniformLocation(p_mone, "u_vgeo");
            u_mok_coff = glGetUniformLocation(p_mone, "u_coff");
            u_mok_lw0 = glGetUniformLocation(p_mone, "u_lw0");
            u_mok_lw1 = glGetUniformLocation(p_mone, "u_lw1");
            pk_locs(p_mone, &pkl_one);
            for (int k = 0; k < 2; k++) {
                static const char *const ns[2] = {"merge in one pass (RGB sprites on top)", "merge in one pass (RGB sprites under a layer)"};
                if (mos[k].p) continue;
                if (gm_fs_source_one_short(k, src, sizeof src)) mos[k].p = build(vs_mone_vary, src, attrs_simple, 2, ns[k]);
                if (!mos[k].p) { rt_log("gpu: program %s did not build: the general merge instead", ns[k]); continue; }
                mos[k].pl = glGetUniformLocation(mos[k].p, "u_pl");
                mos[k].fb = glGetUniformLocation(mos[k].p, "u_fb");
                mos[k].vgeo = glGetUniformLocation(mos[k].p, "u_vgeo");
                mos[k].coff = glGetUniformLocation(mos[k].p, "u_coff");
                mos[k].lw0 = glGetUniformLocation(mos[k].p, "u_lw0");
                mos[k].lw1 = glGetUniformLocation(mos[k].p, "u_lw1");
                mos[k].ov = glGetUniformLocation(mos[k].p, "u_ov");
                pk_locs(mos[k].p, &mos[k].pk);
            }
        }
    }
    /* t28: "merge hide" (vdp2_hide=1), with the merge in one pass */
    if (p_mone && gpu_vdp2_hide_on && !p_mhide) {
        p_mhide = build(vs_simple, fs_merge_hide, attrs_simple, 2, "merge hide (the dots sprites cover)");
        if (p_mhide) {
            u_mhd_fb = glGetUniformLocation(p_mhide, "u_fb");
            u_mhd_lut = glGetUniformLocation(p_mhide, "u_lut");
            u_mhd_col = glGetUniformLocation(p_mhide, "u_col");
            u_mhd_geo = glGetUniformLocation(p_mhide, "u_geo");
            u_mhd_coff = glGetUniformLocation(p_mhide, "u_coff");
            u_mhd_hp = glGetUniformLocation(p_mhide, "u_hp");
            if (u_mhd_fb == -1 || u_mhd_lut == -1 || u_mhd_col == -1 || u_mhd_geo == -1 || u_mhd_coff == -1 || u_mhd_hp == -1) {
                rt_log("gpu: \"merge hide\" lacks a uniform: the merge walks every dot");
                p_mhide = 0;
            }
        } else {
            rt_log("gpu: \"merge hide\" did not build: the merge walks every dot");
        }
    }
    if (gpu_merge_one && !p_mone) {
        if (g_scale == 1 && vary && gpu_vdp2_fused) rt_log("gpu: the merge in one pass did not build: merge_one=0");
        gpu_merge_one = 0;
    }
    if (p_mhi_pk) {
        for (int i = 0; i < 5; i++) u_mhk_tex[i] = glGetUniformLocation(p_mhi_pk, tn[i]);
        u_mhk_geo = glGetUniformLocation(p_mhi_pk, "u_geo");
        u_mhk_vgeo = glGetUniformLocation(p_mhi_pk, "u_vgeo");
        u_mhk_coff = glGetUniformLocation(p_mhi_pk, "u_coff");
        u_mhk_lw0 = glGetUniformLocation(p_mhi_pk, "u_lw0");
        u_mhk_lw1 = glGetUniformLocation(p_mhi_pk, "u_lw1");
        pk_locs(p_mhi_pk, &pkl_hi);
    }
    if (g_max > 1 && p_mhi_pk && vary && !mhr.p) {
        static const char nr[] = "merge hi (packed planes, a short way for RGB sprites)";
        if (gm_fs_source(2, 1, 1, src, sizeof src)) mhr.p = build(vs_mhi_vary, src, attrs_simple, 2, nr);
        else rt_log("gpu: program %s: source too long", nr);
        if (mhr.p) {
            for (int i = 0; i < 5; i++) mhr.tex[i] = glGetUniformLocation(mhr.p, tn[i]);
            mhr.geo = glGetUniformLocation(mhr.p, "u_geo");
            mhr.vgeo = glGetUniformLocation(mhr.p, "u_vgeo");
            mhr.coff = glGetUniformLocation(mhr.p, "u_coff");
            mhr.lw0 = glGetUniformLocation(mhr.p, "u_lw0");
            mhr.lw1 = glGetUniformLocation(mhr.p, "u_lw1");
            mhr.rgb = glGetUniformLocation(mhr.p, "u_rgb");
            pk_locs(mhr.p, &pkl_hr);
            static const char np[] = "merge hi (RGB sprites only)";
            if (!mhp.p && gm_fs_source_plain(src, sizeof src)) mhp.p = build(vs_mhi_plain, src, attrs_simple, 2, np);
            if (mhp.p) {
                mhp.lo = glGetUniformLocation(mhp.p, "u_lo");
                mhp.fb = glGetUniformLocation(mhp.p, "u_fb");
                mhp.vgeo = glGetUniformLocation(mhp.p, "u_vgeo");
                mhp.coff = glGetUniformLocation(mhp.p, "u_coff");
            }
            if (mhp.p && gm_fs_source_over(0, src, sizeof src)) mov.p = build(vs_mlo_vary, src, attrs_simple, 2, "merge over (the layer over the sprites)");
            if (mov.p && gm_fs_source_over(1, src, sizeof src)) mho.p = build(vs_mhi_plain, src, attrs_simple, 2, "merge hi (RGB sprites under a layer)");
            if (mho.p) {
                mov.pl = glGetUniformLocation(mov.p, "u_pl");
                mov.lw0 = glGetUniformLocation(mov.p, "u_lw0");
                mov.lw1 = glGetUniformLocation(mov.p, "u_lw1");
                mov.ov = glGetUniformLocation(mov.p, "u_ov");
                pk_locs(mov.p, &pkl_ov);
                mho.lo = glGetUniformLocation(mho.p, "u_lo");
                mho.ov = glGetUniformLocation(mho.p, "u_ovt");
                mho.fb = glGetUniformLocation(mho.p, "u_fb");
                mho.vgeo = glGetUniformLocation(mho.p, "u_vgeo");
                mho.coff = glGetUniformLocation(mho.p, "u_coff");
            }
            if (mhr.rgb == -1) {
                rt_log("gpu: program %s: no u_rgb", nr);
                glDeleteProgram(mhr.p);
                mhr.p = 0;
            }
        }
    }
    return 0;
}

static int build_programs(void)
{
    p_fill = build(vs_simple, fs_fill, attrs_simple, 2, "fill");
    p_copy = build(vs_simple, fs_copy, attrs_simple, 2, "copy");
    if (!p_fill || !p_copy) return -1;
    if (gpu_merge_table && build_merge2() < 0) {
        rt_log("gpu: the two-pass merge did not build: merge_table=0");
        gpu_merge_table = 0;
    }
    /* today's merge program: only when it is used (merge_table=0) */
    if (!gpu_merge_table) {
        p_merge = build(vs_simple, fs_merge, attrs_simple, 2, "merge");
        if (!p_merge) return -1;
    }
    if (build_vdp1(gpu_vdp1_exact) < 0) {
        if (gpu_vdp1_exact) return -1;
        rt_log("gpu: the fast VDP1 programs did not build: the exact ones instead");
        gpu_vdp1_exact = 1;
        if (build_vdp1(1) < 0) return -1;
    }
    u_fill_color = glGetUniformLocation(p_fill, "u_color");
    u_copy_src = glGetUniformLocation(p_copy, "u_src");
    if (p_merge) {
        u_m_pl = glGetUniformLocation(p_merge, "u_pl");
        u_m_fb = glGetUniformLocation(p_merge, "u_fb");
        u_m_cram = glGetUniformLocation(p_merge, "u_cram");
        u_m_par = glGetUniformLocation(p_merge, "u_par");
        u_m_dec = glGetUniformLocation(p_merge, "u_dec");
        u_m_dec2 = glGetUniformLocation(p_merge, "u_dec2");
        u_m_cc = glGetUniformLocation(p_merge, "u_cc");
        u_m_coff = glGetUniformLocation(p_merge, "u_coff");
        u_m_geo = glGetUniformLocation(p_merge, "u_geo");
    }
    return 0;
}

/* ---- VDP1 targets, atlases ---------------------------------------------------------------------- */
static GLuint fb_tex[2][2], fb_fbo[2][2];      /* [scale - 1][buffer]: the ones of the scales in use */
static uint32_t *fb_mem[2];                    /* the memory of scale 2's */
static int buf_scale[2] = {1, 1};              /* the scale each frame buffer is drawn at now */
static GLuint dst_tex, dst_fbo;
static int tw_, th_;               /* target size in words: 512 * scale x 256 * scale */
static int cur_buf;

static void use_scale(int s)
{
    g_scale = s;
    tw_ = FBW * s;
    th_ = FBH * s;
}

/* a target of the frame buffers' kind at the scale in use: its viewport in pixels */
static void bind_words(GLuint fbo)
{
    int ms = multisampled();
    bind_target(fbo, ms ? FBW : tw_, ms ? FBH : th_);
}

/* a rectangle of a frame buffer (bound) set to a word, in dots of the Saturn */
static float enc_chan(int c);
static float enc_msb(int m);
static void fill_words(int x1, int y1, int x2, int y2, uint16_t word)
{
    int ms = multisampled();
    glUseProgram(ms ? p_fill_ms : p_fill);
    glUniform4f(ms ? u_fill_ms_color : u_fill_color, enc_chan(word & 31), enc_chan((word >> 5) & 31), enc_chan((word >> 10) & 31),
                enc_msb(word >> 15));
    draw_rect(x1 / 256.0f - 1.0f, y1 / 128.0f - 1.0f, x2 / 256.0f - 1.0f, y2 / 128.0f - 1.0f, 0, 0, 0, 0);
}

static GLuint atlas_tex[NATLAS];
static uint32_t *atlas_mem[NATLAS];
static int atlas_swz;                    /* the atlases are swizzled (gpu_tex_swizzle, all of them converted) */
static uint8_t swz8[64];                 /* tex_swz8(i, j) at j * 8 + i */
static unsigned atlas_used[NATLAS];
static int atlas_cur = -1, atlas_live;   /* atlas_live: the current atlas takes more texels (pack) */
static int pk_x, pk_y, pk_h;            /* shelf packer */
static struct { uint32_t tex; uint16_t w, h; int16_t x, y; unsigned gen; uint8_t fl, op; } tex_hash[TEX_HASH];   /* op: no transparent texel (t31) */
static unsigned tex_gen = 1;
/* Textures kept from list to list (tex_cache=1): the texels' content (two 32-bit hashes, size,
 * flips) -> where they already are in the current atlas, written since it was last reset (atlas_gen):
 * a list draws them from there instead of writing them again (most of a game's textures are the
 * same from one picture to the next). Only the current atlas: a batch reads one atlas. */
#define TCACHE 8192
static struct { uint32_t h1, h2; uint16_t w, h; int16_t x, y; unsigned agen; uint8_t fl, op; } tcache[TCACHE];
static unsigned atlas_gen = 1;
int gpu_tex_cache = 1;

GpuListStats gpu_list_stats;

/* The next atlas to pack into (the caller has drawn the batch that reads the current one): they
 * are taken in turn, so the next is the one used longest ago. Still read by a picture the GPU may
 * be drawing (every atlas filled within the last AGE presents): wait for the GPU to finish all it
 * has been given (glFinish), after which no atlas is read any more. Exact either way. */
static void next_atlas(void)
{
    uint64_t t0 = sceKernelGetProcessTimeWide();
    atlas_cur = (atlas_cur + 1) % NATLAS;
    if (g_present - atlas_used[atlas_cur] < AGE && !gpu_atlas_pool) {
        /* atlas_pool=0 (as before the pool): a fresh texture instead, vitaGL frees the old one some
         * swaps later (when there is no memory for one: the wait below) */
        uint32_t *m = NULL;
        GLuint t = make_tex(ATLAS_W, ATLAS_H, 0, &m);
        if (m && atlas_swz && tex_layout(t, 1) < 0) m = NULL;
        if (m) {
            glDeleteTextures(1, &atlas_tex[atlas_cur]);
            atlas_tex[atlas_cur] = t;
            atlas_mem[atlas_cur] = m;
            atlas_used[atlas_cur] = g_present - AGE;
            gpu_list_stats.atlases_new++;
        } else {
            glDeleteTextures(1, &t);
        }
    }
    if (g_present - atlas_used[atlas_cur] < AGE) {
        glFinish();
        for (int i = 0; i < NATLAS; i++) atlas_used[i] = g_present - AGE;
        unsigned n = ++gpu_list_stats.atlas_waits;
        if (n <= 3 || (n & (n - 1)) == 0)
            rt_log("gpu: every texture atlas in use: waited %.2f ms for the GPU (%u times so far)",
                   (sceKernelGetProcessTimeWide() - t0) / 1e3, n);
    }
    atlas_used[atlas_cur] = g_present;
    pk_x = pk_y = pk_h = 0;
    tex_gen++;
    atlas_gen++;                                         /* the texture cache's entries of it are gone */
    atlas_live = 1;
    gpu_list_stats.atlases_made++;
    gpu_list_stats.atlas_us += sceKernelGetProcessTimeWide() - t0;
}


/* a row of n texels encoded (gf_enc_texel) into out, reversed when rev: loops of their own, with
 * restrict, so that GCC vectorizes them. Returns the AND of the texels' drawn bits (bit 16, gpu_iface.h):
 * 1 when the row has no transparent texel (t31) */
static uint32_t enc_row(uint32_t *restrict out, const uint32_t *restrict in, int n, int rev)
{
    uint32_t all = 0x10000u;
    if (rev)
        for (int q = 0; q < n; q++) { out[q] = gf_enc_texel(in[n - 1 - q]); all &= in[n - 1 - q]; }
    else
        for (int q = 0; q < n; q++) { out[q] = gf_enc_texel(in[q]); all &= in[q]; }
    return all >> 16;
}

/* places start at multiples of 8 in both directions: the fast programs get a texture's place as
 * ax / 8 and ay / 8 (gpu_shaders.h, a_pos: small integers survive the Vita's interpolation) */
static int pack(int w, int h, int *ox, int *oy)
{
    if (w > ATLAS_W || h > ATLAS_H) return 0;
    if (pk_x + w > ATLAS_W) { pk_y += (pk_h + 7) & ~7; pk_x = 0; pk_h = 0; }
    if (pk_y + h > ATLAS_H) return 0;
    *ox = pk_x;
    *oy = pk_y;
    pk_x += (w + 7) & ~7;
    if (h > pk_h) pk_h = h;
    return 1;
}

/* ---- VDP1 batches ------------------------------------------------------------------------------- */
typedef struct {
    int16_t pos[4];
    int16_t ab[4], cd[4];
    uint16_t tex[4], mode[4], flags[4], gour[4];
    int16_t clip[4], sclip[4];
} GVert;

static GVert *vb;
static uint16_t *ib;
static int nb, batch_dst;          /* exact mode: commands in the batch; one of them reads dst_tex */
static GpuPlanCmd *plan;           /* gpu_plan.h's plan of the list being drawn */
static uint8_t *plan_aff;          /* fast mode: per command, 1 when the affine program draws it (gf_affine_runs) */
static int plan_cap;

/* The fast mode's batch: convex polygons (gpu_vdp1_fast.h) as triangle fans, every attribute of a
 * vertex in one interleaved array (one vertex stream). The constants of a shape are in the pieces
 * gpu_shaders.h describes (vs_vdp1f): the Vita's interpolation leaves a constant up to ~2^-16 of
 * itself off, which a colour word sent whole did not survive (Elliot's clothes, the arrow). Commands
 * join in order while they have the batch's blend state; the GPU blends the triangles of one draw in
 * order, so overlapping half-transparent commands stack as on the Saturn. */
#define FMAXV 8192
#define FMAXI (FMAXV * 3)
typedef struct {
    float pos[4], cov[4], q[4], k[4], tex[4], gr[4], gg[4], gb[4];
} FVert;
static FVert *fvb;
static uint16_t *fv_ix;
static int fnv, fni;               /* vertices, indices in the batch */
static int fblend;                 /* the batch's blend state (GPU_BLEND_*) */
static int faff;                   /* the batch's program: 0 general, 1 affine (fs_vdp1a_main: fv_q holds
                                    * a_uv, fv_cov and fv_k are not used) */
static int fcls;                   /* and its class (vdp1_spec, gpu_shaders.h fs_vdp1f_spec): 0 any command,
                                    * 1 - 4 textured / Gouraud / a colour word, no mesh, no shadow,
                                    * half-luminance or MON */
static unsigned cls_cmds[5];       /* commands drawn by class (the log, with gpu_list_stats) */
static int fnd;                    /* t31: the batch's program is its class's without discards (fpn) */
static long farea;                 /* t43: the dots of the batch's boxes (gf_join) */
int gpu_vdp1_join = 1;             /* config vdp1_join (t43): small commands share a draw with a program that draws both */

/* The blend state of a fast batch. The target's alpha is the MSB (GPU_ENC_A or 0, gpu_shaders.h),
 * so the destination factors do what plot() does with the destination word:
 *   half-transparency  RGB = S (1 - Ad) + D Ad: the average over an MSB word, the source over any
 *                      other; A = the source's (its MSB);
 *   shadow             RGB = K Ad + D (1 - Ad) (K = GPU_ENC_K, the shader's colour): about D / 2
 *                      over an MSB word, D unchanged over any other; A kept;
 *   MON                only A is written (GPU_ENC_A): the word gets the MSB, its colour stays.
 * Every other pass (and the exact mode) draws without blending and with all channels: undone after
 * the draw. */
static void blend_on(int bs)
{
    switch (bs) {
    case GPU_BLEND_HALF:
        glBlendFuncSeparate(GL_ONE_MINUS_DST_ALPHA, GL_DST_ALPHA, GL_ONE, GL_ZERO);
        glEnable(GL_BLEND);
        break;
    case GPU_BLEND_SHADOW:
        glBlendFuncSeparate(GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA, GL_ZERO, GL_ONE);
        glEnable(GL_BLEND);
        break;
    case GPU_BLEND_MON:
        glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_TRUE);
        break;
    }
}

static void blend_off(int bs)
{
    if (bs == GPU_BLEND_HALF || bs == GPU_BLEND_SHADOW) glDisable(GL_BLEND);
    else if (bs == GPU_BLEND_MON) glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
}

static void flush_fast(void)
{
    if (!fni) { fnv = 0; return; }
    uint64_t t0 = sceKernelGetProcessTimeWide();
    gpu_list_stats.verts += (unsigned)fnv;
    int k = faff ? (fcls ? FP_AFF_S + fcls - 1 : FP_AFF) : !gpu_vdp1_affine ? FP_RAW : fcls ? FP_ENC_S + fcls - 1 : FP_ENC;
    GLuint prog = fps[g_scale - 1][k].p;
    GLint ua = fps[g_scale - 1][k].atlas, ui = fps[g_scale - 1][k].info;
    if (fnd && fpns[g_scale - 1][k].p) {                              /* t31: no discard (add_cmd_fast chose it) */
        prog = fpns[g_scale - 1][k].p;
        ua = fpns[g_scale - 1][k].atlas;
        ui = fpns[g_scale - 1][k].info;
    }
    if (flat_run == 1 || flat_run == 2) {
        prog = p_flat[flat_run - 1];
        ua = ui = -1;
    } else if (flat_run == 4) {
        prog = p_nofetch;
        ua = nf_atlas;
        ui = nf_info;
    } else if (flat_run == 7 && fpns[g_scale - 1][k].p) {             /* t29: the class programs without their discards */
        prog = fpns[g_scale - 1][k].p;
        ua = fpns[g_scale - 1][k].atlas;
        ui = fpns[g_scale - 1][k].info;
    }
    glUseProgram(prog);
    if (ua != -1 || ui != -1) {
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, atlas_tex[atlas_cur >= 0 ? atlas_cur : 0]);
        if (ua != -1) glUniform1i(ua, 0);
        if (ui != -1) glUniform4f(ui, 1.0f / ATLAS_W, 1.0f / ATLAS_H, (float)shade_scale(), 0.0f);
    }
    /* one stream: the attributes of the program's locations from the interleaved vertices,
     * pos cov q k tex gr gg gb (general) or pos q tex gr gg gb (affine: q holds a_uv) */
    const float *fa[8] = {fvb->pos, fvb->cov, fvb->q, fvb->k, fvb->tex, fvb->gr, fvb->gg, fvb->gb};
    const float *fa_aff[6] = {fvb->pos, fvb->q, fvb->tex, fvb->gr, fvb->gg, fvb->gb};
    int na = faff ? 6 : 8;
    for (int i = 0; i < na; i++) {
        glEnableVertexAttribArray((GLuint)i);
        glVertexAttribPointer((GLuint)i, 4, GL_FLOAT, GL_FALSE, (GLsizei)sizeof(FVert), faff ? fa_aff[i] : fa[i]);
    }
    for (int i = na; i < 9; i++) glDisableVertexAttribArray((GLuint)i);
    if (faff) gpu_list_stats.affine_draws++;
    blend_on(fblend);
    glDrawElements(GL_TRIANGLES, fni, GL_UNSIGNED_SHORT, fv_ix);
    blend_off(fblend);
    st.draws++;
    if (fblend != GPU_BLEND_NONE) st.blend_draws++;
    fnv = fni = 0;
    gpu_list_stats.draws++;
    gpu_list_stats.draw_us += sceKernelGetProcessTimeWide() - t0;
}

static void flush_exact(void);

/* the batch so far as one draw call (no target change: the copies are made by copy_dst) */
static void flush(void)
{
    flush_fast();
    flush_exact();
}

static void flush_exact(void)
{
    if (!nb) return;
    uint64_t t0 = sceKernelGetProcessTimeWide();
    int k = batch_dst;
    glUseProgram(k ? p_vdp1_dst : p_vdp1);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, atlas_tex[atlas_cur >= 0 ? atlas_cur : 0]);
    glUniform1i(u_v_atlas[k], 0);
    glUniform4f(u_v_info[k], 1.0f / ATLAS_W, 1.0f / ATLAS_H, (float)g_scale, g_exact ? 1.0f : 0.0f);
    if (k) {
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, dst_tex);
        glUniform1i(u_v_dest, 1);
        glUniform4f(u_v_dinfo, 1.0f / tw_, 1.0f / th_, 0.0f, 0.0f);
        glActiveTexture(GL_TEXTURE0);
    }
    static const struct { int off; GLenum type; } at[9] = {
        {offsetof(GVert, pos), GL_SHORT}, {offsetof(GVert, ab), GL_SHORT}, {offsetof(GVert, cd), GL_SHORT},
        {offsetof(GVert, tex), GL_UNSIGNED_SHORT}, {offsetof(GVert, mode), GL_UNSIGNED_SHORT},
        {offsetof(GVert, flags), GL_UNSIGNED_SHORT}, {offsetof(GVert, gour), GL_UNSIGNED_SHORT},
        {offsetof(GVert, clip), GL_SHORT}, {offsetof(GVert, sclip), GL_SHORT},
    };
    for (int i = 0; i < 9; i++) {
        glEnableVertexAttribArray((GLuint)i);
        glVertexAttribPointer((GLuint)i, 4, at[i].type, GL_FALSE, sizeof(GVert), (const uint8_t *)vb + at[i].off);
    }
    glDrawElements(GL_TRIANGLES, nb * 6, GL_UNSIGNED_SHORT, ib);
    st.draws++;
    nb = 0;
    batch_dst = 0;
    gpu_list_stats.draws++;
    gpu_list_stats.draw_us += sceKernelGetProcessTimeWide() - t0;
}

/* the rectangle r of the frame buffer being drawn into, copied to dst_tex (after the commands
 * before it: the caller flushes first). Two scenes: dst_fbo, then the frame buffer again. */
static void copy_dst(const GpuBox *r)
{
    bind_target(dst_fbo, tw_, th_);
    glUseProgram(p_copy);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, fb_tex[g_scale - 1][cur_buf]);
    glUniform1i(u_copy_src, 0);
    draw_rect(r->x0 / 256.0f - 1.0f, r->y0 / 128.0f - 1.0f, r->x1 / 256.0f - 1.0f, r->y1 / 128.0f - 1.0f,
              r->x0 / (float)FBW, r->y0 / (float)FBH, r->x1 / (float)FBW, r->y1 / (float)FBH);
    bind_words(fb_fbo[g_scale - 1][cur_buf]);
    st.copies++;
}

static int iabs(int v) { return v < 0 ? -v : v; }

/* one command (texture already in the atlas at ax, ay when textured); pl: its plan (box, dst) */
static void add_cmd(const Vdp1Cmd *c, const GpuPlanCmd *pl, int ax, int ay)
{
    int line = c->kind == VDP1_LINE;
    int x0 = pl->box.x0, y0 = pl->box.y0, x1 = pl->box.x1, y1 = pl->box.y1;
    int sx = c->sclip[0] > FBW - 1 ? FBW - 1 : c->sclip[0];
    int sy = c->sclip[1] > FBH - 1 ? FBH - 1 : c->sclip[1];
    int uclip = (c->pmod & 0x400) ? ((c->pmod >> 9) & 1 ? 2 : 1) : 0;
    int cc3 = c->pmod & 3, mon = (c->pmod >> 15) & 1;
    /* any command joins the batch: the GPU draws a batch in order, and the plan made the copy
     * again wherever a reading command would have seen a stale one */
    if (nb == MAX_BATCH) flush();
    if (pl->dst) batch_dst = 1;

    /* the line counts of quad(): lines from A-D to B-C, at least one per texture row, at most 1025 */
    int nl = 0, ngeom = 0, aligned = 0;
    if (!line) {
        int lad = iabs(c->x[3] - c->x[0]) > iabs(c->y[3] - c->y[0]) ? iabs(c->x[3] - c->x[0]) : iabs(c->y[3] - c->y[0]);
        int lbc = iabs(c->x[2] - c->x[1]) > iabs(c->y[2] - c->y[1]) ? iabs(c->x[2] - c->x[1]) : iabs(c->y[2] - c->y[1]);
        ngeom = lad > lbc ? lad : lbc;
        nl = ngeom;
        if (c->kind == VDP1_QUAD && c->th - 1 > nl) nl = c->th - 1;
        if (nl > 1024) nl = 1024;
        if (ngeom > 8191) ngeom = 8191;
        aligned = c->x[0] == c->x[3] && c->x[1] == c->x[2] && c->y[0] == c->y[1] && c->y[2] == c->y[3];
    }
    GVert v;
    v.pos[2] = (int16_t)nl;
    v.pos[3] = (int16_t)ngeom;
    v.ab[0] = c->x[0]; v.ab[1] = c->y[0]; v.ab[2] = c->x[1]; v.ab[3] = c->y[1];
    v.cd[0] = c->x[2]; v.cd[1] = c->y[2]; v.cd[2] = c->x[3]; v.cd[3] = c->y[3];
    if (c->kind == VDP1_QUAD) {
        v.tex[0] = (uint16_t)ax; v.tex[1] = (uint16_t)ay; v.tex[2] = c->tw; v.tex[3] = c->th;
    } else {
        v.tex[0] = v.tex[1] = v.tex[2] = v.tex[3] = 0;
    }
    v.mode[0] = c->colr;
    v.mode[1] = c->kind;
    v.mode[2] = c->flip & 1;
    v.mode[3] = (c->flip >> 1) & 1;
    v.flags[0] = (uint16_t)cc3;
    v.flags[1] = (c->pmod >> 2) & 1;
    v.flags[2] = (c->pmod >> 8) & 1;
    v.flags[3] = (uint16_t)mon;
    if (c->pmod & 4) memcpy(v.gour, c->gour, sizeof v.gour);
    else memset(v.gour, 0, sizeof v.gour);
    memcpy(v.clip, c->uclip, sizeof v.clip);
    v.sclip[0] = (int16_t)sx;
    v.sclip[1] = (int16_t)sy;
    v.sclip[2] = (int16_t)uclip;
    v.sclip[3] = (int16_t)aligned;
    GVert *o = vb + nb * 4;
    for (int k = 0; k < 4; k++) {
        o[k] = v;
        o[k].pos[0] = (int16_t)((k & 1) ? x1 : x0);
        o[k].pos[1] = (int16_t)((k & 2) ? y1 : y0);
    }
    nb++;
}

/* fast mode: one polygon of shape s (n corners) into the batch (its texture at ax, ay in the atlas,
 * multiples of 8; s made with the texture at 0, 0); the affine program's a_uv (-K0u, -K0v, the
 * snapping n and h) in fv_q */
/* a timed list (gpu_timing): the dots its polygons cover, by the general and the affine program */
static int area_on;
static double area_dots[2];

static void fast_poly(const GfShape *s, const GfVert *v, int n, int ax, int ay)
{
    if (area_on) {
        double a = 0.0;
        for (int i = 0, j = n - 1; i < n; j = i++) a += (double)v[j].pos[0] * v[i].pos[1] - (double)v[i].pos[0] * v[j].pos[1];
        area_dots[faff ? 1 : 0] += a < 0.0 ? -a * 0.5 : a * 0.5;
    }
    /* indices kept to FMAXV too: a copy of the client array sized by the index count stays inside it */
    if (fnv + n > FMAXV || fni + (n - 2) * 3 > FMAXV) flush_fast();
    int b = fnv;
    /* the colour word (or the texture's place) and the flags in pieces below 2^13 (gpu_shaders.h
     * vs_vdp1f): z = r + 32 g, or -1 - ax / 8; w = flags + 32 (b + 32 MSB), or + 32 ay / 8 */
    float pz, pw;
    if (s->colr < 0.0f) {
        pz = (float)(-1 - (ax >> 3));
        pw = s->flags + 32.0f * (float)(ay >> 3);
    } else {
        int wd = (int)s->colr;
        pz = (float)(wd & 1023);
        pw = s->flags + 32.0f * (float)(wd >> 10);
    }
    float gr[4], gg[4], gb[4];
    for (int j = 0; j < 4; j++) {
        gr[j] = s->gc[0][j];
        gg[j] = s->gc[1][j];
        gb[j] = s->gc[2][j];
    }
    for (int i = 0; i < n; i++, fnv++) {
        FVert *o = fvb + fnv;
        o->pos[0] = v[i].pos[0];
        o->pos[1] = v[i].pos[1];
        o->pos[2] = pz;
        o->pos[3] = pw;
        if (faff) {
            o->q[0] = -v[i].q[1];
            o->q[1] = -v[i].q[3];
            o->q[2] = s->k[2];
            o->q[3] = s->k[3];
        } else {
            memcpy(o->cov, v[i].cov, 16);
            memcpy(o->q, v[i].q, 16);
            memcpy(o->k, s->k, 16);
        }
        memcpy(o->tex, s->tex, 16);
        memcpy(o->gr, gr, 16);
        memcpy(o->gg, gg, 16);
        memcpy(o->gb, gb, 16);
    }
    for (int i = 1; i + 1 < n; i++) {
        fv_ix[fni++] = (uint16_t)b;
        fv_ix[fni++] = (uint16_t)(b + i);
        fv_ix[fni++] = (uint16_t)(b + i + 1);
    }
}

/* fast mode: one command (texture in the atlas at ax, ay, flipped as the command flips it), by the
 * affine program when aff (gf_affine_runs); a new draw when its blend state or program is not the
 * batch's. opq: its texture has no transparent texel (t31: drawn without discards, gpu_vdp1_nd) */
static void add_cmd_fast(const Vdp1Cmd *c, const GpuPlanCmd *pl, int ax, int ay, int aff, int opq)
{
    GfShape sh[GF_MAXSH];
    GpuBox bx[4];
    GfVert v[GF_MAXV];
    int gs = shade_scale(), ms = multisampled(), drawn = !flat_run || flat_run == 8;   /* drawn: as in play */
    int ns = gf_shapes(c, gs, 0, 0, sh), nbx = gf_boxes(c, &pl->box, bx);
    if (ns <= 0 || nbx <= 0) return;                   /* nothing of it: the batch stays as it is (t43) */
    /* the class (vdp1_spec): flags = Gouraud + 2 mesh + 4 mode (gf_shapes; half-transparency, mode
     * 3, is the blend state's); not in the timed runs that use the general program */
    int cls = 0;
    if (ns > 0 && gpu_vdp1_spec && gpu_vdp1_affine && (drawn || flat_run == 7)) {
        int fl = (int)sh[0].flags, mode = fl >> 2;
        if (!(fl & 2) && (mode == 0 || mode == 3)) cls = 1 + (sh[0].colr < 0.0f ? 0 : 2) + (fl & 1);
    }
    if (!flat_run) cls_cmds[cls]++;
    /* t31: no discard for a class's command that is not blended, with no texture or an opaque one;
     * the affine program of a colour word has none anyway (its texel read is never taken) */
    int tex = cls == 1 || cls == 2;
    int nd = gpu_vdp1_nd && cls && drawn && pl->blend == GPU_BLEND_NONE && (!tex || opq) && !(aff && !tex) && (ms || !sh[0].line);
    if (!flat_run && cls) {
        nd_area_cmds++;
        nd_cmds += nd || (aff && !tex && pl->blend == GPU_BLEND_NONE);
    }
    /* t43: with the commands before it when one program can draw both (gf_join); a new draw otherwise */
    {
        long area = (long)(pl->box.x1 - pl->box.x0) * (pl->box.y1 - pl->box.y0) * gs * gs;
        GfBatch bt = {fblend, faff, fcls, fnd, farea};
        if (!fni || !gpu_vdp1_join || !drawn || !gf_join(&bt, pl->blend, aff, cls, nd, area)) {
            if (fni && (pl->blend != fblend || aff != faff || cls != fcls || nd != fnd)) flush_fast();
            if (!fni) farea = 0;
            bt = (GfBatch){pl->blend, aff, cls, nd, farea + area};
        }
        fblend = bt.blend;
        faff = bt.aff;
        fcls = bt.cls;
        fnd = nd = bt.nd;
        farea = bt.area;
    }
    for (int b = 0; b < nbx; b++)
        for (int s = 0; s < ns; s++) {
            int n = (nd || ms) && !aff ? gf_poly_m(&sh[s], &bx[b], v, GF_ND_MARGIN) : gf_poly(&sh[s], &bx[b], v);
            if (n >= 3) fast_poly(&sh[s], v, n, ax, ay);
        }
}

/* ---- planes and merge tables --------------------------------------------------------------------- */
/* The planes are one 704 x 512 texture: T1 in rows 0 .. h-1, T2 in rows 256 .. 256+h-1, the layout
 * the GPU's own VDP2 passes write (gpu_vdp2.c, gpu_int_planes_texture), so that one merge program
 * serves both paths. The CPU composes into ordinary (cached) buffers p1 / p2 (w x h, row stride w):
 * writing dot by dot straight into texture memory, which is not cached, made the composition
 * several times slower on the Vita (68 ms a picture on the title screen). gpu_present copies them
 * row by row into the texture memory (rows of PL_W texels: a multiple of 8, as vitaGL's linear
 * textures need), or with glTexSubImage2D when there is no pointer to it. */
#define PL_W 704
#define PL_H 512
typedef struct {
    int w, h;
    GLuint tex;
    uint32_t *mem;                 /* texture memory (rows of PL_W texels), or NULL */
    uint32_t *p1, *p2;             /* CPU buffers (cached), room for 704 x 256 words each */
} PlaneSet;
static PlaneSet psets[NSETS];
static int pset_cur = -1;
static GLuint ext_planes;          /* gpu_int_planes_texture: what the next present merges */
static int ext_w, ext_h;
static int time_merge;             /* gpu_int_time_merge: the next present times the merge */

/* per picture: merge_table=0 the colour RAM (2048 x 1) and the 8 x 1 table of fs_merge;
 * merge_table=1 the colour table of gpu_merge.h (GM_COL_W x GM_COL_H: rows 0-7 the colour RAM,
 * written per picture; rows 8-135 the RGB words, written once when the set is made) */
typedef struct {
    GLuint cram, par, col;
    uint32_t *pc, *pp, *pcol;
} TabSet;
static TabSet tsets[NSETS];
static int tset_cur;

static GLuint merge_texs[2], merge_fbos[2], read_tex, read_fbo;   /* the merge's: [scale - 1] */
static int merge_ws[2], merge_hs[2], read_w, read_h;
#define merge_tex merge_texs[g_scale - 1]
#define merge_fbo merge_fbos[g_scale - 1]
#define merge_w merge_ws[g_scale - 1]
#define merge_h merge_hs[g_scale - 1]

/* the two-pass merge (gpu_merge.h): the LO target, the word tables (NLUT sets, each rewritten only
 * AGE presents after a present last used it: the GPU may still read it before), the frame-buffer
 * trackers of the no-sprite variant (gpu_plan.h) */
static GLuint lo_tex, lo_fbo;
static GLuint lut_tex[NLUT];
static uint32_t *lut_mem[NLUT];
static unsigned lut_used[NLUT];
static GmLutKey lut_key[NLUT];
static int lut_ok[NLUT], lut_cur = -1;
static GpuFbZero fbz[2];
static GpuFbZero fbpal[2];         /* t50: where words that are neither 0 nor RGB (their MSB clear) may be */
static struct { unsigned skipped, direct, one, lut_builds, lut_waits; uint64_t lut_us; } mst;   /* per STAT_EVERY presents */

/* what the screen shows (show_screen, gpu_show_again): the merge target, the LO target (the
 * no-sprite variant with filter=0), pass HI drawn straight into the screen (merge_direct), black */
enum { SRC_MERGE, SRC_LO, SRC_HI, SRC_BLACK };

/* erases and lists drawn into each frame buffer so far (gpu_shown_intact) */
static unsigned fb_writes[2];

/* what the last present used (gpu_read_picture merges it again, gpu_show_again shows it again) */
static struct {
    unsigned fbw;                              /* fb_writes[buf] at the present */
    int valid, buf, w, h, tset, ws;
    GLuint planes;
    float dec[4], dec2[4], cc[4], coff[4];
    int on, nospr, lut, src;                   /* two-pass merge: picture shown, no-sprite variant, table set, screen source */
    float geo_s[4], geo_1[4], mcoff[4], lw0[4], lw1[4];   /* its uniforms (geo: pass HI at os = scale and os = 1) */
    int packed;                                /* its planes packed (gpu_int_planes_packed): pk decodes them */
    int scale;                                 /* of its frame buffer */
    float rgb;                                 /* gm_rgb_top */
    int plain;                                 /* gm_plain, and little of the picture in pal */
    int over;                                  /* plain by gm_over: pass OV is drawn with pass LO */
    int shrt;                                  /* t53, scale 1: 1 + the program of mos that serves it, or 0 */
    float ov;                                  /* the RGB sprite dots' priority */
    int pal[4];                                /* fbpal's box within the picture, x1 y1 x2 y2 (x1 = x2: none) */
    int one;                                   /* merged in one pass (merge_one): the LO target does not hold it */
    GpuPacked pk;
} last;

static void free_planes(PlaneSet *s)
{
    if (s->tex) glDeleteTextures(1, &s->tex);
    free(s->p1);
    free(s->p2);
    memset(s, 0, sizeof *s);
}

void gpu_planes(int w, int h, uint32_t **t1, uint32_t **t2)
{
    pset_cur = (pset_cur + 1) % NSETS;
    PlaneSet *s = &psets[pset_cur];
    if (!s->tex) {
        s->tex = make_tex(PL_W, PL_H, 0, &s->mem);
        s->p1 = malloc((size_t)PL_W * 256 * 4);
        s->p2 = malloc((size_t)PL_W * 256 * 4);
    }
    s->w = w < 1 ? 1 : w > PL_W ? PL_W : w;
    s->h = h < 1 ? 1 : h > 256 ? 256 : h;
    *t1 = s->p1;
    *t2 = s->p2;
}

/* ---- gpu_int.h: the helpers gpu_vdp2.c draws with ------------------------------------------------ */
GLuint gpu_int_build(const char *vs, const char *fs, const char *const *attrs, int nattr, const char *name)
{
    return build(vs, fs, attrs, nattr, name);
}

GLuint gpu_int_make_tex(int w, int h, uint32_t **mem) { return make_tex(w, h, 0, mem); }

int gpu_int_tex_layout(GLuint tex, int swz) { return tex_layout(tex, swz); }

GLuint gpu_int_make_fbo(GLuint tex)
{
    GLuint f = make_fbo(tex);
    cur_fbo = f;                                       /* make_fbo leaves it bound */
    return f;
}

void gpu_int_unbind(void)
{
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    cur_fbo = ~0u;
}

void gpu_int_bind_target(GLuint fbo, int w, int h) { bind_target(fbo, w, h); }

void gpu_int_draw_rect(float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1)
{
    draw_rect(x0, y0, x1, y1, u0, v0, u1, v1);
}

void gpu_int_flush(void) { flush(); }

static int ext_packed;
static GpuPacked ext_pk;

void gpu_int_planes_texture(GLuint tex, int w, int h)
{
    ext_planes = tex;
    ext_w = w;
    ext_h = h;
    ext_packed = 0;
}

void gpu_int_planes_packed(GLuint tex, int w, int h, const GpuPacked *pk)
{
    ext_planes = tex;
    ext_w = w;
    ext_h = h;
    ext_packed = p_mlo_pk && p_mhi_pk && gpu_merge_table;
    ext_pk = *pk;
}

void gpu_int_time_merge(void) { time_merge = 1; }

unsigned gpu_int_presents(void) { return g_present; }

/* sptype -> where the priority bits, colour-calculation bits and the dot code are (vdp2_render.c) */
static const uint8_t sp_layout[8][5] = {
    /* pr shift, pr bits, ccn shift, ccn bits, dot code bits */
    {14, 2, 11, 3, 11}, {13, 3, 11, 2, 11}, {14, 1, 11, 3, 11}, {13, 2, 11, 2, 11},
    {13, 2, 10, 3, 10}, {12, 3, 11, 1, 11}, {12, 3, 10, 2, 10}, {12, 3, 9, 3, 9},
};

static void ensure_target(GLuint *tex, GLuint *fbo, int *cw, int *ch, int w, int h, int linear)
{
    if (*tex && *cw == w && *ch == h) return;
    if (*fbo) { glDeleteFramebuffers(1, fbo); cur_fbo = ~0u; }
    if (*tex) glDeleteTextures(1, tex);
    *tex = make_tex(w, h, linear, NULL);
    *fbo = make_fbo(*tex);
    cur_fbo = *fbo;
    *cw = w;
    *ch = h;
}

/* pass LO of the last present into the LO target (w x h of its 704 x 256) */
/* the packed planes' decoder (pk_*, gpu_unpack.h): its two textures on units u0, u0 + 1, its uniforms */
static void pk_bind(const PkLoc *l, int u0)
{
    glActiveTexture(GL_TEXTURE0 + u0);
    glBindTexture(GL_TEXTURE_2D, last.pk.vlut);       /* t25: the decode table where the colour RAM was */
    glUniform1i(l->lut, u0);
    glActiveTexture(GL_TEXTURE0 + u0 + 1);
    glBindTexture(GL_TEXTURE_2D, last.pk.vline);
    glUniform1i(l->vline, u0 + 1);
    glActiveTexture(GL_TEXTURE0);
    if (l->pm != -1) glUniform4fv(l->pm, 1, last.pk.pm);
    if (l->pp != -1) glUniform4fv(l->pp, 1, last.pk.pp);
    if (l->pm4 != -1) glUniform4fv(l->pm4, 1, last.pk.pm4);
    for (int i = 0; i < 5; i++)
        if (l->po[i] != -1) glUniform4fv(l->po[i], 1, last.pk.po[i]);
}

static void mlo_pass(void)
{
    bind_target(lo_fbo, GM_LO_W, GM_LO_H);
    int pk = last.packed;
    glUseProgram(pk ? p_mlo_pk : p_mlo);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, last.planes);
    glUniform1i(pk ? u_mlk_pl : u_ml_pl, 0);
    glUniform4fv(pk ? u_mlk_lw0 : u_ml_lw0, 1, last.lw0);
    glUniform4fv(pk ? u_mlk_lw1 : u_ml_lw1, 1, last.lw1);
    if (pk) pk_bind(&pkl_lo, 1);
    /* picture row 0 at NDC -1: texture row 0 */
    draw_rect(-1.0f, -1.0f, (float)last.w / 352.0f - 1.0f, (float)last.h / 128.0f - 1.0f, 0.0f, 0.0f, (float)last.w, (float)last.h);
}

/* pass HI of the last present at os (g_scale or 1), into the bound target: the rectangle x0 .. x1,
 * y0 .. y1 in NDC with picture row 0 at y0 */
static double ov_ms;               /* pass OV of the timed picture */
/* t51: pass OV of the last present (last.over) into its target, after pass LO */
static void mov_pass(void)
{
    if (!ov_tex) {
        ov_tex = make_tex(GM_LO_W, GM_LO_H, 0, NULL);
        ov_fbo = make_fbo(ov_tex);
        cur_fbo = ov_fbo;
    }
    bind_target(ov_fbo, GM_LO_W, GM_LO_H);
    glUseProgram(mov.p);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, last.planes);
    glUniform1i(mov.pl, 0);
    if (mov.lw0 != -1) glUniform4fv(mov.lw0, 1, last.lw0);
    if (mov.lw1 != -1) glUniform4fv(mov.lw1, 1, last.lw1);
    glUniform4f(mov.ov, last.ov, 0.0f, 0.0f, 0.0f);
    pk_bind(&pkl_ov, 1);
    draw_rect(-1.0f, -1.0f, (float)last.w / 352.0f - 1.0f, (float)last.h / 128.0f - 1.0f, 0.0f, 0.0f, (float)last.w, (float)last.h);
}
static int ms_watch;               /* pictures to go of the first ones drawn multisampled */
static int hi_way;                 /* the timed picture's comparison: 1 with the short way for RGB sprites, -1 without (0: as set) */
static void mhi_pass(int os, float x0, float y0, float x1, float y1)
{
    int pk = last.packed;
    float u0 = 0.0f, v0 = 0.0f, u1 = (float)(last.w * os), v1 = (float)(last.h * os);
    if (mhp.p && last.plain && (hi_way ? hi_way == 2 : gpu_merge_plain && g_scale == 2)) {
        /* t50: every dot by the program for RGB sprites alone, then the box that holds others */
        int ov = last.over;
        glUseProgram(ov ? mho.p : mhp.p);
        if (ov) {
            glActiveTexture(GL_TEXTURE2);
            glBindTexture(GL_TEXTURE_2D, ov_tex);
            glUniform1i(mho.ov, 2);
        }
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, fb_tex[g_scale - 1][last.buf]);
        glUniform1i(ov ? mho.fb : mhp.fb, 1);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, lo_tex);
        glUniform1i(ov ? mho.lo : mhp.lo, 0);
        glUniform4fv(ov ? mho.vgeo : mhp.vgeo, 1, os == g_scale ? last.geo_s : last.geo_1);
        glUniform4fv(ov ? mho.coff : mhp.coff, 1, last.mcoff);
        draw_rect(x0, y0, x1, y1, u0, v0, u1, v1);
        if (last.pal[0] >= last.pal[2]) return;
        float a = (float)last.pal[0] / last.w, b = (float)last.pal[1] / last.h, c = (float)last.pal[2] / last.w, d = (float)last.pal[3] / last.h;
        float w = x1 - x0, h = y1 - y0, uw = u1, vh = v1;
        x1 = x0 + w * c; x0 += w * a;
        y1 = y0 + h * d; y0 += h * b;
        u0 = uw * a; u1 = uw * c;
        v0 = vh * b; v1 = vh * d;
    }
    int rgb = pk && mhr.p && g_scale == 2 && last.rgb > 0.0f && (hi_way ? hi_way > 0 : gpu_merge_rgb);       /* t48 */
    glUseProgram(rgb ? mhr.p : pk ? p_mhi_pk : p_mhi);
    GLuint texs[5] = {last.planes, lo_tex, fb_tex[g_scale - 1][last.buf], lut_tex[last.lut], tsets[last.tset].col};
    for (int i = 0; i < 5; i++) {
        glActiveTexture(GL_TEXTURE0 + i);
        glBindTexture(GL_TEXTURE_2D, texs[i]);
        glUniform1i(rgb ? mhr.tex[i] : pk ? u_mhk_tex[i] : u_mh_tex[i], i);
    }
    glActiveTexture(GL_TEXTURE0);
    GLint lg = rgb ? mhr.geo : pk ? u_mhk_geo : u_mh_geo, lvg = rgb ? mhr.vgeo : pk ? u_mhk_vgeo : u_mh_vgeo;
    glUniform4fv(lg, 1, os == g_scale ? last.geo_s : last.geo_1);
    if (lvg != -1) glUniform4fv(lvg, 1, os == g_scale ? last.geo_s : last.geo_1);
    glUniform4fv(rgb ? mhr.coff : pk ? u_mhk_coff : u_mh_coff, 1, last.mcoff);
    glUniform4fv(rgb ? mhr.lw0 : pk ? u_mhk_lw0 : u_mh_lw0, 1, last.lw0);
    glUniform4fv(rgb ? mhr.lw1 : pk ? u_mhk_lw1 : u_mh_lw1, 1, last.lw1);
    if (rgb) glUniform4f(mhr.rgb, last.rgb, 0.0f, 0.0f, 0.0f);
    if (pk) pk_bind(rgb ? &pkl_hr : &pkl_hi, 5);
    draw_rect(x0, y0, x1, y1, u0, v0, u1, v1);
}

/* both passes in one (merge_one) into the bound target at os = 1 (scale 1): the picture's w x h */
static void mone_pass(int shrt)
{
    float x0 = -1.0f, y0 = -1.0f, x1 = 1.0f, y1 = 1.0f, u0 = 0.0f, v0 = 0.0f, u1 = (float)last.w, v1 = (float)last.h;
    if (shrt) {
        /* t53: every dot by the short program, then the box that holds palette words by the general one */
        int k = shrt - 1;
        glUseProgram(mos[k].p);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, fb_tex[g_scale - 1][last.buf]);
        glUniform1i(mos[k].fb, 1);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, last.planes);
        glUniform1i(mos[k].pl, 0);
        glUniform4fv(mos[k].vgeo, 1, last.geo_1);
        glUniform4fv(mos[k].coff, 1, last.mcoff);
        if (mos[k].lw0 != -1) glUniform4fv(mos[k].lw0, 1, last.lw0);
        if (mos[k].lw1 != -1) glUniform4fv(mos[k].lw1, 1, last.lw1);
        if (mos[k].ov != -1) glUniform4f(mos[k].ov, last.ov, 0.0f, 0.0f, 0.0f);
        pk_bind(&mos[k].pk, 4);
        draw_rect(x0, y0, x1, y1, u0, v0, u1, v1);
        if (last.pal[0] >= last.pal[2]) return;
        u0 = (float)last.pal[0]; v0 = (float)last.pal[1];
        u1 = (float)last.pal[2]; v1 = (float)last.pal[3];
        x0 = 2.0f * u0 / (float)last.w - 1.0f; x1 = 2.0f * u1 / (float)last.w - 1.0f;
        y0 = 2.0f * v0 / (float)last.h - 1.0f; y1 = 2.0f * v1 / (float)last.h - 1.0f;
    }
    glUseProgram(p_mone);
    GLuint texs[4] = {last.planes, fb_tex[g_scale - 1][last.buf], lut_tex[last.lut], tsets[last.tset].col};
    for (int i = 0; i < 4; i++) {
        glActiveTexture(GL_TEXTURE0 + i);
        glBindTexture(GL_TEXTURE_2D, texs[i]);
        glUniform1i(u_mok_tex[i], i);
    }
    glActiveTexture(GL_TEXTURE0);
    glUniform4fv(u_mok_geo, 1, last.geo_1);
    if (u_mok_vgeo != -1) glUniform4fv(u_mok_vgeo, 1, last.geo_1);
    glUniform4fv(u_mok_coff, 1, last.mcoff);
    glUniform4fv(u_mok_lw0, 1, last.lw0);
    glUniform4fv(u_mok_lw1, 1, last.lw1);
    pk_bind(&pkl_one, 4);
    draw_rect(x0, y0, x1, y1, u0, v0, u1, v1);
}

/* t28: the merge target's depth buffer (made again when the target is): 1 when it has one */
static int merge_depth(void)
{
    if (mh_rb_fbo == merge_fbo && mh_rb_w == merge_w && mh_rb_h == merge_h) return mh_rb_ok;
    if (mh_rb) glDeleteRenderbuffers(1, &mh_rb);
    glGenRenderbuffers(1, &mh_rb);
    glBindRenderbuffer(GL_RENDERBUFFER, mh_rb);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, merge_w, merge_h);
    glBindFramebuffer(GL_FRAMEBUFFER, merge_fbo);
    cur_fbo = merge_fbo;
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, mh_rb);
    mh_rb_ok = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    mh_rb_fbo = merge_fbo;
    mh_rb_w = merge_w;
    mh_rb_h = merge_h;
    if (!mh_rb_ok) rt_log("gpu: the merge target (%d x %d) got no depth buffer: the merge walks every dot", merge_w, merge_h);
    return mh_rb_ok;
}

/* t28: "merge hide" into the merge target (ow x oh, bound again here) before the merge in one pass,
 * the depth test set for it: 1, or 0 (the merge then draws every dot) */
static int mhide_pass(int ow, int oh)
{
    if (!p_mhide || last.pk.hide_pmax <= 0.0f || !merge_depth()) return 0;
    bind_target(merge_fbo, ow, oh);
    glEnable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);
    glDepthFunc(GL_ALWAYS);
    glClearDepthf(1.0f);
    glClear(GL_DEPTH_BUFFER_BIT);
    glUseProgram(p_mhide);
    GLuint texs[3] = {fb_tex[g_scale - 1][last.buf], lut_tex[last.lut], tsets[last.tset].col};
    GLint locs[3] = {u_mhd_fb, u_mhd_lut, u_mhd_col};
    for (int i = 0; i < 3; i++) {
        glActiveTexture(GL_TEXTURE0 + i);
        glBindTexture(GL_TEXTURE_2D, texs[i]);
        glUniform1i(locs[i], i);
    }
    glActiveTexture(GL_TEXTURE0);
    glUniform4fv(u_mhd_geo, 1, last.geo_1);
    glUniform4fv(u_mhd_coff, 1, last.mcoff);
    const float hp[4] = {last.pk.hide_pmax, 0.0f, 0.0f, 0.0f};
    glUniform4fv(u_mhd_hp, 1, hp);
    draw_rect(-1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 0.0f, (float)last.w, (float)last.h);
    glDepthFunc(GL_LESS);                             /* the merge: only where "merge hide" wrote nothing */
    glDepthMask(GL_FALSE);
    mh_pics++;
    return 1;
}

static void mhide_end(void)
{
    glDisable(GL_DEPTH_TEST);
    glDepthFunc(GL_ALWAYS);
}

/* the LO target's w x h picture copied into the bound target (nearest: each dot of LO becomes
 * os x os dots of a w * os x h * os target) */
static void lo_copy(void)
{
    glUseProgram(p_copy);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, lo_tex);
    glUniform1i(u_copy_src, 0);
    draw_rect(-1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 0.0f, (float)last.w / GM_LO_W, (float)last.h / GM_LO_H);
}

/* the word table of these merge parameters: a set that holds it already (the one in use first),
 * else the set used longest ago, rebuilt (in a cached buffer, then one copy: texture memory is not
 * cached). A set read within the last AGE presents is not rewritten: glFinish first (counted,
 * logged). */
static int merge_lut(const MergeParams *mp)
{
    GmLutKey k;
    gm_lut_key(mp, &k);
    if (lut_cur >= 0 && lut_ok[lut_cur] && !memcmp(&k, &lut_key[lut_cur], sizeof k)) return lut_cur;
    for (int i = 0; i < NLUT; i++)
        if (lut_ok[i] && !memcmp(&k, &lut_key[i], sizeof k)) return lut_cur = i;
    uint64_t t0 = sceKernelGetProcessTimeWide();
    int best = 0;
    for (int i = 1; i < NLUT; i++)
        if (g_present - lut_used[i] > g_present - lut_used[best]) best = i;
    if (g_present - lut_used[best] < AGE) {
        static unsigned waits;
        glFinish();                                    /* nothing reads any table any more */
        mst.lut_waits++;
        waits++;
        if ((waits & (waits - 1)) == 0) rt_log("gpu: merge table rebuilt with every set in use: waited for the GPU (%u times)", waits);
    }
    static uint32_t buf[GM_LUT_W * GM_LUT_H];
    gm_lut_build(&k, buf);
    memcpy(lut_mem[best], buf, sizeof buf);
    lut_key[best] = k;
    lut_ok[best] = 1;
    lut_cur = best;
    mst.lut_builds++;
    mst.lut_us += sceKernelGetProcessTimeWide() - t0;
    return best;
}

/* the merge into the bound target of w * os x h * os pixels */
static void merge_pass(int os)
{
    glUseProgram(p_merge);
    TabSet *ts = &tsets[last.tset];
    GLuint texs[4] = {last.planes, fb_tex[g_scale - 1][last.buf], ts->cram, ts->par};
    GLint locs[4] = {u_m_pl, u_m_fb, u_m_cram, u_m_par};
    for (int i = 0; i < 4; i++) {
        glActiveTexture(GL_TEXTURE0 + i);
        glBindTexture(GL_TEXTURE_2D, texs[i]);
        glUniform1i(locs[i], i);
    }
    glActiveTexture(GL_TEXTURE0);
    glUniform4fv(u_m_dec, 1, last.dec);
    glUniform4fv(u_m_dec2, 1, last.dec2);
    glUniform4fv(u_m_cc, 1, last.cc);
    glUniform4fv(u_m_coff, 1, last.coff);
    glUniform4f(u_m_geo, (float)last.w, (float)last.h, (float)os, (float)g_scale);
    /* picture row 0 at NDC -1: texture row 0, as everywhere in this file */
    draw_rect(-1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 0.0f, (float)(last.w * os), (float)(last.h * os));
}

uint64_t gpu_swap_us;               /* time spent in vglSwapBuffers (waiting for the GPU / display) */
static float g_fade = 1.0f;         /* gpu_set_fade: the screen's brightness */

void gpu_set_fade(float k) { g_fade = k < 0.0f ? 0.0f : k > 1.0f ? 1.0f : k; }

/* ---- swap measurements (gpu_log_timing) ----------------------------------------------------------
 * vitaGL calls disp_cb from GXM's display queue once the GPU has finished a picture (all scenes
 * before that swap: the GPU runs them in order), before it is put on the display. A swap returns
 * after sceGxmDisplayQueueAddEntry (blocks while two swaps are pending: vitaGL 2bdbe89 has three
 * display buffers) and the hand-shake with vitaGL's garbage collector (waits for the round started
 * at the previous swap). Per swap: how many swaps the GPU had not finished when it returned (the
 * pictures in flight), and whether a picture was finished during the swap (then the time up to that
 * point counts as waiting for the display queue, the rest as end of scene + collector). */
static volatile uint32_t disp_done, disp_t;               /* pictures finished, when the last one */
static volatile uint32_t disp_iv, disp_iv_n;              /* sum of the intervals between them (us), count */
static unsigned swaps;
static struct {
    uint64_t total, queue, rest;
    unsigned n, nq, lag[4];
} sw;

/* t42: the pictures' rhythm on the screen. vitaGL shows a picture at the next vblank, then waits
 * (sceDisplayWaitVblankStartMulti(its swap interval)) before the next one's callback. Whether that
 * call counts from now or from the last wait is not documented: from the last wait, a picture 3
 * vblanks long is followed by one of 1, the mean still a perfect 33.37 ms (test 39: "30 fps" on the
 * counter, NiGHTS' motion not fluid). So with an interval of 2 or more vitaGL waits for one vblank
 * (its flip) and the vblanks up to the picture's own are counted here, with the display's counter:
 * a picture is never shown sooner than disp_n vblanks after the one before. disp_hist: how many
 * vblanks each picture stayed (0: replaced before it was shown; the last: 5 or more). */
static volatile int disp_n, disp_own;           /* the interval asked (0: none); 1: counted here */
static volatile uint32_t disp_hist[6];
static int disp_flip, disp_flip_on;             /* display queue thread: the vblank of the last flip */
/* t43: how old the pictures are when they come on the screen: the vblanks from the game's VBlank that
 * made each (gpu_next_vblank, before its swap) to its flip. swap_vb: that vblank per swap, in the
 * order of the callbacks (as many: gpu_init lets the display queue empty first); 0: not a game's */
#define NSWAPVB 16
static volatile int swap_vb[NSWAPVB], next_vb;
static volatile int disp_lat;                   /* of the last picture shown (0: unknown) */
static volatile uint32_t lat_hist[10];
void gpu_next_vblank(int vb) { next_vb = vb; }
int gpu_latency(void) { return __atomic_load_n(&disp_lat, __ATOMIC_ACQUIRE); }

/* t48 (scale_auto): the pictures shown, and those of them the GPU made too late: swap_sub, when the CPU
 * had queued all of a picture (before its swap); the GPU was busy with the one before still, and it
 * stayed longer than its interval. Taken by scale_step */
static volatile uint32_t swap_sub[NSWAPVB], late_pics, shown_pics;

/* the vblanks the picture before stayed on the screen (0: none) beyond the interval */
static int disp_rhythm(uint32_t nth)
{
    int over = 0;
    int v = sceDisplayGetVcount(), n = __atomic_load_n(&disp_n, __ATOMIC_ACQUIRE);
    if (disp_flip_on && n > 1 && __atomic_load_n(&disp_own, __ATOMIC_ACQUIRE)) {
        int k = disp_flip + n - 1 - v;          /* vblanks to let pass: the flip is at the one after */
        if (k > n) k = n;
        for (; k > 0; k--) sceDisplayWaitVblankStart();
        v = sceDisplayGetVcount();
    }
    if (disp_flip_on) {
        int d = v + 1 - disp_flip;
        over = d - (n > 1 ? n : 1);
        __atomic_add_fetch(&disp_hist[d < 0 ? 0 : d > 5 ? 5 : d], 1, __ATOMIC_RELAXED);
    }
    disp_flip = v + 1;
    disp_flip_on = 1;
    int vb = __atomic_load_n(&swap_vb[nth % NSWAPVB], __ATOMIC_ACQUIRE), lat = vb ? disp_flip - vb : 0;
    __atomic_store_n(&disp_lat, lat, __ATOMIC_RELEASE);
    if (vb) __atomic_add_fetch(&lat_hist[lat < 0 ? 0 : lat > 9 ? 9 : lat], 1, __ATOMIC_RELAXED);
    return over < 0 ? 0 : over;
}

/* the counter must be up to date when a wait for the vblank returns: checked once (it would add a
 * vblank to every picture); if not, vitaGL's own interval as until t41 */
static void disp_rhythm_init(void)
{
    int bad = 0;
    for (int i = 0; i < 3; i++) {
        sceDisplayWaitVblankStart();
        int a = sceDisplayGetVcount();
        sceKernelDelayThread(4000);
        if (sceDisplayGetVcount() != a) bad++;
    }
    __atomic_store_n(&disp_own, bad == 0, __ATOMIC_RELEASE);
    rt_log("gpu: the pictures' vblanks counted by %s", bad ? "vitaGL (the display's counter is late)" : "the display callback (t42)");
}

void gpu_set_interval(int n)
{
    __atomic_store_n(&disp_n, n, __ATOMIC_RELEASE);
    eglSwapInterval(NULL, n > 1 && __atomic_load_n(&disp_own, __ATOMIC_ACQUIRE) ? 1 : n);
}

static void disp_cb(void *framebuf)
{
    (void)framebuf;
    uint32_t t = (uint32_t)sceKernelGetProcessTimeWide(), prev = __atomic_load_n(&disp_t, __ATOMIC_RELAXED);
    uint32_t nth = __atomic_load_n(&disp_done, __ATOMIC_RELAXED);
    if (nth) {
        __atomic_add_fetch(&disp_iv, t - prev, __ATOMIC_RELAXED);
        __atomic_add_fetch(&disp_iv_n, 1, __ATOMIC_RELAXED);
    }
    int busy = nth && (int32_t)(prev - __atomic_load_n(&swap_sub[nth % NSWAPVB], __ATOMIC_ACQUIRE)) > 0;
    __atomic_store_n(&disp_t, t, __ATOMIC_RELEASE);
    __atomic_add_fetch(&disp_done, 1, __ATOMIC_ACQ_REL);
    if (disp_rhythm(nth) && busy) __atomic_add_fetch(&late_pics, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&shown_pics, 1, __ATOMIC_RELEASE);
}

/* t48: the scale the frame buffers take at their next erase (gpu_auto.h). scale_hidden: the picture being
 * presented hides a change (t50: merge2's caller sets it) */
static GpuAuto scale_auto;
static int want_scale = 1, scale_hidden, scale_play;
static double list_dots;           /* the dots of the VDP1 lists' boxes, a running mean (the log) */
static unsigned scale_pics[2], scale_changes, scale_late;                /* per log: pictures presented at each scale */
static void scale_step(void)
{
    __atomic_exchange_n(&shown_pics, 0, __ATOMIC_ACQUIRE);
    unsigned late = __atomic_exchange_n(&late_pics, 0, __ATOMIC_RELAXED);
    scale_late += late;
    if (g_max < 2 || gpu_vdp1_exact || g_exact) return;
    if (!gpu_scale_auto) { want_scale = g_max; return; }
    want_scale = gpu_auto_step(&scale_auto, late, scale_hidden, scale_play || __atomic_load_n(&disp_n, __ATOMIC_RELAXED) > 1);
}

/* t50: whether picture mp hides a change of scale: black, faded to nearly black or white, or of another
 * size than the one before it */
static void scale_look(const MergeParams *mp, int on)
{
    static int pw, ph, pws;
    int lo = -256, hi = 256;
    if (mp->sp_coff == 1 || mp->sp_coff == 2)
        for (int i = 0; i < 3; i++) {
            int c = mp->coff[mp->sp_coff - 1][i];
            if (c > lo) lo = c;
            if (c < hi) hi = c;
        }
    else lo = hi = 0;
    scale_hidden = !on || lo <= -232 || hi >= 232 || mp->w != pw || mp->h != ph || mp->ws != pws;
    scale_play = mp->ws > 0;
    pw = mp->w;
    ph = mp->h;
    pws = mp->ws;
}

static void swap_buffers(void)
{
    uint32_t done0 = __atomic_load_n(&disp_done, __ATOMIC_ACQUIRE);
    uint64_t s0 = sceKernelGetProcessTimeWide();
    __atomic_store_n(&swap_vb[swaps % NSWAPVB], next_vb, __ATOMIC_RELEASE);
    next_vb = 0;
    __atomic_store_n(&swap_sub[swaps % NSWAPVB], (uint32_t)s0, __ATOMIC_RELEASE);
    vglSwapBuffers(GL_FALSE);
    uint64_t s1 = sceKernelGetProcessTimeWide();
    swaps++;
    uint32_t done1 = __atomic_load_n(&disp_done, __ATOMIC_ACQUIRE), td = __atomic_load_n(&disp_t, __ATOMIC_ACQUIRE);
    gpu_swap_us += s1 - s0;
    unsigned lag = (int)(swaps - done1) < 0 ? 0 : swaps - done1;
    sw.lag[lag > 3 ? 3 : lag]++;
    sw.total += s1 - s0;
    sw.n++;
    uint32_t into = td - (uint32_t)s0;                 /* the last finish, after the swap started? */
    if (done1 != done0 && into <= (uint32_t)(s1 - s0)) {
        sw.queue += into;
        sw.rest += (s1 - s0) - into;
        sw.nq++;
    } else {
        sw.rest += s1 - s0;
    }
    scale_step();
}

/* the picture on the screen, 4:3 in the middle of 960 x 544 as vita_main.c did with vita2d,
 * darkened to g_fade (black drawn over it, 1 - g_fade opaque); then the swap. The picture is
 * last.src: the merge target (merge_tex), the LO target (its w x h), pass HI drawn here (the
 * output dot of each screen dot is the one the copy of a merge target would sample: floor of the
 * same interpolated coordinate), or black. The screen outside the picture: two black bars
 * (gpu_screen_bars, the same edges as the picture's, so that each dot is drawn once), or a clear
 * of the whole screen first (gpu_screen_bars=0, and a black picture) */
static void show_screen(void)
{
    use_scale(last.scale);
    bind_target(0, 960, 544);
    /* a widescreen picture (vdp1.c vdp1_ws: 470 or 426 dots, 16:9) fills the screen */
    float sw_ = last.ws ? 960.0f : 544.0f * 4.0f / 3.0f, x0 = (960.0f - sw_) / 2.0f;
    float xl = x0 / 480.0f - 1.0f, xr = (x0 + sw_) / 480.0f - 1.0f;
    if (!gpu_screen_bars || g_fade <= 0.0f || last.src == SRC_BLACK) {
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
    } else {
        glUseProgram(p_fill);
        glUniform4f(u_fill_color, 0.0f, 0.0f, 0.0f, 1.0f);
        draw_rect(-1.0f, -1.0f, xl, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f);
        draw_rect(xr, -1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f);
    }
    if (g_fade > 0.0f && last.src != SRC_BLACK) {
        /* picture row 0 (texture row 0) at the top of the screen */
        if (last.src == SRC_HI) {
            mhi_pass(g_scale, xl, 1.0f, xr, -1.0f);
        } else {
            glUseProgram(p_copy);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, last.src == SRC_LO ? lo_tex : merge_tex);
            glUniform1i(u_copy_src, 0);
            if (last.src == SRC_LO) draw_rect(xl, 1.0f, xr, -1.0f, 0.0f, 0.0f, (float)last.w / GM_LO_W, (float)last.h / GM_LO_H);
            else draw_rect(xl, 1.0f, xr, -1.0f, 0.0f, 0.0f, 1.0f, 1.0f);
        }
        if (g_fade < 1.0f) {
            /* every other pass draws without blending (blend_off undoes the fast mode's) */
            glUseProgram(p_fill);
            glUniform4f(u_fill_color, 0.0f, 0.0f, 0.0f, 1.0f - g_fade);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            glEnable(GL_BLEND);
            draw_rect(-1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f);
            glDisable(GL_BLEND);
        }
    }
    swap_buffers();
    cur_fbo = ~0u;                                     /* the swap ends the screen's scene */
}

/* whether gpu_show_again can show the last picture as it was: not when merge_direct drew pass HI
 * straight into the screen and its frame buffer was erased or drawn into since (pass HI would read
 * what the next pictures drew there) */
int gpu_shown_intact(void)
{
    return !g_ready || !last.valid || last.src != SRC_HI || fb_writes[last.buf] == last.fbw;
}

void gpu_show_again(void)
{
    if (!g_ready || !last.valid) return;
    flush();
    if (!gpu_shown_intact()) {
        /* its frame buffer changed: the picture without its sprites (LO, kept until the next present) */
        static int said;
        if (!said++) rt_log("gpu: the last picture shown again without its sprites (merge_direct: its frame buffer was drawn into since)");
        last.src = SRC_LO;
    }
    show_screen();
}

float gpu_pic_ms_last;   /* t35: "the GPU finished a picture every" of the last log (vita_main.c's timed pictures) */
void gpu_log_timing(void)
{
    if (!g_ready || !gpu_timing) return;
    double n = sw.n ? (double)sw.n : 1.0;
    uint32_t iv = __atomic_exchange_n(&disp_iv, 0, __ATOMIC_RELAXED), ivn = __atomic_exchange_n(&disp_iv_n, 0, __ATOMIC_RELAXED);
    gpu_pic_ms_last = ivn ? (float)(iv / (ivn * 1e3)) : 0.0f;
    /* t29: the free memory only in the first two logs. vglMemFree walks vitaGL's heaps; the stops of
     * 100-270 ms every 250 pictures stayed in test 24 with the log written by its own thread (t28) */
    static int mem_asked;
    char mem[96];
    if (mem_asked < 2) {
        mem_asked++;
        uint64_t m0 = sceKernelGetProcessTimeWide();
        double vram = vglMemFree(VGL_MEM_VRAM) / 1048576.0, ram = vglMemFree(VGL_MEM_RAM) / 1048576.0;
        snprintf(mem, sizeof mem, "free memory: VRAM %.1f MB, RAM %.1f MB (asked in %.1f ms)", vram, ram,
                 (sceKernelGetProcessTimeWide() - m0) / 1e3);
    } else {
        snprintf(mem, sizeof mem, "free memory not asked again");
    }
    rt_log("gpu: %u swaps, %.2f ms each: waiting for the display queue (until the GPU finished a picture, in %u swaps) "
           "%.2f ms, the rest (end of scene, garbage collector) %.2f ms; pictures the GPU had not finished when a swap "
           "returned: 0 %u, 1 %u, 2 %u, 3 or more %u; the GPU finished a picture every %.2f ms; %s",
           sw.n, sw.total / n / 1e3, sw.nq, sw.queue / n / 1e3, sw.rest / n / 1e3, sw.lag[0], sw.lag[1], sw.lag[2],
           sw.lag[3], ivn ? iv / (ivn * 1e3) : 0.0, mem);
    memset(&sw, 0, sizeof sw);
    {
        unsigned h[6];
        for (int i = 0; i < 6; i++) h[i] = __atomic_exchange_n(&disp_hist[i], 0, __ATOMIC_RELAXED);
        rt_log("gpu: rhythm (t42): pictures on the screen for 1 vblank %u, 2 %u, 3 %u, 4 %u, 5 or more %u; never shown %u",
               h[1], h[2], h[3], h[4], h[5], h[0]);
        unsigned q[10];
        for (int i = 0; i < 10; i++) q[i] = __atomic_exchange_n(&lat_hist[i], 0, __ATOMIC_RELAXED);
        rt_log("gpu: latency (t43): vblanks from the game's VBlank to the screen: 1 %u, 2 %u, 3 %u, 4 %u, 5 %u, 6 %u, 7 %u, 8 %u, 9 or more %u",
               q[0] + q[1], q[2], q[3], q[4], q[5], q[6], q[7], q[8], q[9]);
    }
    unsigned ct = cls_cmds[0] + cls_cmds[1] + cls_cmds[2] + cls_cmds[3] + cls_cmds[4];
    if (ct)
        rt_log("gpu: VDP1 commands by program class (vdp1_spec=%d): any %.0f%%, textured %.0f%%, textured Gouraud %.0f%%, "
               "colour %.0f%%, colour Gouraud %.0f%%; without a discard (vdp1_nodiscard=%d, t31) %.0f%% of those of a class",
               gpu_vdp1_spec, 100.0 * cls_cmds[0] / ct, 100.0 * cls_cmds[1] / ct,
               100.0 * cls_cmds[2] / ct, 100.0 * cls_cmds[3] / ct, 100.0 * cls_cmds[4] / ct, gpu_vdp1_nd,
               nd_area_cmds ? 100.0 * nd_cmds / nd_area_cmds : 0.0);
    memset(cls_cmds, 0, sizeof cls_cmds);
    nd_cmds = nd_area_cmds = 0;
    if (g_max > 1) {
        rt_log("gpu: polygon scale (t50, scale_auto=%d, %s): %u pictures at scale 2, %u at 1, %u changes; %u late because of the GPU; "
               "now %d (given up in a scene %u times so far; lists of %.0f dots)", gpu_scale_auto, g_ms ? "multisampled" : "not multisampled",
               scale_pics[1], scale_pics[0], scale_changes, scale_late, want_scale, scale_auto.drops, list_dots);
    }
    if (plain_n)
        rt_log("gpu: merge (t53, merge_plain=%d): %u pictures with RGB sprites only, but for a box of %.1f%% of them; %u of them with a layer over the sprites", gpu_merge_plain, plain_n,
               100.0 * plain_area / plain_n, over_n);
    plain_n = over_n = 0;
    plain_area = 0.0;
    scale_pics[0] = scale_pics[1] = scale_changes = scale_late = 0;
}

/* measurement (once, gpu_time_scenes): a scene of each target size the renderer uses, on a
 * target of its own made for it: one with a single dot drawn (what a scene costs: GXM loads and
 * stores the colour surface per scene, or not), one filled (2-instruction fill program) */
void gpu_time_scenes(void)
{
    if (!g_ready) return;
    flush();
    use_scale(g_max);
    if (g_ms) {
        /* a multisampled frame buffer, one of the two (left filled with word 0, as it is at the start) */
        bind_words(fb_fbo[1][0]);
        uint64_t t0 = gpu_done_now();
        fill_words(0, 0, 1, 1, 0);
        uint64_t t1 = gpu_done_now();
        fill_words(0, 0, FBW, FBH, 0);
        uint64_t t2 = gpu_done_now();
        rt_log("gpu: a scene on a multisampled frame buffer (512 x 256 pixels, 1024 x 512 words): one pixel %.2f ms, all filled %.2f ms",
               (t1 - t0) / 1e3, (t2 - t1) / 1e3);
    }
    static const char *const what[5] = {"VDP1 frame buffer", "VDP2 layers (LAY)", "VDP2 planes (PL)", "merge", "screen size"};
    int sz[5][2] = {{tw_, th_}, {704, 1280}, {704, 512}, {352 * g_scale, 240 * g_scale}, {960, 544}};
    for (int i = 0; i < 5; i++) {
        GLuint t = make_tex(sz[i][0], sz[i][1], 0, NULL), f = make_fbo(t);
        cur_fbo = f;
        glViewport(0, 0, sz[i][0], sz[i][1]);
        glUseProgram(p_fill);
        glUniform4f(u_fill_color, 0.0f, 0.0f, 0.0f, 1.0f);
        uint64_t t0 = gpu_done_now();                   /* everything before drawn (this target bound) */
        draw_rect(-1.0f, -1.0f, -1.0f + 2.0f / sz[i][0], -1.0f + 2.0f / sz[i][1], 0.0f, 0.0f, 0.0f, 0.0f);
        uint64_t t1 = gpu_done_now();
        draw_rect(-1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f);
        uint64_t t2 = gpu_done_now();
        rt_log("gpu: a scene on a %d x %d target (%s): one dot %.2f ms, all filled %.2f ms (each with a glFinish)",
               sz[i][0], sz[i][1], what[i], (t1 - t0) / 1e3, (t2 - t1) / 1e3);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        cur_fbo = ~0u;
        glDeleteFramebuffers(1, &f);
        glDeleteTextures(1, &t);
    }
}

static void merge1(const MergeParams *mp, int on);
static void merge2(const MergeParams *mp, int on);

void gpu_present(int display_buf, const MergeParams *mp)
{
    if (!g_ready) return;
    flush();
    int w = mp->w, h = mp->h;
    if (w < 1) w = 1;
    if (w > 704) w = 704;
    if (h < 1) h = 1;
    if (h > 256) h = 256;
    /* the planes: drawn by the GPU (gpu_int_planes_texture since the last present) or the CPU's */
    GLuint planes = 0;
    int on = 0, cpu = 0, packed = 0;
    if (ext_planes) {
        planes = ext_planes;
        on = mp->display_on && ext_w == w && ext_h == h;
        packed = ext_packed;
    } else if (pset_cur >= 0) {
        planes = psets[pset_cur].tex;
        on = mp->display_on && psets[pset_cur].w == w && psets[pset_cur].h == h;
        cpu = 1;
    }
    ext_planes = 0;
    ext_packed = 0;
    if (mp->display_on && !on) {
        static int said;
        if (!said++) rt_log("gpu: present without planes of %d x %d, shown black", w, h);
    }

    /* the tables of this picture: a fresh set (the GPU may still read the last three) */
    tset_cur = (tset_cur + 1) % NSETS;
    TabSet *ts = &tsets[tset_cur];
    if (gpu_merge_table) {
        /* rows 0-7 of the colour table: the colour RAM as sprite dots read it (offset folded in) */
        if (on) memcpy(ts->pcol, mp->cram, CRAM_W * 4);
    } else {
        memcpy(ts->pc, mp->cram, CRAM_W * 4);
        /* per value i of a palette dot's priority bits / colour-calculation bits / a layer: R its
         * priority, G its sprite ratio, B layer i's ratio, A whether a palette dot of those priority
         * bits takes part in the sprite colour calculation (SPCTL's condition: 1 yes, 0 no, 2 when the
         * dot's MSB is set) */
        uint32_t par[8];
        for (int i = 0; i < 8; i++) {
            uint32_t ccok = mp->sp_cc_cond == 3 ? 2u : (uint32_t)vdp2_sprite_cc(mp->sp_cc_cond, mp->sp_cc_num, mp->sp_prio[i] & 7, 0);
            par[i] = (uint32_t)(mp->sp_prio[i] & 7) | (uint32_t)(mp->sp_ratio[i] & 31) << 8 |
                     (uint32_t)(i < 6 ? mp->layer_ratio[i] & 31 : 0) << 16 | ccok << 24;
        }
        memcpy(ts->pp, par, sizeof par);
    }
    if (on && cpu) {
        PlaneSet *s = &psets[pset_cur];
        if (s->mem) {
            for (int y = 0; y < h; y++) {
                memcpy(s->mem + (size_t)y * PL_W, s->p1 + (size_t)y * w, (size_t)w * 4);
                memcpy(s->mem + (size_t)(256 + y) * PL_W, s->p2 + (size_t)y * w, (size_t)w * 4);
            }
        } else {
            glBindTexture(GL_TEXTURE_2D, s->tex);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, s->p1);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 256, w, h, GL_RGBA, GL_UNSIGNED_BYTE, s->p2);
        }
    }

    last.valid = 1;
    last.buf = display_buf & 1;
    last.scale = buf_scale[last.buf];
    use_scale(last.scale);
    scale_pics[last.scale - 1]++;
    if (ms_watch && last.scale == 2 && !--ms_watch) gpu_msaa_watch(0);     /* they are drawn: gpu_msaa.h */
    last.fbw = fb_writes[last.buf];
    last.w = w;
    last.h = h;
    last.ws = mp->ws;
    last.planes = planes;
    last.packed = packed;
    if (packed) last.pk = ext_pk;
    last.tset = tset_cur;
    scale_look(mp, on);
    if (gpu_merge_table) merge2(mp, on);
    else merge1(mp, on);

    /* the picture on the screen */
    show_screen();
    g_present++;

    /* the scenes since the last present: the frame-buffer draws, erases and copies of the lists
     * drawn since (those of skipped pictures included), the merge and the screen */
    st.sum_scenes += st.scenes;
    st.sum_copies += st.copies;
    st.sum_draws += st.draws;
    st.sum_blend += st.blend_draws;
    if (st.scenes > st.worst_scenes) st.worst_scenes = st.scenes;
    if (st.copies > st.worst_copies) st.worst_copies = st.copies;
    st.scenes = st.copies = st.draws = st.blend_draws = 0;
    if ((g_present - AGE) % STAT_EVERY == 0) {
        rt_log("gpu: %d pictures: %.2f scenes per picture (worst %u), %.2f destination copies (worst %u), %.1f draw calls (%.1f blended)",
               STAT_EVERY, st.sum_scenes / (double)STAT_EVERY, st.worst_scenes, st.sum_copies / (double)STAT_EVERY,
               st.worst_copies, st.sum_draws / (double)STAT_EVERY, st.sum_blend / (double)STAT_EVERY);
        st.sum_scenes = st.sum_copies = st.sum_draws = st.sum_blend = st.worst_scenes = st.worst_copies = 0;
        if (gpu_merge_table)
            rt_log("gpu: merge of %d pictures: %u without pass HI (no sprite), %u with pass HI drawn into the screen, %u in one pass, "
                   "word table built %u times (%.2f ms each), %u waits for the GPU", STAT_EVERY, mst.skipped, mst.direct, mst.one, mst.lut_builds,
                   mst.lut_builds ? mst.lut_us / (mst.lut_builds * 1e3) : 0.0, mst.lut_waits);
        memset(&mst, 0, sizeof mst);
    }
}

int gpu_int_merge_hide(int buf, const MergeParams *mp, GLuint *fb, GLuint *lut, float hs[4])
{
    if (!g_ready || !gpu_merge_table || !p_mhi || !mp->display_on) return 0;
    int l = merge_lut(mp), sc = buf_scale[buf & 1];
    lut_used[l] = g_present;
    *fb = fb_tex[sc - 1][buf & 1];
    *lut = lut_tex[l];
    float geo[4], c4[4], l0[4], l1[4];
    gm_uniforms(mp, sc, sc, geo, c4, l0, l1);
    hs[0] = (float)sc;
    hs[1] = geo[2];
    hs[2] = geo[3];
    hs[3] = 0.0f;
    return 1;
}

/* the two-pass merge (merge_table=1, gpu_merge.h) of the picture set up in last: pass LO, then
 * pass HI into the merge target, or nothing more (shown by show_screen: pass HI drawn into the
 * screen, or LO itself when the frame buffer reads only word 0) */
static void merge2(const MergeParams *mp, int on)
{
    last.on = on;
    last.src = SRC_BLACK;
    if (!on) {
        time_merge = 0;
        return;
    }
    last.lut = merge_lut(mp);
    lut_used[last.lut] = g_present;
    float c4[4], l0[4], l1[4];
    gm_uniforms(mp, g_scale, g_scale, last.geo_s, last.mcoff, last.lw0, last.lw1);
    gm_uniforms(mp, 1, g_scale, last.geo_1, c4, l0, l1);
    last.rgb = gm_rgb_top(mp);
    last.plain = last.packed && gm_plain(mp, last.pk.spr_pmax);
    int ov1 = !last.plain && last.packed && g_scale == 1 && gm_over(mp, last.pk.spr_pmax, last.pk.spr_p2);
    last.plain |= ov1;
    last.over = !last.plain && last.packed && g_scale == 2 && gpu_merge_plain && mho.p && gm_over(mp, last.pk.spr_pmax, last.pk.spr_p2);
    last.ov = (float)(mp->rgb_sprite_prio & 7);
    last.plain |= last.over;
    {
        const GpuFbZero *z = &fbpal[last.buf];
        int *p = last.pal;
        p[0] = z->x1 > 0 ? z->x1 : 0;
        p[1] = z->y1 > 0 ? z->y1 : 0;
        p[2] = z->x2 < last.w ? z->x2 : last.w;
        p[3] = z->y2 < last.h ? z->y2 : last.h;
        if (!z->dirty || p[0] >= p[2] || p[1] >= p[3]) p[0] = p[2] = p[1] = p[3] = 0;
        long area = (long)(p[2] - p[0]) * (p[3] - p[1]), all = (long)last.w * last.h;
        if (area * 10 > all * 8) last.plain = 0;
        if (last.plain) plain_n++, plain_area += (double)area / all;
    }
    last.nospr = gpu_merge_skip && gpu_fbz_empty(&fbz[last.buf], last.w, last.h);
    if (last.over && (!last.plain || last.nospr)) last.over = last.plain = 0;     /* pass OV is not drawn */
    last.shrt = last.plain && g_scale == 1 && gpu_merge_plain && mos[ov1].p ? 1 + ov1 : 0;
    if (ov1) last.plain = 0;                          /* mhi_pass's pass OV: scale 2 alone */
    over_n += last.over || (ov1 && last.shrt);
    int ow = last.w * g_scale, oh = last.h * g_scale;
    /* the timed picture (gpu_timing) is drawn into the merge target, pass HI included */
    int direct = gpu_merge_direct && !g_filter && g_scale == 2 && !time_merge;
    uint64_t tm0 = sceKernelGetProcessTimeWide(), tm1 = 0;
    last.one = 0;
    if (gpu_merge_one && p_mone && last.packed && g_scale == 1 && !last.nospr && !direct) {
        /* both passes in one (merge_one) into the merge target */
        mst.one++;
        last.one = 1;
        ensure_target(&merge_tex, &merge_fbo, &merge_w, &merge_h, ow, oh, g_filter);
        bind_target(merge_fbo, ow, oh);
        int mh = mhide_pass(ow, oh);                  /* t28: the dots sprites cover first (vdp2_hide) */
        mone_pass(mh ? 0 : last.shrt);
        if (mh) mhide_end();
        last.src = SRC_MERGE;
        if (time_merge) {
            /* timed: then (after vdp2_hide's) the merge of every dot, then the two passes, into the same
             * target (the same dots), for comparison */
            time_merge = 0;
            tm1 = gpu_done_now();
            uint64_t tmf = tm1;
            if (mh) {
                bind_target(merge_fbo, ow, oh);
                mone_pass(0);
                tmf = gpu_done_now();
            } else if (last.shrt) {
                bind_target(merge_fbo, ow, oh);
                mone_pass(0);
                tmf = gpu_done_now();
                rt_log("gpu: merge of that picture by the short program (t53, %s): %.2f ms; by the general one %.2f ms",
                       last.shrt == 2 ? "under a layer" : "sprites on top", (tm1 - tm0) / 1e3, (tmf - tm1) / 1e3);
            }
            mlo_pass();
            uint64_t tm2 = gpu_done_now();
            bind_target(merge_fbo, ow, oh);
            mhi_pass(g_scale, -1.0f, -1.0f, 1.0f, 1.0f);
            uint64_t tm3 = gpu_done_now();
            if (mhp.p && last.plain) {
                bind_target(merge_fbo, ow, oh);
                hi_way = 2;
                mhi_pass(g_scale, -1.0f, -1.0f, 1.0f, 1.0f);
                hi_way = 0;
                rt_log("gpu: pass HI of that picture with merge_plain=1: %.2f ms", (gpu_done_now() - tm3) / 1e3);
            }
            char full[96] = "";
            if (mh) snprintf(full, sizeof full, " with the dots sprites cover skipped (vdp2_hide); every dot: %.2f ms", (tmf - tm1) / 1e3);
            rt_log("gpu: merge of that picture in one pass (%d x %d): %.2f ms%s; the two passes: LO %.2f ms, HI %.2f ms", ow, oh,
                   (tm1 - tm0) / 1e3, full, (tm2 - tmf) / 1e3, (tm3 - tm2) / 1e3);
        }
        return;
    }
    mlo_pass();
    ov_ms = 0.0;
    if (last.over) {
        uint64_t to = time_merge ? gpu_done_now() : 0;
        mov_pass();
        if (time_merge) ov_ms = (gpu_done_now() - to) / 1e3;
    }
    if (time_merge) tm1 = gpu_done_now();
    if (last.nospr) {
        mst.skipped++;
        if (g_filter) {
            /* the screen filters the merge target as before: LO copied into it (each dot g_scale x g_scale) */
            ensure_target(&merge_tex, &merge_fbo, &merge_w, &merge_h, ow, oh, g_filter);
            bind_target(merge_fbo, ow, oh);
            lo_copy();
            last.src = SRC_MERGE;
        } else {
            last.src = SRC_LO;
        }
    } else if (direct) {
        mst.direct++;
        last.src = SRC_HI;
    } else {
        ensure_target(&merge_tex, &merge_fbo, &merge_w, &merge_h, ow, oh, g_filter);
        bind_target(merge_fbo, ow, oh);
        mhi_pass(g_scale, -1.0f, -1.0f, 1.0f, 1.0f);
        last.src = SRC_MERGE;
    }
    if (time_merge) {
        time_merge = 0;
        uint64_t tm2 = last.src == SRC_LO ? tm1 : gpu_done_now();
        char gen[280] = "";
        if (!last.nospr && g_scale == 2 && mhr.p && last.packed) {
            /* t48: then with and without the short way for RGB sprite dots, into the same target (the same dots) */
            hi_way = 1;
            mhi_pass(g_scale, -1.0f, -1.0f, 1.0f, 1.0f);
            uint64_t tm3 = gpu_done_now();
            hi_way = -1;
            mhi_pass(g_scale, -1.0f, -1.0f, 1.0f, 1.0f);
            uint64_t tm4 = gpu_done_now();
            hi_way = 2;
            mhi_pass(g_scale, -1.0f, -1.0f, 1.0f, 1.0f);
            hi_way = 0;
            snprintf(gen, sizeof gen, "; again, merge_rgb=1%s %.2f ms, merge_rgb=0 %.2f ms, merge_plain=1%s %.2f ms", last.rgb > 0.0f ? "" : " (not for this picture)",
                     (tm3 - tm2) / 1e3, (tm4 - tm3) / 1e3, last.plain ? "" : " (not for this picture)", (gpu_done_now() - tm4) / 1e3);
        }
        if (ov_ms > 0.0) snprintf(gen + strlen(gen), sizeof gen - strlen(gen), "; of pass LO, the layer over the sprites %.2f ms", ov_ms);
        rt_log("gpu: merge of that picture: pass LO (%d x %d) %.2f ms, %s (%d x %d) %.2f ms%s", last.w, last.h, (tm1 - tm0) / 1e3,
               last.nospr ? "no sprite: no pass HI, the copy of LO" : "pass HI", ow, oh, (tm2 - tm1) / 1e3, gen);
    }
}

/* today's merge (merge_table=0): fs_merge into the merge target */
static void merge1(const MergeParams *mp, int on)
{
    GLuint planes = last.planes;
    int w = last.w, h = last.h;
    /* types 7-15 decode as type 7, like vdp2_render.c's default case */
    const uint8_t *L = sp_layout[mp->sptype < 0 ? 0 : mp->sptype > 7 ? 7 : mp->sptype];
    last.src = SRC_MERGE;
    last.dec[0] = (float)(1 << L[0]); last.dec[1] = (float)(1 << L[1]);
    last.dec[2] = (float)(1 << L[2]); last.dec[3] = (float)(1 << L[3]);
    last.dec2[0] = (float)(1 << L[4]); last.dec2[1] = mp->spclmd ? 1.0f : 0.0f;
    last.dec2[2] = (float)(mp->rgb_sprite_prio & 7); last.dec2[3] = on ? 1.0f : 0.0f;
    last.cc[0] = mp->sp_cc_en ? 1.0f : 0.0f; last.cc[1] = mp->add_mode ? 1.0f : 0.0f;
    last.cc[2] = (mp->sp_coff == 1 || mp->sp_coff == 2) ? 1.0f : 0.0f;
    /* RGB dots: their priority is PRISA's first, and their MSB is set */
    last.cc[3] = vdp2_sprite_cc(mp->sp_cc_cond, mp->sp_cc_num, mp->rgb_sprite_prio & 7, 0x8000) ? 1.0f : 0.0f;
    for (int k = 0; k < 3; k++) last.coff[k] = last.cc[2] > 0.5f ? (float)mp->coff[mp->sp_coff - 1][k] : 0.0f;
    last.coff[3] = 0.0f;
    if (!planes) {
        /* no planes at all yet: the shader only draws black (display flag 0), any texture will do */
        uint32_t *p1, *p2;
        gpu_planes(w, h, &p1, &p2);
        last.planes = psets[pset_cur].tex;
    }

    /* merge, at the scale of the frame buffers */
    ensure_target(&merge_tex, &merge_fbo, &merge_w, &merge_h, w * g_scale, h * g_scale, g_filter);
    bind_target(merge_fbo, w * g_scale, h * g_scale);
    uint64_t tm0 = sceKernelGetProcessTimeWide();
    merge_pass(g_scale);
    if (time_merge) {
        uint32_t px;
        time_merge = 0;
        glFinish();
        glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, &px);
        rt_log("gpu: merge of that picture (%d x %d): %.2f ms", w * g_scale, h * g_scale,
               (sceKernelGetProcessTimeWide() - tm0) / 1e3);
    }
}

int gpu_read_picture(uint32_t *out, int *w, int *h)
{
    if (!g_ready || !last.valid) return 0;
    flush();
    use_scale(last.scale);
    if (gpu_merge_table && !last.on) {               /* display off (or no planes): black */
        for (int i = 0; i < last.w * last.h; i++) out[i] = 0xFF000000u;
        *w = last.w;
        *h = last.h;
        return 1;
    }
    ensure_target(&read_tex, &read_fbo, &read_w, &read_h, last.w, last.h, 0);
    bind_target(read_fbo, last.w, last.h);
    /* what the screen shows, at the picture's resolution: LO (no sprite), or pass HI at os = 1 */
    if (!gpu_merge_table) merge_pass(1);
    else if (last.nospr) lo_copy();
    else if (last.one) mone_pass(last.shrt);               /* the LO target does not hold this picture */
    else mhi_pass(1, -1.0f, -1.0f, 1.0f, 1.0f);
    glFinish();
    glReadPixels(0, 0, last.w, last.h, GL_RGBA, GL_UNSIGNED_BYTE, out);
    for (int i = 0; i < last.w * last.h; i++) out[i] |= 0xFF000000u;
    *w = last.w;
    *h = last.h;
    return 1;
}

int gpu_read_fb(int buf, uint8_t *out)
{
    if (!g_ready) return 0;
    flush();
    use_scale(buf_scale[buf & 1]);
    bind_words(fb_fbo[g_scale - 1][buf & 1]);
    glFinish();
    uint32_t *px = malloc((size_t)tw_ * th_ * 4);
    if (!px) return 0;
    glReadPixels(0, 0, tw_, th_, GL_RGBA, GL_UNSIGNED_BYTE, px);
    for (int y = 0; y < FBH; y++)
        for (int x = 0; x < FBW; x++) {
            uint32_t v = px[(size_t)y * g_scale * tw_ + (size_t)x * g_scale];   /* top-left sub-pixel */
            /* R G B A in memory order: the channels are byte / 8, the MSB alpha >= 64 */
            uint16_t w = (uint16_t)(((v >> 3) & 31) | ((v >> 11) & 31) << 5 | ((v >> 19) & 31) << 10 |
                                    ((v >> 24) >= 64 ? 0x8000 : 0));
            out[(y * FBW + x) * 2] = (uint8_t)(w >> 8);                         /* big-endian word */
            out[(y * FBW + x) * 2 + 1] = (uint8_t)w;
        }
    free(px);
    return 1;
}

/* ---- VDP1 entry points ------------------------------------------------------------------------- */
/* channel c (0..31) of a word as the byte gpu_shaders.h stores, as a colour for the fill / clear
 * (+0.25: the same byte whether the conversion rounds or truncates) */
static float enc_chan(int c) { return (8.0f * (float)c + GPU_ENC_O + 0.25f) / 255.0f; }
static float enc_msb(int m) { return ((m ? GPU_ENC_A : 0) + 0.25f) / 255.0f; }

void gpu_erase(int buf, int x1, int y1, int x2, int y2, uint16_t word)
{
    if (!g_ready) return;
    flush();
    if (x1 < 0) x1 = 0;
    if (y1 < 0) y1 = 0;
    if (x2 > FBW) x2 = FBW;
    if (y2 > FBH) y2 = FBH;
    if (x1 >= x2 || y1 >= y2) return;
    cur_buf = buf & 1;
    fb_writes[cur_buf]++;
    const GpuFbZero *z = &fbz[cur_buf];
    if (buf_scale[cur_buf] != want_scale && (!z->dirty || (x1 <= z->x1 && y1 <= z->y1 && x2 >= z->x2 && y2 >= z->y2))) {
        /* t48: nothing but word 0 stays in the buffer outside this erase: it takes the target of the
         * scale wanted now, word 0 all over first */
        use_scale(buf_scale[cur_buf] = want_scale);
        scale_changes++;
        bind_words(fb_fbo[g_scale - 1][cur_buf]);
        if (x1 > 0 || y1 > 0 || x2 < FBW || y2 < FBH) fill_words(0, 0, FBW, FBH, 0);
    }
    use_scale(buf_scale[cur_buf]);
    gpu_fbz_erase(&fbpal[cur_buf], x1, y1, x2, y2, word & 0x8000 ? 0 : word);
    gpu_fbz_erase(&fbz[cur_buf], x1, y1, x2, y2, word);   /* where other words than 0 may be (the merge's no-sprite variant) */
    bind_words(fb_fbo[g_scale - 1][cur_buf]);
    fill_words(x1, y1, x2, y2, word);
}

static int time_list;              /* gpu_time_next_list: the next list is timed */
int gpu_time_brief;                /* t36: that list without the 7 scratch draws (vita_main.c's later timed pictures) */

void gpu_time_next_list(void) { time_list = 1; }

void gpu_draw_list(const Vdp1List *l)
{
    if (!g_ready) return;
    flush();
    int timed = time_list;
    uint64_t tq = 0;
    if (timed) {                                       /* the GPU's queue drained first */
        time_list = 0;
        glFinish();
        tq = sceKernelGetProcessTimeWide();
        area_on = 1;
        area_dots[0] = area_dots[1] = 0.0;
    }
    uint64_t t0 = sceKernelGetProcessTimeWide(), draw0 = gpu_list_stats.draw_us, tex_us = 0;
    if (flat_run) {
        bind_words(flat_fbos[g_scale - 1]);            /* the timing draws (p_flat): a scratch target */
    } else {
        cur_buf = l->buf & 1;
        use_scale(buf_scale[cur_buf]);
        fb_writes[cur_buf]++;
        {   /* where the buffer may now hold other words than 0 (the merge's no-sprite variant) */
            GpuFbZero *z = &fbz[cur_buf];
            if (!z->dirty || z->x1 > 0 || z->y1 > 0 || z->x2 < FBW || z->y2 < FBH) gpu_fbz_draw(z, l);
        }
        bind_words(fb_fbo[g_scale - 1][cur_buf]);
    }
    tex_gen++;                                         /* the list's texel indices are its own */
    int atlas_touched = 0;
    if (l->ncmd > plan_cap) {
        GpuPlanCmd *np = realloc(plan, sizeof *plan * (size_t)l->ncmd);
        if (np) plan = np;
        uint8_t *na = np ? realloc(plan_aff, (size_t)l->ncmd) : NULL;
        if (na) plan_aff = na;
        if (!np || !na) { rt_log("gpu: no memory for the plan of a list of %d commands", l->ncmd); return; }
        plan_cap = l->ncmd;
    }
    int fast = !gpu_vdp1_exact && !g_exact;
    int enc = fast && gpu_vdp1_affine;                 /* texels written pre-encoded (gf_enc_texel) */
    gpu_plan_cmds(l, plan, !fast);                     /* fast: no copies, blend states */
    if (enc) gf_affine_runs(l, plan, shade_scale(), plan_aff);   /* which commands the affine program draws */
    if (g_max > 1 && !flat_run) {                      /* scale_auto: how large the lists are */
        double a = 0.0;
        for (int i = 0; i < l->ncmd; i++)
            if (plan[i].draw) a += (double)(plan[i].box.x1 - plan[i].box.x0) * (plan[i].box.y1 - plan[i].box.y0);
        list_dots += (a - list_dots) * 0.125;
    }
    uint64_t t1 = sceKernelGetProcessTimeWide();
    for (int i = 0; i < l->ncmd; i++) {
        const Vdp1Cmd *c = &l->cmd[i];
        int ax = 0, ay = 0, opq = 0;                   /* opq: bit 0 the texture has no transparent texel (t31), bit 1 it has palette words (t50) */
        if (plan[i].copy) {                            /* exact mode: the commands so far first, then the copy */
            flush();
            copy_dst(&plan[i].rect);
        }
        if (!plan[i].draw) continue;
        if (c->kind == VDP1_QUAD) {
            int w = c->tw, h = c->th;
            if (w < 1 || h < 1 || w > ATLAS_W || h > ATLAS_H || (uint64_t)c->tex + (uint64_t)w * h > (uint64_t)l->cap_tex) continue;
            /* the same texels again (same start, same size; in fast mode the same flips, the
             * texels being stored flipped): the rectangle already packed */
            unsigned fl = fast ? (unsigned)(c->flip & 3) : 0;
            unsigned slot = (c->tex * 2654435761u ^ (unsigned)(w << 8 | h) ^ fl * 0x9E3779B9u) % TEX_HASH;
            int found = 0;
            for (unsigned probe = 0; probe < 8; probe++) {
                unsigned k = (slot + probe) % TEX_HASH;
                if (tex_hash[k].gen != tex_gen) break;
                if (tex_hash[k].tex == c->tex && tex_hash[k].w == w && tex_hash[k].h == h && tex_hash[k].fl == fl) {
                    ax = tex_hash[k].x;
                    ay = tex_hash[k].y;
                    opq = tex_hash[k].op;
                    found = 1;
                    break;
                }
            }
            /* the same texels in an earlier list, still in the current atlas: drawn from there */
            uint32_t h1 = 0, h2 = 0;
            unsigned cslot = 0;
            if (!found && gpu_tex_cache) {                 /* t43: not timed any more (two system calls per texture) */
                const uint32_t *src = l->texels + c->tex;
                /* the content hash vdp1.c stored after the texels (gpu_iface.h), or worked out here */
                if ((uint64_t)c->tex + (uint64_t)w * h + VDP1_TEX_HASH_WORDS <= (uint64_t)l->cap_tex) {
                    h1 = src[w * h];
                    h2 = src[w * h + 1];
                } else {
                    vdp1_tex_hash(src, w, h, &h1, &h2);
                }
                cslot = (h1 ^ (h2 * 31u) ^ (unsigned)(w << 9 | h << 1) ^ fl) % TCACHE;
                for (unsigned probe = 0; probe < 8 && atlas_live; probe++) {
                    unsigned k = (cslot + probe) % TCACHE;
                    if (tcache[k].agen != atlas_gen) break;
                    if (tcache[k].h1 == h1 && tcache[k].h2 == h2 && tcache[k].w == w && tcache[k].h == h && tcache[k].fl == fl) {
                        ax = tcache[k].x;
                        ay = tcache[k].y;
                        opq = tcache[k].op;
                        found = 1;
                        gpu_list_stats.tex_reused += (uint64_t)w * (uint64_t)h;
                        break;
                    }
                }
                if (found) {
                    for (unsigned q = 0; q < 8; q++) {         /* the list's own index too */
                        unsigned k = (slot + q) % TEX_HASH;
                        if (tex_hash[k].gen != tex_gen) {
                            tex_hash[k].gen = tex_gen;
                            tex_hash[k].tex = c->tex;
                            tex_hash[k].w = (uint16_t)w;
                            tex_hash[k].h = (uint16_t)h;
                            tex_hash[k].x = (int16_t)ax;
                            tex_hash[k].y = (int16_t)ay;
                            tex_hash[k].fl = (uint8_t)fl;
                            tex_hash[k].op = (uint8_t)opq;
                            break;
                        }
                    }
                }
            }
            if (!found) {
                uint64_t c0 = sceKernelGetProcessTimeWide(), d0 = gpu_list_stats.draw_us;
                if (!atlas_live || !pack(w, h, &ax, &ay)) {
                    flush();                           /* the batch so far reads the old atlas */
                    next_atlas();
                    pack(w, h, &ax, &ay);                  /* fits: w, h <= the atlas size */
                }
                if (!atlas_touched) {                  /* read by this list: not rewritten for AGE presents */
                    atlas_touched = 1;
                    atlas_used[atlas_cur] = g_present;
                }
                gpu_list_stats.texels += (uint64_t)w * (uint64_t)h;
                uint32_t *dst = atlas_mem[atlas_cur] + (size_t)ay * ATLAS_W + ax;
                const uint32_t *src = l->texels + c->tex;
                uint32_t all = enc ? 1u : 0u;          /* the AND of the rows' enc_row: no transparent texel */
                if (atlas_swz) {
                    /* swizzled: 8 rows at a time into a cached band, then each 8 x 8 block of them
                     * in its order, one write per block (ax, ay multiples of 8, the blocks the
                     * packer gave whole: the dots past w, h are never read) */
                    static uint32_t band[8][ATLAS_W] __attribute__((aligned(16)));
                    const int wb = (w + 7) & ~7;           /* t43: whole blocks: zeros past w and h */
                    for (int r0 = 0; r0 < h; r0 += 8) {
                        int nr = h - r0 < 8 ? h - r0 : 8;
                        for (int k = 0; k < nr; k++) {
                            const uint32_t *sr = src + (size_t)((fl & 2) ? h - 1 - (r0 + k) : r0 + k) * w;
                            if (enc) all &= enc_row(band[k], sr, w, fl & 1);
                            else if (fl & 1) for (int q = 0; q < w; q++) band[k][q] = sr[w - 1 - q];
                            else memcpy(band[k], sr, (size_t)w * 4);
                            for (int q = w; q < wb; q++) band[k][q] = 0u;
                        }
                        for (int k = nr; k < 8; k++) memset(band[k], 0, (size_t)wb * 4);
                        for (int b = 0; b < wb >> 3; b++)
                            tex_swz_block(atlas_mem[atlas_cur] + ((size_t)tex_swz((uint32_t)((ax >> 3) + b), (uint32_t)((ay + r0) >> 3)) << 6),
                                          band[0] + b * 8, ATLAS_W);
                    }
                }
                for (int r = 0; r < h && !atlas_swz; r++) {
                    const uint32_t *sr = src + (size_t)((fl & 2) ? h - 1 - r : r) * w;
                    /* reversed or encoded in a cached row first: the atlas memory is not cached */
                    static uint32_t row[ATLAS_W];
                    if (enc) {
                        all &= enc_row(row, sr, w, fl & 1);
                        sr = row;
                    } else if (fl & 1) {
                        for (int q = 0; q < w; q++) row[q] = sr[w - 1 - q];
                        sr = row;
                    }
                    memcpy(dst + (size_t)r * ATLAS_W, sr, (size_t)w * 4);
                }
                int pal = 0;                           /* t50: a drawn texel without the MSB */
                for (int q = 0; q < w * h && !pal; q++) pal = (src[q] & 0x18000u) == 0x10000u;
                opq = (int)all | pal << 1;
                for (unsigned q = 0; q < 8; q++) {
                    unsigned k = (slot + q) % TEX_HASH;
                    if (tex_hash[k].gen != tex_gen) {
                        tex_hash[k].gen = tex_gen;
                        tex_hash[k].tex = c->tex;
                        tex_hash[k].w = (uint16_t)w;
                        tex_hash[k].h = (uint16_t)h;
                        tex_hash[k].x = (int16_t)ax;
                        tex_hash[k].y = (int16_t)ay;
                        tex_hash[k].fl = (uint8_t)fl;
                        tex_hash[k].op = (uint8_t)opq;
                        break;
                    }
                }
                if (gpu_tex_cache) {                   /* kept for the lists to come (a full run of probes: the oldest place) */
                    unsigned k = cslot, best = cslot;
                    for (unsigned q = 0; q < 8; q++, k = (cslot + q) % TCACHE) {
                        if (tcache[k].agen != atlas_gen) { best = k; break; }
                    }
                    tcache[best].agen = atlas_gen;
                    tcache[best].h1 = h1;
                    tcache[best].h2 = h2;
                    tcache[best].w = (uint16_t)w;
                    tcache[best].h = (uint16_t)h;
                    tcache[best].x = (int16_t)ax;
                    tcache[best].y = (int16_t)ay;
                    tcache[best].fl = (uint8_t)fl;
                    tcache[best].op = (uint8_t)opq;
                }
                /* a flush above is a draw: counted there, not here */
                tex_us += (sceKernelGetProcessTimeWide() - c0) - (gpu_list_stats.draw_us - d0);
            } else if (!atlas_touched) {
                atlas_touched = 1;
                atlas_used[atlas_cur] = g_present;
            }
        }
        if (!flat_run && plan[i].blend != GPU_BLEND_MON && plan[i].blend != GPU_BLEND_SHADOW &&
            (c->kind == VDP1_QUAD ? opq & 2 : !(c->colr & 0x8000)))
            gpu_fbz_add(&fbpal[cur_buf], plan[i].box.x0, plan[i].box.y0, plan[i].box.x1, plan[i].box.y1);
        if (fast) add_cmd_fast(c, &plan[i], ax, ay, enc && plan_aff[i] && (!flat_run || flat_run >= 6), opq & 1);
        else add_cmd(c, &plan[i], ax, ay);
    }
    flush();
    uint64_t t2 = sceKernelGetProcessTimeWide();
    if (timed) {
        /* the scene ends in glFinish: the GPU starts on the list there */
        uint64_t t3 = gpu_done_now();
        int nq = 0, na = 0;
        for (int i = 0; i < l->ncmd; i++) {
            if (!plan[i].draw) continue;
            nq++;
            na += enc && plan_aff[i];
        }
        if (flat_run) {
            static const char *const what[9] = {"", "the coverage test and a constant colour", "a constant colour",
                                                "the general program (as drawn)", "the general program without its texel read",
                                                "the general program, the atlas read in the other layout (garbage texels)",
                                                "the general and affine programs, no classes (as drawn until t24)",
                                                "the programs by class (as drawn) without their discards", "the programs by class (as drawn)"};
            rt_log("gpu: the same list into a scratch target%s%s, with %s: GPU %.2f ms", g_max < 2 ? "" : multisampled() ?
                   " (scale 2, multisampled)" : g_scale == 2 ? " (scale 2)" : " (scale 1)", flat_run < 6 ? ", every command by the general layout" : "",
                   what[flat_run], (t3 - t2) / 1e3);
        }
        else
            rt_log("gpu: one VDP1 list (%d commands drawn, %d by the affine program, buffer %d, %s mode): GPU %.2f ms after "
                   "%.2f ms of CPU set-up; polygons over %.0f dots (%.0f affine) at scale %d%s", nq, na, cur_buf, fast ? "fast" : "exact",
                   (t3 - t2) / 1e3, (t2 - tq) / 1e3, area_dots[0] + area_dots[1], area_dots[1], g_scale, multisampled() ? " (multisampled)" : "");
        area_on = 0;
    }
    if (flat_run) return;                              /* not counted */
    if (timed && fast && p_flat[0] && p_flat[1] && !gpu_time_brief) {
        /* t48, with polygon_scale=2: again without its discards, then the same list at the other scale */
        static const int order_1[7] = {7, 6, 3, 5, 4, 1, 2}, order_2[2] = {7, 8};
        int two = g_max > 1, sc = g_scale;
        for (int n = 0; n < (two ? 2 : 7); n++) {
            int f = two ? order_2[n] : order_1[n];
            if (f == 8) use_scale(3 - sc);
            if (!flat_texs[g_scale - 1]) {
                uint32_t *mem = NULL;
                GLuint t = make_tex(tw_, th_, 0, &mem);
                flat_texs[g_scale - 1] = t;
                flat_fbos[g_scale - 1] = make_fbo(t);
                cur_fbo = flat_fbos[g_scale - 1];
                if (multisampled()) gpu_msaa_add(flat_fbos[1], mem);
            }
            if ((f == 4 && !p_nofetch) || (f == 5 && (!atlas_swz || atlas_cur < 0)) || ((f >= 3) && !gpu_vdp1_affine) ||
                (f == 6 && !gpu_vdp1_spec) || (f == 7 && (!gpu_vdp1_spec || !fpns[g_scale - 1][FP_ENC_S + 1].p))) continue;
            int at = atlas_cur;
            if (f == 5) tex_layout(atlas_tex[at], 0);
            flat_run = f;
            time_list = 1;
            gpu_draw_list(l);
            if (f == 5) tex_layout(atlas_tex[at], 1);     /* the draws are done (the timing waited for them) */
        }
        flat_run = 0;
        use_scale(sc);
        bind_words(fb_fbo[g_scale - 1][cur_buf]);
    }
    gpu_list_stats.lists++;
    gpu_list_stats.cmds += (unsigned)l->ncmd;
    gpu_list_stats.plan_us += t1 - t0;
    gpu_list_stats.tex_us += tex_us;
    gpu_list_stats.setup_us += (t2 - t1) - tex_us - (gpu_list_stats.draw_us - draw0);
}

/* the exact mode's destination copy, made when the exact mode is first used (the fast mode never
 * reads the target: no 2 MB copy then) */
static void ensure_dst(void)
{
    if (dst_tex) return;
    dst_tex = make_tex(tw_, th_, 0, NULL);
    dst_fbo = make_fbo(dst_tex);
    cur_fbo = dst_fbo;
    glViewport(0, 0, tw_, th_);
    glClearColor(enc_chan(0), enc_chan(0), enc_chan(0), enc_msb(0));
    glClear(GL_COLOR_BUFFER_BIT);
}

void gpu_set_curves(int on) { gf_curves = on != 0; }

void gpu_set_exact(int on)
{
    flush();
    if (on && g_max > 1 && !gpu_vdp1_exact) {          /* t48: two scales, maybe multisampled: the fast mode's only */
        rt_log("gpu: the exact VDP1 mode at polygon_scale=2 only with vdp1_exact=1");
        return;
    }
    /* the exact programs, built now when the fast mode is in use (check mode turns them on) */
    if (on && build_vdp1(1) < 0) {
        rt_log("gpu: the exact VDP1 programs did not build: the fast ones stay");
        on = 0;
    }
    if (on) ensure_dst();
    g_exact = on != 0;
}

/* ---- start / stop ------------------------------------------------------------------------------- */
/* t48: polygon_scale=2 of the fast mode: its programs, for multisampled frame buffers (vdp1_msaa=1, when
 * the GPU does as expected: gpu_msaa_start) or for 1024 x 512 pixels as before; back to scale 1 alone
 * (g_max) when they do not build */
static void init_scale_2(void)
{
    int can = gpu_vdp1_affine && gpu_vdp1_spec && gpu_vdp1_nd;
    if (gpu_vdp1_msaa && !can) rt_log("gpu: vdp1_msaa needs vdp1_affine=1, vdp1_spec=1 and vdp1_nodiscard=1");
    if (gpu_vdp1_msaa && can) {
        for (int i = 0; i < 2; i++) gpu_msaa_add(fb_fbo[1][i], fb_mem[i]);
        g_ms = gpu_msaa_start(fb_fbo[1][0], fb_mem[0], FBW, FBH);
        if (g_ms) {
            p_fill_ms = build(vs_simple, fs_fill, attrs_simple, 2, "fill at scale 2");
            u_fill_ms_color = p_fill_ms ? glGetUniformLocation(p_fill_ms, "u_color") : -1;
            if (!p_fill_ms || !build_vdp1_2()) {
                rt_log("gpu: the multisampled VDP1 programs did not build: vdp1_msaa=0");
                gpu_int_unbind();
                gpu_msaa_stop();
                free_vdp1_2();
                g_ms = 0;
            }
        }
    }
    if (!g_ms && !build_vdp1_2()) {
        rt_log("gpu: the VDP1 programs of scale 2 did not build: polygon_scale=1");
        free_vdp1_2();
        g_max = 1;
        return;
    }
    ms_watch = g_ms ? 60 : 0;
    gpu_msaa_watch(g_ms);
    use_scale(2);
    for (int i = 0; i < 2; i++) {                      /* the test drew into one: word 0 again */
        bind_words(fb_fbo[1][i]);
        fill_words(0, 0, FBW, FBH, 0);
    }
    rt_log("gpu: polygon_scale=2: frame buffers of 1024 x 512 words%s, %s", g_ms ? ", multisampled (512 x 256 pixels, the programs run once in each)" : "",
           gpu_scale_auto ? "in play, unless the GPU keeps being late (scale_auto=1)" : "always (scale_auto=0)");
}

int gpu_init(int scale, int filter)
{
    bp_done = 0;                                       /* the progress screen counts this start's programs */
    g_max = scale >= 2 ? 2 : 1;
    g_ms = 0;
    use_scale(1);                                      /* scale 2's programs further down */
    g_filter = filter != 0;
    g_present = AGE;
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);                      /* the fast mode's blends (flush_fast) add */
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glDisable(GL_CULL_FACE);
    glDisable(GL_SCISSOR_TEST);
    glDepthMask(GL_FALSE);
    if (build_programs() < 0) return -1;
    if (g_exact && build_vdp1(1) < 0) g_exact = 0;     /* a gpu_set_exact(1) from before a shutdown */
    rt_log("gpu: programs built");

    vb = malloc(sizeof(GVert) * 4 * MAX_BATCH);
    ib = malloc(sizeof(uint16_t) * 6 * MAX_BATCH);
    if (!vb || !ib) return -1;
    fvb = calloc(FMAXV, sizeof(FVert));
    fv_ix = malloc(sizeof(uint16_t) * FMAXI);
    if (!fvb || !fv_ix) return -1;
    fnv = fni = 0;
    fblend = GPU_BLEND_NONE;
    faff = 0;
    rt_log("gpu: VDP1 %s mode%s", gpu_vdp1_exact ? "exact" : "fast (blending, no destination copies)",
           !gpu_vdp1_exact && gpu_vdp1_affine ? ", rectangles by the affine program, pre-encoded atlas" : "");
    for (int i = 0; i < MAX_BATCH; i++) {
        uint16_t b = (uint16_t)(i * 4);
        uint16_t *q = ib + i * 6;
        q[0] = b; q[1] = (uint16_t)(b + 1); q[2] = (uint16_t)(b + 2);
        q[3] = (uint16_t)(b + 1); q[4] = (uint16_t)(b + 3); q[5] = (uint16_t)(b + 2);
    }

    /* the frame buffers, cleared to word 0 (encoded), and the exact mode's destination copy. The exact
     * mode has one scale (its programs are told it), the fast mode the targets of both with
     * polygon_scale=2 (t48) */
    int exact = gpu_vdp1_exact || g_exact;
    for (int sc = exact ? g_max : 1; sc <= g_max; sc++)
        for (int i = 0; i < 2; i++) {
            use_scale(sc);
            fb_tex[sc - 1][i] = make_tex(tw_, th_, 0, sc == 2 ? &fb_mem[i] : NULL);
            fb_fbo[sc - 1][i] = make_fbo(fb_tex[sc - 1][i]);
            cur_fbo = fb_fbo[sc - 1][i];
            glViewport(0, 0, tw_, th_);
            glClearColor(enc_chan(0), enc_chan(0), enc_chan(0), enc_msb(0));
            glClear(GL_COLOR_BUFFER_BIT);
        }
    if (g_max == 2 && !exact) init_scale_2();
    use_scale(g_max);
    gpu_auto_init(&scale_auto);
    want_scale = g_max > 1 && gpu_scale_auto && !exact ? scale_auto.scale : g_max;
    use_scale(want_scale);
    buf_scale[0] = buf_scale[1] = want_scale;
    list_dots = 0.0;
    if (exact) ensure_dst();

    /* the texture atlases, all made now (none is made or deleted while playing: next_atlas) */
    for (int i = 0; i < NATLAS; i++) {
        if (!atlas_tex[i]) atlas_tex[i] = make_tex(ATLAS_W, ATLAS_H, 0, &atlas_mem[i]);
        if (!atlas_mem[i]) { rt_log("gpu: no memory for the texture atlases"); return -1; }
    }
    for (int j = 0; j < 64; j++) swz8[j] = (uint8_t)tex_swz8((uint32_t)(j & 7), (uint32_t)(j >> 3));
    atlas_swz = 0;
    if (gpu_tex_swizzle) {
        int ok = 1;
        for (int i = 0; i < NATLAS && ok; i++) ok = tex_layout(atlas_tex[i], 1) == 0;
        if (!ok) {
            for (int i = 0; i < NATLAS; i++) tex_layout(atlas_tex[i], 0);
            rt_log("gpu: the VDP1 atlases could not be made swizzled: linear");
        }
        atlas_swz = ok;
    }
    /* swap measurements (gpu_timing=1, gpu_log_timing): the launcher's swaps all shown first, so
     * that the callback counts this renderer's swaps from 0 */
    {                                           /* t42: always (the pictures' rhythm, disp_rhythm) */
        glFinish();
        sceGxmDisplayQueueFinish();
        swaps = 0;
        disp_rhythm_init();
        __atomic_store_n(&disp_done, 0, __ATOMIC_RELEASE);
        vglSetDisplayCallback(disp_cb);
    }

    for (int i = 0; i < NSETS; i++) {
        tsets[i].cram = make_tex(CRAM_W, 1, 0, &tsets[i].pc);
        tsets[i].par = make_tex(8, 1, 0, &tsets[i].pp);
        if (!tsets[i].pc || !tsets[i].pp) return -1;
    }
    /* the two-pass merge: the LO target, the colour tables (their RGB rows written now, once), the
     * word tables (written when first used); the frame buffers hold word 0 everywhere (cleared) */
    if (gpu_merge_table) {
        lo_tex = make_tex(GM_LO_W, GM_LO_H, 0, NULL);
        lo_fbo = make_fbo(lo_tex);
        cur_fbo = lo_fbo;
        uint32_t *rgb = malloc(32768 * 4);
        if (!rgb) return -1;
        gm_col_rgb(rgb);
        for (int i = 0; i < NSETS; i++) {
            tsets[i].col = make_tex(GM_COL_W, GM_COL_H, 0, &tsets[i].pcol);
            if (!tsets[i].pcol) { free(rgb); return -1; }
            memcpy(tsets[i].pcol + GM_COL_RGB, rgb, 32768 * 4);
        }
        free(rgb);
        for (int i = 0; i < NLUT; i++) {
            lut_tex[i] = make_tex(GM_LUT_W, GM_LUT_H, 0, &lut_mem[i]);
            if (!lut_mem[i]) return -1;
            lut_used[i] = 0;
            lut_ok[i] = 0;
        }
        lut_cur = -1;
        rt_log("gpu: merge in two passes (sprite word decoded by a table)%s%s", gpu_merge_skip ? ", without pass HI when the frame buffer is empty" : "",
               gpu_merge_direct && !g_filter && g_max == 2 ? ", pass HI drawn straight into the screen at scale 2" : "");
    } else {
        rt_log("gpu: merge by one program (merge_table=0)");
    }
    gpu_fbz_reset(&fbz[0]);
    gpu_fbz_reset(&fbz[1]);
    gpu_fbz_reset(&fbpal[0]);
    gpu_fbz_reset(&fbpal[1]);
    memset(&mst, 0, sizeof mst);
    for (int i = 0; i < NATLAS; i++) atlas_used[i] = 0;
    atlas_cur = -1;
    atlas_live = 0;
    pset_cur = -1;
    last.valid = 0;
    g_ready = 1;
    rt_log("gpu: vitaGL renderer, frame buffers %d x %d, filter %d", tw_, th_, g_filter);
    /* gpu_timing=1: the cost of a scene per target size, measured here once, before the game
     * draws (its temporary targets made and deleted now, not during play) */
    if (gpu_timing) gpu_time_scenes();
    return 0;
}

void gpu_shutdown(void)
{
    if (!g_ready) return;
    glFinish();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    cur_fbo = ~0u;
    if (gpu_timing) vglSetDisplayCallback(NULL);
    gpu_msaa_stop();
    for (int i = 0; i < 4; i++) {
        if (fb_fbo[i >> 1][i & 1]) glDeleteFramebuffers(1, &fb_fbo[i >> 1][i & 1]);
        if (fb_tex[i >> 1][i & 1]) glDeleteTextures(1, &fb_tex[i >> 1][i & 1]);
        fb_fbo[i >> 1][i & 1] = fb_tex[i >> 1][i & 1] = 0;
    }
    if (dst_fbo) glDeleteFramebuffers(1, &dst_fbo);
    if (dst_tex) glDeleteTextures(1, &dst_tex);
    for (int i = 0; i < 2; i++) {
        if (flat_fbos[i]) glDeleteFramebuffers(1, &flat_fbos[i]);
        if (flat_texs[i]) glDeleteTextures(1, &flat_texs[i]);
        flat_fbos[i] = flat_texs[i] = 0;
    }
    dst_fbo = dst_tex = 0;
    for (int i = 0; i < 2; i++) {
        if (merge_fbos[i]) glDeleteFramebuffers(1, &merge_fbos[i]);
        if (merge_texs[i]) glDeleteTextures(1, &merge_texs[i]);
        merge_fbos[i] = merge_texs[i] = 0;
        merge_ws[i] = merge_hs[i] = 0;
    }
    if (read_fbo) glDeleteFramebuffers(1, &read_fbo);
    if (read_tex) glDeleteTextures(1, &read_tex);
    read_fbo = read_tex = 0;
    read_w = read_h = 0;
    for (int i = 0; i < NATLAS; i++) {
        if (atlas_tex[i]) glDeleteTextures(1, &atlas_tex[i]);
        atlas_tex[i] = 0;
        atlas_mem[i] = NULL;
    }
    for (int i = 0; i < NSETS; i++) {
        free_planes(&psets[i]);
        glDeleteTextures(1, &tsets[i].cram);
        glDeleteTextures(1, &tsets[i].par);
        if (tsets[i].col) glDeleteTextures(1, &tsets[i].col);
        memset(&tsets[i], 0, sizeof tsets[i]);
    }
    if (lo_fbo) glDeleteFramebuffers(1, &lo_fbo);
    if (lo_tex) glDeleteTextures(1, &lo_tex);
    lo_fbo = lo_tex = 0;
    if (ov_fbo) glDeleteFramebuffers(1, &ov_fbo);
    if (ov_tex) glDeleteTextures(1, &ov_tex);
    ov_fbo = ov_tex = 0;
    for (int i = 0; i < NLUT; i++) {
        if (lut_tex[i]) glDeleteTextures(1, &lut_tex[i]);
        lut_tex[i] = 0;
        lut_mem[i] = NULL;
        lut_ok[i] = 0;
    }
    lut_cur = -1;
    glDeleteProgram(p_fill);
    glDeleteProgram(p_copy);
    GLuint *mp_[5] = {&p_merge, &p_mlo, &p_mhi, &p_mlo_pk, &p_mhi_pk};
    for (int i = 0; i < 5; i++) {
        if (*mp_[i]) glDeleteProgram(*mp_[i]);
        *mp_[i] = 0;                                   /* gpu_init builds the ones in use again */
    }
    GLuint *vp[8] = {&p_vdp1, &p_vdp1_dst, &p_flat[0], &p_flat[1], &p_nofetch, &p_fill_ms, &mhr.p, &mhp.p};
    for (int i = 0; i < 8; i++) {
        if (*vp[i]) glDeleteProgram(*vp[i]);
        *vp[i] = 0;                                    /* gpu_init builds them again */
    }
    free_vdp1_2();
    for (int k = 0; k < FP_N; k++) {
        if (fps[0][k].p) glDeleteProgram(fps[0][k].p);
        if (fpns[0][k].p) glDeleteProgram(fpns[0][k].p);
        fps[0][k].p = fpns[0][k].p = 0;
    }
    free(vb);
    free(ib);
    free(plan);
    free(plan_aff);
    vb = NULL;
    ib = NULL;
    plan = NULL;
    plan_aff = NULL;
    plan_cap = 0;
    nb = 0;
    free(fvb);
    free(fv_ix);
    fvb = NULL;
    fv_ix = NULL;
    fnv = fni = 0;
    g_ready = 0;
}
