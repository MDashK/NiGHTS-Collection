/* PS Vita host: the collection's launcher, then one game on three threads / three cores.
 *   launcher (launcher.c): the user's pictures, fades and music; leaving a game (its "return to
 *            system", or L + R + START, or START + SELECT held for 2 s: those two fade the picture
 *            and the sound out first, see return_start) restarts the application, which brings
 *            the launcher back with every piece of state fresh.
 *   game  (core 0): the recompiled game and the Saturn model. The VDP1 is not rasterized here: its
 *                   command lists are recorded and queued (vq.c); at each VBlank the VDP2 state is
 *                   copied (vdp2_snapshot) and queued as a picture; paced to 50 Hz.
 *   video (core 1, the main thread, which owns vitaGL): takes the queue in order; VDP1 lists and
 *                   erases go to the GPU (gpu.c); a picture has its backgrounds drawn by the GPU
 *                   (vdp2_gpu=2: from the cell cache, vdp2_cache.c; vdp2_gpu=1 or what the cache
 *                   does not cover: vdp2_gpu.c prepares per-line values for passes L / C;
 *                   gpu_vdp2.c draws) or composed on the CPU without sprites (split planes, with
 *                   helper threads on cores 0 and 2), and the sprite layer merged on the GPU.
 *   sound (core 2): runs the 68000 + SCSP (snd_run) paced by the audio output.
 * Data: ux0:data/NightsCollection/<nights|xmas>/ hold files/0NIGHTS, data.img, toc.txt and the cd/ tracks (.ogg)
 * (tools/prepare_vita_data.py); the log, saves and missing.txt of each game are written there too.
 * Diagnostics: L + R + SELECT held together writes a capture of a picture to <game>/diag/NNN/
 * (src/runtime/diag.h; the host draws it again with "nights_host replay").
 * The runtime GLSL compiler of vitaGL needs ur0:data/libshacccg.suprx on the Vita.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <psp2/appmgr.h>
#include <psp2/audioout.h>
#include <psp2/ctrl.h>
#include <psp2/display.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/power.h>
#include <vitaGL.h>

#include "saturn.h"
#include "game.h"
#include "gpu.h"
#include "gpu_vdp2.h"
#include "diag.h"
#include "launcher.h"
#include "gpu_plan.h"
#include "vdp2_gpu.h"

int _newlib_heap_size_user = 160 * 1024 * 1024;
unsigned int sceUserMainThreadStackSize = 4 * 1024 * 1024;   /* the main thread becomes the video thread */

#define DATA_ROOT "ux0:data/NightsCollection"
static char data_dir[256];
static int cfg_dsp, cfg_filter, cfg_scale, cfg_check, cfg_helpers, cfg_vdp2_gpu, cfg_gpu_timing, cfg_timed_pics, cfg_curves;   /* settings (load_config, below) */
static int cfg_dead_lists, cfg_vram_pages, cfg_gc_core, cfg_return_drain;

const char *host_data_path(void) { return data_dir; }
const char *host_disc_path(void) { return data_dir; }
uint64_t host_time_us(void) { return sceKernelGetProcessTimeWide(); }

/* ---- the log, written by a thread of its own (t28, t30) --------------------------------------------
 * rt_log (mem.c) opened, appended to and closed log.txt for every line: 10-25 ms a line on the
 * memory card, in the thread that logged (the ten lines of every 250 pictures stopped the video thread
 * 100-235 ms: the stutters every ~8 s of tests 22-25; the sound thread's lines stopped the sound).
 * t28 gave the lines to a "log" thread through a buffer behind a mutex the thread also took to empty
 * it: test 25 still showed the video thread's statistics taking 41-200 ms ("the last statistics
 * took"), the thread (lowest priority, on the game's and the sound's busy cores) holding that mutex
 * when it was put aside. t30: the threads that log only ever wait for each other (a short copy under
 * log_plock); the log thread takes what they published (log_head) without a lock and gives the room
 * back through log_tail. A change of folder (the launcher's log, then the game's) is a marker line in
 * the buffer: "\1" + the folder. Before the process ends (exit_process, host_exit) what waits is
 * written by log_drain. */
#define LOG_BUF (128 * 1024)
static char log_buf[LOG_BUF];
static unsigned log_head, log_tail;          /* bytes put in / taken out (they run on; mod LOG_BUF) */
static char log_pdir[256];                   /* the folder of the last line put in (the threads that log) */
static char log_dir[256];                    /* the folder the log thread writes to now */
static unsigned log_dropped;                 /* lines that did not fit (the buffer full) */
static int log_started;                      /* the first write of the process starts the file again */
static int log_plock, log_cbusy;             /* the threads that log; the one emptying the buffer */
static SceUID log_go = -1;

/* every line waiting written now (the log thread, or the thread that ends the process) */
static void log_drain(void)
{
    static char out[LOG_BUF];
    while (__atomic_exchange_n(&log_cbusy, 1, __ATOMIC_ACQUIRE)) sceKernelDelayThread(1000);
    unsigned tail = log_tail, head = __atomic_load_n(&log_head, __ATOMIC_ACQUIRE), n = head - tail;
    unsigned at = tail % LOG_BUF, first = n < LOG_BUF - at ? n : LOG_BUF - at;
    memcpy(out, log_buf + at, first);
    memcpy(out + first, log_buf, n - first);
    __atomic_store_n(&log_tail, head, __ATOMIC_RELEASE);    /* the room is free again */
    unsigned dropped = __atomic_exchange_n(&log_dropped, 0, __ATOMIC_ACQ_REL);
    const char *p = out, *end = out + n;
    SceUID fd = -1;
    while (p < end || dropped) {
        if (p < end && *p == '\1') {                         /* another folder from here on */
            const char *e = memchr(p, '\n', (size_t)(end - p));
            if (!e) break;
            if (fd >= 0) { sceIoClose(fd); fd = -1; }
            size_t k = (size_t)(e - p - 1) < sizeof log_dir - 1 ? (size_t)(e - p - 1) : sizeof log_dir - 1;
            memcpy(log_dir, p + 1, k);
            log_dir[k] = 0;
            p = e + 1;
            continue;
        }
        if (fd < 0) {
            char path[300];
            snprintf(path, sizeof path, "%s/log.txt", log_dir);
            fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | (log_started ? SCE_O_APPEND : SCE_O_TRUNC), 0666);
            log_started = 1;
            if (fd < 0) break;
        }
        if (dropped) {
            char note[96];
            int k = snprintf(note, sizeof note, "log: %u lines lost (the log's buffer was full)\n", dropped);
            sceIoWrite(fd, note, (SceSize)k);
            dropped = 0;
        }
        const char *e = p < end ? memchr(p, '\1', (size_t)(end - p)) : NULL;
        if (!e) e = end;
        if (e > p) sceIoWrite(fd, p, (SceSize)(e - p));
        p = e;
    }
    if (fd >= 0) sceIoClose(fd);
    __atomic_store_n(&log_cbusy, 0, __ATOMIC_RELEASE);
}

