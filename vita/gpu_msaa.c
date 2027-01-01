/* 4x multisampled targets whose samples are kept (gpu_msaa.h).
 *
 * GXM can store every sample of a multisampled scene: a render target of w x h pixels in 4x mode with
 * a colour surface of 2 w x 2 h that is not scaled down (SCE_GXM_COLOR_SURFACE_SCALE_NONE). vitaGL has
 * one multisample mode for everything, chosen at its start, and always scales down; so its GXM
 * calls that matter are taken here at link time (CMakeLists.txt, --wrap), changed for the targets of
 * gpu_msaa_add and passed on as they are for all the others:
 *   sceGxmBeginScene                          the scene of such a target gets our render target;
 *   sceGxmShaderPatcherCreateFragmentProgram  the programs made while one is bound are made for 4x
 *                                             (GXM wants a program made for its scene's mode; vitaGL
 *                                             makes them at the first draw and when the blending
 *                                             changes). So a GL program used on such a target is used
 *                                             on no other kind;
 *   sceGxmSetRegionClip                       kept inside our target (vitaGL's is the texture's size).
 * The colour surface is vitaGL's own (no multisampling: SCALE_NONE, the texture's 2 w x 2 h).
 *
 * By default the four samples are on a rotated grid; SCE_GXM_RENDER_TARGET_CUSTOM_MULTISAMPLE_LOCATIONS
 * places them: per sample a byte, x and y in 1/16 of a pixel. Wanted: the middles of the quarters
 * ((4, 4), (12, 4), (4, 12), (12, 12)), each stored as the word of its quarter. Which sample goes to which
 * word is not documented, so gpu_msaa_start measures where the sample behind each word lies, for every
 * order, and keeps the first that is right.
 *
 * vitaGL's glFinish ends the scene, begins the next one on the same target and then waits: a scene is
 * open on the target bound whenever it returns. Our render target may only be destroyed with another
 * target bound (test 43: destroyed under its open scene, every later scene failed with "within scene",
 * 805B0007, and the application froze at its start). */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include <psp2/gxm.h>
#include <vitaGL.h>

#include "gpu_int.h"
#include "gpu_msaa.h"

void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static struct { GLuint fbo; void *data; } tg[GPU_MSAA_MAX];
static int ntg;
static SceGxmRenderTarget *rt;
static int bound;                          /* the target bound now is one of tg */
static int in_ms;                          /* the scene begun last is one of ours */
static int begin_err;                      /* the last error of a scene begun with rt */
static unsigned nscenes;

int __real_sceGxmBeginScene(SceGxmContext *context, unsigned int flags, const SceGxmRenderTarget *renderTarget,
                            const SceGxmValidRegion *validRegion, SceGxmSyncObject *vertexSyncObject,
                            SceGxmSyncObject *fragmentSyncObject, const SceGxmColorSurface *colorSurface,
                            const SceGxmDepthStencilSurface *depthStencil);
int __wrap_sceGxmBeginScene(SceGxmContext *context, unsigned int flags, const SceGxmRenderTarget *renderTarget,
                            const SceGxmValidRegion *validRegion, SceGxmSyncObject *vertexSyncObject,
                            SceGxmSyncObject *fragmentSyncObject, const SceGxmColorSurface *colorSurface,
                            const SceGxmDepthStencilSurface *depthStencil)
{
    in_ms = 0;
    if (rt && colorSurface) {
        const void *d = sceGxmColorSurfaceGetData(colorSurface);
        for (int i = 0; i < ntg; i++) {
            if (d != tg[i].data) continue;
            int r = __real_sceGxmBeginScene(context, flags, rt, validRegion, vertexSyncObject, fragmentSyncObject, colorSurface, depthStencil);
            nscenes++;
            if (r >= 0) {
                in_ms = 1;
                return r;
            }
            static int said;
            begin_err = r;
            if (said++ < 4) rt_log("gpu: a multisampled scene did not begin: %08X", (unsigned)r);
            break;                         /* vitaGL's own then: its draws need a scene */
        }
    }
    return __real_sceGxmBeginScene(context, flags, renderTarget, validRegion, vertexSyncObject, fragmentSyncObject, colorSurface, depthStencil);
}

