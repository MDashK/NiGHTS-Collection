/* The collection's launcher: the user's pictures drawn with vitaGL, fades between them, the CD
 * track of each screen as background music and NiGHTS's own menu sounds (see launcher.h).
 *
 * Screens: 0 NiGHTS (1.png), 1 Christmas NiGHTS (2.png), 2 About (3.png). A change of screen fades
 * the picture out into fade_screen.png (FADE_OUT_US) and from it into the new picture (FADE_IN_US);
 * input is ignored meanwhile. Screen 0 plays its game's track 19, screen 1 track 15, About goes on
 * with the track of the screen it was opened from. When the track changes, its volume follows the
 * picture: down with the fade-out, the new track starts at the middle, up with the fade-in.
 *
 * Start: the pictures and the sound effects are loaded first. Then black frames, until the music
 * thread has the track open (START_BLACK_FRAMES at least, START_WAIT_US at most), and only then
 * does the picture come up from black (FADE_START_US) while the music starts at full volume from
 * its first sample (no fade-in: the track's own beginning is heard as recorded); music started
 * with the loading ran while nothing could be seen, and its beginning was lost. The application
 * also starts here when a game returns to the launcher (vita_main.c). Starting a game or leaving
 * takes both down to black / silence (FADE_BLACK_US); a game also lets its select sound end first
 * (LEAVE_SFX_MAX_US at most).
 *
 * Sound effects, cut from NiGHTS by tools/capture_sfx.py (ux0:data/NightsCollection/nights/sfx):
 * move.wav on every change of screen (left / right, and About opened or closed: the same kind of
 * step), select.wav when cross starts a game. A missing or unreadable file is silence.
 *
 * Drawing: two tiny GLSL programs. One mixes two pictures and scales the result (k = 0 is black),
 * which covers every fade; the other draws the 8x8 font (font8x8.h) as alpha out of a 128 x 64
 * texture, whose cell 0 (a control character, never drawn as text) is solid so that boxes come
 * from the same program. A picture that cannot be loaded becomes a dark colour with its screen's
 * name and buttons written over it, so the launcher stays usable without its assets.
 *
 * Audio: a thread of its own with a BGM port (44100 Hz stereo, AUDIO_GRAIN frames per output),
 * libvorbisfile, the volume applied to the samples and ramped over each grain (no clicks). The
 * main thread only publishes the wanted track and volume and counts up effect requests; the
 * thread opens / loops / closes the files itself, so a slow open never stalls the picture. While
 * the music is silent its track does not advance, so that a track always starts at its first
 * sample when its volume comes up. The effects are added after the music's volume, at full
 * volume whatever the fade, on up to SFX_VOICES voices (a new one overlaps those still sounding);
 * sums beyond CLIP_KNEE are bent towards full scale rather than clipped hard.
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <psp2/audioout.h>
#include <psp2/ctrl.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <png.h>
#include <vitaGL.h>
#include <vorbis/vorbisfile.h>

#include "font8x8.h"
#include "launcher.h"

#define ASSET_DIR "app0:launcher"
#define DATA_ROOT "ux0:data/NightsCollection"
/* the sound effects' folder: the first game folder that has them (a set with only the USA NiGHTS
 * has nightsu/sfx and no nights folder: test 22) */
static const char *const sfx_dirs[] = {DATA_ROOT "/nights/sfx", DATA_ROOT "/nightsu/sfx", DATA_ROOT "/xmas/sfx",
                                       DATA_ROOT "/xmasu/sfx"};

#define SCREEN_W 960
#define SCREEN_H 544

/* fades and waits, in microseconds: a change of screen is FADE_OUT_US + FADE_IN_US */
#define FADE_OUT_US 500000
#define FADE_IN_US 500000
#define FADE_START_US 1000000          /* the picture up from black at the start (the music starts at full volume) */
#define FADE_BLACK_US 500000           /* down to black / silence when leaving */
#define START_BLACK_FRAMES 3           /* drawn before the start fade: vitaGL's first-use costs fall there */
#define START_WAIT_US 1000000          /* the start fade waits at most this long for the music's file */
#define LEAVE_SFX_MAX_US 1500000       /* leaving waits for the effects to end at most this long after the press */

#define AUDIO_RATE 44100
#define AUDIO_GRAIN 1024               /* frames per sceAudioOutOutput */
#define AUDIO_STACK (256 * 1024)       /* libvorbis decodes with alloca */
#define SFX_MAX_BYTES (2 * 1024 * 1024)   /* a larger file is not a menu sound: not loaded */
#define SFX_VOICES 4                   /* effects sounding at once; one more replaces the furthest along */
#define CLIP_KNEE 24576                /* music + effects beyond this are bent towards full scale */

#define STICK_LO 50                    /* the left stick counts as left / right beyond these */
#define STICK_HI 205

enum { SCR_NIGHTS = 0, SCR_XMAS = 1, SCR_ABOUT = 2, PIC_FADE = 3, NPIC = 4 };
enum { ST_WAIT, ST_START, ST_IDLE, ST_OUT, ST_IN, ST_MESSAGE, ST_LEAVE };
enum { SFX_MOVE, SFX_SELECT, SFX_N };

