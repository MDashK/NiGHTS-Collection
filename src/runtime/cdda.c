/* CD-DA playback: the CD block (cdblock.c) starts and stops audio tracks; the samples are mixed into
 * the sound output after the SCSP (snd_run's caller calls cdda_mix).
 *
 * Sources: the Vita reads <disc>/cd/trackNN.ogg (tools/conv_cdda.sh) with libvorbisfile; the host
 * test build reads <disc>/cdda/trackNN.wav (extract_disc.py). A track sector is 588 stereo frames.
 */
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#include "saturn.h"

#ifdef __vita__
#include <stdlib.h>
#include <psp2/kernel/threadmgr.h>
#include <vorbis/vorbisfile.h>
/* an OggVorbis_File must stay where ov_fopen made it (it points into itself): it is allocated and
 * handed over by pointer, never copied */
static OggVorbis_File *vf;
#else
#include <unistd.h>
static FILE *wav;
#endif

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int playing, cur_track;
static int volume = 256;                  /* 1.0 = 256 */

/* Decoding ahead (cdda_decoder, the Vita's thread on the game's core): the Vorbis decoding was a
 * big part of the sound thread's time while a track plays. The decoder fills a ring of samples; the
 * sound thread (cdda_mix) only copies from it. Without the thread (host) cdda_mix reads the source
 * itself.
 * t43: the thread opens the tracks too. cdda_play only leaves a request (req) and silences the track
 * that was playing: until t42 it opened the file, found the place and decoded the first samples on the
 * game thread, and the decoder, above the game, then filled its 1.5 s in one go: the game stopped for
 * a moment whenever a ring changed the music (test 40). The source belongs to the thread that reads
 * it; play_gen tells a request, or a source just opened, that another play or a stop came after it. */
#define RING 65536                        /* stereo frames (1.49 s; t31, 0.37 s before), a power of two */
#define CHUNK 512                         /* frames decoded per step (11.6 ms of sound) */
static int16_t ring[2 * RING];
static unsigned rd, wr;                   /* frames taken / put (lock) */
static int src_eof;                       /* the source has no more frames (lock) */
static int threaded;                      /* cdda_decoder runs */
static int held;                          /* t43: ready but not heard yet: the drive still seeks (cdda_go) */
static unsigned heard;                     /* t44: frames heard of the track that plays (lock) */
static unsigned short_frames;             /* t31: frames the ring did not have while a track played (cdda_short) */
static unsigned play_gen;                 /* t43: counts the plays and stops (lock) */
static struct { int on, track; unsigned gen; uint32_t sector, lstart, lend; int repeats; } req;   /* (lock) */
/* The repeat of a play (cdda_play's last arguments, from cdblock.c's start_play): at loop_end (frames from the track's
 * start; 0: the end of the track) the source goes back to loop_start and goes on, loops_left more
 * times (-1: always), with no gap: test 17, Christmas NiGHTS' music stopped for a moment at each
 * repeat (the CD block's sector clock reopened the track on the game thread only after the audio
 * had run out). The CD block keeps its own position (cdblock.c no longer restarts the audio).
 * src_pos: the source's next frame. */
static uint32_t loop_start, loop_end, src_pos;
static int loops_left;

#ifdef __vita__
typedef OggVorbis_File *Source;
static int source_open(Source *src, const char *dir, int track, uint32_t sector, char *path, size_t len)
{
    snprintf(path, len, "%s/cd/track%02d.ogg", dir, track);
    *src = (OggVorbis_File *)malloc(sizeof(OggVorbis_File));
    if (!*src) return 0;
    if (ov_fopen(path, *src) != 0) { free(*src); *src = NULL; return 0; }
    ov_pcm_seek(*src, (ogg_int64_t)sector * 588);
    return 1;
}
static void source_close(Source *src) { ov_clear(*src); free(*src); *src = NULL; }
#else
typedef FILE *Source;
static int source_open(Source *src, const char *dir, int track, uint32_t sector, char *path, size_t len)
{
    snprintf(path, len, "%s/cdda/track%02d.wav", dir, track);
    *src = fopen(path, "rb");
    if (!*src) return 0;
    fseek(*src, 44 + (long)sector * 588 * 4, SEEK_SET);
    return 1;
}
static void source_close(Source *src) { fclose(*src); }
#endif