static int tw, th;                         /* the target, in pixels */

void __real_sceGxmSetRegionClip(SceGxmContext *context, SceGxmRegionClipMode mode, unsigned int xMin, unsigned int yMin,
                                unsigned int xMax, unsigned int yMax);
void __wrap_sceGxmSetRegionClip(SceGxmContext *context, SceGxmRegionClipMode mode, unsigned int xMin, unsigned int yMin,
                                unsigned int xMax, unsigned int yMax)
{
    if (in_ms) {
        if (xMax > (unsigned)tw - 1u) xMax = (unsigned)tw - 1u;
        if (yMax > (unsigned)th - 1u) yMax = (unsigned)th - 1u;
    }
    __real_sceGxmSetRegionClip(context, mode, xMin, yMin, xMax, yMax);
}

int __real_sceGxmShaderPatcherCreateFragmentProgram(SceGxmShaderPatcher *shaderPatcher, SceGxmShaderPatcherId programId,
                                                    SceGxmOutputRegisterFormat outputFormat, SceGxmMultisampleMode multisampleMode,
                                                    const SceGxmBlendInfo *blendInfo, const SceGxmProgram *vertexProgram,
                                                    SceGxmFragmentProgram **fragmentProgram);
int __wrap_sceGxmShaderPatcherCreateFragmentProgram(SceGxmShaderPatcher *shaderPatcher, SceGxmShaderPatcherId programId,
                                                    SceGxmOutputRegisterFormat outputFormat, SceGxmMultisampleMode multisampleMode,
                                                    const SceGxmBlendInfo *blendInfo, const SceGxmProgram *vertexProgram,
                                                    SceGxmFragmentProgram **fragmentProgram)
{
    return __real_sceGxmShaderPatcherCreateFragmentProgram(shaderPatcher, programId, outputFormat, bound ? SCE_GXM_MULTISAMPLE_4X : multisampleMode,
                                                           blendInfo, vertexProgram, fragmentProgram);
}

void gpu_msaa_add(GLuint fbo, void *data)
{
    if (ntg < GPU_MSAA_MAX) {
        tg[ntg].fbo = fbo;
        tg[ntg++].data = data;
    }
}

int gpu_msaa_is(GLuint fbo)
{
    for (int i = 0; i < ntg; i++)
        if (tg[i].fbo == fbo) return 1;
    return 0;
}

void gpu_msaa_bind(GLuint fbo) { bound = gpu_msaa_is(fbo); }

/* ---- the test --------------------------------------------------------------------------------- */
static const char *const attrs[] = {"a_xy", "a_uv"};
static const char vs_test[] =
    "attribute vec2 a_xy;\n"
    "attribute vec2 a_uv;\n"
    "varying vec2 v_uv;\n"
    "void main()\n"
    "{\n"
    "    v_uv = a_uv;\n"
    "    gl_Position = vec4(a_xy.x, a_xy.y, 0.0, 1.0);\n"
    "}\n";
static const char fs_test[] =
    "precision highp float;\n"
    "varying vec2 v_uv;\n"
    "void main()\n"
    "{\n"
    "    gl_FragColor = vec4(v_uv.x, v_uv.y, 0.0, 1.0);\n"
    "}\n";

/* pixels [x0, x1) x [y0, y1) of the target (row 0 at NDC -1), u and v running over the whole of them */
static void box(float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1)
{
    gpu_int_draw_rect(2.0f * x0 / (float)tw - 1.0f, 2.0f * y0 / (float)th - 1.0f, 2.0f * x1 / (float)tw - 1.0f,
                      2.0f * y1 / (float)th - 1.0f, u0, v0, u1, v1);
}

/* our render target destroyed: the screen bound first, so that glFinish ends the scene that is open on
 * ours and begins the next one on the screen's */