static const char *const pic_file[NPIC] = {"1.png", "2.png", "3.png", "fade_screen.png"};
static const char *const sfx_file[SFX_N] = {"move.wav", "select.wav"};
static const int screen_track[2] = {19, 15};          /* CD audio track of screens 0 and 1 */
static const char *const game_title[2] = {"NiGHTS into Dreams...", "Christmas NiGHTS into Dreams..."};

/* rt_log when the launcher is linked with the runtime, sceClibPrintf otherwise */
void rt_log(const char *fmt, ...) __attribute__((weak, format(printf, 1, 2)));

static void lg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void lg(const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (rt_log) rt_log("%s", buf);
    else sceClibPrintf("%s\n", buf);
}

/* ---- music and sound effects ---------------------------------------------------------------------- */
typedef struct {
    int16_t *pcm;                      /* stereo; NULL: the effect is missing (silent) */
    int frames;
} Sfx;

typedef struct {
    int e;                             /* the effect playing, -1: free */
    int pos;                           /* its next frame */
} Voice;

static struct {
    char path[2][160];                 /* the OGG of screens 0 and 1 */
    int want;                          /* track wanted: 0 / 1 (index into path), -1 none */
    int vol;                           /* 0 .. 65536, the picture's brightness / mix */
    int quit;
    int ready;                         /* the track the thread last opened (or failed to open) */
    int dead;                          /* the thread found no port and has ended */
    /* effects: loaded before the thread starts and freed after it has ended, so read-only for it */
    Sfx sfx[SFX_N];
    int sfx_req[SFX_N];                /* requests, counted up by the main thread */
    int sfx_sent;                      /* their sum (main thread only) */
    int sfx_taken;                     /* the requests the thread has started (thread -> main) */
    int sfx_busy;                      /* voices still sounding after the thread's last grain */
    SceUID thread;
    /* the port plays from the buffer given until the next output returns: two in turn */
    int16_t pcm[2][AUDIO_GRAIN * 2];
    int16_t mono[AUDIO_GRAIN];
    int32_t mix[AUDIO_GRAIN * 2];      /* music + effects before the clip */
} A;

/* frames stereo 16-bit samples from vf (channels ch), looping at the end; 0 = the file is unusable */
static int decode(OggVorbis_File *vf, int ch, int16_t *out, int frames)
{
    int got = 0, stalls = 0;
    while (got < frames) {
        int bs;
        char *dst = ch == 2 ? (char *)(out + got * 2) : (char *)(A.mono + got);
        long r = ov_read(vf, dst, (frames - got) * ch * 2, 0, 2, 1, &bs);   /* little-endian, 16-bit, signed */
        if (r > 0) {
            got += (int)(r / (ch * 2));
            stalls = 0;
            continue;
        }
        /* the end (loop), or a hole in the data (go on); an empty or broken file gives up */
        if (++stalls > 8) return 0;
        if (r == 0 && ov_pcm_seek(vf, 0) != 0) return 0;
        if (r < 0 && r != OV_HOLE) return 0;
    }
    if (ch == 1)
        for (int i = frames - 1; i >= 0; i--) out[i * 2] = out[i * 2 + 1] = A.mono[i];
    return 1;
}

/* x towards 16 bits: unchanged up to CLIP_KNEE, beyond it bent (slope 1 at the knee) so that it
 * only approaches full scale; |x| < 5 * 32768 (the music and SFX_VOICES effects) */
static int16_t soft_clip(int32_t x)
{
    const int32_t room = 32767 - CLIP_KNEE;
    if (x > CLIP_KNEE) {
        int32_t o = x - CLIP_KNEE;
        return (int16_t)(CLIP_KNEE + o * room / (o + room));
    }
    if (x < -CLIP_KNEE) {
        int32_t o = -x - CLIP_KNEE;
        return (int16_t)-(CLIP_KNEE + o * room / (o + room));
    }
    return (int16_t)x;
}

/* the effects asked for since the last grain, each on a free voice or else on the one furthest
 * along; returns how many requests have been taken in all */
static int sfx_take(Voice *vc, int *seen)
{
    int taken = 0;
    for (int e = 0; e < SFX_N; e++) {
        int r = __atomic_load_n(&A.sfx_req[e], __ATOMIC_ACQUIRE);
        if (r != seen[e] && A.sfx[e].pcm) {
            /* several requests within one grain would sound as one: one start */
            int v = -1;
            for (int k = 0; k < SFX_VOICES && v < 0; k++)
                if (vc[k].e < 0) v = k;
            if (v < 0) {
                v = 0;
                for (int k = 1; k < SFX_VOICES; k++)
                    if (vc[k].pos > vc[v].pos) v = k;
            }
            vc[v].e = e;
            vc[v].pos = 0;
        }
        seen[e] = r;
        taken += r;
    }
    return taken;
}

/* the voices' next grain added to pcm (the music after its volume); fade: the last grain before
 * the thread ends, the effects ramped down to 0 instead of cut */