static void log_sink(const char *dir, const char *line)
{
    char rec[1300];
    size_t n = strlen(line), k = 0;
    if (n > 1000) n = 1000;
    while (__atomic_exchange_n(&log_plock, 1, __ATOMIC_ACQUIRE)) sceKernelDelayThread(50);
    if (strcmp(dir, log_pdir)) {                             /* another folder: its marker first */
        snprintf(log_pdir, sizeof log_pdir, "%s", dir);
        k = (size_t)snprintf(rec, 270, "\1%s\n", log_pdir);
    }
    memcpy(rec + k, line, n);
    rec[k + n] = '\n';
    k += n + 1;
    unsigned head = log_head, tail = __atomic_load_n(&log_tail, __ATOMIC_ACQUIRE);
    if (head - tail + k > LOG_BUF) {
        __atomic_add_fetch(&log_dropped, 1, __ATOMIC_ACQ_REL);
        if (rec[0] == '\1') log_pdir[0] = 0;                 /* the marker again with the next line */
    } else {
        unsigned at = head % LOG_BUF, first = k < LOG_BUF - at ? (unsigned)k : LOG_BUF - at;
        memcpy(log_buf + at, rec, first);
        memcpy(log_buf, rec + first, k - first);
        __atomic_store_n(&log_head, head + (unsigned)k, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&log_plock, 0, __ATOMIC_RELEASE);
    sceKernelSignalSema(log_go, 1);
}

static int log_thread(SceSize args, void *argp)
{
    (void)args; (void)argp;
    for (;;) {
        sceKernelWaitSema(log_go, 1, NULL);
        log_drain();
    }
    return 0;
}

/* the log thread started and rt_log's lines given to it (main, before the other threads): on the
 * sound's core above the helpers (its writes mostly wait for the card) */
static void log_start(void)
{
    extern void (*rt_log_sink)(const char *dir, const char *line);
    log_go = sceKernelCreateSema("log_go", 0, 0, 1 << 20, NULL);
    SceUID t = log_go >= 0 ? sceKernelCreateThread("log", log_thread, 0x10000100 + 12, 0x4000, 0, SCE_KERNEL_CPU_MASK_USER_2, NULL) : -1;
    if (t < 0 || sceKernelStartThread(t, 0, NULL) < 0) {
        log_go = -1;
        rt_log("log: no thread of its own (%08X): every line written by the thread that logs it", (unsigned)t);
        return;
    }
    snprintf(log_dir, sizeof log_dir, "%s", data_dir);
    snprintf(log_pdir, sizeof log_pdir, "%s", data_dir);
    rt_log_sink = log_sink;
    rt_log("log: written by a thread of its own");
}

/* the process ends: the log's waiting lines written first */
static void exit_process(int code)
{
    if (log_go >= 0) log_drain();
    sceKernelExitProcess(code);
}

void host_exit(int code)
{
    rt_log("exit %d", code);
    if (log_go >= 0) log_drain();
    /* back to the menu: start the application again (all state is fresh: threads, audio ports,
     * vitaGL and its GPU memory go with the process); "-menu" makes it show the menu even when
     * config.txt asks to start a game at once, "-screen" on the game that was played */
    static char arg_menu[] = "-menu", arg_screen[] = "-screen", arg_xmas[] = "xmas", arg_nights[] = "nights";
    char *const args[] = {arg_menu, arg_screen, !strncmp(game->id, "xmas", 4) ? arg_xmas : arg_nights, NULL};
    sceAppMgrLoadExec("app0:eboot.bin", args, NULL);
    sceKernelExitProcess(code);
}

/* ---- back to the launcher -------------------------------------------------------------------------
 * L + R + START, or START + SELECT held for 2 s (pad_read, on the game thread), start the return:
 * over RETURN_FADE_US the screen goes down to black (the video thread, gpu_set_fade) and the sound
 * to silence (audio_thread), both following the time since the start. The game runs on but gets no
 * input any more, and the video thread draws nothing of it any more (return_step: its lists and
 * pictures are taken from the queue and dropped): it shows the last picture again every
 * RETURN_STEP_US, darker each time, so the fade runs at the display's pace however slow the game's
 * pictures are. After RETURN_BLACK_US of black the video thread restarts the application
 * (host_exit): the launcher comes up from black with its own fade-in. When the last picture cannot
 * be shown again as it was (gpu_shown_intact: merge_direct drew its sprites straight into the
 * screen and its VDP1 buffer was drawn into since), the game's pictures are drawn on until one is
 * shown, for at most RETURN_CATCH_US (then it is shown without its sprites). return_drain=0: the
 * game's pictures are drawn all through the fade, as before (the last one shown again while none
 * comes). */
#define RETURN_FADE_US 1000000
#define RETURN_BLACK_US 100000
#define RETURN_STEP_US 16000
#define RETURN_CATCH_US 300000
static volatile int return_on;              /* set once, by the game thread */
static uint64_t return_t;                   /* when: written before return_on */

static void return_start(uint64_t now, const char *why)
{
    if (__atomic_load_n(&return_on, __ATOMIC_ACQUIRE)) return;
    return_t = now;
    __atomic_store_n(&return_on, 1, __ATOMIC_RELEASE);
    rt_log("back to the launcher (%s)", why);
}

/* microseconds since the return started; -1 while playing */
static int64_t return_elapsed(void)
{
    if (!__atomic_load_n(&return_on, __ATOMIC_ACQUIRE)) return -1;
    uint64_t now = sceKernelGetProcessTimeWide();
    return now > return_t ? (int64_t)(now - return_t) : 0;
}

/* the picture's brightness / the sound's level d microseconds into the return: 1 down to 0 */
static float return_level(int64_t d)
{
    if (d < 0) return 1.0f;
    return d >= RETURN_FADE_US ? 0.0f : 1.0f - (float)d / (float)RETURN_FADE_US;
}

/* the video thread, before each picture or step of the fade: the screen's brightness, and the
 * restart once the fade and its black are over (host_exit does not return) */
static void return_video(void)
{
    int64_t d = return_elapsed();
    if (d < 0) return;
    if (d >= RETURN_FADE_US + RETURN_BLACK_US) host_exit(0);
    gpu_set_fade(return_level(d));
}

/* ---- picture: the game thread queues copies of the VDP2 state ------------------------------- */
#define NSNAP 3
static Vdp2Snapshot snaps[NSNAP];
static volatile int snap_used[NSNAP];      /* queued or being composed */
static uint32_t snap_field[NSNAP];          /* the game's field number of each copy (video_loop's pacing) */
static uint8_t snap_new[NSNAP];             /* the copy is the first offered since the VDP1 frame buffers swapped */
static int snap_vb[NSNAP];                  /* the screen's vblank count when it was made (t43: gpu_latency) */
static uint32_t game_field;
static int vdp1_unoffered;                  /* game thread: a swap since the last copy offered */
static int vdp1_half;                       /* the game swapped its VDP1 frame buffers every second field or so (t30: a third to 3/5 of the fields)
                                             * in the last second: play, 25 or 30 pictures a second */
static int cfg_pace = 1;                    /* pacing: 1 (video_loop) */
static uint64_t game_frame_t, game_frame_us;
static volatile int shown_fps, game_fps, dropped;
static volatile uint64_t compose_us;

/* a field: 313 lines of 1820 cycles at 28.4 MHz (PAL, 20058 us), 263 at 28.6 MHz (the USA disc, 16715 us);
 * set with the game (main) */
static unsigned frame_us = 20058, field_hz = 50;
#define FRAME_US frame_us
#define CATCH_UP_US (3 * FRAME_US)
#define NHELP 2
#define TIME_CMDS 350                       /* gpu_timing=1: the picture timed once, in a scene with lists this long */
static volatile int helper_busy[NHELP];     /* a helper is drawing a band (helper_thread) */
static unsigned bands_by[3];                /* bands drawn by the video thread / helper core 0 / helper core 2 */
static unsigned bands_stolen;
static uint64_t helper_wait_us;
extern unsigned rt_slave_full_n;   /* sh2_interp.c (t34) */
extern int rt_dmatab_max[2];        /* sh2_interp.c (t37): the games' DMA transfer tables */
extern unsigned rt_dmatab_capped[2];
extern unsigned rt_sort_far;        /* sh2_interp.c (t40) */
static void log_sound_stats(void);

/* diagnostic captures (L + R + SELECT, see pad_read and video_loop): the buffers are allocated in
 * main before vitaGL starts; nothing else happens until the buttons are pressed */
static volatile int diag_req;               /* set by the game thread's pad_read, taken by the video thread */
static int diag_ok;                         /* the buffers exist */
/* t32: the game's RAM (high and low work RAM) and the master's registers copied by the game thread at
 * the press of L + R + SELECT, written with the capture (hwram.bin, lwram.bin, regs.txt): to compare
 * the port's state with a Mednafen save state of the same place (work/t32) */
static uint8_t *diag_ram;
static volatile int diag_ram_have;
static char diag_regs[400];
static SceUID srec_go = -1;                 /* sound_record=1: wakes the thread that writes the WAV (srec_thread) */
static DiagBufs dbufs;
static DiagRec drec;                        /* the VDP1 events recorded before the captured picture */
static Vdp2VramTrack *vtrack;               /* vram_pages=1: which VRAM pages each GPU set needs (main) */

/* t43 (config pace_buffer=1): play, a VDP1 picture every second field. Every one of the game's
 * pictures is shown, in order, each for its two fields (gpu.c's disp_rhythm): one that comes late is
 * shown a field late and those after it stay that much later, so that the next late one is already
 * waited for by a picture on the screen. (Until t42 a picture was dropped, or the game put back, as
 * soon as the next field was queued: no reserve was ever built up, and each picture whose work took
 * longer than usual was seen: 1.4% of them in NiGHTS, 3.8% in Christmas NiGHTS, 10-20% in its slow
 * scenes, test 40, with the average work well below a picture's 33 ms.) The delay from the game's
 * VBlank to the screen is measured (gpu_latency, in the screen's vblanks); above pace_latency the
 * video thread asks the game for one field's rest (host_vblank puts its schedule back by one), which
 * the pictures waiting hide. At most SLIP_MAX rests at once and one every SLIP_EVERY fields; with no
 * free copy of the VDP2's state the game waits for the video thread. */
#define SLIP_MAX 6
#define SLIP_EVERY 10
static int cfg_pace_buf = 1, cfg_pace_lat = 5;
static uint32_t slip_req, slips;

/* a copy given back to the game thread (which may write it again at once) */
static void snap_release(int slot)
{
    __atomic_store_n(&snap_used[slot], 0, __ATOMIC_RELEASE);
}

static int diag_wait;                       /* pictures still to come before the capture */

/* the game's mode byte (the one vdp1_ws reads): 1 in play */
static int in_play(void) { return game && sat->hwram[game->slave_gbr & 0xFFFFF] == 1; }

void host_vblank(void)
{
    /* a free copy: when the video thread is behind, this picture is not shown (the VDP1 lists are
     * still all drawn: they are queued apart) */
    int slot = -1;
    game_field++;
    /* t29: the TV SCREEN option (NiGHTS: Select Diary > OPTION; Christmas NiGHTS: OPTIONS) kept at
     * NORMAL. WIDE draws the 3D squeezed for a 16:9 television, on top of this port's own widescreen.
     * Both games keep it at 0x060CB001 and 0x060CB008 of their settings (1 = WIDE: host runs comparing
     * the RAM with NORMAL and WIDE chosen; 0 there in menus and in play) */
    if (sat->hwram[0xCB001] | sat->hwram[0xCB008]) sat->hwram[0xCB001] = sat->hwram[0xCB008] = 0;
    /* the game's VDP1 picture rate: frame-buffer swaps counted over a second's fields (50, 60) */
    {
        static int last_db = -1, swaps, fields;
        int db = vdp1_display_buf();
        if (db != last_db) { swaps++; vdp1_unoffered = 1; }
        last_db = db;
        if (++fields >= (int)field_hz) {
            /* t30: from a third of the fields up: a game that swaps more rarely (the ends of the bosses
             * of test 25: the floor turns by VDP2, the VDP1 picture changes a few times a second) has
             * every field shown (5-8 a second were, only those with a new VDP1 picture) */
            __atomic_store_n(&vdp1_half, swaps >= (int)field_hz / 3 && swaps <= (int)field_hz * 3 / 5, __ATOMIC_RELEASE);
            swaps = fields = 0;
        }
    }
    /* t43: with a VDP1 picture every second field the fields between are not shown (video_loop):
     * nothing is copied or queued for them; past three without a new picture (the game stopped
     * swapping: a fade by the VDP2 alone) one is offered all the same (vdp1_half ends within a second) */
    static int since;
    const int half = cfg_pace && __atomic_load_n(&vdp1_half, __ATOMIC_ACQUIRE);
    since++;
    const int offer = !half || vdp1_unoffered || since > 3 || cfg_check;
    const int wait = half && cfg_pace_buf && in_play() && __atomic_load_n(&return_on, __ATOMIC_ACQUIRE) == 0;
    uint64_t w0 = 0;
    while (offer && slot < 0) {
        for (int i = 0; i < NSNAP && slot < 0; i++)
            if (!__atomic_load_n(&snap_used[i], __ATOMIC_ACQUIRE)) slot = i;
        if (slot >= 0 || !wait) break;
        uint64_t t = sceKernelGetProcessTimeWide();     /* the video thread is behind: the game waits for it */
        if (!w0) w0 = t;
        if (t - w0 > 100000) break;
        sceKernelDelayThread(200);
    }
    if (w0) perf_acc[PERF_WAIT] += sceKernelGetProcessTimeWide() - w0;
    if (!offer) {
        /* nothing */
    } else if (slot >= 0) {
        __atomic_store_n(&snap_used[slot], 1, __ATOMIC_RELEASE);
        uint64_t s0 = sceKernelGetProcessTimeWide();
        snap_field[slot] = game_field;            /* before vq_push_frame publishes the copy */
        snap_new[slot] = (uint8_t)(vdp1_unoffered || since > 3);
        snap_vb[slot] = sceDisplayGetVcount();
        vdp1_unoffered = 0;
        since = 0;
        vdp2_snapshot(&snaps[slot]);
        perf_acc[PERF_SNAP] += sceKernelGetProcessTimeWide() - s0;
        vq_push_frame_keep(vdp1_display_buf(), &snaps[slot], wait && snap_new[slot]);
    } else {
        dropped++;
    }

    /* 50 Hz (PAL; 60 with the USA disc): a frame of 313 (263) lines of 1820 cycles, the clock the CD block and
     * the CD-DA timing follow. Frames start on a fixed schedule (next_t, FRAME_US apart): a frame
     * that took longer is made up by the next ones (no sleep until the schedule is met again), so
     * that the game keeps real time on average (the movies' pictures stay with their sound, which
     * the sound thread plays in real time) when single frames vary around 20 ms. Behind by more than
     * CATCH_UP_US (loading, a slow scene): the schedule starts again from now, no burst of frames. */
    static int count;
    static uint64_t t0, next_t;
    uint64_t now = sceKernelGetProcessTimeWide();
    game_frame_us = now - game_frame_t;
    next_t = next_t ? next_t + FRAME_US : now + FRAME_US;
    {   /* t43: a field's rest for the video thread (slip_req) */
        static int slip_tok = SLIP_MAX, slip_f;
        if (++slip_f >= SLIP_EVERY) { slip_f = 0; if (slip_tok < SLIP_MAX) slip_tok++; }
        if (__atomic_exchange_n(&slip_req, 0, __ATOMIC_ACQ_REL) && slip_tok > 0) {
            slip_tok--;
            next_t += FRAME_US;
            __atomic_add_fetch(&slips, 1, __ATOMIC_RELAXED);
        }
    }
    if (now < next_t) {
        sceKernelDelayThread((SceUInt)(next_t - now));
        perf_acc[PERF_PACE] += sceKernelGetProcessTimeWide() - now;
    } else if (now - next_t > CATCH_UP_US) {
        next_t = now;
    }
    /* let the helper on this core finish the band it is drawing (see helper_thread) */
    for (int i = 0; i < 200 && __atomic_load_n(&helper_busy[0], __ATOMIC_ACQUIRE); i++) sceKernelDelayThread(50);
    game_frame_t = sceKernelGetProcessTimeWide();
    log_sound_stats();
    count++;
    if (game_frame_t - t0 >= 1000000) { game_fps = count; count = 0; t0 = game_frame_t; }
    if (rt_frame_count() % 250 == 0) {
        unsigned b0 = __atomic_exchange_n(&bands_by[0], 0, __ATOMIC_RELAXED), b1 = __atomic_exchange_n(&bands_by[1], 0, __ATOMIC_RELAXED),
                 b2 = __atomic_exchange_n(&bands_by[2], 0, __ATOMIC_RELAXED), bt = b0 + b1 + b2 ? b0 + b1 + b2 : 1;
        rt_log("frame %d: game %d fps (%.1f ms), shown %d fps, compose %.1f ms (bands %u%% video, %u%% core 0, %u%% core 2, "
               "%u redrawn; waited %.1f ms for helpers), dropped %d, mode %02X", rt_frame_count(), game_fps, game_frame_us / 1000.0,
               shown_fps, compose_us / 1000.0, b0 * 100 / bt, b1 * 100 / bt, b2 * 100 / bt,
               __atomic_exchange_n(&bands_stolen, 0, __ATOMIC_RELAXED),
               (double)__atomic_exchange_n(&helper_wait_us, 0, __ATOMIC_RELAXED) / 1000.0, dropped, sat->hwram[game->slave_gbr & 0xFFFFF]);
    }
}

void host_frame(const uint32_t *pix, int w, int h) { (void)pix; (void)w; (void)h; }

/* The backgrounds are drawn in bands of BAND lines that the video thread (core 1) and two helpers
 * take in turn: one on the game's core 0 and one on the sound's core 2, each with a lower priority
 * than the thread that owns the core, so they only draw in its idle time (the game waiting for the
 * next frame, the sound waiting for the audio output). A helper can be stopped in the middle of a
 * band when its core's owner wakes up: the video thread then does not wait for it but draws every
 * band that is not finished yet itself (the same values: both write the same thing). It only waits
 * for the helpers before it starts the next picture (vdp2_render_begin_split changes what they
 * read); the game thread lets its helper finish its band in host_vblank, so that wait is short. */
#define BAND 16
#define MAX_BANDS 32                        /* 512 lines */
static SceUID part_go;
static volatile int part_h;
static int next_band = 1 << 20;             /* the next band to take; >= the band count when none (b * BAND fits an int) */
static unsigned pic_gen;                    /* the picture being drawn */
static unsigned band_done[MAX_BANDS];       /* = pic_gen when that band of this picture is drawn */

static int take_band(void) { return __atomic_fetch_add(&next_band, 1, __ATOMIC_ACQ_REL); }

static int helper_thread(SceSize args, void *argp)
{
    int k = args >= sizeof(int) ? *(const int *)argp : 0;   /* 0: core 0, 1: core 2 */
    for (;;) {
        sceKernelWaitSema(part_go, 1, NULL);
        for (;;) {
            __atomic_store_n(&helper_busy[k], 1, __ATOMIC_RELEASE);
            int b = take_band(), y = b * BAND;
            if (y >= part_h) break;
            unsigned gen = __atomic_load_n(&pic_gen, __ATOMIC_ACQUIRE);
            vdp2_render_part(k == 0 ? 0 : 2, y, y + BAND < part_h ? y + BAND : part_h);
            __atomic_store_n(&band_done[b], gen, __ATOMIC_RELEASE);
            __atomic_add_fetch(&bands_by[1 + k], 1, __ATOMIC_RELAXED);
            __atomic_store_n(&helper_busy[k], 0, __ATOMIC_RELEASE);
        }
        __atomic_store_n(&helper_busy[k], 0, __ATOMIC_RELEASE);
    }
    return 0;
}

static void wait_helpers(void)
{
    for (int k = 0; k < NHELP; k++)
        while (__atomic_load_n(&helper_busy[k], __ATOMIC_ACQUIRE)) sceKernelDelayThread(50);
}

/* The split composition of s into t1 / t2 by this thread and the helpers (the protocol above).
 * When it returns every band is drawn, but a helper stopped in the middle of a band may still be
 * writing it (the same values): wait_helpers before t1 / t2 are read on the CPU. */
static void compose_bands(const Vdp2Snapshot *s, uint32_t *t1, uint32_t *t2, MergeParams *mp)
{
    uint64_t w0 = sceKernelGetProcessTimeWide();
    wait_helpers();
    helper_wait_us += sceKernelGetProcessTimeWide() - w0;
    vdp2_render_begin_split(s, t1, t2, mp);
    if (!mp->display_on) return;
    int h = mp->h, nb = (h + BAND - 1) / BAND;
    if (nb > MAX_BANDS) nb = MAX_BANDS;
    part_h = nb * BAND < h ? nb * BAND : h;
    unsigned gen = __atomic_add_fetch(&pic_gen, 1, __ATOMIC_ACQ_REL);
    __atomic_store_n(&next_band, 0, __ATOMIC_RELEASE);
    if (cfg_helpers > 0) sceKernelSignalSema(part_go, cfg_helpers);
    for (;;) {
        int b = take_band(), y = b * BAND;
        if (y >= part_h) break;
        vdp2_render_part(1, y, y + BAND < part_h ? y + BAND : part_h);
        __atomic_store_n(&band_done[b], gen, __ATOMIC_RELEASE);
        __atomic_add_fetch(&bands_by[0], 1, __ATOMIC_RELAXED);
    }
    /* bands a helper took and has not finished (stopped by its core's owner): draw them here */
    for (int b = 0; b < nb; b++)
        if (__atomic_load_n(&band_done[b], __ATOMIC_ACQUIRE) != gen) {
            int y = b * BAND;
            vdp2_render_part(1, y, y + BAND < part_h ? y + BAND : part_h);
            bands_stolen++;
        }
    /* every band is taken: park the counter far past any picture's bands, so that a helper woken
     * late (an old semaphore count, or between its busy flag and its next take) cannot get a band
     * index of the next picture before that picture's state is published by next_band = 0 (with
     * the counter left just past nb, a taller next picture would hand out bands early). 1 << 20:
     * b * BAND must not overflow an int. */
    __atomic_store_n(&next_band, 1 << 20, __ATOMIC_RELEASE);
}

/* the picture size of a snapshot (as vdp2_render's render_setup) */
static void snap_size(const Vdp2Snapshot *s, int *w, int *h)
{
    int tvmd = s->reg[0] << 8 | s->reg[1], hres = tvmd & 7, vres = (tvmd >> 4) & 3;
    *w = hres == 1 ? 352 : hres == 2 ? 640 : hres == 3 ? 704 : 320;
    *h = vres == 0 ? 224 : vres == 1 ? 240 : 256;
}

/* check mode (gpu_check=1 in config.txt): the VDP1 is drawn in software too; now and then a picture
 * is composed both ways and the differences are logged (the first pictures also as PPM files) */
static void write_ppm(const char *name, const uint32_t *pix, int w, int h)
{
    char path[300];
    snprintf(path, sizeof path, "%s/%s", data_dir, name);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (int i = 0; i < w * h; i++) {
        uint8_t rgb[3] = {(uint8_t)pix[i], (uint8_t)(pix[i] >> 8), (uint8_t)(pix[i] >> 16)};
        fwrite(rgb, 1, 3, f);
    }
    fclose(f);
}

/* check mode, a picture whose backgrounds the GPU drew: its planes (T1 / T2) read back and compared
 * with the CPU's split composition of the same snapshot */
static void check_planes(const Vdp2Snapshot *s, int n)
{
    static uint32_t gpl[704 * 512], c1[704 * 256], c2[704 * 256];
    static MergeParams cmp;
    if (!gpu_read_planes(gpl)) { rt_log("check %d: no GPU planes", n); return; }
    vdp2_render_begin_split(s, c1, c2, &cmp);
    if (!cmp.display_on) return;
    int w = cmp.w, h = cmp.h, diff = 0;
    vdp2_render_part(1, 0, h);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint32_t g1 = gpl[y * 704 + x], g2 = gpl[(256 + y) * 704 + x], r1 = c1[y * w + x], r2 = c2[y * w + x];
            if (g1 == r1 && g2 == r2) continue;
            if (diff++ < 5)
                rt_log("check %d: planes differ at %d,%d (CPU layer %u): GPU T1 %08X T2 %08X, CPU T1 %08X T2 %08X", n, x, y,
                       (unsigned)(r1 >> 28) & 7, (unsigned)g1, (unsigned)g2, (unsigned)r1, (unsigned)r2);
        }
    rt_log("check %d (frame %d): GPU planes %dx%d, %d dots differ from the CPU's", n, rt_frame_count(), w, h, diff);
    if (n < 4) {
        static uint32_t t1[704 * 256];
        for (int y = 0; y < h; y++) memcpy(t1 + y * w, gpl + y * 704, (size_t)w * 4);
        char name[64];
        snprintf(name, sizeof name, "check%d_t1.ppm", n);
        write_ppm(name, t1, w, h);
    }
}