static void free_rt(void)
{
    if (!rt) return;
    gpu_int_unbind();
    gpu_msaa_bind(0);
    glFinish();
    int r = sceGxmDestroyRenderTarget(rt);
    if (r < 0) rt_log("gpu: the multisampled render target was not destroyed: %08X", (unsigned)r);
    rt = NULL;
}

/* the target (custom sample places when loc) made again; 0 or GXM's error */
static int make_rt(uint32_t loc, int custom)
{
    free_rt();
    SceGxmRenderTargetParams p;
    memset(&p, 0, sizeof p);
    p.flags = custom ? SCE_GXM_RENDER_TARGET_CUSTOM_MULTISAMPLE_LOCATIONS : 0;
    p.width = (uint16_t)tw;
    p.height = (uint16_t)th;
    p.scenesPerFrame = 8;
    p.multisampleMode = SCE_GXM_MULTISAMPLE_4X;
    p.multisampleLocations = loc;
    p.driverMemBlock = -1;                       /* sceGxm allocates its memory */
    int r = sceGxmCreateRenderTarget(&p, &rt);
    if (r < 0) rt = NULL;
    return r;
}

/* Where the sample stored as word (i & 1, i >> 1) of a pixel lies: pos[i] = {x, y} in 1/16 (-1: not
 * where the test can see it). Pixel k of row 4 is covered from its left edge to (k + 1/2) / 16, pixel k
 * of row 8 from its top; a sample is written from the k on whose edge has passed it. Returns 1 when
 * every word of the pixels drawn whole was written and none outside. shade: the u, v that a program
 * saw in a whole pixel (8) and in one covered up to 0.4 (4), words 0 and 3. */
static int probe(GLuint prog, GLuint fbo, const uint32_t *mem, int pos[4][2], uint8_t shade[8])
{
    const int W = 2 * tw;
    gpu_int_bind_target(fbo, tw, th);
    glDisable(GL_BLEND);
    glUseProgram(prog);
    box(0.0f, 0.0f, (float)tw, (float)th, 0.0f, 0.0f, 0.0f, 0.0f);
    for (int k = 0; k < 16; k++) {
        float e = ((float)k + 0.5f) / 16.0f;
        box((float)(4 + 2 * k), 4.0f, (float)(4 + 2 * k) + e, 5.0f, 1.0f, 1.0f, 1.0f, 1.0f);
        box((float)(4 + 2 * k), 8.0f, (float)(4 + 2 * k) + 1.0f, 8.0f + e, 1.0f, 1.0f, 1.0f, 1.0f);
    }
    box(4.0f, 12.0f, 8.0f, 14.0f, 1.0f, 1.0f, 1.0f, 1.0f);
    box(12.0f, 12.0f, 13.0f, 13.0f, 0.0f, 0.0f, 1.0f, 1.0f);
    box(16.0f, 12.0f, 16.4f, 12.4f, 0.0f, 0.0f, 0.4f, 0.4f);
    glFinish();
#define WORD(px, py, i) mem[(size_t)(2 * (py) + ((i) >> 1)) * (size_t)W + (size_t)(2 * (px) + ((i) & 1))]
    int ok = 1;
    for (int i = 0; i < 4; i++) {
        for (int a = 0; a < 2; a++) {
            int n = 0, first = -1;
            for (int k = 0; k < 16; k++)
                if ((WORD(4 + 2 * k, a ? 8 : 4, i) & 255u) > 128u) {
                    if (first < 0) first = k;
                    n++;
                }
            pos[i][a] = first >= 0 && n == 16 - first ? first : -1;   /* k + 1/2 > 16 x: the first is x itself */
        }
        for (int py = 11; py < 15; py++)
            for (int px = 3; px < 9; px++) {
                int in = px >= 4 && px < 8 && py >= 12 && py < 14;
                if (((WORD(px, py, i) & 255u) > 128u) != in) ok = 0;
            }
    }
    for (int j = 0; j < 2; j++) {
        uint32_t w8 = WORD(12, 12, j * 3), w4 = WORD(16, 12, j * 3);
        shade[j * 4] = (uint8_t)w8;
        shade[j * 4 + 1] = (uint8_t)(w8 >> 8);
        shade[j * 4 + 2] = (uint8_t)w4;
        shade[j * 4 + 3] = (uint8_t)(w4 >> 8);
    }
    return ok;
}