static void sfx_mix(Voice *vc, int16_t *pcm, int fade)
{
    int any = 0;
    for (int v = 0; v < SFX_VOICES; v++) any |= vc[v].e >= 0;
    if (!any) return;
    for (int i = 0; i < AUDIO_GRAIN * 2; i++) A.mix[i] = pcm[i];
    for (int v = 0; v < SFX_VOICES; v++) {
        if (vc[v].e < 0) continue;
        const Sfx *s = &A.sfx[vc[v].e];
        const int16_t *src = s->pcm + (size_t)vc[v].pos * 2;
        int n = s->frames - vc[v].pos;
        if (n > AUDIO_GRAIN) n = AUDIO_GRAIN;
        if (fade) {
            for (int i = 0; i < n; i++) {
                A.mix[i * 2] += src[i * 2] * (AUDIO_GRAIN - i) / AUDIO_GRAIN;
                A.mix[i * 2 + 1] += src[i * 2 + 1] * (AUDIO_GRAIN - i) / AUDIO_GRAIN;
            }
        } else {
            for (int i = 0; i < n * 2; i++) A.mix[i] += src[i];
        }
        vc[v].pos += n;
        if (vc[v].pos >= s->frames || fade) vc[v].e = -1;
    }
    for (int i = 0; i < AUDIO_GRAIN * 2; i++) pcm[i] = soft_clip(A.mix[i]);
}

static int audio_thread(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    int port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_BGM, AUDIO_GRAIN, AUDIO_RATE, SCE_AUDIO_OUT_MODE_STEREO);
    if (port < 0) {
        lg("launcher: sceAudioOutOpenPort failed: %08X", (unsigned)port);
        __atomic_store_n(&A.dead, 1, __ATOMIC_RELEASE);   /* nobody waits for music or effects */
        return 0;
    }
    int vol[2] = {SCE_AUDIO_OUT_MAX_VOL, SCE_AUDIO_OUT_MAX_VOL};
    sceAudioOutSetVolume(port, SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH, vol);

    OggVorbis_File vf;
    Voice vc[SFX_VOICES];
    int seen[SFX_N] = {0};
    for (int v = 0; v < SFX_VOICES; v++) vc[v].e = -1, vc[v].pos = 0;
    int open = 0, cur = -1, ch = 2, gain = 0, side = 0, taken = 0;
    for (;;) {
        /* asked to end: once more while effects sound, to fade them out */
        int quit = __atomic_load_n(&A.quit, __ATOMIC_ACQUIRE), busy = 0;
        for (int v = 0; v < SFX_VOICES; v++) busy += vc[v].e >= 0;
        if (quit && !busy) break;

        int want = __atomic_load_n(&A.want, __ATOMIC_ACQUIRE);
        if (want != cur) {
            /* tried once per change: a missing file stays silent without being asked for again */
            if (open) ov_clear(&vf);
            open = 0;
            cur = want;
            gain = 0;                  /* a new track starts from silence, whatever the last one was at */
            if (want >= 0 && ov_fopen(A.path[want], &vf) == 0) {
                vorbis_info *vi = ov_info(&vf, -1);
                if (vi && (vi->channels == 1 || vi->channels == 2)) {
                    open = 1;
                    ch = vi->channels;
                    if (vi->rate != AUDIO_RATE) lg("launcher: %s is %ld Hz, played at %d", A.path[want], vi->rate, AUDIO_RATE);
                } else {
                    lg("launcher: %s: unsupported channel count", A.path[want]);
                    ov_clear(&vf);
                }
            } else if (want >= 0) {
                lg("launcher: no music: %s", A.path[want]);
            }
            __atomic_store_n(&A.ready, want, __ATOMIC_RELEASE);
        }
        int16_t *pcm = A.pcm[side];
        side ^= 1;
        /* the volume squared (closer to how loud it sounds), ramped from the last grain's; while
         * it stays 0 nothing is decoded, so that the track waits at its position (the start) */
        int v = __atomic_load_n(&A.vol, __ATOMIC_ACQUIRE);
        int target = (int)(((int64_t)v * v) >> 16);
        if (open && (gain || target) && !decode(&vf, ch, pcm, AUDIO_GRAIN)) {
            lg("launcher: %s cannot be decoded, music off", A.path[cur]);
            ov_clear(&vf);
            open = 0;
        }
        if (!open || (gain == 0 && target == 0)) {
            memset(pcm, 0, sizeof A.pcm[0]);
        } else {
            for (int i = 0; i < AUDIO_GRAIN; i++) {
                int g = gain + (int)((int64_t)(target - gain) * (i + 1) / AUDIO_GRAIN);
                pcm[i * 2] = (int16_t)((pcm[i * 2] * g) >> 16);
                pcm[i * 2 + 1] = (int16_t)((pcm[i * 2 + 1] * g) >> 16);
            }
        }
        gain = target;

        if (!quit) taken = sfx_take(vc, seen);
        sfx_mix(vc, pcm, quit);
        busy = 0;
        for (int k = 0; k < SFX_VOICES; k++) busy += vc[k].e >= 0;
        /* busy first: whoever sees this grain's count of requests taken also sees its voices */
        __atomic_store_n(&A.sfx_busy, busy, __ATOMIC_RELEASE);
        __atomic_store_n(&A.sfx_taken, taken, __ATOMIC_RELEASE);
        sceAudioOutOutput(port, pcm);
    }
    sceAudioOutOutput(port, NULL);     /* waits for the last grain */
    if (open) ov_clear(&vf);
    sceAudioOutReleasePort(port);
    return 0;
}