static void check_picture(const Vdp2Snapshot *s, int buf, int gpu_planes_drawn)
{
    static uint32_t ref[704 * 256], got[704 * 256];
    static uint8_t fb[0x40000];
    static int n;
    int w, h, gw, gh;
    wait_helpers();                                     /* they use the compositor's state */
    vdp2_render_snapshot(s, ref, &w, &h);               /* software: the snapshot holds the software frame buffer */
    if (!gpu_read_picture(got, &gw, &gh) || gw != w || gh != h) { rt_log("check: no GPU picture (%dx%d)", gw, gh); return; }
    int diff = 0, fbdiff = 0;
    for (int i = 0; i < w * h; i++) diff += (ref[i] & 0xFFFFFF) != (got[i] & 0xFFFFFF);
    gpu_read_fb(buf, fb);
    for (int i = 0; i < 0x40000; i += 2) fbdiff += fb[i] != s->fb[i] || fb[i + 1] != s->fb[i + 1];
    rt_log("check %d (frame %d): picture %dx%d, %d pixels differ; VDP1 frame buffer: %d words differ", n, rt_frame_count(), w, h, diff, fbdiff);
    if (n < 4) {
        char name[64];
        snprintf(name, sizeof name, "check%d_sw.ppm", n); write_ppm(name, ref, w, h);
        snprintf(name, sizeof name, "check%d_gpu.ppm", n); write_ppm(name, got, w, h);
    }
    if (gpu_planes_drawn) check_planes(s, n);
    n++;
}

/* ---- diagnostic captures (diag.h) --------------------------------------------------------------- */
/* the request (L + R + SELECT) seen after a picture: both VDP1 targets read back as they are now,
 * then every erase / list is recorded until the capture, DIAG_REC_PICTURES pictures later, so
 * that the shown buffer can be drawn again in software from what the GPU was given */
static void pend_flush(int b);
static void diag_start(unsigned picture)
{
    if (!diag_ok) { rt_log("diag: no capture (its buffers could not be allocated at start)"); return; }
    pend_flush(0);                                      /* t36: the erases kept back are in the targets read */
    pend_flush(1);
    int ok0 = gpu_read_fb(0, drec.fb0[0]), ok1 = gpu_read_fb(1, drec.fb0[1]);
    diag_rec_start(&drec);
    /* a target not read back (gpu_read_fb found no memory for its buffer) would make its software
     * replay start from garbage: marked lost, the capture then merges with the shown fb instead */
    if (!ok0) drec.lost_mask |= 1;
    if (!ok1) drec.lost_mask |= 2;
    diag_wait = DIAG_REC_PICTURES;
    rt_log("diag: capture asked at picture %u (frame %d): recording the VDP1 for %d pictures", picture, rt_frame_count(),
           DIAG_REC_PICTURES);
}

/* the band composition as a capture runs it: compose_bands, then no helper writes any more */
static void diag_bands(const Vdp2Snapshot *s, uint32_t *t1, uint32_t *t2, MergeParams *mp)
{
    compose_bands(s, t1, t2, mp);
    wait_helpers();
}

/* right after the present of picture `picture` (snapshot s, VDP1 buffer buf): what the GPU shows
 * read back, the CPU paths drawn from the same snapshot, all written to <game>/diag/NNN; vpic / vline:
 * the passes L / C preparation of a GPU picture (NULL when the cell cache drew it: diag makes its own);
 * cpic / cline: the cell cache's picture and line table when it drew it (else NULL) */
static void diag_capture_vita(const Vdp2Snapshot *s, int buf, int on_gpu, const uint32_t *t1, const uint32_t *t2,
                              const MergeParams *mp, const Vdp2GpuPic *vpic, const uint8_t *vline, const Vdp2CPic *cpic,
                              const uint8_t *cline, unsigned picture)
{
    uint64_t t0 = sceKernelGetProcessTimeWide();
    char dir[300];
    SceIoStat st;
    int n;
    snprintf(dir, sizeof dir, "%s/diag", data_dir);
    sceIoMkdir(dir, 0777);
    for (n = 0; n < 1000; n++) {
        snprintf(dir, sizeof dir, "%s/diag/%03d", data_dir, n);
        if (sceIoGetstat(dir, &st) < 0) break;
    }
    if (n == 1000 || sceIoMkdir(dir, 0777) < 0) { rt_log("diag: cannot create %s", dir); return; }
    rt_log("diag: %s: reading the picture back from the GPU", dir);
    /* what the GPU shows (the picture merged again at scale 1), its VDP1 target and its planes */
    int gw = 0, gh = 0;
    if (!gpu_read_picture(dbufs.shown, &gw, &gh) || gw > DIAG_PW || gh > DIAG_PH) gw = gh = 0;
    dbufs.shown_w = gw;
    dbufs.shown_h = gh;
    memset(dbufs.shown_fb, 0, 0x40000);
    gpu_read_fb(buf, dbufs.shown_fb);
    memset(dbufs.planes, 0, (size_t)DIAG_PW * 512 * 4);
    if (on_gpu) {
        gpu_read_planes(dbufs.planes);
        if (vpic && vline) {
            memcpy(dbufs.line, vline, (size_t)VDP2G_LINE_W * VDP2G_LINE_H * 4);
            memcpy(dbufs.pic, vpic, sizeof *vpic);
        }
    } else if (t1 && t2 && mp->display_on && mp->w <= DIAG_PW && mp->h <= DIAG_PH) {
        wait_helpers();                             /* a stopped helper may still write its band */
        for (int y = 0; y < mp->h; y++) {
            memcpy(dbufs.planes + (size_t)y * DIAG_PW, t1 + (size_t)y * mp->w, (size_t)mp->w * 4);
            memcpy(dbufs.planes + (size_t)(256 + y) * DIAG_PW, t2 + (size_t)y * mp->w, (size_t)mp->w * 4);
        }
    }
    dbufs.prep_have = on_gpu && vpic && vline;
    {   /* the screen itself: gpu_read_picture waited for the GPU; two VBlanks later the display
         * should show this picture (or the one before), as the player saw it (scaled, filtered) */
        SceDisplayFrameBuf fb;
        memset(&fb, 0, sizeof fb);
        fb.size = sizeof fb;
        sceDisplayWaitVblankStart();
        sceDisplayWaitVblankStart();
        if (sceDisplayGetFrameBuf(&fb, SCE_DISPLAY_SETBUF_NEXTFRAME) >= 0 && fb.base && fb.width > 0 && fb.width <= 1024 &&
            fb.height > 0 && fb.height <= 1024 && fb.pitch >= fb.width && fb.pixelformat == SCE_DISPLAY_PIXELFORMAT_A8B8G8R8)
            diag_write_ppm(dir, "screen.ppm", (const uint32_t *)fb.base, (int)fb.width, (int)fb.height, (int)fb.pitch);
    }
    uint64_t t1r = sceKernelGetProcessTimeWide();
    rt_log("diag: read back in %.0f ms; the CPU's pictures and the files next", (t1r - t0) / 1000.0);
    wait_helpers();                                 /* the CPU pictures use the compositor's state */
    extern int gpu_vdp1_exact;
    DiagHeader hd;
    diag_header_init(&hd, game->id, 1);
    hd.picture = (int32_t)picture;
    hd.frame = rt_frame_count();
    hd.display_buf = buf;
    hd.vdp2_gpu = cfg_vdp2_gpu;
    hd.vdp1_exact = gpu_vdp1_exact;
    hd.polygon_scale = cfg_check ? 1 : cfg_scale;
    hd.helpers = cfg_helpers;
    hd.gpu_check = cfg_check;
    hd.on_gpu = on_gpu;
    hd.prep_ok = on_gpu;
    hd.from_cache = cpic != NULL;
    if (cpic && cline) {
        diag_write_file(dir, "cache_line.bin", cline, (size_t)(cpic->h > 0 && cpic->h <= VDP2C_LINE_H ? cpic->h : 0) * VDP2C_LINE_W * 4);
        diag_write_file(dir, "cache_pic.bin", cpic, sizeof *cpic);
    }
    if (__atomic_exchange_n(&diag_ram_have, 0, __ATOMIC_ACQ_REL)) {   /* t32 */
        diag_write_file(dir, "hwram.bin", diag_ram, 0x100000);
        diag_write_file(dir, "lwram.bin", diag_ram + 0x100000, 0x100000);
        diag_write_file(dir, "regs.txt", diag_regs, strlen(diag_regs));
    }
    char sum[600];
    int r = diag_capture(dir, &hd, s, &drec, &dbufs, diag_bands, sum, sizeof sum);
    rt_log("diag: wrote %s in %.0f ms (GPU read-back %.0f ms)%s: %s", dir, (sceKernelGetProcessTimeWide() - t0) / 1000.0,
           (t1r - t0) / 1000.0, r ? " WITH ERRORS" : "", sum);
}

/* the return to the launcher, on the video thread: what the game queues is dropped (its lists given
 * back, its snapshots freed), the last picture is shown again RETURN_STEP_US apart with the fade of
 * now (return_video; host_exit once the fade and its black are over) */
static void return_step(void)
{
    static uint64_t last;
    VqEvent e;
    while (vq_pop(&e, 0)) {
        if (e.type == VQ_DRAW) vq_done(&e);
        else if (e.type == VQ_FRAME) snap_release((int)((Vdp2Snapshot *)e.user - snaps));
    }
    uint64_t now = sceKernelGetProcessTimeWide();
    if (last && now - last < RETURN_STEP_US) {
        sceKernelDelayThread((SceUInt)(RETURN_STEP_US - (now - last)));
        now = sceKernelGetProcessTimeWide();
    }
    last = now;
    return_video();
    gpu_show_again();
}

/* the VRAM texture of a GPU set brought up to date for snapshot s: only the 2 KB pages that changed
 * since that set was last written (vram_pages=1, vdp2_gpu.h's tracker; compare = 0 when the cell
 * cache's prepare has just compared s), else all of it. Returns the pages written. */
static unsigned vram_upload(const Vdp2Snapshot *s, uint8_t *dst, int compare)
{
    if (vtrack && cfg_vram_pages) {
        static uint16_t pages[VDP2G_PAGES];
        if (compare) {
            vdp2_vram_compare_snap(vtrack, s);
        }
        int np = vdp2_vram_set_pages(vtrack, dst, pages);
        for (int i = 0; i < np; i++)
            memcpy(dst + (size_t)pages[i] * VDP2G_PAGE, s->vram + (size_t)pages[i] * VDP2G_PAGE, VDP2G_PAGE);
        return (unsigned)np;
    }
    memcpy(dst, s->vram, sizeof s->vram);
    return VDP2G_PAGES;
}

/* VDP1 lists held back (vdp1_hold=1, gpu_plan.h's gpu_list_hold): one per frame buffer at most,
 * its event kept until it is drawn (held_draw) or erased over (vq_done without drawing) */
static int cfg_vdp1_hold = 1;
static int cfg_diag_capture;            /* diag_capture=1: L + R + SELECT also captures the picture (diag/NNN) */
static VqEvent held[2];
static int held_on[2];
static unsigned held_n, held_drawn, held_dropped;
/* t36: erases kept back too (with vdp1_hold), until their buffer is drawn into or shown: test 32's top
 * view and boss held almost every list (0.8-1.0 per picture) and had 5 scenes a picture instead of 4,
 * the erase a scene of its own (load and store of the target) and the held list, drawn at the picture
 * that shows it, another one. Kept back, the erase goes into the list's scene. The erases of a buffer
 * kept back always come before its held list (an erase that comes while a list is held drops it or
 * draws it first) and run in their order; host DEADLIST_CHECK plays the same */
#define PEND_MAX 4
static VqEvent pend[2][PEND_MAX];
static int pend_n[2];
static unsigned pend_kept;
static void pend_flush(int b)
{
    for (int i = 0; i < pend_n[b]; i++) gpu_erase(pend[b][i].buf, pend[b][i].x1, pend[b][i].y1, pend[b][i].x2, pend[b][i].y2, pend[b][i].word);
    pend_n[b] = 0;
}
static void held_draw(int b)
{
    if (!held_on[b]) return;
    pend_flush(b);
    gpu_draw_list(held[b].list);
    vq_done(&held[b]);
    held_on[b] = 0;
    held_drawn++;
}

/* t31 (config vsync=1): with the USA discs (60 fields) in the every-second-field rhythm (play: the
 * game's 30 VDP1 pictures a second) each picture stays on the screen two fields, vitaGL's display
 * callback waiting for two vblanks after it (eglSwapInterval 2); else no wait (vglWaitVblankStart
 * off, as before: a picture shows at the vblank after the GPU finished it). Test 26: the GPU
 * finishing play pictures 25-33 ms apart put them on the screen 1, 2 or 3 fields apart: NiGHTS'
 * motion "not fluid" at 30 pictures a second. The game's field (frame_us) is then the screen's
 * (59.94 Hz, the Saturn's 59.83), so that the game's pictures come as fast as the screen takes them. */
static int cfg_vsync = 1;
static int vsync_cur;
static void set_vsync(int iv)
{
    if (iv == vsync_cur) return;
    vsync_cur = iv;
    gpu_set_interval(iv);
}

