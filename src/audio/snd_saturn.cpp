// The Saturn's sound system: the 68000 (Musashi) running the game's sound driver from sound RAM,
// and the SCSP (scsp.cpp, from the SegaRally2Native port). Both run in step with the SH-2's scan
// lines: snd_run() makes one 44.1 kHz sample per call step, with 256 68000 cycles (11.2896 MHz).
//
// 68000 map: 0x000000-0x0FFFFF sound RAM (512 KB, mirrored), 0x100000-0x100EE3 SCSP registers.
// SH-2 map: 0x25A00000 sound RAM (plain memory, mem.c), 0x25B00000 SCSP registers (here).
#include <cstdlib>
#include <cstring>
#ifdef SND_IDLE_TRACE
#include <cstdio>
#endif
#include <pthread.h>
#include <sched.h>
#ifdef __vita__
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#endif
#ifdef SND_SPLIT
#include <cstdio>
#include <ctime>
#endif

#include "scsp.h"

extern "C" {
#include "m68k.h"
#include "saturn.h"
}

namespace {
// The Vita runs the sound in its own thread (vita_main.c): the SH-2 side and snd_run then take this
// lock around everything that touches the 68000 or the SCSP. Sound RAM is shared without it, as on
// the console (both CPUs see it at any time).
pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
struct Guard {
    Guard() { pthread_mutex_lock(&lock); }
    ~Guard() { pthread_mutex_unlock(&lock); }
};
// The mutex does not hand itself to a waiting thread, so the sound thread, which takes it again a
// moment after letting it go, would keep the SH-2 waiting for a whole block. The SH-2 side says it
// is waiting and snd_run steps aside until it got the lock.
int sh2_waiting;
struct ShGuard {
    ShGuard() {
        __atomic_add_fetch(&sh2_waiting, 1, __ATOMIC_ACQ_REL);
        pthread_mutex_lock(&lock);
        __atomic_sub_fetch(&sh2_waiting, 1, __ATOMIC_ACQ_REL);
    }
    ~ShGuard() { pthread_mutex_unlock(&lock); }
};
// Once per snd_run call (32 samples), and only for a moment: the SH-2 gets the lock it is waiting
// for, then the sound goes on. The SH-2 runs on another core, so this waits by spinning (at most
// some tens of microseconds) until it has the lock (sh2_waiting goes back to 0 once it has it). It
// used to sleep (sceKernelDelayThread(0), a trip through the scheduler of ~150 us, several times per
// call): when the SH-2 polls the SCSP, as it does around the loadings, that made the sound blocks
// take 21 ms for their 11.6 ms (tests 9 and 10: crackling between loadings and screens).
}  // namespace
// what the sound thread waits for (vita_main.c's sound line): the SH-2's accesses to the SCSP, the
// microseconds spent stepping aside for them and in taking the lock (the times only on the Vita)
// and (vita) the estimated microseconds of the SCSP and of the 68000 (one sample per call timed)
extern "C" unsigned snd_n_sh2, snd_us_aside, snd_us_lock, snd_us_scsp, snd_us_m68k;
unsigned snd_n_sh2, snd_us_aside, snd_us_lock, snd_us_scsp, snd_us_m68k;
namespace {
void step_aside() {
    for (int i = 0; i < 20000 && __atomic_load_n(&sh2_waiting, __ATOMIC_ACQUIRE); i++) {
#ifdef __vita__
        __asm__ volatile("" ::: "memory");
#else
        if ((i & 255) == 255) sched_yield();   // the host may run both on one core
#endif
    }
}
Scsp scsp;
bool cpu_on = false;
int overshoot = 0;
uint8_t *ram() { return sat->sound_ram; }

// ---- the sound driver's idle loop ----
// With nothing to do, the driver of both games (68000 code at 0x10C6-0x111F, the same in NiGHTS and
// Christmas NiGHTS) spins on: its own command queue (bytes 0x8840 and 0x8842 equal: empty), the
// SH-2's eight command slots (bytes 0x700 + 16 i, 0: empty) and Timer A's pending bit (SCIPD bit 6,
// SCSP register 0x420), adding 1 to the word at 0x8844 at the top of each pass (about 430 cycles).
// That is about 2/3 of the 68000's time in play. Parking: when a pass starts (the addq at 0x10C6
// writes 0x8844) with all three empty and no interrupt that the 68000 would take, it stops there,
// and the following samples do not run it while they stay empty (0x8844 still counts a pass every
// IDLE_PASS cycles). Nothing but the SCSP's timers (between samples), the SH-2 (between snd_run
// calls) and interrupts can change what the loop reads, so a parked loop would have made exactly
// these passes. Timer A, which paces the music, is seen exactly: the driver resumes at its read of
// SCIPD (0x1116, with the registers a pass leaves there) in the cycle where the running loop reads
// it, so the tempo is the one of the loop run cycle by cycle. A command or an interrupt resumes it at
// 0x10CA at the start of the sample that finds it (the running loop sees a command up to one pass,
// about 2 samples, later: nothing adds up). snd_set_idle(0) turns it off.
int idle_on = 1;
bool parked = false;
const int IDLE_PASS = 428;          // cycles of one empty pass, addq to addq (Musashi's counts, measured)
const int IDLE_READ = 402;          // cycles from the start of the addq to the start of the read of SCIPD
uint64_t m68_time;                  // the 68000's cycles until the start of the slice to come
uint64_t slice_t0;                  // ... until the start of the slice being run
uint64_t park_t;                    // ... until the start of the parking pass's addq
unsigned park_count;                // the word 0x8844 after that addq
#ifdef SND_IDLE_TRACE
uint64_t trace_addq;
#endif

bool idle_code() {   // the loop is the one described above (checked at each park)
    static const struct { uint16_t a, w; } sig[] = {
        {0x10C6, 0x526E}, {0x10C8, 0x1844}, {0x10CC, 0x102E}, {0x10CE, 0x1842}, {0x10D0, 0xB02E},
        {0x10D2, 0x1840}, {0x10EC, 0x41F8}, {0x10EE, 0x0700}, {0x1110, 0x0238}, {0x1112, 0x007F},
        {0x1114, 0x04E0}, {0x1116, 0x302D}, {0x1118, 0x0420}, {0x111A, 0xD000}};
    const uint8_t *r = ram();
    for (const auto &s : sig)
        if ((r[s.a] << 8 | r[s.a + 1]) != s.w) return false;
    return m68k_get_reg(NULL, M68K_REG_A6) == 0x7000 && m68k_get_reg(NULL, M68K_REG_A5) == 0x100000;
}
// the loop's own reads: 0 all empty and no interrupt to take, 1 only Timer A's bit set, 2 a command
// or an interrupt
int idle_state() {
    const uint8_t *r = ram();
    if (r[0x8840] != r[0x8842]) return 2;
    for (int i = 0; i < 8; i++)
        if (r[0x700 + 16 * i]) return 2;
    int lv = scsp.irq_level(), mask = (int)(m68k_get_reg(NULL, M68K_REG_SR) >> 8) & 7;
    if (lv && (lv > mask || lv == 7)) return 2;
    return (scsp.read16(0x420) & 0x40) ? 1 : 0;
}
void idle_count(uint64_t t) {   // 0x8844 as the passes started by cycle time t leave it
    unsigned v = park_count + (unsigned)((t - park_t) / IDLE_PASS);
    uint8_t *p = ram() + 0x8844;
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}
}  // namespace