static void audio_start(const LauncherGame games[2])
{
    for (int i = 0; i < 2; i++)
        snprintf(A.path[i], sizeof A.path[i], DATA_ROOT "/%s/cd/track%02d.ogg", games[i].id, screen_track[i]);
    A.want = -1;
    A.ready = -1;
    A.vol = 0;
    A.quit = 0;
    A.thread = sceKernelCreateThread("launcher_bgm", audio_thread, 0x10000100 - 10, AUDIO_STACK, 0, 0, NULL);
    if (A.thread < 0) {
        lg("launcher: no audio thread: %08X", (unsigned)A.thread);
        return;
    }
    if (sceKernelStartThread(A.thread, 0, NULL) < 0) {
        sceKernelDeleteThread(A.thread);
        A.thread = -1;
    }
}

static void audio_stop(void)
{
    if (A.thread < 0) return;
    __atomic_store_n(&A.quit, 1, __ATOMIC_RELEASE);
    sceKernelWaitThreadEnd(A.thread, NULL, NULL);
    sceKernelDeleteThread(A.thread);
    A.thread = -1;
}

static void audio_track(int t) { __atomic_store_n(&A.want, t, __ATOMIC_RELEASE); }

static void audio_volume(float v)
{
    int q = (int)(v * 65536.0f + 0.5f);
    __atomic_store_n(&A.vol, q < 0 ? 0 : q > 65536 ? 65536 : q, __ATOMIC_RELEASE);
}

static int audio_dead(void) { return A.thread < 0 || __atomic_load_n(&A.dead, __ATOMIC_ACQUIRE); }

/* the thread has opened track t (or found it missing): it can start at once */
static int audio_ready(int t) { return audio_dead() || __atomic_load_n(&A.ready, __ATOMIC_ACQUIRE) == t; }

static void sfx_play(int e)
{
    if (audio_dead() || !A.sfx[e].pcm) return;
    A.sfx_sent++;
    __atomic_fetch_add(&A.sfx_req[e], 1, __ATOMIC_RELEASE);
}

/* every effect asked for has been started and has ended */
static int sfx_quiet(void)
{
    if (audio_dead()) return 1;
    if (__atomic_load_n(&A.sfx_taken, __ATOMIC_ACQUIRE) != A.sfx_sent) return 0;
    return __atomic_load_n(&A.sfx_busy, __ATOMIC_ACQUIRE) == 0;
}

static unsigned rd16(const uint8_t *p) { return (unsigned)p[0] | (unsigned)p[1] << 8; }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static int16_t s16(const uint8_t *p) { int v = (int)rd16(p); return (int16_t)(v >= 32768 ? v - 65536 : v); }

/* a PCM WAV file (16-bit, mono or stereo) as stereo samples, *frames of them; NULL (logged) when
 * it is missing, too large or anything else. Other rates are played at AUDIO_RATE. */
static int16_t *load_wav(const char *path, int *frames)
{
    *frames = 0;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;                      /* sfx_load tries the next folder, and logs when none has it */
    uint8_t *buf = NULL;
    long size = fseek(f, 0, SEEK_END) == 0 ? ftell(f) : -1;
    if (size >= 12 && size <= SFX_MAX_BYTES && fseek(f, 0, SEEK_SET) == 0) {
        buf = malloc((size_t)size);
        if (buf && fread(buf, 1, (size_t)size, f) != (size_t)size) {
            free(buf);
            buf = NULL;
        }
    }
    fclose(f);
    if (!buf) {
        lg("launcher: %s: unreadable, or larger than %d bytes", path, SFX_MAX_BYTES);
        return NULL;
    }

    /* the chunks: "fmt " and "data" are needed, the rest is skipped */
    size_t n = (size_t)size, p = 12, dlen = 0;
    unsigned fmt = 0, ch = 0, bits = 0;
    uint32_t rate = 0;
    const uint8_t *data = NULL;
    int riff = !memcmp(buf, "RIFF", 4) && !memcmp(buf + 8, "WAVE", 4);
    while (riff && p + 8 <= n) {
        size_t len = rd32(buf + p + 4), avail = n - p - 8;
        const uint8_t *c = buf + p + 8;
        if (!memcmp(buf + p, "fmt ", 4) && len >= 16 && len <= avail) {
            fmt = rd16(c);
            ch = rd16(c + 2);
            rate = rd32(c + 4);
            bits = rd16(c + 14);
            if (fmt == 0xFFFE && len >= 26) fmt = rd16(c + 24);   /* WAVE_FORMAT_EXTENSIBLE: its sub-format */
        } else if (!memcmp(buf + p, "data", 4)) {
            data = c;
            dlen = len < avail ? len : avail;   /* a length past the end (a file cut short): what is there */
        }
        if (len >= avail) break;
        p += 8 + len + (len & 1);
    }
    int16_t *out = NULL;
    if (!riff || fmt != 1 || bits != 16 || (ch != 1 && ch != 2) || !data || dlen < ch * 2) {
        lg("launcher: %s: not a 16-bit mono / stereo PCM WAV file", path);
    } else {
        int nf = (int)(dlen / (ch * 2));
        out = malloc((size_t)nf * 4);
        if (out) {
            for (int i = 0; i < nf; i++) {
                const uint8_t *s = data + (size_t)i * ch * 2;
                out[i * 2] = s16(s);
                out[i * 2 + 1] = s16(s + (ch - 1) * 2);
            }
            *frames = nf;
            if (rate != AUDIO_RATE) lg("launcher: %s is %u Hz, played at %d", path, (unsigned)rate, AUDIO_RATE);
        }
    }
    free(buf);
    return out;
}