static void video_loop(void)
{
    /* where the video thread's time goes, logged every 250 pictures */
    uint64_t vt_lists = 0, vt_compose = 0, vt_present = 0, vt_t0 = sceKernelGetProcessTimeWide(), vt_swap0 = 0;
    uint64_t vt_prep = 0, vt_copy = 0, vt_gl = 0;      /* the GPU path's share of compose */
    unsigned vt_pages = 0;                             /* VRAM pages written into the GPU's sets */
    int vt_n = 0, vt_gpu = 0, fallback_said = 0;
    unsigned vt_win = 0;                  /* windows of 250 pictures so far */
    int vt_timed = 0, vt_cmds_max = 0;    /* gpu_timing=1: the timed picture made; the most commands of a list this window */
    static MergeParams mp;
    static Vdp2GpuPic vpic;
    static uint8_t vline[VDP2G_LINE_W * VDP2G_LINE_H * 4];   /* the line table, built in cached memory */
    static Vdp2CPic cpic;                                    /* vdp2_gpu=2: the cell cache's picture */
    static uint8_t cline[VDP2C_LINE_W * VDP2C_LINE_H * 4];  /* its line table, built in cached memory */
    static unsigned cache_said[VDP2C_NWHY];                 /* pictures not from the cache, per reason (logged once) */
    int count = 0, pictures = 0;
    unsigned shown_total = 0;
    uint64_t t0 = sceKernelGetProcessTimeWide();
    /* pacing (see below) */
    int pace_half = 0, pace_any = 0, pace_good = 0, pace_said = 0, pace_carry = 0, pace_sync_said = 0;
    int pace_hold = 10, pace_left = 0, pace_since_full = 1000;
    uint32_t pace_last = 0;
    unsigned pace_behind = 0, pace_skips = 0;
    uint64_t pace_busy = 0, pace_lst = 0, pace_lists0 = 0;
    unsigned gap_hist[6] = {0}, gap_lost = 0;           /* t42: logged with the pictures' rhythm */
    for (;;) {
        VqEvent e;
        int returning = __atomic_load_n(&return_on, __ATOMIC_ACQUIRE);
        if (returning) {
            set_vsync(0);                               /* the fade's pictures every 16 ms */
            if (cfg_return_drain && (gpu_shown_intact() || return_elapsed() >= RETURN_CATCH_US)) {
                return_step();
                continue;
            }
            return_video();                             /* the fade of now (host_exit at its end) */
        }
        if (!vq_pop(&e, RETURN_STEP_US)) {
            /* return_drain=0, nothing queued: the fade goes on over the last picture (return_drain=1
             * waits here for the game's next picture: the last one cannot be shown as it was) */
            if (returning && !cfg_return_drain) gpu_show_again();
            continue;
        }
        if (e.type == VQ_DRAW) {
            uint64_t l0 = sceKernelGetProcessTimeWide();
            int b = e.list->buf & 1;
            held_draw(b);                               /* a list held back under this one: drawn first */
            /* a list whose buffer is erased before any picture that can show it is not drawn
             * (gpu_plan.h's gpu_list_dead); kept while a diagnostic capture records the lists. One
             * that no queued picture shows is held back (gpu_list_hold, vdp1_hold=1) */
            static VqEvent next[64];
            int nn = vq_peek(next, 64);
            if (e.list->ncmd > vt_cmds_max) vt_cmds_max = e.list->ncmd;
            if (cfg_dead_lists && !drec.on && gpu_list_dead(e.list, next, nn)) gpu_list_stats.dead++;
            else if (cfg_vdp1_hold && cfg_dead_lists && !cfg_diag_capture && !drec.on && gpu_list_hold(e.list, next, nn)) {
                held[b] = e;
                held_on[b] = 1;
                held_n++;
                vt_lists += sceKernelGetProcessTimeWide() - l0;
                continue;                               /* vq_done when it is drawn or dropped */
            } else {
                pend_flush(b);                          /* t36: erases kept back come first, in its scene */
                gpu_draw_list(e.list);
            }
            if (drec.on) diag_rec_event(&drec, &e);   /* before vq_done: the list is copied */
            uint64_t l1 = sceKernelGetProcessTimeWide();
            /* a list that took long (test 9: the game slowed to 15 fps waiting for this thread, with
             * no figure to tell why): what it held */
            static int slow_lists;
            if (l1 - l0 > 60000 && slow_lists < 24) {
                slow_lists++;
                rt_log("video: a slow list: %.1f ms on the CPU for %d commands, %d texels (picture %u)", (l1 - l0) / 1e3,
                       e.list->ncmd, e.list->ntex, shown_total);
            }
            vq_done(&e);
            vt_lists += l1 - l0;
            continue;
        }
        if (e.type == VQ_ERASE) {
            int b = e.buf & 1;
            if (held_on[b]) {
                if (gpu_erase_covers(&e, held[b].list)) {   /* erased over: never drawn */
                    vq_done(&held[b]);
                    held_on[b] = 0;
                    held_dropped++;
                    gpu_list_stats.dead++;
                } else {
                    held_draw(b);
                }
            }
            if (cfg_vdp1_hold && cfg_dead_lists && !cfg_diag_capture && !drec.on) {
                if (pend_n[b] == PEND_MAX) pend_flush(b);
                pend[b][pend_n[b]++] = e;               /* t36: kept back until its buffer is drawn into or shown */
                pend_kept++;
            } else {
                pend_flush(b);
                gpu_erase(e.buf, e.x1, e.y1, e.x2, e.y2, e.word);
            }
            if (drec.on) diag_rec_event(&drec, &e);
            continue;
        }
        Vdp2Snapshot *s = (Vdp2Snapshot *)e.user;
        int slot = (int)(s - snaps);
        if (drec.on && diag_wait > 0) diag_wait--;      /* skipped pictures count too */
        /* t28: a capture whose recording is over takes this picture, shown or not. Until t27 it waited
         * for a picture the video thread showed: behind (the boss of test 23, its backgrounds on the
         * CPU) it skipped every one, the recording went on, its folds redrew lists in software (140 ms
         * each) and nothing was ever captured */
        int diag_due = drec.on && diag_wait <= 0;
        int is_new = snap_new[slot] || pace_carry;
        if (snap_new[slot] && pace_carry) gap_lost++;   /* t42: the VDP1 picture carried here was never shown */
        int sync = cfg_pace && __atomic_load_n(&vdp1_half, __ATOMIC_ACQUIRE);
        /* t43: play at every second field: none of the game's pictures is left out (cfg_pace_buf, host_vblank) */
        const int keep = e.keep && !returning;
        if (!diag_due && !keep && vq_pending_frames() > 0) {     /* a newer picture is queued: skip this one */
            snap_release(slot);
            pace_behind++;
            pace_carry = is_new;                        /* the newer one shows that VDP1 picture too */
            continue;
        }
        /* pacing (pace=1). Showing whichever picture was newest when the video thread got there gave
         * pictures an uneven 1, 2 or 3 fields apart: the motion jerked (tests 9, 10).
         *   The game makes a VDP1 picture every second field (play: 25 a second, as on the Saturn):
         *   the first field of each is shown, so the pictures are evenly spaced and each new one
         *   is seen as soon as it is there.
         *   Every field (menus): every field while the video thread keeps up; when more than 30%
         *   of a second's pictures came too late (15% until t23: the dream selects at 40-48 a second
         *   went to 25), every second field, evenly, for at least 10 s (twice as long each time it
         *   had to come back to it within 10 s), back to every field when a picture's work at every
         *   field (its composition and present, and one field's lists) fitted in 14 ms for 3 s.
         *   Until t23 every second field counted two fields' lists per picture: 18 ms in the
         *   dream selects, which never went back to every field (test 20). */
        if (!diag_due && !keep && (sync ? !is_new : pace_half && pace_any && (uint32_t)(snap_field[slot] - pace_last) < 2)) {
            snap_release(slot);
            pace_skips++;
            continue;
        }
        if (sync != pace_sync_said && pace_said < 16) {
            pace_said++;
            rt_log("video: the game's VDP1 pictures come %s: %s", sync ? "every second field" : "every field or not at all",
                   sync ? "each shown at its first field" : "every field shown while the video thread keeps up");
        }
        pace_sync_said = sync;
        pace_carry = 0;
        if (pace_any) {                                 /* t42: the game's fields between two shown pictures */
            uint32_t g = snap_field[slot] - pace_last;
            gap_hist[g > 5 ? 5 : g]++;
        }
        pace_last = snap_field[slot];
        pace_any = 1;
        {   /* shown: a list held back for the buffer it shows drawn first (and the erases kept back) */
            uint64_t h0 = sceKernelGetProcessTimeWide();
            held_draw(e.buf & 1);
            pend_flush(e.buf & 1);
            vt_lists += sceKernelGetProcessTimeWide() - h0;
        }
        uint64_t c0 = sceKernelGetProcessTimeWide();
        int w, h, on_gpu = 0;
        /* the GPU time of the next list, of the VDP2 passes and of the merge: once per 250 pictures with
         * gpu_timing=2; with gpu_timing=1 once per run, in the first window of 250 pictures whose lists
         * reached TIME_CMDS commands (play: 450-700; menus fewer). Until t25 every 3000 pictures: a stop
         * of 120-310 ms each time, the "stutters" of test 22 (the CD music with them in Christmas) */
        int time_this = vt_n == 125 && (cfg_gpu_timing >= 2 || (cfg_gpu_timing == 1 && cfg_timed_pics && !vt_timed && vt_cmds_max >= TIME_CMDS));
        /* t35: up to 3 more per run (gpu_timing=1) where the GPU fell behind (the last block's picture
         * every > 34.5 ms: the top view, a boss), 1500 pictures or more apart */
        {
            extern float gpu_pic_ms_last;
            static int slow_timed;
            static unsigned pics_since_timed;
            pics_since_timed++;
            if (!time_this && vt_n == 125 && cfg_gpu_timing == 1 && cfg_timed_pics && vt_timed && slow_timed < 3 && pics_since_timed >= 1500 &&
                gpu_pic_ms_last > 34.5f) {
                time_this = 1;
                slow_timed++;
                gpu_time_brief = 1;                     /* t36: its list without the scratch draws: a shorter stop */
                rt_log("video: the GPU finished a picture every %.2f ms in the last block: this one timed (t35, %d of 3)",
                       gpu_pic_ms_last, slow_timed);
            }
            if (time_this) pics_since_timed = 0;
        }
        if (time_this) vt_timed = 1;
        if (time_this) gpu_time_next_list();
        uint32_t *t1 = NULL, *t2 = NULL;
        int via_cache = 0;
        if (cfg_vdp2_gpu) {
            /* the backgrounds on the GPU: per-line values and the textures here, the dots there */
            uint64_t w0 = sceKernelGetProcessTimeWide();
            wait_helpers();                             /* a CPU picture's band may still be drawn */
            helper_wait_us += sceKernelGetProcessTimeWide() - w0;
            GpuVdp2Up up;
            gpu_vdp2_upload(&up);
            if (time_this) gpu_vdp2_time();
            /* vdp2_gpu=2: from the cell cache (vdp2_cache.h); the prepare compares the VRAM in
             * vtrack, so the VRAM uploads below take the pages without comparing again */
            if (cfg_vdp2_gpu == 2) {
                int cache_ok = gpu_vdp2_cache_prepare(s, vtrack, &cpic, cline, up.cram, &mp);
                if (cache_ok) {
                    uint64_t m0 = sceKernelGetProcessTimeWide();
                    if (cpic.display_on) {
                        memcpy(up.line2, cline, (size_t)cpic.h * VDP2C_LINE_W * 4);
                        if (cpic.bitmaps) vt_pages += vram_upload(s, up.vram, 0);
                    }
                    uint64_t m1 = sceKernelGetProcessTimeWide();
                    gpu_vdp2_hide(e.buf, &mp);           /* T1 skips the dots under sprites (vdp2_sprite_skip) */
                    gpu_vdp2_compose_cache(&cpic);
                    uint64_t m2 = sceKernelGetProcessTimeWide();
                    vt_prep += m0 - c0;
                    vt_copy += m1 - m0;
                    vt_gl += m2 - m1;
                    vt_gpu++;
                    on_gpu = via_cache = 1;
                } else if (!cache_said[cpic.why]++) {
                    rt_log("vdp2: a picture not drawn from the cell cache (%s): passes L / C; the next ones are counted",
                           vdp2c_why_text[cpic.why]);
                }
            }
            if (!on_gpu && gpu_vdp2_passes_ready() && vdp2_gpu_prepare(s, &vpic, vline, up.cram, &mp)) {
                uint64_t m0 = sceKernelGetProcessTimeWide();
                if (vpic.display_on) {
                    vt_pages += vram_upload(s, up.vram, cfg_vdp2_gpu != 2);
                    memcpy(up.line, vline, (size_t)vpic.h * VDP2G_LINE_W * 4);
                }
                uint64_t m1 = sceKernelGetProcessTimeWide();
                gpu_vdp2_compose(&vpic);
                uint64_t m2 = sceKernelGetProcessTimeWide();
                vt_prep += m0 - c0;
                vt_copy += m1 - m0;
                vt_gl += m2 - m1;
                vt_gpu++;
                on_gpu = 1;
            } else if (!on_gpu && !fallback_said++) {
                rt_log("vdp2: a picture composed on the CPU (%s); the next ones are not logged",
                       !gpu_vdp2_passes_ready() ? "no layer target for passes L / C" : vpic.why ? vpic.why : "?");
            }
        }
        if (!on_gpu) {
            snap_size(s, &w, &h);
            gpu_planes(w, h, &t1, &t2);
            compose_bands(s, t1, t2, &mp);
        }
        compose_us = sceKernelGetProcessTimeWide() - c0;
        vt_compose += compose_us;
        uint64_t p0 = sceKernelGetProcessTimeWide();
        if (returning) return_video();                 /* drawn during the return: the fade of now */
        set_vsync(cfg_vsync && field_hz == 60 && !returning && (sync || pace_half) ? 2 : 0);
        gpu_next_vblank(snap_vb[slot]);
        gpu_present(e.buf, &mp);
        /* t43: the game's rest (cfg_pace_buf), when what is on the screen is older than pace_latency; one
         * asked is seen some pictures later */
        {
            static int rest_wait;
            if (rest_wait > 0) rest_wait--;
            else if (keep && cfg_vsync && field_hz == 60 && gpu_latency() > cfg_pace_lat) {
                __atomic_store_n(&slip_req, 1, __ATOMIC_RELEASE);
                rest_wait = 6;
            }
        }
        vt_present += sceKernelGetProcessTimeWide() - p0;
        if (++vt_n == 250) {
            uint64_t now2 = sceKernelGetProcessTimeWide();
            static uint64_t stats_us;                   /* t29: how long the last one of these blocks took */
            rt_log("video: 250 pictures in %.1f s: per picture lists %.1f ms, compose %.1f ms, present %.1f ms "
                   "(of which waiting for the GPU in the swap %.1f ms), idle/other %.1f ms; the last statistics took %.1f ms",
                   (now2 - vt_t0) / 1e6, vt_lists / 250e3, vt_compose / 250e3, vt_present / 250e3,
                   (gpu_swap_us - vt_swap0) / 250e3,
                   ((now2 - vt_t0) - vt_lists - vt_compose - vt_present) / 250e3, stats_us / 1e3);
            /* the GPU backgrounds: CPU time per GPU picture in the preparation, the texture copies
             * and the GL calls of the two passes (the GPU's own time shows in the swap wait) */
            if (vt_gpu)
                rt_log("video: backgrounds of %d of 250 pictures on the GPU: prepare %.2f ms, copies %.2f ms (%.1f VRAM pages of 2 KB), "
                       "passes %.2f ms", vt_gpu, vt_prep / (vt_gpu * 1e3), vt_copy / (vt_gpu * 1e3), vt_pages / (double)vt_gpu,
                       vt_gl / (vt_gpu * 1e3));
            if (vtrack) {
                static unsigned long looked0;
                rt_log("video: VRAM pages of 2 KB looked at (t43: only those written since the last picture) %.1f per picture of %d",
                       (vtrack->looked - looked0) / 250.0, VDP2G_PAGES);
                looked0 = vtrack->looked;
            }
            /* the VDP1 lists (gpu_draw_list), per picture: what they held and where their time went */
            {
                static GpuListStats ls0;
                GpuListStats ls = gpu_list_stats, d;
                d.plan_us = ls.plan_us - ls0.plan_us; d.tex_us = ls.tex_us - ls0.tex_us;
                d.setup_us = ls.setup_us - ls0.setup_us; d.draw_us = ls.draw_us - ls0.draw_us;
                d.lists = ls.lists - ls0.lists; d.cmds = ls.cmds - ls0.cmds; d.draws = ls.draws - ls0.draws;
                d.atlases_made = ls.atlases_made - ls0.atlases_made;
                d.texels = ls.texels - ls0.texels; d.verts = ls.verts - ls0.verts;
                d.atlas_us = ls.atlas_us - ls0.atlas_us; d.atlas_waits = ls.atlas_waits - ls0.atlas_waits;
                d.atlases_new = ls.atlases_new - ls0.atlases_new;
                d.affine_draws = ls.affine_draws - ls0.affine_draws; d.dead = ls.dead - ls0.dead;
                d.tex_reused = ls.tex_reused - ls0.tex_reused;
                ls0 = ls;
                rt_log("video: lists per picture: %.1f lists drawn (%.1f skipped as never seen), %.0f commands, %.0f texels copied "
                       "(%.0f found in the atlas), "
                       "%.0f corners, %.1f draws (%.1f affine), %.2f atlases started (%u waits for the GPU, %u textures made); plan %.2f ms, "
                       "texels %.2f ms (next atlas %.2f), set-up %.2f ms, draw calls %.2f ms",
                       d.lists / 250.0, d.dead / 250.0, d.cmds / 250.0, d.texels / 250.0, d.tex_reused / 250.0, d.verts / 250.0,
                       d.draws / 250.0,
                       d.affine_draws / 250.0, d.atlases_made / 250.0, d.atlas_waits, d.atlases_new, d.plan_us / 250e3, d.tex_us / 250e3,
                       d.atlas_us / 250e3, d.setup_us / 250e3, d.draw_us / 250e3);
                static unsigned hn0, hd0, hx0, pk0;
                if (cfg_vdp1_hold)
                    rt_log("video: lists held back (no queued picture showed them): %.2f per picture, of them %.2f drawn later, "
                           "%.2f erased over (never drawn); erases kept back for their list's scene (t36) %.2f per picture",
                           (held_n - hn0) / 250.0, (held_drawn - hd0) / 250.0, (held_dropped - hx0) / 250.0, (pend_kept - pk0) / 250.0);
                hn0 = held_n;
                hd0 = held_drawn;
                hx0 = held_dropped;
                pk0 = pend_kept;
            }
            if (cfg_vdp2_gpu == 2) gpu_vdp2_log(250);
            rt_log("video: rhythm (t42): the game's fields from one shown picture to the next: 1 %u, 2 %u, 3 %u, 4 %u, 5 or more %u; "
                   "VDP1 pictures never shown %u; fields the game rested (pace_buffer=%d, pace_latency=%d) %u", gap_hist[1], gap_hist[2],
                   gap_hist[3], gap_hist[4], gap_hist[5], gap_lost, cfg_pace_buf, cfg_pace_lat, __atomic_exchange_n(&slips, 0, __ATOMIC_RELAXED));
            {   /* t44: the game thread counts them; read without a lock, only for the log */
                static unsigned ch0[6];
                unsigned ch[6];
                for (int i = 1; i < 6; i++) { unsigned v = vdp1_change_hist[i]; ch[i] = v - ch0[i]; ch0[i] = v; }
                rt_log("video: the game's own rhythm (t44): fields it took for each of its pictures: 1 %u, 2 %u, 3 %u, 4 %u, 5 or more %u",
                       ch[1], ch[2], ch[3], ch[4], ch[5]);
            }
            memset(gap_hist, 0, sizeof gap_hist);
            gap_lost = 0;
            gpu_log_timing();
            stats_us = sceKernelGetProcessTimeWide() - now2;
            vt_n = 0; vt_lists = vt_compose = vt_present = 0; vt_t0 = now2; vt_swap0 = gpu_swap_us;
            pace_lists0 = 0;                    /* (until t23 the next difference wrapped: that second never fitted) */
            vt_win++;
            vt_cmds_max = 0;
            vt_gpu = 0; vt_prep = vt_copy = vt_gl = 0; vt_pages = 0;
        }
        if (cfg_check && ++pictures % 250 == 50) check_picture(s, e.buf, on_gpu);
        shown_total++;
        if (drec.on && diag_wait <= 0) {
            diag_capture_vita(s, e.buf, on_gpu, t1, t2, &mp, via_cache ? NULL : &vpic, via_cache ? NULL : vline,
                              via_cache ? &cpic : NULL, via_cache ? cline : NULL, shown_total);
            drec.on = 0;
        } else if (!drec.on && __atomic_exchange_n(&diag_req, 0, __ATOMIC_ACQ_REL)) {
            diag_start(shown_total);
        }
        snap_release(slot);
        count++;
        uint64_t now = sceKernelGetProcessTimeWide();
        pace_busy += now - c0;                          /* this picture's composition and present */
        pace_lst += vt_lists - pace_lists0;             /* the lists (every field's, shown or not) */
        pace_lists0 = vt_lists;
        {   /* a picture that took long: where its time went (the swap waits for the GPU) */
            static int slow_pics;
            if (now - c0 > 100000 && slow_pics < 24) {
                slow_pics++;
                rt_log("video: a slow picture: %.1f ms (compose %.1f ms, present %.1f ms) (picture %u)", (now - c0) / 1e3,
                       compose_us / 1e3, (now - p0) / 1e3, shown_total);
            }
        }
        if (now - t0 >= 1000000) {
            shown_fps = count;
            /* the every-field mode's fallback (above), judged once a second */
            if (cfg_pace && !__atomic_load_n(&vdp1_half, __ATOMIC_ACQUIRE)) {
                if (!pace_half) {
                    pace_since_full++;
                    if (pace_behind * 100 > (unsigned)(count + pace_behind) * 30) {
                        pace_half = 1;
                        pace_good = 0;
                        pace_hold = pace_since_full < 10 ? (pace_hold < 160 ? pace_hold * 2 : pace_hold) : 10;
                        pace_left = pace_hold;
                        if (pace_said < 16) {
                            pace_said++;
                            rt_log("video: %d pictures shown, %u late in 1 s: every second field for %d s at least", count,
                                   pace_behind, pace_hold);
                        }
                    }
                } else {
                    if (pace_left > 0) pace_left--;
                    uint64_t fields = (now - t0) / FRAME_US;
                    uint64_t per = count ? pace_busy / (uint64_t)count + pace_lst / (fields ? fields : 1) : 0;
                    pace_good = count && per < FRAME_US * 7 / 10 ? pace_good + 1 : 0;   /* 14 ms at 50 Hz */
                    if (pace_left == 0 && pace_good >= 3) {
                        pace_half = 0;
                        pace_since_full = 0;
                        if (pace_said < 16) {
                            pace_said++;
                            rt_log("video: %.1f ms of work per picture: every field again", per / 1000.0);
                        }
                    }
                }
            }
            pace_busy = pace_lst = 0;
            pace_behind = pace_skips = 0;
            count = 0;
            t0 = now;
        }
    }
}

