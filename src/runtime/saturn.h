/* The Saturn as the runtime models it: memory, the devices and the services shared between them.
 *
 * One game runs at a time (NiGHTS or Christmas NiGHTS); game.h describes the differences. Everything
 * runs on one host thread: the master SH-2 runs the recompiled code, the slave's jobs are run when
 * the master signals them (see slave_run_jobs in rt.c), the sound CPU will run in its own thread.
 */
#ifndef SATURN_H
#define SATURN_H

#include <stdint.h>
#include <stdio.h>
#include "sh2.h"
#include "modules.h"

#ifdef __cplusplus
extern "C" {
#endif
#include "gpu_iface.h"   /* VDP1 lists, the queue (phase 6) */

/* ---- memory ---------------------------------------------------------------------------------- */
typedef struct Saturn {
    uint8_t hwram[0x100000];       /* 0x06000000 high work RAM */
    uint8_t lwram[0x100000];       /* 0x00200000 low work RAM */
    uint8_t vdp1_vram[0x80000];    /* 0x05C00000 */
    uint8_t vdp1_fb[2][0x40000];   /* 0x05C80000: the frame buffer the CPU sees is the one not being drawn */
    uint8_t vdp2_vram[0x80000];    /* 0x05E00000 */
    uint8_t vdp2_cram[0x1000];     /* 0x05F00000 */
    uint8_t sound_ram[0x80000];    /* 0x05A00000 (68000 side) */
    uint8_t backup[0x8000];        /* 0x00180000, odd bytes only on the bus */
} Saturn;

extern Saturn *sat;
extern SH2 cpu_master, cpu_slave;

void mem_init(void);
void mem_remap_vdp1_fb(void);       /* after a frame buffer change */

/* t43: which 2 KB pages of the two video memories were written, and when. Every write to them comes
 * through mem.c (their pages are not in mem_page: the CPUs' writes are mmio_write*) or scu.c's DMA
 * (vram_plain), and gives its page the memory's current number; the readers move that number on:
 * the VDP2's at each snapshot (vdp2_snapshot copies only the pages newer than the copy it writes, and
 * the video thread looks only at the pages whose number differs from the last picture's), the VDP1's
 * at each list (vdp1.c keeps the decoded textures whose pages were not written since). Until t42 the
 * game thread copied the VDP2's 512 KB at every field, the video thread compared them at every
 * picture (3 ms), and every texture of a list was decoded again (5 ms a field in Christmas NiGHTS) */
#define VRAM_PAGE 2048
#define VRAM_NPAGE (0x80000 / VRAM_PAGE)
extern uint32_t vdp1_vram_seq[VRAM_NPAGE], vdp1_vram_now;
extern uint32_t vdp2_vram_seq[VRAM_NPAGE], vdp2_vram_now;
/* the n bytes at bus address a, all in one 64 KB page of a video memory: their place (write: their
 * pages marked), or NULL when a is not in one */
uint8_t *vram_plain(uint32_t a, uint32_t n, int write);

/* plain big-endian accessors on host memory */
static inline uint32_t be16(const uint8_t *p) { return (uint32_t)(p[0] << 8 | p[1]); }
static inline uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static inline void wbe16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static inline void wbe32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }

/* bus access without a CPU (DMA engines, HLE code): same map as the CPUs, master's on-chip view */
uint32_t bus_read8(uint32_t a);
uint32_t bus_read16(uint32_t a);
uint32_t bus_read32(uint32_t a);
void bus_write8(uint32_t a, uint32_t v);
void bus_write16(uint32_t a, uint32_t v);
void bus_write32(uint32_t a, uint32_t v);

/* ---- devices (each in its own file) ------------------------------------------------------------ */
/* registers: a = address within the device, size 1/2/4 */
uint32_t onchip_read(SH2 *c, uint32_t a, int size);
void onchip_write(SH2 *c, uint32_t a, uint32_t v, int size);
void onchip_frt_input(SH2 *c);               /* MINIT / SINIT write: FRT input capture */
void onchip_reset(SH2 *c);

uint32_t scu_read(uint32_t a, int size);
void scu_write(uint32_t a, uint32_t v, int size);
void scu_reset(void);
/* interrupt sources (bit numbers of the SCU interrupt status register) */
enum {
    SCU_VBLANK_IN = 0, SCU_VBLANK_OUT, SCU_HBLANK_IN, SCU_TIMER0, SCU_TIMER1, SCU_DSP_END,
    SCU_SOUND_REQ, SCU_SMPC, SCU_PAD, SCU_DMA2_END, SCU_DMA1_END, SCU_DMA0_END, SCU_DMA_ILLEGAL,
    SCU_SPRITE_END, SCU_ABUS = 16
};
void scu_raise(int source);
int scu_pending(int *level, int *vector);    /* highest unmasked pending interrupt */
void scu_ack(int source);
void scu_line(int line, int vblank_line);    /* timers, per scan line */
uint32_t scu_ims(void);

uint32_t smpc_read(uint32_t a);
void smpc_write(uint32_t a, uint32_t v);
void smpc_reset(void);