/* before the audio thread starts: it reads them without locks */
static void sfx_load(void)
{
    for (int e = 0; e < SFX_N; e++) {
        char path[96];
        for (size_t d = 0; d < sizeof sfx_dirs / sizeof sfx_dirs[0] && !A.sfx[e].pcm; d++) {
            snprintf(path, sizeof path, "%s/%s", sfx_dirs[d], sfx_file[e]);
            A.sfx[e].pcm = load_wav(path, &A.sfx[e].frames);
        }
        if (!A.sfx[e].pcm) lg("launcher: no sound effect %s in any game folder (nights, nightsu, xmas, xmasu: sfx)", sfx_file[e]);
    }
}

/* after the audio thread has ended */
static void sfx_free(void)
{
    for (int e = 0; e < SFX_N; e++) {
        free(A.sfx[e].pcm);
        A.sfx[e].pcm = NULL;
        A.sfx[e].frames = 0;
    }
}

/* ---- GL ------------------------------------------------------------------------------------------ */
static const char vs_src[] =
    "attribute vec2 a_xy;\n"
    "attribute vec2 a_uv;\n"
    "varying vec2 v_uv;\n"
    "void main()\n"
    "{\n"
    "    v_uv = a_uv;\n"
    "    gl_Position = vec4(a_xy.x, a_xy.y, 0.0, 1.0);\n"
    "}\n";

/* two pictures mixed (u_mix = 0: all u_a), times u_k (0 = black) */
static const char fs_pic_src[] =
    "precision mediump float;\n"
    "uniform sampler2D u_a;\n"
    "uniform sampler2D u_b;\n"
    "uniform float u_mix;\n"
    "uniform float u_k;\n"
    "varying vec2 v_uv;\n"
    "void main()\n"
    "{\n"
    "    vec4 ca = texture2D(u_a, v_uv);\n"
    "    vec4 cb = texture2D(u_b, v_uv);\n"
    "    vec3 c = mix(ca.rgb, cb.rgb, u_mix) * u_k;\n"
    "    gl_FragColor = vec4(c.r, c.g, c.b, 1.0);\n"
    "}\n";

/* the font: the texture's alpha times u_color (blended over the picture) */
static const char fs_text_src[] =
    "precision mediump float;\n"
    "uniform sampler2D u_a;\n"
    "uniform vec4 u_color;\n"
    "varying vec2 v_uv;\n"
    "void main()\n"
    "{\n"
    "    float a = texture2D(u_a, v_uv).a;\n"
    "    gl_FragColor = vec4(u_color.r, u_color.g, u_color.b, u_color.a * a);\n"
    "}\n";

#define FONT_TW 128                    /* 16 x 8 cells of 8 x 8 */
#define FONT_TH 64
#define MAX_CHARS 128                  /* per draw_text call */

static struct {
    GLuint tex[NPIC], font;
    int missing[NPIC];
    GLuint vs, fs_pic, fs_text, p_pic, p_text;
    GLint u_pic_a, u_pic_b, u_pic_mix, u_pic_k, u_text_a, u_text_color;
    float xy[MAX_CHARS * 12], uv[MAX_CHARS * 12];
} L;

static GLuint make_tex(int w, int h, const void *rgba, int linear)
{
    GLuint t;
    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, linear ? GL_LINEAR : GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, linear ? GL_LINEAR : GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return t;
}

/* a PNG as an RGBA texture (row 0 = the top); 0 when it cannot be read */
static GLuint load_png(const char *path)
{
    png_image img;
    memset(&img, 0, sizeof img);
    img.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_file(&img, path)) {
        lg("launcher: cannot read %s: %s", path, img.message);
        return 0;
    }
    img.format = PNG_FORMAT_RGBA;
    void *buf = malloc(PNG_IMAGE_SIZE(img));
    if (!buf || !png_image_finish_read(&img, NULL, buf, 0, NULL)) {
        lg("launcher: cannot decode %s: %s", path, img.message);
        png_image_free(&img);
        free(buf);
        return 0;
    }
    GLuint t = make_tex((int)img.width, (int)img.height, buf, 1);
    free(buf);
    return t;
}

static GLuint compile(GLenum type, const char *src)
{
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        GLsizei n = 0;
        glGetShaderInfoLog(s, sizeof log - 1, &n, log);
        log[n > 0 ? n : 0] = 0;
        lg("launcher: shader did not compile: %s", log);
    }
    return s;
}

static GLuint link(GLuint vs, GLuint fs)
{
    GLuint p = glCreateProgram();
    glAttachShader(p, vs);
    glAttachShader(p, fs);
    glBindAttribLocation(p, 0, "a_xy");
    glBindAttribLocation(p, 1, "a_uv");
    glLinkProgram(p);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) lg("launcher: program did not link");
    return p;
}