static int source_read(int16_t *buf, int n);

#ifdef __vita__
static void source_seek(uint32_t frame) { ov_pcm_seek(vf, (ogg_int64_t)frame); }
#else
static void source_seek(uint32_t frame) { fseek(wav, 44 + (long)frame * 4, SEEK_SET); }
#endif

/* up to n frames (n <= 1024) as the play goes, repeats included (the thread that reads the source) */
static int source_read_loop(int16_t *buf, int n)
{
    for (int tries = 0; tries < 2; tries++) {
        int want = n;
        if (loop_end && src_pos < loop_end && loop_end - src_pos < (uint32_t)want) want = (int)(loop_end - src_pos);
        int got = loop_end && src_pos >= loop_end ? 0 : source_read(buf, want);
        if (got > 0) {
            src_pos += (uint32_t)got;
            return got;
        }
        if (!loops_left) return 0;               /* the end of the play */
        if (loops_left > 0) loops_left--;
        source_seek(loop_start);
        src_pos = loop_start;
    }
    return 0;
}

/* the source of track opened and made the one that plays, unless another play or a stop came since gen */
static void start_source(int track, uint32_t sector, uint32_t lstart, uint32_t lend, int repeats, unsigned gen)
{
    char path[600];
    Source fresh, old = NULL;
    uint64_t t0 = host_time_us();
    int ok = source_open(&fresh, host_disc_path(), track, sector, path, sizeof path);
    uint64_t t1 = host_time_us();
    pthread_mutex_lock(&lock);
    if (gen != play_gen) {
        pthread_mutex_unlock(&lock);
        if (ok) source_close(&fresh);
        return;
    }
#ifdef __vita__
    old = vf;
    vf = ok ? fresh : NULL;
#else
    old = wav;
    wav = ok ? fresh : NULL;
#endif
    playing = ok;
    unsigned before = heard;
    int last = cur_track;
    heard = 0;
    cur_track = track;
    rd = wr = 0;
    src_eof = 0;
    src_pos = sector * 588u;
    loop_start = lstart;
    loop_end = lend;
    loops_left = repeats;
    pthread_mutex_unlock(&lock);
    if (old) source_close(&old);
    if (ok) LOGI("CD-DA: track %d from sector %u (opened in %.1f ms); of track %d before it %.2f s were heard", track, sector, (t1 - t0) / 1e3, last, before / 44100.0);
    else rt_log("CD-DA: %s missing", path);
}

/* track from a sector of it, then repeats more times (-1: always) from frame lstart to frame lend
 * (0: the track's end). hold: not heard before cdda_go */
void cdda_play(int track, uint32_t sector, uint32_t lstart, uint32_t lend, int repeats, int hold)
{
    pthread_mutex_lock(&lock);
    unsigned gen = ++play_gen;
    playing = 0;                                  /* the track before is silent from now on */
    held = hold;
    int th = __atomic_load_n(&threaded, __ATOMIC_ACQUIRE);
    if (th) {
        req.on = 1;
        req.gen = gen;
        req.track = track;
        req.sector = sector;
        req.lstart = lstart;
        req.lend = lend;
        req.repeats = repeats;
    }
    pthread_mutex_unlock(&lock);
    if (!th) start_source(track, sector, lstart, lend, repeats, gen);
}

void cdda_go(void)
{
    pthread_mutex_lock(&lock);
    held = 0;
    pthread_mutex_unlock(&lock);
}

void cdda_stop(void)
{
    pthread_mutex_lock(&lock);
    play_gen++;
    req.on = 0;
    playing = 0;
    pthread_mutex_unlock(&lock);
}

void cdda_set_volume(int v) { volume = v; }

/* t31: the frames mixed as silence since the last call because the decoder was behind */
unsigned cdda_short(void)
{
    pthread_mutex_lock(&lock);
    unsigned n = short_frames;
    short_frames = 0;
    pthread_mutex_unlock(&lock);
    return n;
}