extern "C" {

int snd_int_ack(int) { return M68K_INT_ACK_AUTOVECTOR; }   // the SCSP keeps the level until acknowledged

unsigned int m68k_read_memory_8(unsigned int a) {
    a &= 0xFFFFFF;
#ifdef SND_IDLE_TRACE
    if ((a & 0x7FFFE) == 0x8844) {
        static int n;
        if (n++ < 20) fprintf(stderr, "SND_IDLE_TRACE: 0x%X read8 at %06X\n", a, m68k_get_reg(NULL, M68K_REG_PPC));
    }
#endif
    if (a < 0x100000) return ram()[a & 0x7FFFF];
    if (a < 0x100EE4) return scsp.read8(a & 0xFFFF);
    return 0;
}
unsigned int m68k_read_memory_16(unsigned int a) {
    a &= 0xFFFFFF;
#ifdef SND_IDLE_TRACE
    if ((a & 0x7FFFE) == 0x8844 && m68k_get_reg(NULL, M68K_REG_PPC) != 0x10C6) {
        static int n;
        if (n++ < 20) fprintf(stderr, "SND_IDLE_TRACE: 0x8844 read16 at %06X\n", m68k_get_reg(NULL, M68K_REG_PPC));
    }
    if (a == 0x100420 && m68k_get_reg(NULL, M68K_REG_PPC) == 0x1116 && !idle_on) {   // cycles since the addq
        uint64_t now = slice_t0 + (uint64_t)m68k_cycles_run();
        fprintf(stderr, "SND_IDLE_TRACE: read %d\n", (int)(now - trace_addq));
    }
#endif
    if (a < 0x100000) { const uint8_t *p = ram() + (a & 0x7FFFE); return (unsigned)(p[0] << 8 | p[1]); }
    if (a < 0x100EE4) {
        unsigned v = scsp.read16(a & 0xFFFE);
        m68k_set_irq((unsigned)scsp.irq_level());
        return v;
    }
    return 0;
}
unsigned int m68k_read_memory_32(unsigned int a) { return m68k_read_memory_16(a) << 16 | m68k_read_memory_16(a + 2); }
unsigned int m68k_read_disassembler_8(unsigned int a) { return m68k_read_memory_8(a); }
unsigned int m68k_read_disassembler_16(unsigned int a) { return m68k_read_memory_16(a); }
unsigned int m68k_read_disassembler_32(unsigned int a) { return m68k_read_memory_32(a); }
void m68k_write_memory_8(unsigned int a, unsigned int v) {
    a &= 0xFFFFFF;
    if (a < 0x100000) { ram()[a & 0x7FFFF] = (uint8_t)v; return; }
    if (a < 0x100EE4) { scsp.write8(a & 0xFFFF, (uint8_t)v); m68k_set_irq((unsigned)scsp.irq_level()); }
}
// t43 (test 40: "sporadically missing sounds"): the last commands the game gave the driver, taken as the
// driver clears each one's slot: when, the command, the state it left in that sequence's status word
// (0x404 -> + 0x80 + 2 * sequence: state, error 0x80-0x84), and the notes begun until then (and those
// that took a voice still loud). A capture (L + R + SELECT) writes them to the log: a sound that was
// missing is either not there (the game did not ask), refused by the driver, or begun and cut
static struct { uint32_t ms; uint8_t cmd[6], state, err; uint32_t keys, cuts; } cmd_ring[128];
static unsigned cmd_n, cmd_starts, cmd_errs;
static void cmd_done(const uint8_t *p, int slot) {
    auto &e = cmd_ring[cmd_n++ & 127];
    const uint8_t *r = ram();
    e.ms = (uint32_t)(m68_time * 1000 / (256 * 44100));
    e.cmd[0] = p[0];
    for (int i = 1; i < 6; i++) e.cmd[i] = p[1 + i];
    const uint32_t hi = ((uint32_t)r[0x405] << 16 | (uint32_t)r[0x406] << 8 | r[0x407]) & 0x7FFFE;
    const uint8_t *st = r + (hi < 0x7FF00 ? hi : 0) + 0x80 + 2 * (p[2] & 7);
    e.state = st[0];
    e.err = st[1];
    e.keys = scsp_keys;
    e.cuts = scsp_cuts;
    if (p[0] == 1) {
        cmd_starts++;
        if (st[1] & 0x80) cmd_errs++;
    }
#ifdef SND_CMDLOG
    rt_log("SND: t %llu slot %d cmd %02X %02X %02X %02X %02X %02X state %02X err %02X keys %u cuts %u", (unsigned long long)(m68_time / 256), slot,
           e.cmd[0], e.cmd[1], e.cmd[2], e.cmd[3], e.cmd[4], e.cmd[5], e.state, e.err, (unsigned)e.keys, (unsigned)e.cuts);
#else
    (void)slot;
#endif
}
// t44: the effects the game itself did not play, its channel taken by one as important (recomp.py 'sndbusy')
static struct { uint32_t ms, cmd; int16_t pri, cur, left; uint8_t ch; } busy_ring[32];
static unsigned busy_n;
void rt_snd_busy(uint32_t ch, uint32_t cmd, uint32_t pri, uint32_t cur, uint32_t left) {
    auto &e = busy_ring[busy_n++ & 31];
    e.ms = (uint32_t)(m68_time * 1000 / (256 * 44100));
    e.ch = (uint8_t)ch;
    e.cmd = cmd & 0xFFFFFF;
    e.pri = (int16_t)pri;
    e.cur = (int16_t)cur;
    e.left = (int16_t)left;
}
void snd_cmd_stats(unsigned v[6]) {
    v[0] = cmd_n; v[1] = cmd_starts; v[2] = cmd_errs; v[3] = scsp_keys; v[4] = scsp_cuts; v[5] = busy_n;
}
void snd_cmd_dump(void) {
    const unsigned n = cmd_n, k = n < 128 ? n : 128;
    const uint32_t now = (uint32_t)(m68_time * 1000 / (256 * 44100));
    rt_log("sound commands: the last %u of %u (ms ago: command, its bytes = state / error of the sequence, notes begun / loud notes cut since the one before)", k, n);
    char line[256];
    int len = 0;
    for (unsigned i = n - k; i != n; i++) {
        const auto &e = cmd_ring[i & 127], &q = cmd_ring[(i - 1) & 127];
        const bool first = i == n - k;
        len += snprintf(line + len, sizeof line - (size_t)len, " %u: %02X %02X%02X%02X%02X%02X = %02X/%02X %u/%u |", (unsigned)(now - e.ms), e.cmd[0], e.cmd[1], e.cmd[2],
                        e.cmd[3], e.cmd[4], e.cmd[5], e.state, e.err, first ? 0u : (unsigned)(e.keys - q.keys), first ? 0u : (unsigned)(e.cuts - q.cuts));
        if ((i - (n - k)) % 4 == 3 || i + 1 == n) {
            rt_log("snd%s", line);
            len = 0;
        }
    }
    const unsigned bn = busy_n, bk = bn < 32 ? bn : 32;
    rt_log("sound effects the game itself did not play (t44), their channel busy with one as important: the last %u of %u (ms ago: channel, "
           "sequence bank sound, priority / the playing one's, its frames left)", bk, bn);
    len = 0;
    for (unsigned i = bn - bk; i != bn; i++) {
        const auto &e = busy_ring[i & 31];
        len += snprintf(line + len, sizeof line - (size_t)len, " %u: %u %06X %d/%d %d |", (unsigned)(now - e.ms), e.ch, (unsigned)e.cmd, e.pri, e.cur, e.left);
        if ((i - (bn - bk)) % 6 == 5 || i + 1 == bn) {
            rt_log("snd busy%s", line);
            len = 0;
        }
    }
}
void m68k_write_memory_16(unsigned int a, unsigned int v) {
    a &= 0xFFFFFF;
    if (a < 0x100000) {
        uint8_t *p = ram() + (a & 0x7FFFE);
        if (__builtin_expect((a & 0x7FF8F) == 0x700 && !v && p[0], 0)) cmd_done(p, (a >> 4) & 7);
        p[0] = (uint8_t)(v >> 8);
        p[1] = (uint8_t)v;
        // the top of the driver's idle loop: park there when the pass would find nothing to do
        if ((a & 0x7FFFE) == 0x8844 && m68k_get_reg(NULL, M68K_REG_PPC) == 0x10C6) {
#ifdef SND_IDLE_TRACE
            uint64_t now = slice_t0 + (uint64_t)m68k_cycles_run();
            if (!idle_on && idle_state() == 0) fprintf(stderr, "SND_IDLE_TRACE: pass %d\n", (int)(now - trace_addq));
            trace_addq = now;
#endif
            if (idle_on && idle_code() && idle_state() == 0) {
                parked = true;
                park_t = slice_t0 + (uint64_t)m68k_cycles_run();   // the addq's own cycles are not counted yet
                park_count = v & 0xFFFF;
                m68k_end_timeslice();
            }
        }
        return;
    }
    if (a < 0x100EE4) { scsp.write16(a & 0xFFFE, (uint16_t)v); m68k_set_irq((unsigned)scsp.irq_level()); }
}
void m68k_write_memory_32(unsigned int a, unsigned int v) {
    m68k_write_memory_16(a, v >> 16);
    m68k_write_memory_16(a + 2, v & 0xFFFF);
}

// ---- the SH-2 side ----
void scsp_reset(void) {
    ShGuard g;
#ifndef __vita__
    if (getenv("SCSP_REF")) Scsp::set_reference(true);   // the plain code, to compare with (host)
    if (getenv("SCSP_FM")) Scsp::set_fm_mode(atoi(getenv("SCSP_FM")));
#endif
    scsp.init(sat->sound_ram, 0x80000, true);
    cpu_on = false;
    parked = false;
    overshoot = 0;
    m68k_init();
    m68k_set_cpu_type(M68K_CPU_TYPE_68000);
}

void scsp_sound_cpu(int on) {
    {
        ShGuard g;
        if (on && !cpu_on) {
            m68k_pulse_reset();
            overshoot = 0;
        }
        cpu_on = on != 0;
        parked = false;
    }
    LOGI("sound CPU %s", on ? "on" : "off");
}

uint32_t scsp_read(uint32_t a, int size) {
    ShGuard g;
    snd_n_sh2++;
    a &= 0xFFF;
    if (size == 1) return scsp.read8(a);
    if (size == 2) return scsp.read16(a & ~1u);
    return (uint32_t)scsp.read16(a & ~3u) << 16 | scsp.read16((a & ~3u) + 2);
}

void scsp_write(uint32_t a, uint32_t v, int size) {
    ShGuard g;
    snd_n_sh2++;
    a &= 0xFFF;
    if (size == 1) scsp.write8(a, (uint8_t)v);
    else if (size == 2) scsp.write16(a & ~1u, (uint16_t)v);
    else { scsp.write16(a & ~3u, (uint16_t)(v >> 16)); scsp.write16((a & ~3u) + 2, (uint16_t)v); }
    if (cpu_on) m68k_set_irq((unsigned)scsp.irq_level());
}

// the SCSP's effects DSP (reverb etc., the biggest part of the sound's cost) on or off
void snd_set_dsp(int on) {
    ShGuard g;
    scsp.set_dsp_enabled(on != 0);
}

}  // extern "C"
namespace {
// n samples (stereo, interleaved) into out, or (lr not null) their direct mix and effect sends
// into lr and mix (Scsp::render_dry), for snd_finish
void run(int n, int16_t *out, int32_t *lr, int32_t *mix) {
#ifdef __vita__
    uint64_t t0 = sceKernelGetProcessTimeWide();
    step_aside();
    uint64_t t1 = sceKernelGetProcessTimeWide();
    Guard g;
    snd_us_aside += (unsigned)(t1 - t0);
    snd_us_lock += (unsigned)(sceKernelGetProcessTimeWide() - t1);
#else
    step_aside();
    Guard g;
#endif
#ifdef SND_SPLIT
    // host only: the time of the SCSP (render + timers) and of the 68000 per block of 512 samples
    static double t_render, t_m68k;
    static long n_samples, n_parked;
    timespec ta, tb;
#endif
    for (int i = 0; i < n; i++) {
        float l, r;
#ifdef SND_SPLIT
        if (++n_samples == 44100 * 4) {
            const double nb = 44100 * 4 / 512.0;
            extern unsigned long scsp_stat[6];
            double ns = scsp_stat[0] ? (double)scsp_stat[0] : 1;
            fprintf(stderr, "SND_SPLIT per block (us): SCSP %.1f  68000 %.1f  parked %.1f%% of the samples  SH-2 accesses %.1f per block"
                    " | slots per sample: active %.1f, no route %.1f, sample 0 %.1f, FM %.1f, releasing %.1f\n",
                    t_render / nb, t_m68k / nb, n_parked * 100.0 / (44100 * 4), snd_n_sh2 / nb,
                    scsp_stat[1] / ns, scsp_stat[2] / ns, scsp_stat[3] / ns, scsp_stat[4] / ns, scsp_stat[5] / ns);
            for (auto &x : scsp_stat) x = 0;
            t_render = t_m68k = 0;
            n_samples = n_parked = 0;
            snd_n_sh2 = 0;
        }
        clock_gettime(CLOCK_MONOTONIC, &ta);
#endif
#ifdef __vita__
        struct Probe {   // the first sample of each call timed, x n: the SCSP's part and the 68000's
            uint64_t t0, t1;
            int n;
            ~Probe() {
                if (!t0) return;
                uint64_t t2 = sceKernelGetProcessTimeWide();
                snd_us_scsp += unsigned((t1 - t0) * (unsigned)n);
                snd_us_m68k += unsigned((t2 - t1) * (unsigned)n);
            }
        } probe{0, 0, n};
        if (i == 0) probe.t0 = sceKernelGetProcessTimeWide();
#endif
        if (lr) {
            scsp.render_dry(lr[2 * i], lr[2 * i + 1], mix + 16 * i);
        } else {
            scsp.render(l, r);
            int il = (int)l, ir = (int)r;
            out[2 * i] = (int16_t)(il > 32767 ? 32767 : il < -32768 ? -32768 : il);
            out[2 * i + 1] = (int16_t)(ir > 32767 ? 32767 : ir < -32768 ? -32768 : ir);
        }
        scsp.tick_timers();
#ifdef __vita__
        if (i == 0) probe.t1 = sceKernelGetProcessTimeWide();
#endif
#ifdef SND_SPLIT
        clock_gettime(CLOCK_MONOTONIC, &tb);
        t_render += (double)(tb.tv_sec - ta.tv_sec) * 1e6 + (double)(tb.tv_nsec - ta.tv_nsec) / 1e3;
        if (parked) n_parked++;
        struct SplitEnd {   // the rest of the step (the 68000), however it ends
            timespec t;
            double *acc;
            ~SplitEnd() {
                timespec e;
                clock_gettime(CLOCK_MONOTONIC, &e);
                *acc += (double)(e.tv_sec - t.tv_sec) * 1e6 + (double)(e.tv_nsec - t.tv_nsec) / 1e3;
            }
        } split_end{tb, &t_m68k};
#endif
        if (cpu_on) {
            m68k_set_irq((unsigned)scsp.irq_level());
            int budget = 256 - overshoot;
            if (parked) {   // overshoot is 0 here
                int st = idle_state(), off = -1;   // off: the slice's cycles still spent in the loop
                bool at_read = false;
                if (st == 2) {
                    off = 0;                        // a command or an interrupt: on at 0x10CA now
                } else if (st == 1) {
                    // Timer A: the loop's first read of SCIPD from the start of this slice on
                    uint64_t first = park_t + IDLE_READ, tn = first;
                    if (m68_time > first) tn += (m68_time - first + IDLE_PASS - 1) / IDLE_PASS * IDLE_PASS;
                    if (tn - m68_time < (uint64_t)budget) {
                        off = (int)(tn - m68_time);
                        at_read = true;
                    }
                }
                if (off < 0) {                      // nothing to see in this sample: it goes by in the loop
                    m68_time += (uint64_t)budget;
                    idle_count(m68_time);
                    continue;
                }
                m68_time += (uint64_t)off;
                idle_count(m68_time);
                if (at_read) {                      // the registers a pass leaves at 0x1116
                    m68k_set_reg(M68K_REG_D0, 0);
                    m68k_set_reg(M68K_REG_D7, 0xFFFF);
                    m68k_set_reg(M68K_REG_A0, 0x780);
                    ram()[0x4E0] &= 0x7F;
                    m68k_set_reg(M68K_REG_PC, 0x1116);
                }
                parked = false;
                budget -= off;
            }
            if (budget > 0) {
                slice_t0 = m68_time;
                int used = m68k_execute(budget);
                if (parked) {                       // parked in this slice: its rest is spent in the loop
                    m68_time += (uint64_t)(used > budget ? used : budget);
                    overshoot = used > budget ? used - budget : 0;
                    idle_count(m68_time);
                } else {
                    m68_time += (uint64_t)used;
                    overshoot = used - budget;
                }
            } else {
                overshoot = -budget;
            }
        }
    }
}
}  // namespace