static void gl_setup(void)
{
    L.vs = compile(GL_VERTEX_SHADER, vs_src);
    L.fs_pic = compile(GL_FRAGMENT_SHADER, fs_pic_src);
    L.fs_text = compile(GL_FRAGMENT_SHADER, fs_text_src);
    L.p_pic = link(L.vs, L.fs_pic);
    L.p_text = link(L.vs, L.fs_text);
    L.u_pic_a = glGetUniformLocation(L.p_pic, "u_a");
    L.u_pic_b = glGetUniformLocation(L.p_pic, "u_b");
    L.u_pic_mix = glGetUniformLocation(L.p_pic, "u_mix");
    L.u_pic_k = glGetUniformLocation(L.p_pic, "u_k");
    L.u_text_a = glGetUniformLocation(L.p_text, "u_a");
    L.u_text_color = glGetUniformLocation(L.p_text, "u_color");

    /* the pictures; a missing one becomes a dark colour (the fade screen a darker one) */
    for (int i = 0; i < NPIC; i++) {
        char path[64];
        snprintf(path, sizeof path, ASSET_DIR "/%s", pic_file[i]);
        L.tex[i] = load_png(path);
        if (!L.tex[i]) {
            static const uint32_t dark = 0xFF402018u, darker = 0xFF100804u;   /* 0xAABBGGRR: bytes R G B A */
            L.tex[i] = make_tex(1, 1, i == PIC_FADE ? &darker : &dark, 0);
            L.missing[i] = 1;
        }
    }

    /* the font: glyph c in cell (c % 16, c / 16), white, coverage in alpha; cell 0 solid */
    uint32_t *f = calloc(FONT_TW * FONT_TH, 4);
    if (f) {
        for (int c = 0; c < 128; c++)
            for (int y = 0; y < 8; y++)
                for (int x = 0; x < 8; x++) {
                    int on = c == 0 || (c >= 32 && (font8x8_basic[c - 32][y] >> x & 1));
                    f[(c / 16 * 8 + y) * FONT_TW + c % 16 * 8 + x] = on ? 0xFFFFFFFFu : 0x00FFFFFFu;
                }
        L.font = make_tex(FONT_TW, FONT_TH, f, 0);
        free(f);
    }
}

static void gl_release(void)
{
    glDeleteTextures(NPIC, L.tex);
    if (L.font) glDeleteTextures(1, &L.font);
    glUseProgram(0);
    glDeleteProgram(L.p_pic);
    glDeleteProgram(L.p_text);
    glDeleteShader(L.vs);
    glDeleteShader(L.fs_pic);
    glDeleteShader(L.fs_text);
    glDisableVertexAttribArray(0);
    glDisableVertexAttribArray(1);
    glDisable(GL_BLEND);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, 0);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, 0);
    memset(&L, 0, sizeof L);
}

/* n vertices (triangles) of L.xy / L.uv, xy in screen pixels (converted here to NDC) */
static void draw_tris(int n)
{
    for (int i = 0; i < n; i++) {
        L.xy[i * 2] = L.xy[i * 2] / (SCREEN_W / 2) - 1.0f;
        L.xy[i * 2 + 1] = 1.0f - L.xy[i * 2 + 1] / (SCREEN_H / 2);
    }
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, L.xy);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 0, L.uv);
    glDrawArrays(GL_TRIANGLES, 0, n);
}

/* one rectangle as vertices k * 6 .. k * 6 + 5 */
static void put_rect(int k, float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1)
{
    const float x[6] = {x0, x1, x0, x1, x1, x0}, y[6] = {y0, y0, y1, y0, y1, y1};
    const float u[6] = {u0, u1, u0, u1, u1, u0}, v[6] = {v0, v0, v1, v0, v1, v1};
    for (int i = 0; i < 6; i++) {
        L.xy[(k * 6 + i) * 2] = x[i];
        L.xy[(k * 6 + i) * 2 + 1] = y[i];
        L.uv[(k * 6 + i) * 2] = u[i];
        L.uv[(k * 6 + i) * 2 + 1] = v[i];
    }
}

static void text_begin(float r, float g, float b, float a)
{
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glUseProgram(L.p_text);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, L.font);
    glUniform1i(L.u_text_a, 0);
    glUniform4f(L.u_text_color, r, g, b, a);
}

static void draw_box(float x, float y, float w, float h, float r, float g, float b, float a)
{
    text_begin(r, g, b, a);
    put_rect(0, x, y, x + w, y + h, 4.0f / FONT_TW, 4.0f / FONT_TH, 4.0f / FONT_TW, 4.0f / FONT_TH);
    draw_tris(6);
    glDisable(GL_BLEND);
}

/* s at (x, y) (top left), each glyph scale x scale pixels per font pixel */
static void draw_text(float x, float y, int scale, const char *s, float r, float g, float b, float a)
{
    if (!L.font) return;
    text_begin(r, g, b, a);
    int n = 0;
    float sz = 8.0f * (float)scale;
    for (; *s && n < MAX_CHARS; s++, x += sz) {
        unsigned c = (unsigned char)*s;
        if (c <= 32 || c >= 127) continue;           /* spaces, controls and the rest: blank */
        float u = (float)(c % 16 * 8) / FONT_TW, v = (float)(c / 16 * 8) / FONT_TH;
        put_rect(n++, x, y, x + sz, y + sz, u, v, u + 8.0f / FONT_TW, v + 8.0f / FONT_TH);
    }
    if (n) draw_tris(n * 6);
    glDisable(GL_BLEND);
}