/* ---- pad: a Saturn 3D control pad (the left stick is its analog stick) ---------------------- */
static SceCtrlData pad_now;
static uint64_t pad_t;

/* t32: debug modes, L + R + TRIANGLE cycles them (logged with the game frame): to tell, in a place
 * of the game that is long to reach (test 27: the top view of Mystic Forest's fourth lap, its 3D
 * models missing from the VDP1 lists), which part of the port is at fault while playing there.
 *   0 as always;
 *   1 the games' culling as in 4:3 (widescreen's widened bounds off: rt_ws_x 0, recomp.py WS_TUNE);
 *   2 the level's code (the overlays at 0x060B0000-0x060CFFFF) run by the interpreter;
 *   3 the main program (0x06004000-0x060AFFFF) run by the interpreter (slow).
 * TRIANGLE (the Saturn's X) is hidden from the game while L and R are held. */
static int dbg_mode;
static void debug_mode_next(void)
{
    extern int rt_ws_cull_off;
    extern uint32_t rt_interp_lo, rt_interp_hi;
    static const char *const what[4] = {"as always", "the culling as in 4:3 (widescreen bounds off)",
                                        "the level's overlays (0x060B0000-0x060CFFFF) interpreted",
                                        "the main program (0x06004000-0x060AFFFF) interpreted (slow)"};
    dbg_mode = (dbg_mode + 1) % 4;
    rt_ws_cull_off = dbg_mode == 1;
    rt_interp_lo = dbg_mode == 2 ? 0x060B0000u : dbg_mode == 3 ? 0x06004000u : 0u;
    rt_interp_hi = dbg_mode == 2 ? 0x060D0000u : dbg_mode == 3 ? 0x060B0000u : 0u;
    rt_log("debug: L + R + TRIANGLE at game frame %d: mode %d, %s", rt_frame_count(), dbg_mode, what[dbg_mode]);
}

static void pad_read(void)
{
    uint64_t t = sceKernelGetProcessTimeWide();
    if (t - pad_t < 2000) return;            /* the SMPC asks a few times per frame */
    pad_t = t;
    sceCtrlPeekBufferPositive(0, &pad_now, 1);
    const uint32_t raw = pad_now.buttons, lr = SCE_CTRL_LTRIGGER | SCE_CTRL_RTRIGGER;
    /* L + R + SELECT held together: a diagnostic capture (once per press). The three buttons are
     * hidden from the game while all are held (SELECT is the Saturn's Z) */
    {
        const uint32_t combo = lr | SCE_CTRL_SELECT;
        static int combo_held;
        int held = (raw & combo) == combo;
        /* t27: each step of a capture logged (a capture asked in test 22 left the sound alone and the
         * log of that run was not kept: where it stopped is now in the log) */
        static uint64_t asked_t;
        static int asked_said;
        if (asked_t && !asked_said && t - asked_t > 3000000) {
            asked_said = 1;
            if (__atomic_load_n(&diag_req, __ATOMIC_ACQUIRE))
                rt_log("diag: the capture asked 3 s ago was not taken by the video thread yet");
            else if (drec.on)
                rt_log("diag: the capture asked 3 s ago is still %s", diag_wait > 0 ? "recording the VDP1" : "being drawn / written");
        }
        if (held && !combo_held) {
            if (diag_ok) {
                if (diag_ram) {                                      /* t32: the RAM as it is now */
                    memcpy(diag_ram, sat->hwram, 0x100000);
                    memcpy(diag_ram + 0x100000, sat->lwram, 0x100000);
                    const SH2 *m = &cpu_master;
                    snprintf(diag_regs, sizeof diag_regs, "game frame %d\nmaster: pc %08X pr %08X gbr %08X vbr %08X mach %08X macl %08X sr %03X\n"
                             "r0-7 %08X %08X %08X %08X %08X %08X %08X %08X\nr8-15 %08X %08X %08X %08X %08X %08X %08X %08X\n",
                             rt_frame_count(), m->pc, m->pr, m->gbr, m->vbr, m->mach, m->macl, sh2_get_sr((SH2 *)m),
                             m->r[0], m->r[1], m->r[2], m->r[3], m->r[4], m->r[5], m->r[6], m->r[7],
                             m->r[8], m->r[9], m->r[10], m->r[11], m->r[12], m->r[13], m->r[14], m->r[15]);
                    __atomic_store_n(&diag_ram_have, 1, __ATOMIC_RELEASE);
                }
                __atomic_store_n(&diag_req, 1, __ATOMIC_RELEASE);   /* diag_capture=1 */
                asked_t = t;
                asked_said = 0;
                rt_log("diag: L + R + SELECT at game frame %d: a picture capture asked", rt_frame_count());
            } else rt_log("diag: L + R + SELECT: no picture capture (%s)%s", cfg_diag_capture ? "its buffers could not be allocated at start" :
                        "diag_capture=1 was not read from config.txt", srec_go >= 0 ? ", the sound only" : "");
            if (srec_go >= 0) sceKernelSignalSema(srec_go, 1);            /* sound_record=1 (default) */
            snd_cmd_dump();                                               /* t43: the last sound commands */
        }
        combo_held = held;
        if (held) pad_now.buttons &= ~combo;
    }
    /* t32: L + R + TRIANGLE: the next debug mode (debug_mode_next) */
    {
        const uint32_t combo = lr | SCE_CTRL_TRIANGLE;
        static int dbg_held;
        int held = (raw & combo) == combo;
        if (held && !dbg_held) debug_mode_next();
        dbg_held = held;
        if (held) pad_now.buttons &= ~SCE_CTRL_TRIANGLE;
    }
    /* L + R + START: back to the launcher (return_start). START is hidden from the game while L
     * and R are both held, so that the combination never pauses it (L and R alone still reach it) */
    if ((raw & lr) == lr) {
        if (raw & SCE_CTRL_START) return_start(t, "L + R + START");
        pad_now.buttons &= ~SCE_CTRL_START;
    }
    /* START + SELECT held for 2 seconds: back to the launcher too */
    static uint64_t combo_t;
    if ((raw & (SCE_CTRL_START | SCE_CTRL_SELECT)) == (SCE_CTRL_START | SCE_CTRL_SELECT)) {
        if (!combo_t) combo_t = t;
        else if (t - combo_t > 2000000) return_start(t, "START + SELECT");
    } else {
        combo_t = 0;
    }
    /* while it returns, the game sees a pad at rest */
    if (__atomic_load_n(&return_on, __ATOMIC_ACQUIRE)) {
        pad_now.buttons = 0;
        pad_now.lx = pad_now.ly = 128;
    }
}

int host_pad_analog(int *x, int *y, int *l, int *r)
{
    pad_read();
    /* a small dead zone around the centre */
    int lx = pad_now.lx, ly = pad_now.ly;
    *x = (lx > 112 && lx < 144) ? 128 : lx;
    *y = (ly > 112 && ly < 144) ? 128 : ly;
    *l = (pad_now.buttons & SCE_CTRL_LTRIGGER) ? 255 : 0;
    *r = (pad_now.buttons & SCE_CTRL_RTRIGGER) ? 255 : 0;
    return 1;
}

uint32_t host_pad(void)
{
    pad_read();
    SceCtrlData c = pad_now;
    uint32_t b = 0, k = c.buttons;
    if (k & SCE_CTRL_RIGHT) b |= 1u << 15;
    if (k & SCE_CTRL_LEFT) b |= 1u << 14;
    if (k & SCE_CTRL_DOWN) b |= 1u << 13;
    if (k & SCE_CTRL_UP) b |= 1u << 12;
    if (k & SCE_CTRL_START) b |= 1u << 11;
    if (k & SCE_CTRL_CROSS) b |= 1u << 10;      /* A */
    if (k & SCE_CTRL_SQUARE) b |= 1u << 9;      /* C (t29: circle was C, square B) */
    if (k & SCE_CTRL_CIRCLE) b |= 1u << 8;      /* B */
    if (k & SCE_CTRL_RTRIGGER) b |= 1u << 7;    /* R */
    if (k & SCE_CTRL_TRIANGLE) b |= 1u << 6;    /* X */
    if (k & SCE_CTRL_SELECT) b |= 1u << 4;      /* Z (test 17; it was Y) */
    if (k & SCE_CTRL_LTRIGGER) b |= 1u << 3;    /* L */
    return b;
}

/* ---- sound: the 68000 + SCSP run here, as fast as the output takes the samples --------------- */
#define AGRAIN 512
void host_audio(const int16_t *s, int n) { (void)s; (void)n; }

/* the sound thread does no file I/O: the game thread writes its figures to the log */
static volatile double snd_avg_ms, snd_worst_ms, snd_fx_ms, snd_fx_worst_ms, snd_scsp_ms, snd_m68k_ms, snd_wait_ms;
static volatile unsigned snd_n_late, snd_n_sh2_blk;
static unsigned snd_standins;                /* blocks played without the effects (output thread), since the last figures */
static int snd_stats_new;
static unsigned snd_underruns;               /* blocks the output found no sound for (silence sent) */
extern unsigned snd_n_sh2, snd_us_aside, snd_us_lock, snd_us_scsp, snd_us_m68k;   /* snd_saturn.cpp */
void snd_run_dry(int n, int32_t *lr, int32_t *mix);
void snd_finish(int n, const int32_t *lr, const int32_t *mix, int16_t *out, int dsp);

/* The sound in three threads:
 *   sound (core 2): the 68000 and the SCSP's slots make a block's direct mix and effect sends
 *     (snd_run_dry: test 12, 6-7 ms of each 11.6 ms block in NiGHTS's flight, 2.5-4.5 in Christmas);
 *   effects (any core, below the game, the video, the sound and the CD-DA threads: their idle time):
 *     the effects DSP and the final mix (snd_finish: ~3 ms of CPU per block);
 *   sound out (core 2, above the sound): the CD-DA, the fade of the return to the launcher and
 *     sceAudioOutOutput.
 * The blocks go round a ring of NBLK. The effects thread takes them in order (blk_fin, by
 * compare-and-swap). The output never waits on it for more than a few ms: a block the effects
 * thread has not taken is finished by the output thread without the DSP, and one it is still busy
 * with is played without the DSP from its direct mix (a stand-in) while the effects thread finishes
 * it anyway (the DSP's echo goes on right) and then frees it. Test 12 (the effects thread on cores 0
 * and 1 only, and a block it had taken waited for: with both cores busy it was held for up to
 * 60 ms): ~1000 blocks of silence in a few minutes, crackling and broken effects.
 * sound_dsp=0: the sound thread finishes every block, without the DSP. */
#define NBLK 6                       /* 70 ms of blocks: the effects thread may fall that far behind (t22; 4 before) */
enum { BLK_FREE, BLK_DRY, BLK_BUSY, BLK_READY, BLK_PLAYED, BLK_GONE };
#define BLK_TAG(n, s) ((n) << 3 | (s))       /* block number << 3 | state: no mix-up with the ring's next round */
static struct {
    int32_t lr[AGRAIN * 2];      /* the slots' direct mix, before the effects and the clamp */
    int32_t mix[AGRAIN * 16];    /* the effect sends */
    int16_t out[AGRAIN * 2];
    unsigned tag;
} blk[NBLK];
static int16_t standin[2][AGRAIN * 2];      /* the output's stand-ins (two: the output may still read the last) */
static unsigned blk_fin;         /* the next block for the effects thread */
static SceUID blk_free = -1, blk_dry = -1, blk_ready = -1;   /* semaphores: wake-ups of the sound, effects and output threads */
static int aout_port = -1;
static int snd_fx_on;            /* the effects thread finishes the blocks (sound_dsp 1 or 2) */