/* What the test was doing, kept in a file while it does it: a start that finds it there knows that the
 * one before never came back from it (a GPU that hangs takes the application with it), and from then on
 * does without that part. Deleting the file (or shader_cache) tries again. The same for the first
 * pictures drawn so (gpu_msaa_watch), but only the start after it does without: closing the game that
 * early looks the same. */
#define STATE_FILE "ux0:data/NightsCollection/shader_cache/msaa_test.txt"
#define STATE_VER 2                                        /* of the test: another version tries again */
enum { ST_NONE, ST_OWN, ST_CUSTOM, ST_NO_CUSTOM, ST_NO_MSAA, ST_PLAY, ST_PLAY_NO_CUSTOM };
static int state_kept, watching;                           /* what the file says after the test; gpu_msaa_watch */
static int state_read(void)
{
    int ver = 0, st = ST_NONE;
    FILE *f = fopen(STATE_FILE, "r");
    if (!f) return ST_NONE;
    if (fscanf(f, "%d %d", &ver, &st) != 2 || ver != STATE_VER) st = ST_NONE;
    fclose(f);
    return st;
}

static void state_write(int st)
{
    if (st == ST_NONE) {
        remove(STATE_FILE);
        return;
    }
    FILE *f = fopen(STATE_FILE, "w");
    if (!f) return;
    fprintf(f, "%d %d\n", STATE_VER, st);
    fclose(f);
}