static void draw_text_centered(float y, int scale, const char *s, float r, float g, float b, float a)
{
    draw_text((float)(int)((SCREEN_W - (float)strlen(s) * 8.0f * (float)scale) / 2.0f), y, scale, s, r, g, b, a);
}

/* what a screen without its picture shows instead, at opacity a */
static void draw_label(int pic, float a)
{
    static const char *const name[3] = {"NiGHTS into Dreams...", "Christmas NiGHTS into Dreams...", "NiGHTS Collection"};
    static const char *const hint[3][2] = {
        {"LEFT / RIGHT: switch    CROSS: play", "TRIANGLE: about    CIRCLE: exit"},
        {"LEFT / RIGHT: switch    CROSS: play", "TRIANGLE: about    CIRCLE: exit"},
        {"Unofficial PS Vita port", "CIRCLE: back"},
    };
    if (pic >= 3 || !L.missing[pic] || a <= 0.0f) return;
    draw_text_centered(200, 3, name[pic], 1.0f, 0.9f, 0.4f, a);
    draw_text_centered(300, 2, hint[pic][0], 1.0f, 1.0f, 1.0f, a);
    draw_text_centered(340, 2, hint[pic][1], 1.0f, 1.0f, 1.0f, a);
}

/* the frame: picture a mixed with picture b (mix 0 = all a), brightness k */
static void draw_pictures(int a, int b, float mix, float k)
{
    glDisable(GL_BLEND);
    glUseProgram(L.p_pic);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, L.tex[b]);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, L.tex[a]);
    glUniform1i(L.u_pic_a, 0);
    glUniform1i(L.u_pic_b, 1);
    glUniform1f(L.u_pic_mix, mix);
    glUniform1f(L.u_pic_k, k);
    put_rect(0, 0, 0, SCREEN_W, SCREEN_H, 0.0f, 0.0f, 1.0f, 1.0f);
    draw_tris(6);
    if (a == b) {
        draw_label(a, k);
    } else {
        draw_label(a, (1.0f - mix) * k);
        draw_label(b, mix * k);
    }
}

/* where the chosen game's files go, over the screen */
static void draw_message(const LauncherGame *g, int screen)
{
    char where[96];
    snprintf(where, sizeof where, DATA_ROOT "/%s/", g->id);
    const char *lines[] = {
        game_title[screen],
        "Game data not found.",
        "",
        "Copy these files from your own disc",
        "to the folder",
        where,
        "",
        "  data.img",
        "  toc.txt",
        "  files/0NIGHTS",
        "  cd/*.ogg  (the CD audio tracks)",
        "",
        "Press any button.",
    };
    const int n = (int)(sizeof lines / sizeof lines[0]);
    size_t longest = 0;
    for (int i = 0; i < n; i++) if (strlen(lines[i]) > longest) longest = strlen(lines[i]);
    int scale = 3;                                   /* the largest that fits */
    while (scale > 1 && ((float)longest * 8 * scale + 64 > SCREEN_W || (float)n * 10 * scale + 64 > SCREEN_H)) scale--;
    float w = (float)longest * 8 * scale + 64, h = (float)n * 10 * scale + 54;
    /* whole pixels: the font is sampled nearest, texel centres must stay inside their texels */
    float x = (float)(int)((SCREEN_W - w) / 2), y = (float)(int)((SCREEN_H - h) / 2);
    draw_box(x - 3, y - 3, w + 6, h + 6, 1.0f, 0.85f, 0.3f, 0.9f);   /* a thin border */
    draw_box(x, y, w, h, 0.02f, 0.02f, 0.08f, 0.92f);
    for (int i = 0; i < n; i++) {
        int title = i == 0, last = i == n - 1;
        draw_text(x + 32, y + 32 + (float)i * 10 * scale, scale, lines[i],
                  title || last ? 1.0f : 0.95f, title ? 0.85f : 0.95f, title ? 0.3f : last ? 0.6f : 0.95f, 1.0f);
    }
}

/* ---- the loop -------------------------------------------------------------------------------------- */
static uint32_t read_pad(void)
{
    SceCtrlData c;
    memset(&c, 0, sizeof c);
    if (sceCtrlPeekBufferPositive(0, &c, 1) < 0) return 0;
    uint32_t b = c.buttons & (SCE_CTRL_SELECT | SCE_CTRL_START | SCE_CTRL_UP | SCE_CTRL_RIGHT | SCE_CTRL_DOWN |
                              SCE_CTRL_LEFT | SCE_CTRL_LTRIGGER | SCE_CTRL_RTRIGGER | SCE_CTRL_TRIANGLE |
                              SCE_CTRL_CIRCLE | SCE_CTRL_CROSS | SCE_CTRL_SQUARE);
    if (c.lx < STICK_LO) b |= SCE_CTRL_LEFT;
    else if (c.lx > STICK_HI) b |= SCE_CTRL_RIGHT;
    return b;
}

/* how far a phase that started at t0 and lasts dur is: 0 .. 1 */
static float phase(SceUInt64 t0, int dur)
{
    SceUInt64 t = sceKernelGetProcessTimeWide() - t0;
    return t >= (SceUInt64)dur ? 1.0f : (float)t / (float)dur;
}