static unsigned blk_state(int i) { return __atomic_load_n(&blk[i].tag, __ATOMIC_ACQUIRE); }
static void blk_set(int i, unsigned tag) { __atomic_store_n(&blk[i].tag, tag, __ATOMIC_RELEASE); }
static int blk_cas(int i, unsigned from, unsigned to)
{
    return __atomic_compare_exchange_n(&blk[i].tag, &from, to, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

/* the next block for the effects thread, if it is made (dry): 1 and its number in *k if this thread
 * got it (it is then BUSY) */
static int blk_take(unsigned *k)
{
    unsigned n = __atomic_load_n(&blk_fin, __ATOMIC_ACQUIRE);
    if (!blk_cas((int)(n % NBLK), BLK_TAG(n, BLK_DRY), BLK_TAG(n, BLK_BUSY))) return 0;
    __atomic_store_n(&blk_fin, n + 1, __ATOMIC_RELEASE);
    *k = n;
    return 1;
}

static void blk_release(int i)
{
    blk_set(i, BLK_FREE);
    sceKernelSignalSema(blk_free, 1);
}

/* sound_record=1: the last SREC_SECONDS of what the Vita plays (after the CD-DA and the fades), kept
 * in RAM; L + R + SELECT (the diagnostic capture) also writes them as <game>/diag/sound_NNN.wav, in
 * a thread of its own (below everything: the game goes on). To compare a sound with Mednafen's. */
#define SREC_SECONDS 30
#define SREC_FRAMES ((44100 * SREC_SECONDS / AGRAIN) * AGRAIN)
static int cfg_sound_record = 1;
static int cfg_fx_high = 0;             /* sound_fx_high=1: the effects thread above the game and video threads */
static int cfg_fx_core3 = 1;            /* sound_fx_core3: the effects thread on the fourth core when the system allows it */
static int16_t *srec_buf;               /* SREC_FRAMES stereo frames */
static volatile unsigned srec_blocks;   /* blocks written so far (the next one at (srec_blocks % ...) * AGRAIN) */
static void srec_put(const int16_t *o)
{
    if (!srec_buf) return;
    unsigned b = srec_blocks;
    memcpy(srec_buf + (size_t)(b % (SREC_FRAMES / AGRAIN)) * AGRAIN * 2, o, (size_t)AGRAIN * 4);
    __atomic_store_n(&srec_blocks, b + 1, __ATOMIC_RELEASE);
}

static int srec_thread(SceSize args, void *argp)
{
    (void)args; (void)argp;
    for (;;) {
        sceKernelWaitSema(srec_go, 1, NULL);
        unsigned end = __atomic_load_n(&srec_blocks, __ATOMIC_ACQUIRE), nb = SREC_FRAMES / AGRAIN;
        unsigned n = end < nb ? end : nb, first = end - n;
        char dir[300], path[340];
        snprintf(dir, sizeof dir, "%s/diag", data_dir);
        sceIoMkdir(dir, 0777);
        SceIoStat st;
        int k;
        for (k = 0; k < 1000; k++) {
            snprintf(path, sizeof path, "%s/sound_%03d.wav", dir, k);
            if (sceIoGetstat(path, &st) < 0) break;
        }
        SceUID fd = k < 1000 ? sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777) : -1;
        if (fd < 0) { rt_log("sound record: cannot write %s", path); continue; }
        uint32_t bytes = n * AGRAIN * 4;
        uint8_t h[44] = {'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ', 16, 0, 0, 0, 1, 0, 2, 0,
                         0x44, 0xAC, 0, 0, 0x10, 0xB1, 2, 0, 4, 0, 16, 0, 'd', 'a', 't', 'a', 0, 0, 0, 0};
        uint32_t riff = bytes + 36;
        memcpy(h + 4, &riff, 4);
        memcpy(h + 40, &bytes, 4);
        sceIoWrite(fd, h, sizeof h);
        /* oldest first; the output goes on meanwhile and may overwrite the first blocks written last
         * (written in 64 KB pieces, the oldest end first, it stays ahead of them) */
        for (unsigned b = first; b < end;) {
            unsigned at = b % nb, m = end - b < 32 ? end - b : 32;
            if (at + m > nb) m = nb - at;                /* up to the ring's end, the rest from its start */
            sceIoWrite(fd, srec_buf + (size_t)at * AGRAIN * 2, (SceSize)m * AGRAIN * 4);
            b += m;
        }
        sceIoClose(fd);
        rt_log("sound record: the last %.1f s played written to %s", n * (double)AGRAIN / 44100.0, path);
    }
    return 0;
}

static int audio_out_thread(SceSize args, void *argp)
{
    (void)args; (void)argp;
    static int16_t quiet[AGRAIN * 2];
    static int ret_gain = 65536;
    unsigned r = 0;
    int held = -1, si = 0;       /* held: the block the output was last given (freed after the next) */
    for (;;) {
        int i = (int)(r % NBLK);
        int16_t *o = NULL;
        int gone = 0;
        /* wait a little (up to 4 ms) for the effects thread */
        SceUInt to = 4000;
        while (blk_state(i) != BLK_TAG(r, BLK_READY) && sceKernelWaitSema(blk_ready, 1, &to) == 0) {}
        unsigned tg = blk_state(i);
        unsigned k;
        if (tg == BLK_TAG(r, BLK_READY)) {
            o = blk[i].out;
        } else if (tg == BLK_TAG(r, BLK_DRY) && blk_take(&k)) {
            /* not taken by the effects thread: finished here, without the DSP (k == r: the blocks
             * before were all taken or played) */
            snd_finish(AGRAIN, blk[i].lr, blk[i].mix, blk[i].out, 0);
            o = blk[i].out;
            __atomic_add_fetch(&snd_standins, 1, __ATOMIC_RELAXED);
        } else if (tg == BLK_TAG(r, BLK_BUSY)) {
            /* the effects thread is on it: a stand-in without the DSP; the block is then its to free */
            int16_t *s = standin[si];
            si ^= 1;
            snd_finish(AGRAIN, blk[i].lr, blk[i].mix, s, 0);
            if (blk_cas(i, BLK_TAG(r, BLK_BUSY), BLK_TAG(r, BLK_GONE))) {
                o = s;
                gone = 1;
                __atomic_add_fetch(&snd_standins, 1, __ATOMIC_RELAXED);
            } else if (blk_state(i) == BLK_TAG(r, BLK_READY)) {
                o = blk[i].out;  /* it finished meanwhile */
            }
        }
        if (o) {
            if (!gone) blk_set(i, BLK_TAG(r, BLK_PLAYED));
            cdda_mix(o, AGRAIN);
            /* the return to the launcher: down to silence with the picture (the level squared, closer
             * to how loud it sounds, as the launcher's fades), ramped over the block (no clicks) */
            int64_t rd = return_elapsed();
            if (rd >= 0) {
                float lv = return_level(rd);
                int g1 = (int)(lv * lv * 65536.0f);
                for (int j = 0; j < AGRAIN; j++) {
                    int32_t g = ret_gain + (g1 - ret_gain) * (j + 1) / AGRAIN;
                    o[2 * j] = (int16_t)(((int32_t)o[2 * j] * g) >> 16);
                    o[2 * j + 1] = (int16_t)(((int32_t)o[2 * j + 1] * g) >> 16);
                }
                ret_gain = g1;
            }
            srec_put(o);
            sceAudioOutOutput(aout_port, o);
            if (held >= 0) blk_release(held);   /* the one before is played */
            held = gone ? -1 : i;
            r++;
        } else {
            /* not made yet (the sound thread behind): silence for this block */
            if (r) __atomic_add_fetch(&snd_underruns, 1, __ATOMIC_RELAXED);
            sceAudioOutOutput(aout_port, quiet);
            if (held >= 0) blk_release(held);
            held = -1;
        }
    }
    return 0;
}

/* the effects thread: the DSP and the final mix of the blocks, in order */
/* the effects thread on the fourth core (core 3, the system's: SCE_KERNEL_CPU_MASK_SYSTEM), when the
 * system lets an application use it (a plugin): fx_alive once it runs; fx_abandon when it did not
 * start in time and the usual thread took over (it then never touches a block: the DSP must see
 * the blocks in order, by one thread) */
static volatile int fx_alive, fx_abandon;

static int effects_thread(SceSize args, void *argp)
{
    (void)args; (void)argp;
    uint64_t acc = 0, worst = 0;
    int n = 0;
    __atomic_store_n(&fx_alive, 1, __ATOMIC_RELEASE);
    if (__atomic_load_n(&fx_abandon, __ATOMIC_ACQUIRE)) return 0;
    for (;;) {
        sceKernelWaitSema(blk_dry, 1, NULL);
        unsigned k;
        while (blk_take(&k)) {
            int i = (int)(k % NBLK);
            uint64_t t0 = sceKernelGetProcessTimeWide();
            snd_finish(AGRAIN, blk[i].lr, blk[i].mix, blk[i].out, 1);
            if (blk_cas(i, BLK_TAG(k, BLK_BUSY), BLK_TAG(k, BLK_READY))) sceKernelSignalSema(blk_ready, 1);
            else blk_release(i);         /* GONE: the output played a stand-in */
            uint64_t dt = sceKernelGetProcessTimeWide() - t0;
            acc += dt;
            if (dt > worst) worst = dt;
            if (++n == 250) {
                snd_fx_ms = acc / 250000.0;
                snd_fx_worst_ms = worst / 1000.0;
                acc = worst = 0;
                n = 0;
            }
        }
    }
    return 0;
}

static void log_sound_stats(void)
{
    unsigned sc[6];
    snd_cmd_stats(sc);
    if (__atomic_exchange_n(&snd_stats_new, 0, __ATOMIC_ACQ_REL))
        rt_log("sound: %.2f ms to make each 11.6 ms block (worst %.2f; about %.2f the SCSP's slots, %.2f the 68000, %.2f waiting "
               "for the SH-2 (%.1f accesses per block)), effects %.2f ms per block (worst %.2f) in their own thread, %u of the last 500 "
               "blocks without them (the effects thread late), %u blocks of silence so far; CD-DA frames the decoder did not "
               "have in time (t31) %u; models the master transformed itself, the slave out of polygon places (t34) %u; the game's "
               "DMA transfer tables (t37): at most %d / %d entries, entries replaced at the 85th place %u / %u; polygons past the "
               "depth lists' 512 buckets, dropped (t40) %u; sound commands (t43) %u: %u sounds started, %u refused by the driver, "
               "%u notes, %u of them on a voice still loud; effects the game itself did not play, their channel busy (t44) %u",
               snd_avg_ms, snd_worst_ms, snd_scsp_ms, snd_m68k_ms, snd_wait_ms, snd_n_sh2_blk / 500.0, snd_fx_on ? snd_fx_ms : 0.0,
               snd_fx_on ? snd_fx_worst_ms : 0.0, snd_n_late, snd_underruns, cdda_short(), rt_slave_full_n,
               rt_dmatab_max[0] / 12 + 1, rt_dmatab_max[1] / 12 + 1, rt_dmatab_capped[0], rt_dmatab_capped[1], rt_sort_far,
               sc[0], sc[1], sc[2], sc[3], sc[4], sc[5]);
}

static int audio_thread(SceSize args, void *argp)
{
    (void)args; (void)argp;
    aout_port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_BGM, AGRAIN, 44100, SCE_AUDIO_OUT_MODE_STEREO);
    if (aout_port < 0) { rt_log("sceAudioOutOpenPort failed: %08X", aout_port); return 0; }
    blk_free = sceKernelCreateSema("blk_free", 0, NBLK, 1 << 20, NULL);
    blk_dry = sceKernelCreateSema("blk_dry", 0, 0, 1 << 20, NULL);
    blk_ready = sceKernelCreateSema("blk_ready", 0, 0, 1 << 20, NULL);
    SceUID ot = sceKernelCreateThread("sound out", audio_out_thread, 0x10000100 - 20, 0x4000, 0, SCE_KERNEL_CPU_MASK_USER_2, NULL);
    if (blk_free < 0 || blk_dry < 0 || blk_ready < 0 || ot < 0) {
        rt_log("FATAL: the sound output not set up (%08X %08X %08X %08X)", (unsigned)blk_free, (unsigned)blk_dry,
               (unsigned)blk_ready, (unsigned)ot);
        return 0;
    }
    /* below the game and video threads (0x10000100), the sound (-10) and the CD-DA decoder (+10), above
     * the helpers (+20): the idle time of any core (core 2's above all: the sound thread works ~30-60%
     * of it); on core 2 alone if the three cores are refused, without the effects if no thread can be
     * made */
    /* sound_fx_high=1 (t21's default): above the game and the video threads, on cores 1 and 2. Test
     * 18: in play the effects take ~6.2 ms of each 11.6 ms block (half a core, not the 2.4 ms of the
     * menus): above the video thread they halved its share of core 1 and play fell to 8-20 fps. Back
     * below them by default (sound_fx_high=0), with NBLK 6 blocks to fall behind by (t20: up to 8%
     * of the blocks in play went without the effects with 4) */
    SceUID ft = 0;
    int fx3 = 0;                                          /* the effects thread runs on the fourth core */
    if (snd_fx_on && cfg_fx_core3) {
        /* the fourth core first (sound_fx_core3=1): the effects alone on a core of their own, with
         * nothing to take from the game, the video or the sound threads */
        SceUID t3 = sceKernelCreateThread("effects", effects_thread, 0x10000100 - 5, 0x4000, 0, SCE_KERNEL_CPU_MASK_SYSTEM, NULL);
        if (t3 >= 0 && sceKernelStartThread(t3, 0, NULL) >= 0) {
            for (int w = 0; w < 40 && !__atomic_load_n(&fx_alive, __ATOMIC_ACQUIRE); w++) sceKernelDelayThread(5000);
            if (__atomic_load_n(&fx_alive, __ATOMIC_ACQUIRE)) {
                rt_log("sound: the effects thread on the fourth core (core 3)");
                fx3 = 1;                                   /* running: none of the others */
            } else {
                __atomic_store_n(&fx_abandon, 1, __ATOMIC_RELEASE);
                rt_log("sound: the effects thread on the fourth core did not start in 200 ms: on the usual cores");
            }
        } else {
            rt_log("sound: the fourth core is not open to applications (%08X): the effects on the usual cores", (unsigned)t3);
        }
    }
    if (snd_fx_on && cfg_fx_high && !fx3) {
        ft = sceKernelCreateThread("effects", effects_thread, 0x10000100 - 5, 0x4000, 0,
                                   SCE_KERNEL_CPU_MASK_USER_1 | SCE_KERNEL_CPU_MASK_USER_2, NULL);
        if (ft < 0) rt_log("sound: the effects thread not made above the video thread (%08X): below it", (unsigned)ft);
    }
    if (snd_fx_on && !fx3 && ft <= 0) {
        ft = sceKernelCreateThread("effects", effects_thread, 0x10000100 + 15, 0x4000, 0,
                                   SCE_KERNEL_CPU_MASK_USER_0 | SCE_KERNEL_CPU_MASK_USER_1 | SCE_KERNEL_CPU_MASK_USER_2, NULL);
        if (ft < 0) {
            rt_log("sound: the effects thread not made on the three cores (%08X): on core 2", (unsigned)ft);
            ft = sceKernelCreateThread("effects", effects_thread, 0x10000100 + 15, 0x4000, 0, SCE_KERNEL_CPU_MASK_USER_2, NULL);
        }
        if (ft < 0) {
            rt_log("sound: no effects thread (%08X): the sound goes without the effects DSP", (unsigned)ft);
            snd_fx_on = 0;
            ft = 0;
        }
    }
    sceKernelStartThread(ot, 0, NULL);
    if (ft > 0) sceKernelStartThread(ft, 0, NULL);
    uint64_t acc = 0, worst = 0;
    int blocks = 0;
    for (unsigned w = 0;; w++) {
        int i = (int)(w % NBLK);
        /* this block's slot free (the output frees them in order, the effects thread a stand-in's
         * block when it is done with it) */
        while ((blk_state(i) & 7) != BLK_FREE) sceKernelWaitSema(blk_free, 1, NULL);
        uint64_t t0 = sceKernelGetProcessTimeWide();
        for (int j = 0; j < AGRAIN; j += 32)   /* small steps: the SH-2 gets the lock in between */
            snd_run_dry(32, blk[i].lr + 2 * j, blk[i].mix + 16 * j);
        uint64_t dt = sceKernelGetProcessTimeWide() - t0;
        blk_set(i, BLK_TAG(w, BLK_DRY));
        unsigned k;
        if (!snd_fx_on) {
            if (blk_take(&k)) {
                snd_finish(AGRAIN, blk[i].lr, blk[i].mix, blk[i].out, 0);
                /* as the effects thread: the output may have played a stand-in meanwhile (GONE) */
                if (blk_cas(i, BLK_TAG(k, BLK_BUSY), BLK_TAG(k, BLK_READY))) sceKernelSignalSema(blk_ready, 1);
                else blk_release(i);
            }
        } else {
            sceKernelSignalSema(blk_dry, 1);
        }
        /* how long a block of 512 samples (11.6 ms of sound) takes to make: above 11.6 ms the sound
         * cannot keep up; what of it the SCSP, the 68000 and the waits for the SH-2 take */
        acc += dt;
        if (dt > worst) worst = dt;
        if (++blocks == 500) {
            unsigned a = __atomic_exchange_n(&snd_us_aside, 0, __ATOMIC_ACQ_REL), l = __atomic_exchange_n(&snd_us_lock, 0, __ATOMIC_ACQ_REL);
            unsigned us_scsp = __atomic_exchange_n(&snd_us_scsp, 0, __ATOMIC_ACQ_REL);
            unsigned us_m68k = __atomic_exchange_n(&snd_us_m68k, 0, __ATOMIC_ACQ_REL);
            unsigned n_sh2 = __atomic_exchange_n(&snd_n_sh2, 0, __ATOMIC_ACQ_REL);
            snd_avg_ms = acc / 500000.0;
            snd_worst_ms = worst / 1000.0;
            snd_scsp_ms = us_scsp / 500000.0;
            snd_m68k_ms = us_m68k / 500000.0;
            snd_wait_ms = (a + l) / 500000.0;
            snd_n_sh2_blk = n_sh2;
            snd_n_late = __atomic_exchange_n(&snd_standins, 0, __ATOMIC_ACQ_REL);
            __atomic_store_n(&snd_stats_new, 1, __ATOMIC_RELEASE);
            acc = worst = 0;
            blocks = 0;
        }
    }
    return 0;
}