int gpu_msaa_start(GLuint fbo, const uint32_t *mem, int w, int h)
{
    static const uint8_t grid[4] = {0x44, 0x4C, 0xC4, 0xCC};       /* y << 4 | x of words 0-3 */
    int pos[4][2], found = 0, tried = 0;
    uint8_t sh[8];
    tw = w;
    th = h;
    if (!mem || !gpu_msaa_is(fbo)) return 0;
    int state = state_read();
    if (state == ST_PLAY || state == ST_PLAY_NO_CUSTOM) {
        rt_log("gpu: multisampling: the last start stopped within its first pictures: not used this time");
        state_write(state == ST_PLAY ? ST_NONE : ST_NO_CUSTOM);
        gpu_msaa_stop();
        return 0;
    }
    if (state == ST_OWN) state = ST_NO_MSAA;
    if (state == ST_CUSTOM) state = ST_NO_CUSTOM;
    if (state != ST_NONE)
        rt_log("gpu: multisampling: an earlier start never came back from the test: %s from now on (" STATE_FILE " deleted: tried again)",
               state == ST_NO_MSAA ? "not used" : "GXM's own sample places");
    if (state == ST_NO_MSAA) {
        state_write(state);
        gpu_msaa_stop();
        return 0;
    }
    state_write(ST_OWN);
    begin_err = 0;
    if (make_rt(0, 0) < 0) {                               /* the default (rotated) places first: does it draw at all? */
        rt_log("gpu: no multisampled render target: polygon_scale=2 without vdp1_msaa");
        state_write(state);
        gpu_msaa_stop();
        return 0;
    }
    GLuint prog = gpu_int_build(vs_test, fs_test, attrs, 2, "multisampling test");
    if (!prog) {
        state_write(state);
        gpu_msaa_stop();
        return 0;
    }
    int ok = probe(prog, fbo, mem, pos, sh);
    /* a program must run once per pixel, at its middle (gpu.c works its values out for that): u, v of a
     * whole pixel 1/2 in both words looked at */
    static const uint8_t whole[4] = {0, 1, 4, 5};
    for (int i = 0; i < 4; i++)
        if (sh[whole[i]] < 112 || sh[whole[i]] > 143) ok = 0;
    rt_log("gpu: multisampling, GXM's own places (1/16): %d,%d %d,%d %d,%d %d,%d; whole pixels %s; shaded at %u,%u and %u,%u of 255, "
           "covered up to 0.4: %u,%u and %u,%u (%u scenes)", pos[0][0], pos[0][1], pos[1][0], pos[1][1], pos[2][0], pos[2][1], pos[3][0], pos[3][1],
           ok ? "right" : "WRONG", sh[0], sh[1], sh[4], sh[5], sh[2], sh[3], sh[6], sh[7], nscenes);
    if (ok && !begin_err) {
        int own = 1;                                       /* each word's sample in its own quarter */
        for (int i = 0; i < 4; i++)
            for (int a = 0; a < 2; a++) {
                int hi = a ? i >> 1 : i & 1;
                if (pos[i][a] < 0 || (pos[i][a] >= 8) != hi) own = 0;
            }
        state_write(state == ST_NO_CUSTOM ? state : ST_CUSTOM);
        /* the middles of the quarters, for every order of the samples (0, 1, 2, 3 = E4 first) */
        for (int n = 0; n < 256 && !found && state != ST_NO_CUSTOM; n++) {
            int o = (0xE4 + n) & 255, s[4] = {o & 3, o >> 2 & 3, o >> 4 & 3, o >> 6};
            if ((1 << s[0] | 1 << s[1] | 1 << s[2] | 1 << s[3]) != 15) continue;
            uint32_t loc = 0;
            for (int i = 0; i < 4; i++) loc |= (uint32_t)grid[s[i]] << (8 * i);
            int r = make_rt(loc, 1);
            if (r < 0) {
                if (!tried) rt_log("gpu: multisampling at places of our own: %08X", (unsigned)r);
                break;
            }
            tried++;
            begin_err = 0;
            int good = probe(prog, fbo, mem, pos, sh);
            if (tried <= 4)
                rt_log("gpu: multisampling: places %08X measured at %d,%d %d,%d %d,%d %d,%d%s", (unsigned)loc, pos[0][0], pos[0][1], pos[1][0],
                       pos[1][1], pos[2][0], pos[2][1], pos[3][0], pos[3][1], begin_err ? " (its scene did not begin)" : good ? "" : " (not whole)");
            if (begin_err) break;
            for (int i = 0; i < 4; i++)
                if (sh[whole[i]] < 112 || sh[whole[i]] > 143) good = 0;
            for (int i = 0; i < 4; i++) {
                int dx = pos[i][0] - (grid[i] & 15), dy = pos[i][1] - (grid[i] >> 4);
                if (pos[i][0] < 0 || pos[i][1] < 0 || dx < -1 || dx > 1 || dy < -1 || dy > 1) good = 0;
            }
            if (good) {
                found = 1;
                rt_log("gpu: multisampling at the middles of the quarters: places %08X (order %d of those tried); shaded at %u,%u",
                       (unsigned)loc, tried, sh[0], sh[1]);
            }
        }
        if (!found) {
            rt_log("gpu: multisampling: no order of %d gives the middles of the quarters (the last: %d,%d %d,%d %d,%d %d,%d): %s", tried,
                   pos[0][0], pos[0][1], pos[1][0], pos[1][1], pos[2][0], pos[2][1], pos[3][0], pos[3][1],
                   own ? "GXM's own places" : "not used");
            begin_err = 0;
            found = own && make_rt(0, 0) >= 0 && probe(prog, fbo, mem, pos, sh) && !begin_err;
        }
    }
    gpu_int_unbind();
    gpu_msaa_bind(0);
    glFinish();
    glDeleteProgram(prog);
    state_write(state);
    state_kept = state;
    if (!found) {
        rt_log("gpu: the multisampling test failed: polygon_scale=2 without vdp1_msaa");
        gpu_msaa_stop();
    }
    return found;
}

void gpu_msaa_watch(int on)
{
    if (on == watching) return;
    watching = on;
    state_write(!on ? state_kept : state_kept == ST_NO_CUSTOM ? ST_PLAY_NO_CUSTOM : ST_PLAY);
}

void gpu_msaa_stop(void)
{
    gpu_msaa_watch(0);
    free_rt();
    ntg = 0;
    bound = 0;
}