int launcher_run(const LauncherGame games[2], int first_screen)
{
    memset(&L, 0, sizeof L);
    memset(&A, 0, sizeof A);
    A.thread = -1;
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG);     /* the stick reads 0 (left) otherwise */
    vglWaitVblankStart(GL_TRUE);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, SCREEN_W, SCREEN_H);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_SCISSOR_TEST);
    /* everything slow before the music: it must not run while nothing can be seen */
    gl_setup();
    sfx_load();
    audio_start(games);

    int cur = first_screen == SCR_XMAS ? SCR_XMAS : SCR_NIGHTS;
    int next = cur, about_from = cur;   /* About plays (and goes back to) the screen it came from */
    int state = ST_WAIT, music_change = 0, result = -1, done = 0, black = 0;
    SceUInt64 t0 = sceKernelGetProcessTimeWide();
    uint32_t old = read_pad();          /* a button already held does not count as pressed */
    audio_volume(0.0f);
    audio_track(cur);                   /* opened now, played from its first sample by the start fade */

    while (!done) {
        uint32_t held = read_pad(), press = held & ~old;
        old = held;

        switch (state) {
        case ST_WAIT:
            if (black >= START_BLACK_FRAMES && (audio_ready(cur) || phase(t0, START_WAIT_US) >= 1.0f)) {
                state = ST_START;
                t0 = sceKernelGetProcessTimeWide();
            }
            break;
        case ST_START:
            if (phase(t0, FADE_START_US) >= 1.0f) state = ST_IDLE;
            break;
        case ST_IDLE:
            next = -1;
            if (cur == SCR_ABOUT) {
                if (press & SCE_CTRL_CIRCLE) next = about_from;
            } else if (press & (SCE_CTRL_LEFT | SCE_CTRL_RIGHT)) {
                next = cur ^ 1;
            } else if (press & SCE_CTRL_TRIANGLE) {
                about_from = cur;
                next = SCR_ABOUT;
            } else if (press & SCE_CTRL_CROSS) {
                if (games[cur].data_ok) {
                    sfx_play(SFX_SELECT);
                    result = cur;
                    state = ST_LEAVE;
                    t0 = sceKernelGetProcessTimeWide();
                } else {
                    state = ST_MESSAGE;
                }
            } else if (press & SCE_CTRL_CIRCLE) {
                result = -1;
                state = ST_LEAVE;
                t0 = sceKernelGetProcessTimeWide();
            }
            if (next >= 0) {
                /* the track of a screen: its own, or About's screen of origin */
                int from = cur == SCR_ABOUT ? about_from : cur, to = next == SCR_ABOUT ? about_from : next;
                music_change = from != to;
                sfx_play(SFX_MOVE);
                state = ST_OUT;
                t0 = sceKernelGetProcessTimeWide();
            }
            break;
        case ST_MESSAGE:
            if (press) state = ST_IDLE;
            break;
        case ST_OUT:
            if (phase(t0, FADE_OUT_US) >= 1.0f) {
                cur = next;
                if (music_change) {
                    /* silence before the new track, so that the thread holds it at its start */
                    audio_volume(0.0f);
                    audio_track(cur == SCR_ABOUT ? about_from : cur);
                }
                state = ST_IN;
                t0 = sceKernelGetProcessTimeWide();
            }
            break;
        case ST_IN:
            if (phase(t0, FADE_IN_US) >= 1.0f) state = ST_IDLE;
            break;
        case ST_LEAVE:
            /* this frame is the black one: after the fade, and after the effects (a game's select
             * sound) or LEAVE_SFX_MAX_US */
            if (phase(t0, FADE_BLACK_US) >= 1.0f && (sfx_quiet() || phase(t0, LEAVE_SFX_MAX_US) >= 1.0f)) done = 1;
            break;
        }

        /* the picture and the music volume of this frame */
        float p;
        switch (state) {
        case ST_WAIT:
            /* black, drawn the way the fade will be: its first-use costs are paid here */
            draw_pictures(cur, cur, 0.0f, 0.0f);
            audio_volume(0.0f);
            black++;
            break;
        case ST_START:
            /* the picture comes up from black; the music starts at full volume (its first sample) */
            p = phase(t0, FADE_START_US);
            draw_pictures(cur, cur, 0.0f, p);
            audio_volume(1.0f);
            break;
        case ST_OUT:
            p = phase(t0, FADE_OUT_US);
            draw_pictures(cur, PIC_FADE, p, 1.0f);
            audio_volume(music_change ? 1.0f - p : 1.0f);
            break;
        case ST_IN:
            p = phase(t0, FADE_IN_US);
            draw_pictures(PIC_FADE, cur, p, 1.0f);
            audio_volume(music_change ? p : 1.0f);
            break;
        case ST_LEAVE:
            p = phase(t0, FADE_BLACK_US);
            draw_pictures(cur, cur, 0.0f, 1.0f - p);
            audio_volume(1.0f - p);
            break;
        default:                        /* ST_IDLE, ST_MESSAGE */
            draw_pictures(cur, cur, 0.0f, 1.0f);
            if (state == ST_MESSAGE) draw_message(&games[cur], cur);
            audio_volume(1.0f);
            break;
        }
        vglSwapBuffers(GL_FALSE);
    }

    audio_volume(0.0f);
    audio_stop();
    sfx_free();
    gl_release();
    return result;
}