/* the CD-DA decoder thread (cdda.c) */
static int cdda_thread(SceSize args, void *argp)
{
    (void)args; (void)argp;
    cdda_decoder();
    return 0;
}

/* ---- settings: ux0:data/NightsCollection/config.txt, "key=value" lines -------------------- */
static int cfg_dsp = 2, cfg_filter = 1;     /* sound_dsp: 0 off, 1 or 2 on (in its own thread; a block without it when that is late) */
static int cfg_scale = 1, cfg_check = 0;    /* polygons at 1x / 2x; check mode (developers) */
static int cfg_helpers = 2;                 /* composition helpers woken per picture: 0, 1 or 2 */
static int cfg_vdp2_gpu = 2;                /* backgrounds: 2 from the GPU's cell cache, 1 by passes L / C, 0 on the CPU */
static int cfg_gpu_timing = 1;              /* 1: the swap figures, once at start a scene's cost, and once per run (in play:
                                             * TIME_CMDS) the timings of 2 (test 11 had none: the GPU work per pass for the next steps); 2: the GPU's VDP2
                                             * passes, merge and one VDP1 list timed once per 250 pictures (each timing
                                             * waits for the GPU: a picture of ~100 ms, a visible stop; test 10) */
/* t39 (config timed_pictures, default 0): with gpu_timing=1, the timed pictures (once in play, up to 3 more in
 * slow scenes): each stops the game 0.1-0.25 s (test 35: 239 ms at the start of play). 1: on, as until t38 */
static int cfg_timed_pics = 0, cfg_curves = 1;
static int cfg_dead_lists = 1;              /* 1: VDP1 lists erased before any picture shows them are not drawn */
static int cfg_vram_pages = 1;              /* 1: the GPU's VRAM texture written by changed 2 KB pages, 0 all of it */
static int cfg_gc_core = -1;                /* vitaGL's garbage collector thread: -1 vitaGL's choice, 0-2 that core */
static int cfg_return_drain = 1;            /* back to the launcher: 1 the game's pictures dropped during the fade, 0 drawn */
static int cfg_sound_idle = 1;              /* 1: the sound driver's idle loop parked (snd_saturn.cpp), 0 run */
static int cfg_cd_speed = 1;                /* the CD drive: 1 the Saturn's (150 sectors a second: the loading screens
                                             * last as they did, e.g. the stage name card), 2 twice that */
static int cfg_ws = 1;                      /* widescreen=1: play in 16:9 (vdp1.c vdp1_ws), 0: 4:3 with bars */
static char cfg_autostart[16];             /* nights / xmas: skip the menu */
static char cfg_nights_version[16] = "auto"; /* auto (the USA disc's data when it is there, 60 Hz), usa, europe */
static char cfg_xmas_version[16] = "auto";   /* the same for Christmas NiGHTS */
static int cfg_migrated;                    /* load_config read a vdp2_gpu=1 of an earlier version as 2 */
static char cfg_unknown[400];               /* config.txt's lines no setting read (logged with the settings) */

/* a line of config.txt that no setting read, kept for the log (t27: "diag_capture = 1" was not read,
 * and nothing said so: L + R + SELECT then wrote the sound alone) */
static void cfg_note_unknown(const char *line)
{
    size_t n = strlen(cfg_unknown);
    if (n + 8 >= sizeof cfg_unknown) return;
    snprintf(cfg_unknown + n, sizeof cfg_unknown - n, "%s\"%s\"", n ? ", " : "", line);
}

static void load_config(void)
{
    FILE *f = fopen(DATA_ROOT "/config.txt", "r");
    if (!f) {
        f = fopen(DATA_ROOT "/config.txt", "w");
        if (f) {
            fputs("# NiGHTS Collection settings\n"
                  "# sound_dsp: the sound chip's effects (reverb). 1 on, 0 off,\n"
                  "# 2 on, left out of a moment of sound when the console is too busy for it\n"
                  "sound_dsp=2\n"
                  "# filter=1: smooth picture, 0: sharp dots\n"
                  "filter=1\n"
                  "# polygon_scale=1: 3D at the Saturn's resolution, 2: at twice that\n"
                  "# (experimental: some dreams and menus run slower)\n"
                  "polygon_scale=1\n"
                  "# widescreen=1: play in 16:9 (the scene drawn wider, the HUD at the edges), 0: 4:3\n"
                  "widescreen=1\n"
                  "# vdp2_gpu=2: backgrounds drawn by the GPU from a cache of decoded cells,\n"
                  "# 1: by the GPU's earlier per-dot passes, 0: composed on the CPU (slow)\n"
                  "vdp2_gpu=2\n"
                  "# (config_version=2: vdp2_gpu is read as written)\n"
                  "config_version=2\n"
                  "# autostart=nights or autostart=xmas: start that game without the menu (hold SELECT\n"
                  "# while the application starts to get the menu anyway)\n"
                  "autostart=\n", f);
            fclose(f);
        }
        return;
    }
    char raw[256], line[256];
    int v, version = 1, vdp2_line = -1, first = 1, cont = 0;
    while (fgets(raw, sizeof raw, f)) {
        /* read without its blanks (spaces, tabs, the line's end), in lower case, a UTF-8 byte order
         * mark at the file's start dropped: "Diag_Capture = 1" is diag_capture=1. Until t27 only the
         * exact form was read; any other was ignored without a word */
        const unsigned char *q = (const unsigned char *)raw;
        int was_cont = cont;
        size_t len = strlen(raw);
        cont = len > 0 && raw[len - 1] != '\n';          /* longer than raw: the rest comes next, ignored */
        if (first && q[0] == 0xEF && q[1] == 0xBB && q[2] == 0xBF) q += 3;
        first = 0;
        if (was_cont) continue;
        size_t n = 0;
        for (; *q; q++)
            if (*q != ' ' && *q != '\t' && *q != '\r' && *q != '\n')
                line[n++] = (char)(*q >= 'A' && *q <= 'Z' ? *q + 32 : *q);
        line[n] = 0;
        if (!n || line[0] == '#') continue;
        if (sscanf(line, "sound_dsp=%d", &v) == 1) cfg_dsp = v;
        else if (sscanf(line, "filter=%d", &v) == 1) cfg_filter = v;
        else if (sscanf(line, "polygon_scale=%d", &v) == 1) cfg_scale = v == 2 ? 2 : 1;
        else if (sscanf(line, "gpu_check=%d", &v) == 1) cfg_check = v;
        else if (sscanf(line, "helpers=%d", &v) == 1) cfg_helpers = v < 0 ? 0 : v > 2 ? 2 : v;
        else if (sscanf(line, "vdp2_gpu=%d", &v) == 1) cfg_vdp2_gpu = vdp2_line = v < 0 ? 0 : v > 2 ? 2 : v;
        else if (sscanf(line, "config_version=%d", &v) == 1) version = v;
        else if (sscanf(line, "gpu_timing=%d", &v) == 1) cfg_gpu_timing = v < 0 ? 0 : v > 2 ? 2 : v;
        else if (sscanf(line, "timed_pictures=%d", &v) == 1) cfg_timed_pics = v != 0;
        else if (sscanf(line, "vdp1_exact=%d", &v) == 1) { extern int gpu_vdp1_exact; gpu_vdp1_exact = v != 0; }   /* gpu.c: 0 fast VDP1 shader */
        else if (sscanf(line, "vdp1_affine=%d", &v) == 1) gpu_vdp1_affine = v != 0;
        else if (sscanf(line, "vdp1_spec=%d", &v) == 1) gpu_vdp1_spec = v != 0;
        else if (sscanf(line, "vdp1_nodiscard=%d", &v) == 1) gpu_vdp1_nd = v != 0;
        else if (sscanf(line, "vdp1_join=%d", &v) == 1) gpu_vdp1_join = v != 0;
        else if (sscanf(line, "vdp1_msaa=%d", &v) == 1) gpu_vdp1_msaa = v != 0;
        else if (sscanf(line, "scale_auto=%d", &v) == 1) gpu_scale_auto = v != 0;
        else if (sscanf(line, "merge_rgb=%d", &v) == 1) gpu_merge_rgb = v != 0;
        else if (sscanf(line, "merge_plain=%d", &v) == 1) gpu_merge_plain = v != 0;
        else if (sscanf(line, "vdp1_curves=%d", &v) == 1) gpu_set_curves(cfg_curves = v != 0);
        else if (sscanf(line, "vsync=%d", &v) == 1) cfg_vsync = v != 0;
        else if (sscanf(line, "pace_buffer=%d", &v) == 1) cfg_pace_buf = v != 0;
        else if (sscanf(line, "pace_latency=%d", &v) == 1) cfg_pace_lat = v < 3 ? 3 : v > 8 ? 8 : v;
        else if (sscanf(line, "pace_slip=%d", &v) == 1) { }                      /* t42 */
        else if (sscanf(line, "merge_one=%d", &v) == 1) gpu_merge_one = v != 0;
        else if (sscanf(line, "vram_compare_thread=%d", &v) == 1) { }            /* until t42 */
        else if (sscanf(line, "vdp2_t2_read=%d", &v) == 1) gpu_vdp2_t2_read = v != 0;   /* gpu_vdp2.h */
        else if (sscanf(line, "vdp2_sprite_skip=%d", &v) == 1) gpu_vdp2_sprite_skip = v != 0;
        else if (sscanf(line, "vdp2_hide=%d", &v) == 1) gpu_vdp2_hide_on = v != 0;
        else if (sscanf(line, "vdp2_spec=%d", &v) == 1) gpu_vdp2_spec = v != 0;
        else if (sscanf(line, "vdp2_line_vary=%d", &v) == 1) gpu_vdp2_line_vary = v != 0;
        else if (sscanf(line, "sound_record=%d", &v) == 1) cfg_sound_record = v != 0;
        else if (sscanf(line, "diag_capture=%d", &v) == 1) cfg_diag_capture = v != 0;
        else if (sscanf(line, "tex_swizzle=%d", &v) == 1) gpu_tex_swizzle = v != 0;
        else if (sscanf(line, "vdp1_hold=%d", &v) == 1) cfg_vdp1_hold = v != 0;
        else if (sscanf(line, "merge_vary=%d", &v) == 1) gpu_merge_vary = v != 0;
        else if (sscanf(line, "vdp2_fused=%d", &v) == 1) gpu_vdp2_fused = v != 0;
        else if (sscanf(line, "sound_fx_high=%d", &v) == 1) cfg_fx_high = v != 0;
        else if (sscanf(line, "sound_fx_core3=%d", &v) == 1) cfg_fx_core3 = v != 0;
        else if (sscanf(line, "screen_bars=%d", &v) == 1) gpu_screen_bars = v != 0;
        else if (sscanf(line, "merge_table=%d", &v) == 1) gpu_merge_table = v != 0;
        else if (sscanf(line, "merge_skip=%d", &v) == 1) gpu_merge_skip = v != 0;
        else if (sscanf(line, "merge_direct=%d", &v) == 1) gpu_merge_direct = v != 0;
        else if (sscanf(line, "dead_lists=%d", &v) == 1) cfg_dead_lists = v != 0;
        else if (sscanf(line, "vram_pages=%d", &v) == 1) cfg_vram_pages = v != 0;
        else if (sscanf(line, "vgl_gc_core=%d", &v) == 1) cfg_gc_core = v < 0 || v > 2 ? -1 : v;
        else if (sscanf(line, "atlas_pool=%d", &v) == 1) gpu_atlas_pool = v != 0;
        else if (sscanf(line, "return_drain=%d", &v) == 1) cfg_return_drain = v != 0;
        else if (sscanf(line, "sound_idle=%d", &v) == 1) cfg_sound_idle = v != 0;
        else if (sscanf(line, "cd_speed=%d", &v) == 1) cfg_cd_speed = v >= 2 ? 2 : 1;
        else if (sscanf(line, "widescreen=%d", &v) == 1) cfg_ws = v != 0;
        else if (sscanf(line, "tex_cache=%d", &v) == 1) gpu_tex_cache = v != 0;
        else if (sscanf(line, "pace=%d", &v) == 1) cfg_pace = v != 0;
        else if (sscanf(line, "autostart=%15s", cfg_autostart) == 1) { }
        else if (sscanf(line, "nights_version=%15s", cfg_nights_version) == 1) { }
        else if (sscanf(line, "xmas_version=%15s", cfg_xmas_version) == 1) { }
        else if (!strcmp(line, "autostart=") || !strcmp(line, "nights_version=") || !strcmp(line, "xmas_version=")) { }
        else cfg_note_unknown(line);
    }
    fclose(f);
    if (cfg_unknown[0]) rt_log("config.txt: lines not understood (ignored): %s", cfg_unknown);
    /* a config.txt of an earlier version (no config_version line) holds vdp2_gpu=1 because that was
     * the default it wrote: read as 2 (the cell cache) and written back as 2, with config_version=2
     * added; from then on vdp2_gpu is read as written */
    if (version < 2) {
        static char buf[8192];
        size_t n = 0;
        if (vdp2_line == 1) cfg_vdp2_gpu = 2;
        cfg_migrated = vdp2_line == 1;
        f = fopen(DATA_ROOT "/config.txt", "r");
        if (f) {
            n = fread(buf, 1, sizeof buf - 1, f);
            fclose(f);
        }
        buf[n] = 0;
        if (n < sizeof buf - 1 && (f = fopen(DATA_ROOT "/config.txt", "w"))) {
            for (const char *q = buf; *q;) {
                const char *e = strchr(q, '\n');
                size_t len = e ? (size_t)(e - q) + 1 : strlen(q);
                if (sscanf(q, "vdp2_gpu=%d", &v) == 1 && v == 1) fputs("vdp2_gpu=2\n", f);
                else fwrite(q, 1, len, f);
                q += len;
            }
            fputs(n && buf[n - 1] != '\n' ? "\n" : "", f);
            fputs("# config_version=2 (added by a later version, which read vdp2_gpu=1, the earlier default, as 2:\n"
                  "# the backgrounds from the GPU's cell cache; vdp2_gpu=1 / 0 are read as written from now on)\n"
                  "config_version=2\n", f);
            fclose(f);
        }
    }
}