extern "C" {
// n samples (stereo, interleaved) into out
void snd_run(int n, int16_t *out) { run(n, out, nullptr, nullptr); }

// The Vita's sound in two threads (vita_main.c): snd_run_dry makes n samples' direct mix (lr, 2 per
// sample, before the effects and the clamp) and effect sends (mix, 16 per sample), snd_finish makes
// the output from them, with the effects DSP (dsp) or without it (then its state is left alone and
// there is no effect return: a block the DSP's thread did not get to in time). snd_finish takes no
// lock: it runs beside snd_run_dry (the DSP's state is its own; it reads the registers the 68000
// writes, 16 bits at a time, and the program is decoded again when the 68000 writes it)
void snd_run_dry(int n, int32_t *lr, int32_t *mix) { run(n, nullptr, lr, mix); }

void snd_finish(int n, const int32_t *lr, const int32_t *mix, int16_t *out, int dsp) {
    for (int i = 0; i < n; i++) {
        float l, r;
        scsp.finish(lr[2 * i], lr[2 * i + 1], mix + 16 * i, dsp != 0, l, r);
        int il = (int)l, ir = (int)r;
        out[2 * i] = (int16_t)(il > 32767 ? 32767 : il < -32768 ? -32768 : il);
        out[2 * i + 1] = (int16_t)(ir > 32767 ? 32767 : ir < -32768 ? -32768 : ir);
    }
}

// the driver's idle loop parked (1, default) or run cycle by cycle (0)
void snd_set_idle(int on) {
    ShGuard g;
    idle_on = on != 0;
    parked = false;
}

}  // extern "C"