/* up to n frames (n <= 1024) of the source into buf: how many */
static int source_read(int16_t *buf, int n)
{
#ifdef __vita__
    int bytes = 0, bs;
    while (bytes < n * 4) {
        long r = ov_read(vf, (char *)buf + bytes, n * 4 - bytes, 0, 2, 1, &bs);    /* little-endian, 16-bit, signed */
        if (r <= 0) break;
        bytes += (int)r;
    }
    return bytes / 4;
#else
    return (int)fread(buf, 4, (size_t)n, wav);
#endif
}

static void mix_into(int16_t *out, const int16_t *buf, int frames)
{
    for (int i = 0; i < 2 * frames; i++) {
        int v = out[i] + ((buf[i] * volume) >> 8);
        out[i] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
    }
}

/* adds n stereo frames of the playing track to out */
void cdda_mix(int16_t *out, int n)
{
    if (!playing || held) return;
    pthread_mutex_lock(&lock);
    if (threaded) {
        /* from the ring; short of frames only at the end of the source (or when the decoder fell
         * behind: those frames stay silent) */
        while (n > 0 && playing && wr != rd) {
            unsigned at = rd & (RING - 1), c = wr - rd;
            if (c > RING - at) c = RING - at;
            if (c > (unsigned)n) c = (unsigned)n;
            mix_into(out, ring + 2 * at, (int)c);
            heard += c;
            rd += c;
            out += 2 * c;
            n -= (int)c;
        }
        if (n > 0 && src_eof && wr == rd) playing = 0;   /* the end: cdblock.c decides about repeats */
        else if (n > 0 && playing) short_frames += (unsigned)n;   /* the decoder behind: silent frames */
        pthread_mutex_unlock(&lock);
        return;
    }
    int16_t buf[2 * 1024];
    while (n > 0 && playing) {
        int want = n > 1024 ? 1024 : n, got = source_read_loop(buf, want);
        if (got <= 0) { playing = 0; break; }     /* the end: cdblock.c decides about repeats */
        mix_into(out, buf, got);
        heard += (unsigned)got;
        out += 2 * got;
        n -= got;
    }
    pthread_mutex_unlock(&lock);
}

/* The decoder (Vita): opens the tracks asked for and fills the ring while one plays. Its priority is
 * above the game's (vita_main.c), so it goes a chunk at a time with a rest after each: about a tenth
 * of the core while the ring fills, less once it is full. Never returns. */
void cdda_decoder(void)
{
    static int16_t buf[2 * CHUNK];
    __atomic_store_n(&threaded, 1, __ATOMIC_RELEASE);
    for (;;) {
        pthread_mutex_lock(&lock);
        if (req.on) {
            int track = req.track, repeats = req.repeats;
            uint32_t sector = req.sector, a = req.lstart, b = req.lend;
            unsigned gen = req.gen;
            req.on = 0;
            pthread_mutex_unlock(&lock);
            start_source(track, sector, a, b, repeats, gen);
            continue;
        }
        unsigned fill = wr - rd, gen = play_gen;
        int go = playing && !src_eof && RING - fill >= CHUNK;
        pthread_mutex_unlock(&lock);
        if (go) {
            int got = source_read_loop(buf, CHUNK);
            pthread_mutex_lock(&lock);
            if (gen != play_gen) {
                /* another play or a stop meanwhile: these samples are not wanted */
            } else if (got <= 0) {
                src_eof = 1;
            } else {
                for (int i = 0; i < got;) {
                    unsigned at = wr & (RING - 1), c = (unsigned)(got - i);
                    if (c > RING - at) c = RING - at;
                    memcpy(ring + 2 * at, buf + 2 * i, c * 4);
                    wr += c;
                    i += (int)c;
                }
            }
            pthread_mutex_unlock(&lock);
        }
        int us = go && fill < 4096 ? 500 : 6000;       /* the first 93 ms of sound sooner */
#ifdef __vita__
        sceKernelDelayThread(us);
#else
        usleep((useconds_t)us);
#endif
    }
}