/* ---- start --------------------------------------------------------------------------------- */
static SceUID sound_tid = -1;               /* created in main, before vitaGL takes the free memory */

static int game_thread(SceSize args, void *argp)
{
    (void)args; (void)argp;
    rt_log("game thread started");
    rt_init();
    snd_set_dsp(cfg_dsp != 0);
    snd_fx_on = cfg_dsp != 0;     /* the effects DSP in its own thread (sound_dsp 1 or 2: the same now) */
    snd_set_idle(cfg_sound_idle);
    {
        extern int cd_sectors_per_second;               /* cdblock.c */
        cd_sectors_per_second = 150 * cfg_cd_speed;
        extern int cd_seek;
        cd_seek = cfg_cd_speed == 1;                    /* the Saturn's drive: its seeks too */
        extern int cd_audio_seek;
        cd_audio_seek = 500;                            /* t43: 200; t44 */
        vdp1_ws = cfg_ws;                               /* widescreen in play (vdp1.c) */
    }
    rt_log("settings: sound_dsp=%d filter=%d polygon_scale=%d gpu_check=%d helpers=%d vdp2_gpu=%d gpu_timing=%d vdp1_affine=%d "
           "dead_lists=%d vram_pages=%d screen_bars=%d vgl_gc_core=%d merge_table=%d merge_skip=%d merge_direct=%d atlas_pool=%d "
           "return_drain=%d sound_idle=%d tex_cache=%d pace=%d cd_speed=%d widescreen=%d vdp2_t2_read=%d vdp2_sprite_skip=%d vdp2_spec=%d vdp2_line_vary=%d tex_swizzle=%d sound_record=%d diag_capture=%d vdp1_hold=%d merge_vary=%d sound_fx_high=%d sound_fx_core3=%d vdp2_fused=%d vdp1_spec=%d vdp1_nodiscard=%d vsync=%d merge_one=%d vdp2_hide=%d nights_version=%s xmas_version=%s timed_pictures=%d pace_buffer=%d pace_latency=%d vdp1_join=%d vdp1_msaa=%d scale_auto=%d merge_rgb=%d merge_plain=%d vdp1_curves=%d", cfg_dsp,
           cfg_filter, cfg_scale, cfg_check, cfg_helpers,
           cfg_vdp2_gpu, cfg_gpu_timing, gpu_vdp1_affine, cfg_dead_lists, cfg_vram_pages, gpu_screen_bars, cfg_gc_core,
           gpu_merge_table, gpu_merge_skip, gpu_merge_direct, gpu_atlas_pool, cfg_return_drain, cfg_sound_idle, gpu_tex_cache,
           cfg_pace, cfg_cd_speed, cfg_ws, gpu_vdp2_t2_read, gpu_vdp2_sprite_skip, gpu_vdp2_spec, gpu_vdp2_line_vary, gpu_tex_swizzle, cfg_sound_record, cfg_diag_capture, cfg_vdp1_hold, gpu_merge_vary, cfg_fx_high, cfg_fx_core3, gpu_vdp2_fused, gpu_vdp1_spec, gpu_vdp1_nd, cfg_vsync,
           gpu_merge_one, gpu_vdp2_hide_on, cfg_nights_version, cfg_xmas_version, cfg_timed_pics, cfg_pace_buf, cfg_pace_lat, gpu_vdp1_join, gpu_vdp1_msaa, gpu_scale_auto, gpu_merge_rgb, gpu_merge_plain, cfg_curves);
    if (cfg_unknown[0]) rt_log("settings: config.txt's lines not understood (ignored): %s", cfg_unknown);
    if (cfg_migrated)
        rt_log("settings: config.txt of an earlier version: its vdp2_gpu=1 (the earlier default) was read and written back as "
               "vdp2_gpu=2 (the cell cache), config_version=2 added (vdp2_gpu=1 is read as written from now on)");
    if (sound_tid >= 0) sceKernelStartThread(sound_tid, 0, NULL);
    rt_run();
    host_exit(0);
    return 0;
}

/* ---- the collection's launcher -------------------------------------------------------------- */
static int data_present(const GameConfig *g)
{
    char path[256];
    SceIoStat st;
    snprintf(path, sizeof path, DATA_ROOT "/%s/data.img", g->id);
    if (sceIoGetstat(path, &st) < 0) return 0;
    snprintf(path, sizeof path, DATA_ROOT "/%s/toc.txt", g->id);
    if (sceIoGetstat(path, &st) < 0) return 0;
    snprintf(path, sizeof path, DATA_ROOT "/%s/files/0NIGHTS", g->id);
    return sceIoGetstat(path, &st) >= 0;
}

int main(int argc, char *argv[])
{
    int want_menu = 0, first_screen = 0;     /* back from a game (host_exit): the menu, on that game */
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-menu")) want_menu = 1;
        else if (!strcmp(argv[i], "-screen") && i + 1 < argc) first_screen = !strcmp(argv[++i], "xmas");
    }
    /* the highest clocks an application may ask for, without lowering one that is already higher
     * (an overclocking plugin's 500 MHz: test 16 ran at 444 because of this call) */
    if (scePowerGetArmClockFrequency() < 444) scePowerSetArmClockFrequency(444);
    if (scePowerGetBusClockFrequency() < 222) scePowerSetBusClockFrequency(222);
    if (scePowerGetGpuClockFrequency() < 222) scePowerSetGpuClockFrequency(222);
    if (scePowerGetGpuXbarClockFrequency() < 166) scePowerSetGpuXbarClockFrequency(166);   /* the GPU's memory crossbar (111 by default) */
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG);
    sceIoMkdir(DATA_ROOT, 0777);
    snprintf(data_dir, sizeof data_dir, "%s", DATA_ROOT);     /* the launcher's log */
    log_level = 1;
    log_start();                              /* t28: the log written by a thread of its own */
    load_config();
    /* the capture buffers (about 10 MB of the newlib heap), allocated once (diag_capture=1) */
    if (cfg_diag_capture) diag_ok = diag_alloc(&dbufs, &drec) == 0;
    if (diag_ok) diag_ram = malloc(0x200000);                /* t32: hwram + lwram (NULL: captures without them) */
    /* 0.5 MB: the VRAM uploads by changed pages and the cell cache's VRAM compare (NULL: the whole
     * VRAM each time, no cell cache) */
    if (cfg_vram_pages || cfg_vdp2_gpu == 2) vtrack = calloc(1, sizeof *vtrack);

    /* the VDP1 targets get several scenes per frame: a frame buffer one per erase / list plus one
     * per destination copy, the copy's target one per copy (gpu_plan.h). The host's estimate over
     * both games' gameplay (GPU plan in its log) peaked at 6 for one frame-buffer target per
     * picture and 5 for the copy target; GXM takes at most 8 */
    /* the threads first: their stacks come from the free memory, which vitaGL takes for itself
     * (all but ram_threshold) when it starts */
    SceUID gt = sceKernelCreateThread("game", game_thread, 0x10000100, 16 * 1024 * 1024, 0, SCE_KERNEL_CPU_MASK_USER_0, NULL);
    SceUID ht = sceKernelCreateThread("video2", helper_thread, 0x10000100 + 20, 0x40000, 0, SCE_KERNEL_CPU_MASK_USER_0, NULL);
    SceUID ht2 = sceKernelCreateThread("video3", helper_thread, 0x10000100 + 20, 0x40000, 0, SCE_KERNEL_CPU_MASK_USER_2, NULL);
    if (cfg_sound_record) {
        srec_buf = calloc((size_t)SREC_FRAMES * 2, sizeof *srec_buf);
        srec_go = srec_buf ? sceKernelCreateSema("srec_go", 0, 0, 1 << 20, NULL) : -1;
        SceUID rt = srec_go >= 0 ? sceKernelCreateThread("sound record", srec_thread, 0x10000100 + 30, 0x4000, 0,
                                                          SCE_KERNEL_CPU_MASK_USER_0 | SCE_KERNEL_CPU_MASK_USER_1, NULL) : -1;
        if (rt >= 0) sceKernelStartThread(rt, 0, NULL);
        if (rt < 0) { free(srec_buf); srec_buf = NULL; srec_go = -1; }
        rt_log("sound record: %s", srec_buf ? "the last 30 s played kept; L + R + SELECT writes them as diag/sound_NNN.wav" :
                                              "no memory (off)");
    }
    sound_tid = sceKernelCreateThread("sound", audio_thread, 0x10000100 - 10, 0x10000, 0, SCE_KERNEL_CPU_MASK_USER_2, NULL);
    /* the CD-DA decoder (cdda.c) on the game's core: it decodes ahead into a ring the sound thread
     * mixes from (the Vorbis decoding was a big part of the sound thread's time). t31: above the game
     * (it was below): test 26, Christmas NiGHTS' museum, its music froze or stuttered when a picture
     * changed (the museum's code interpreted, the game thread busy longer than the ring's 0.37 s); it
     * takes a few ms a second, a chunk at a time */
    SceUID dt = sceKernelCreateThread("cdda", cdda_thread, 0x10000100 - 2, 0x10000, 0, SCE_KERNEL_CPU_MASK_USER_0, NULL);
    if (gt < 0 || ht < 0 || sound_tid < 0 || dt < 0)
        rt_log("FATAL: threads not created (game %08X, video2 %08X, sound %08X, cdda %08X)", (unsigned)gt, (unsigned)ht,
               (unsigned)sound_tid, (unsigned)dt);
    if (gt < 0) exit_process(1);
    if (dt >= 0) sceKernelStartThread(dt, 0, NULL);

    vglSetupRenderTargetScenesNum(1, 6);
    /* vgl_gc_core: vitaGL's garbage collector on one core (its priority as vitaGL sets it); the swap
     * waits for its round of the swap before (gpu.c: gpu_log_timing measures the swap) */
    if (cfg_gc_core >= 0) {
        static const int core_mask[3] = {SCE_KERNEL_CPU_MASK_USER_0, SCE_KERNEL_CPU_MASK_USER_1, SCE_KERNEL_CPU_MASK_USER_2};
        vglSetupGarbageCollector(0x10000100, core_mask[cfg_gc_core]);
    }
    /* ram_threshold: what vitaGL leaves free (the launcher's music thread, file buffers, ...) */
    vglInitExtended(0, 960, 544, 32 * 1024 * 1024, SCE_GXM_MULTISAMPLE_NONE);
    rt_log("vitaGL started");
    SceCtrlData held;
    sceCtrlPeekBufferPositive(0, &held, 1);
    if (held.buttons & (SCE_CTRL_SELECT | SCE_CTRL_START)) want_menu = 1;   /* held at start: menu */
    /* NiGHTS: the USA disc (60 Hz: play at 30 pictures a second, each shown for two of the screen's
     * 60 refreshes) when its data is there, else the European one (25 a second: 2 or 3 refreshes) */
    const GameConfig *nights_g = &game_nights;
#ifdef HAVE_NIGHTSU
    if (!strcmp(cfg_nights_version, "usa") || (strcmp(cfg_nights_version, "europe") && data_present(&game_nightsu)))
        nights_g = &game_nightsu;
#endif
    const GameConfig *xmas_g = &game_xmas;
#ifdef HAVE_XMASU
    if (!strcmp(cfg_xmas_version, "usa") || (strcmp(cfg_xmas_version, "europe") && data_present(&game_xmasu)))
        xmas_g = &game_xmasu;
#endif
    if (!want_menu && !strcmp(cfg_autostart, "nights") && data_present(nights_g)) game = nights_g;
    else if (!want_menu && !strcmp(cfg_autostart, "xmas") && data_present(xmas_g)) game = xmas_g;
    else {
        const LauncherGame games[2] = {{nights_g->id, data_present(nights_g)}, {xmas_g->id, data_present(xmas_g)}};
        int r = launcher_run(games, first_screen);
        if (r < 0) exit_process(0);
        game = r == 1 ? xmas_g : nights_g;
    }
    if (game->ntsc) {
        frame_us = 16715;
        field_hz = 60;
        float hz = 0.0f;                                /* t31: the screen's field (cfg_vsync, set_vsync) */
        if (cfg_vsync && sceDisplayGetRefreshRate(&hz) >= 0 && hz > 59.0f && hz < 61.0f) frame_us = (unsigned)(1e6f / hz + 0.5f);
    }
    vglWaitVblankStart(GL_FALSE);
    snprintf(data_dir, sizeof data_dir, DATA_ROOT "/%s", game->id);
    sceIoMkdir(data_dir, 0777);
    {   /* a fresh log for the game */
        char path[300];
        snprintf(path, sizeof path, "%s/log.txt", data_dir);
        sceIoRemove(path);
    }
    if (diag_ok) rt_log("diag: L + R + SELECT writes a capture to %s/diag", data_dir);
    else if (cfg_diag_capture) rt_log("diag: no capture buffers (out of memory): no picture capture");
    rt_sound_thread = 1;
    rt_async_video = 1;
    vdp1_gpu = cfg_check ? 2 : 1;
    vdp2_snapshot_fb = vdp1_gpu != 1;               /* nothing reads the CPU's VDP1 buffer then (saturn.h) */
    rt_log("starting the GPU renderer (clocks: CPU %d MHz, bus %d, GPU %d, GPU crossbar %d); the game's field %u us (%u Hz)",
           scePowerGetArmClockFrequency(), scePowerGetBusClockFrequency(), scePowerGetGpuClockFrequency(),
           scePowerGetGpuXbarClockFrequency(), frame_us, field_hz);
    gpu_timing = cfg_gpu_timing;
    if (cfg_check) gpu_vdp2_sprite_skip = 0;          /* check mode compares the planes with the CPU's */
    if (cfg_check || cfg_diag_capture) gpu_vdp2_fused = 0;   /* they read T1 / T2 from the planes */
    if (cfg_diag_capture)
        rt_log("diag_capture=1: the backgrounds drawn as T1 and T2 apart, the merge in two passes and the lists of pictures "
               "not shown drawn anyway (t35: tests 28-31 measured with it, ~7-9 ms more of the GPU a picture): diag_capture=0 "
               "to play or to measure the speed");
    if (gpu_init(cfg_check ? 1 : cfg_scale, cfg_filter) < 0) {
        rt_log("FATAL: the GPU renderer did not start (is ur0:data/libshacccg.suprx there?)");
        exit_process(1);
    }
    if (cfg_vdp2_gpu == 2 && !vtrack) {
        rt_log("vdp2: no memory for the VRAM tracker: backgrounds by passes L / C (vdp2_gpu=1)");
        cfg_vdp2_gpu = 1;
    }
    if (cfg_vdp2_gpu) {
        int m = gpu_vdp2_init(cfg_vdp2_gpu);     /* 2, or 1 when the cell cache did not start (logged) */
        if (m < 0) rt_log("vdp2: the GPU backgrounds did not start: composed on the CPU");
        cfg_vdp2_gpu = m < 0 ? 0 : m;
    }
    if (cfg_check) gpu_set_exact(1);
    game_frame_t = sceKernelGetProcessTimeWide();

    part_go = sceKernelCreateSema("part_go", 0, 0, NHELP, NULL);
    static const int help_id[NHELP] = {0, 1};
    if (ht >= 0) sceKernelStartThread(ht, sizeof(int), (void *)&help_id[0]);
    if (ht2 >= 0) sceKernelStartThread(ht2, sizeof(int), (void *)&help_id[1]);
    /* the recompiled code calls deeply (and the interpreter recurses): a big stack (created above) */
    int r = sceKernelStartThread(gt, 0, NULL);
    if (r < 0) { rt_log("FATAL: the game thread did not start (%08X)", (unsigned)r); exit_process(1); }
    /* this thread draws: core 1 */
    sceKernelChangeThreadCpuAffinityMask(0, SCE_KERNEL_CPU_MASK_USER_1);
    sceKernelChangeThreadPriority(0, 0x10000100);
    video_loop();
    return 0;
}