uint32_t vdp1_read(uint32_t a, int size);
void vdp1_write(uint32_t a, uint32_t v, int size);
void vdp1_reset(void);
void vdp1_vblank_in(void);
void vdp1_vblank_out(void);                  /* frame change / auto draw */
void vdp1_after_picture(void);               /* the field's picture is composed */
const uint8_t *vdp1_display_fb(void);        /* the frame buffer the VDP2 shows */
int vdp1_display_buf(void);                  /* its index (0 / 1): what vq_push_frame takes */
extern unsigned vdp1_change_hist[6];         /* t44: [n] = the pictures the game took n fields for (5: 5 or more) */
int vdp1_fb_margin(int buf);                 /* widescreen: the margin buffer buf was drawn with (vdp1.c) */
int vdp1_ws_margin_now(void);                /* widescreen: the margin a list drawn now gets */
extern int vdp1_ws;                          /* setting: widescreen in play (the Vita's widescreen=1, host -ws 1) */
int vdp1_fb_width(void);
/* the software renderer drawing a recorded list / erase into a frame buffer (512 x 256, big-endian):
 * what the GPU must produce (host checks, or a CPU fallback) */
void vdp1_replay_list(const Vdp1List *l, uint8_t *fb);
void vdp1_replay_erase(const VqEvent *e, uint8_t *fb);

uint32_t *vdp1_tex_arena(int *words);        /* t43: where vdp1.c decodes the textures (NULL: no memory) */
void vdp1_tex_stats(unsigned long v[6]);     /* since the last call: textures asked, found, checked again, moved,
                                              * decoded, texels decoded */

/* the queue's producer side (vq.c; the consumer side is in gpu_iface.h) */
Vdp1List *vq_list_get(int buf);              /* an empty list (blocks until one is free) */
void vq_list_release(Vdp1List *l);           /* give back a list that will not be pushed */
int vq_done_before(uint32_t serial, int wait_us);   /* t43: every list up to that number given back (waits at most wait_us) */
void vq_push_draw(Vdp1List *l);
void vq_push_erase(int buf, int x1, int y1, int x2, int y2, uint16_t word);
/* single-threaded hosts: fn is called after every push and drains the queue (vq_pop with 0) */
void vq_set_sync_consumer(void (*fn)(void));

uint32_t vdp2_read(uint32_t a, int size);
void vdp2_write(uint32_t a, uint32_t v, int size);
void vdp2_ras_store(uint8_t *reg);           /* t41: this picture's register changes outside the vblank (vdp2.c) */
extern unsigned vdp2_ras_lost;
void vdp2_reset(void);
int vdp2_lines(void);                        /* 224 / 240 / 256 visible lines */
int vdp2_pal(void);
void vdp2_set_status(int vblank, int hblank, int line);
void vdp2_render(uint32_t *pix, int *w, int *h);   /* the whole picture (ABGR8888) */
typedef struct Vdp2Snapshot {                /* what a picture is made of, copied at VBlank */
    uint8_t reg[0x200];                      /* VDP2's registers 0x000-0x11F; 0x1FE: VDP1's TVMR (vdp2_snapshot) */
    uint8_t vram[0x80000];
    uint8_t cram[0x1000];
    uint8_t fb[0x40000];                     /* the VDP1 frame buffer on display */
    uint32_t vseq[VRAM_NPAGE];               /* t43: the VDP2 VRAM's page numbers at the copy (vdp2_vram_seq) */
    int tracked;                             /* 1: vseq is right (0: a snapshot read from a file) */
} Vdp2Snapshot;
void vdp2_snapshot(Vdp2Snapshot *s);
int vdp1_tvmr(void);                        /* VDP1's TVMR (bit 0: 8 bits a dot, 1024 x 256 frame buffer) */
/* 1 (default): the snapshot copies the VDP1 frame buffer on display. The Vita's GPU path (vdp1_gpu
 * = 1) sets 0: the CPU never draws that buffer there (it stays as it started, 256 KB of zeros) and
 * the GPU merges its own targets, so the copy (256 KB per frame on the game thread) only cost time */
extern int vdp2_snapshot_fb;
void vdp2_render_snapshot(const Vdp2Snapshot *s, uint32_t *pix, int *w, int *h);
void vdp2_render_begin(const Vdp2Snapshot *s, uint32_t *pix, int *w, int *h);
void vdp2_render_part(int worker, int y0, int y1);   /* worker 0 / 1 / 2, each on one thread */

uint32_t cram_read(uint32_t a, int size);
void cram_write(uint32_t a, uint32_t v, int size);

uint32_t cdb_read(uint32_t a, int size);
int cdb_data_port(uint32_t a);               /* a (0..0xFFFFF) is the data transfer port */
void cdb_read_data(uint8_t *dst, uint32_t n); /* n bytes from the data port (n / 2 16-bit reads) */
void cdb_write(uint32_t a, uint32_t v, int size);
void cdb_reset(void);
int cdb_open(const char *data_img, const char *disc_json_dir);
void cdb_tick(int cycles);                   /* drive time */
/* cdda.c: CD-DA from a sector of an audio track, then repeats more times (-1: always) from frame lstart
 * to frame lend (0: the track's end). hold: the drive still seeks: heard from cdda_go on */
void cdda_play(int track, uint32_t sector, uint32_t lstart, uint32_t lend, int repeats, int hold);
void cdda_go(void);
void cdda_stop(void);
void cdda_mix(int16_t *out, int n);          /* adds n stereo frames of CD-DA */
unsigned cdda_short(void);                   /* t31: frames mixed silent since the last call (decoder behind) */
void cdda_decoder(void);                     /* the Vita's CD-DA decoder thread (never returns) */

uint32_t scsp_read(uint32_t a, int size);
void scsp_write(uint32_t a, uint32_t v, int size);
void scsp_reset(void);
void scsp_sound_cpu(int on);
void snd_run(int n, int16_t *out);           /* n stereo samples at 44.1 kHz */
void snd_set_dsp(int on);                    /* the SCSP effects DSP on / off */
void snd_set_idle(int on);                   /* the sound driver's idle loop parked (1) or run (0) */
void snd_cmd_stats(unsigned v[6]);           /* sound commands, sequence starts, refused by the driver, notes, loud notes cut, effects the game dropped */
void snd_cmd_dump(void);                     /* the last 128 sound commands to the log */

uint32_t backup_read(uint32_t a);
void backup_write(uint32_t a, uint32_t v);

/* ---- runtime --------------------------------------------------------------------------------- */
void rt_init(void);
void rt_run(void);                           /* boots the game; returns when it exits */
int rt_frame_count(void);
void rt_register_modules(const GenModule *mods, int count);
void rt_slave_on(int on);                    /* SMPC SSHON / SSHOFF */
void rt_slave_signal(void);                  /* SINIT: the master wakes the slave */
extern int rt_sound_thread;                  /* set by the host: it runs snd_run in its own thread */
extern int rt_async_video;                   /* set by the host: host_vblank instead of vdp2_render + host_frame */
#ifndef __vita__
/* development: census.c (VDP_CENSUS=1) */
extern int census_on;
int census_enabled(void);
void census_vdp1_cmd(int comm, uint16_t pmod, const int *px, const int *py);
void census_vdp1_plot(void);
void census_vdp1_list_end(void);
void census_fb_access(int write);
void census_vdp2_frame(const uint8_t *vdp2_regs);
void census_dump(void);
#define CENSUS(x) do { if (census_on > 0) { x; } } while (0)
#else
#define CENSUS(x) do { } while (0)
#endif
void host_vblank(void);                      /* async video: take the picture state (vdp2_snapshot) */

/* BIOS HLE */
void bios_init(void);
int bios_call(SH2 *c, uint32_t addr);        /* 1 if addr is a BIOS entry (handled) */
int bios_scu_handler(int vector, uint32_t *handler);  /* the handler set with 0x06000300, if any */

/* ---- host services (host_*.c / vita_*.c) ------------------------------------------------------ */
void host_frame(const uint32_t *pix, int w, int h);   /* a finished picture; also paces the game */
void host_audio(const int16_t *samples, int n);       /* n stereo samples at 44.1 kHz */
uint32_t host_pad(void);                     /* Saturn pad bits, 1 = pressed (see smpc.c) */
/* the 3D control pad's axes (0..255, 128 = centre) and triggers (0..255); 0 = report a digital pad */
int host_pad_analog(int *x, int *y, int *l, int *r);
void host_exit(int code);                    /* the game asked to leave (BIOS reset) */
uint64_t host_time_us(void);                 /* a monotonic clock */
/* time spent per frame in each part (microseconds, averaged over the last 250 frames) */
/* per-frame time (microseconds, rt.c logs them every 250 frames): VDP1 (walking and recording the
 * command lists), VDP2 (at VBlank: the picture, or on the Vita the host's snapshot, queueing and
 * pacing), sound (when not in a thread of its own), total; and parts of those: the snapshot copy,
 * the sleep that paces the game to 50 Hz, the waits for a free queue slot or list (the video thread
 * is behind) */
enum { PERF_VDP1, PERF_VDP2, PERF_SOUND, PERF_TOTAL, PERF_SNAP, PERF_PACE, PERF_WAIT, PERF_N };
extern uint64_t perf_acc[PERF_N];
const char *host_data_path(void);            /* writable folder: log, saves, missing.txt */
const char *host_disc_path(void);            /* the game's disc data: files/, data.img, toc.txt */

/* ---- logging ---------------------------------------------------------------------------------- */
extern int log_level;
void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#define LOGV(...) do { if (log_level >= 2) rt_log(__VA_ARGS__); } while (0)
#define LOGI(...) do { if (log_level >= 1) rt_log(__VA_ARGS__); } while (0)
/* unknown register accesses are reported once per address */
void rt_unknown(const char *dev, uint32_t a, uint32_t v, int size, int write);

#ifdef __cplusplus
}
#endif
#endif
