/* The Saturn memory map as both SH-2s see it.
 *
 * Plain memory (work RAM, sound RAM, the VDP1 frame buffer) is reached through mem_page[] by the
 * inline accessors of sh2.h; everything else (the VDP1's and VDP2's VRAM too, t43) comes here (mmio_*), is decoded by
 * address and goes to the device. The top three address bits select the SH-2's cache areas: 0 and 1
 * (cache / cache-through) are the same memory, 2 (associative purge) and 3 (address array) are
 * cache control, 6 is the cache data array (4 KB of on-chip RAM), 7 the on-chip registers.
 */
#include <pthread.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include "saturn.h"

uint8_t *mem_page[65536];
Saturn *sat;
int log_level = 1;

static uint8_t cache_ram[2][0x1000];      /* cache data array of each CPU */

static void map_range(uint32_t base, uint32_t span, uint8_t *mem, uint32_t size)
{
    /* base: physical address (bits 26-0), span: size of the area (mirrors), size: memory size */
    /* the Saturn decodes 27 address bits: bits 27-28 mirror (0x08000000, 0x10000000, 0x18000000),
     * bit 29 is the SH-2's cache-through area */
    for (uint32_t off = 0; off < span; off += 0x10000) {
        uint8_t *p = mem + (off % size);
        for (uint32_t mir = 0; mir < 0x40000000u; mir += 0x08000000u)
            mem_page[((base + off) | mir) >> 16] = p;
    }
}

void mem_remap_vdp1_fb(void)
{
    extern int vdp1_cpu_fb;
#ifndef __vita__
    if (census_enabled()) {                          /* development: count the CPU's accesses */
        for (uint32_t off = 0; off < 0x80000; off += 0x10000)
            for (uint32_t mir = 0; mir < 0x40000000u; mir += 0x08000000u) mem_page[((0x05C80000 + off) | mir) >> 16] = NULL;
        return;
    }
#endif
    map_range(0x05C80000, 0x80000, sat->vdp1_fb[vdp1_cpu_fb], 0x40000);
}

void mem_init(void)
{
    if (!sat) sat = (Saturn *)calloc(1, sizeof(Saturn));
    memset(mem_page, 0, sizeof mem_page);
    map_range(0x00200000, 0x100000, sat->lwram, 0x100000);
    map_range(0x06000000, 0x2000000, sat->hwram, 0x100000);
    /* t38 (tests 33 / 34, NiGHTS' Stick Canyon: something wrote upward past 060FFFFF into the work
     * RAM's mirror at 06100000, over the vector table at 06000000: the game hung or stopped at an
     * interrupt through a garbage vector). The games never use the mirrors: they leave the fast path,
     * accesses through them still reach the RAM (dev_read / dev_write), the first writes are logged
     * with the native place that made them (mmio_ra: addr2line on the ELF, the offset from the
     * mmio_write32 address logged with them), the RAM is saved once (trap_hwram.bin, trap_lwram.bin) and
     * the writes are left out (reads still reach the RAM) */
    for (uint32_t a = 0x06100000u; a < 0x08000000u; a += 0x10000u)
        for (uint32_t mir = 0; mir < 0x40000000u; mir += 0x08000000u) mem_page[(a | mir) >> 16] = NULL;
    map_range(0x05A00000, 0x100000, sat->sound_ram, 0x80000);
    /* t43: the video memories are not in mem_page (vram_plain below): each write marks its page */
    mem_remap_vdp1_fb();
    memset(cache_ram, 0, sizeof cache_ram);
}

/* ---- the video memories (t43, saturn.h) --------------------------------------------------------- */
uint32_t vdp1_vram_seq[VRAM_NPAGE], vdp1_vram_now = 1;
uint32_t vdp2_vram_seq[VRAM_NPAGE], vdp2_vram_now = 1;

/* 0x05C00000-0x05C7FFFF: the VDP1's; 0x05E00000-0x05EFFFFF: the VDP2's, twice */
static inline uint8_t *vram_at(uint32_t a, uint32_t **seq, uint32_t *now)
{
    uint32_t p = a & 0x07FFFFFFu;
    if ((a >> 29) > 1) return NULL;
    if ((p & 0x07F00000u) == 0x05E00000u) { *seq = vdp2_vram_seq; *now = vdp2_vram_now; return sat->vdp2_vram + (p & 0x7FFFF); }
    if ((p & 0x07F80000u) == 0x05C00000u) { *seq = vdp1_vram_seq; *now = vdp1_vram_now; return sat->vdp1_vram + (p & 0x7FFFF); }
    return NULL;
}

uint8_t *vram_plain(uint32_t a, uint32_t n, int write)
{
    uint32_t *seq, now;
    uint8_t *m = vram_at(a, &seq, &now);
    if (!m || (a & 0xFFFF) + n > 0x10000u) return NULL;
    if (write && n) {
        uint32_t o = a & 0x7FFFF;
        for (uint32_t p = o / VRAM_PAGE; p <= (o + n - 1) / VRAM_PAGE; p++) seq[p] = now;
    }
    return m;
}

/* ---- the work RAM's mirrors (t38, mem_init) ---------------------------------------------------- */
static const void *mmio_ra;               /* the native return address of the mmio_write* being run */
static unsigned trap_writes;

static void trap_save(const char *name, const uint8_t *m, size_t n)
{
    char path[512];
    snprintf(path, sizeof path, "%s/%s", host_data_path(), name);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fwrite(m, 1, n, f);
    fclose(f);
}

static void trap_write(SH2 *c, uint32_t a, uint32_t v, int size)
{
    unsigned n = trap_writes++;
    if (n < 24 || (n & 0xFFFFu) == 0) {
        void mmio_write32(SH2 *c, uint32_t a, uint32_t v);
        rt_log("TRAP (t38): %s write%d %08X = %08X into the work RAM's mirror (%u so far), native place %p (mmio_write32 at %p), "
               "frame %d, master pc %08X pr %08X r15 %08X, slave pc %08X pr %08X r15 %08X, this %s",
               "RAM", size * 8, a, v, n + 1, mmio_ra, (const void *)mmio_write32, rt_frame_count(), cpu_master.pc, cpu_master.pr,
               cpu_master.r[15], cpu_slave.pc, cpu_slave.pr, cpu_slave.r[15], c == &cpu_slave ? "slave" : c ? "master" : "a device");
    }
    if (n == 0) {
        trap_save("trap_hwram.bin", sat->hwram, 0x100000);
        trap_save("trap_lwram.bin", sat->lwram, 0x100000);
        rt_log("TRAP (t38): the work RAMs saved as trap_hwram.bin / trap_lwram.bin (before this write)");
    }
}

/* ---- decoding ------------------------------------------------------------------------------- */
static uint32_t dev_read(SH2 *c, uint32_t a, int size)
{
    uint32_t top = a >> 29;
    if (top == 7) {
        if (a >= 0xFFFFFE00u) return onchip_read(c, a, size);
        return 0;                                   /* DRAM / bus settings */
    }
    if (top == 6) {
        uint8_t *p = cache_ram[c ? c->id : 0] + (a & 0xFFF);
        return size == 1 ? p[0] : size == 2 ? be16(p) : be32(p);
    }
    if (top == 2 || top == 3) return 0;
    uint32_t p = a & 0x07FFFFFFu;
    if (p >= 0x06000000u) {                         /* t38: the work RAM's mirrors (mem_init) */
        uint8_t *m = sat->hwram + (p & 0xFFFFFu);
        return size == 1 ? m[0] : size == 2 ? be16(m) : be32(m);
    }
    if (p < 0x00100000u) return 0;                  /* BIOS ROM: not present (HLE) */
    if (p < 0x00180000u) {                          /* SMPC: odd bytes */
        if (size == 1) return smpc_read(p & 0x7F);
        if (size == 2) return smpc_read((p | 1) & 0x7F);
        return (smpc_read((p + 1) & 0x7F) << 16) | smpc_read((p + 3) & 0x7F);
    }
    if (p < 0x00200000u) {                          /* backup RAM: odd bytes */
        if (size == 1) return backup_read(p);
        if (size == 2) return 0xFF00 | backup_read(p | 1);
        return 0xFF00FF00u | backup_read(p + 1) << 16 | backup_read(p + 3);
    }
    if (p < 0x01000000u) { rt_unknown("bus", a, 0, size, 0); return 0; }
    if (p < 0x02000000u) return 0;                  /* MINIT / SINIT: write only */
    if (p < 0x05800000u) return size == 1 ? 0xFF : size == 2 ? 0xFFFF : 0xFFFFFFFFu;   /* A-bus: no cartridge */
    if (p < 0x05900000u) return cdb_read(p & 0xFFFFF, size);
    if (p < 0x05A00000u) return 0;
    if (p >= 0x05B00000u && p < 0x05C00000u) return scsp_read(p & 0xFFF, size);
    if (p >= 0x05D00000u && p < 0x05E00000u) return vdp1_read(p & 0x1F, size);
#ifndef __vita__
    if (p >= 0x05C80000u && p < 0x05D00000u) {        /* census: the VDP1 frame buffer, unmapped */
        extern int vdp1_cpu_fb;
        census_fb_access(0);
        uint8_t *m = sat->vdp1_fb[vdp1_cpu_fb] + (p & 0x3FFFF);
        return size == 1 ? m[0] : size == 2 ? be16(m) : be32(m);
    }
#endif
    if (p >= 0x05F00000u && p < 0x05F80000u) return cram_read(p & 0xFFF, size);
    if (p >= 0x05F80000u && p < 0x05FC0000u) return vdp2_read(p & 0x1FF, size);
    if (p >= 0x05FE0000u && p < 0x05FF0000u) return scu_read(p & 0xFF, size);
    rt_unknown("bus", a, 0, size, 0);
    return 0;
}

static void dev_write(SH2 *c, uint32_t a, uint32_t v, int size)
{
    uint32_t top = a >> 29;
    if (top == 7) {
        if (a >= 0xFFFFFE00u) onchip_write(c, a, v, size);
        return;
    }
    if (top == 6) {
        uint8_t *p = cache_ram[c ? c->id : 0] + (a & 0xFFF);
        if (size == 1) p[0] = (uint8_t)v; else if (size == 2) wbe16(p, v); else wbe32(p, v);
        return;
    }
    if (top == 2 || top == 3) return;               /* cache purge / address array */
    uint32_t p = a & 0x07FFFFFFu;
    if (p >= 0x06000000u) {                         /* t38: the work RAM's mirrors (mem_init) */
        trap_write(c, a, v, size);                  /* logged, and left out: what a runaway loop writes */
        return;                                     /* there would land on the vectors and the stack */
    }
    if (p < 0x00100000u) return;
    if (p < 0x00180000u) {
        if (size == 1) smpc_write(p & 0x7F, v);
        else if (size == 2) smpc_write((p | 1) & 0x7F, v & 0xFF);
        else { smpc_write((p + 1) & 0x7F, (v >> 16) & 0xFF); smpc_write((p + 3) & 0x7F, v & 0xFF); }
        return;
    }
    if (p < 0x00200000u) {
        if (size == 1) backup_write(p, v);
        else if (size == 2) backup_write(p | 1, v);
        else { backup_write(p + 1, v >> 16); backup_write(p + 3, v); }
        return;
    }
    if (p < 0x01000000u) { rt_unknown("bus", a, v, size, 1); return; }
    /* Each CPU signals the other through the other one's FRT input capture: 0x01000000-0x017FFFFF
     * pulses the SLAVE's input (the master writes 0x21000000 after queuing a job: SINIT here),
     * 0x01800000-0x01FFFFFF the MASTER's (the slave's job loop writes 0x21800000 when it is done:
     * MINIT). The game's own code and MAME agree. With the two swapped, the master's "go" set its
     * own flag, so its waits passed and no slave job ever ran: without the slave the dreams' ground
     * (VDP1 polygons built by a slave job) and some 3D models were missing. */
    if (p < 0x01800000u) { onchip_frt_input(&cpu_slave); rt_slave_signal(); return; }   /* SINIT */
    if (p < 0x02000000u) { onchip_frt_input(&cpu_master); return; }                     /* MINIT */
    if (p < 0x05800000u) return;
    if (p < 0x05900000u) { cdb_write(p & 0xFFFFF, v, size); return; }
    if (p < 0x05A00000u) return;
    if (p >= 0x05B00000u && p < 0x05C00000u) { scsp_write(p & 0xFFF, v, size); return; }
    if (p >= 0x05D00000u && p < 0x05E00000u) { vdp1_write(p & 0x1F, v, size); return; }
#ifndef __vita__
    if (p >= 0x05C80000u && p < 0x05D00000u) {
        extern int vdp1_cpu_fb;
        census_fb_access(1);
        uint8_t *m = sat->vdp1_fb[vdp1_cpu_fb] + (p & 0x3FFFF);
        if (size == 1) m[0] = (uint8_t)v; else if (size == 2) wbe16(m, v); else wbe32(m, v);
        return;
    }
#endif
    if (p >= 0x05F00000u && p < 0x05F80000u) { cram_write(p & 0xFFF, v, size); return; }
    if (p >= 0x05F80000u && p < 0x05FC0000u) { vdp2_write(p & 0x1FF, v, size); return; }
    if (p >= 0x05FE0000u && p < 0x05FF0000u) { scu_write(p & 0xFF, v, size); return; }
    rt_unknown("bus", a, v, size, 1);
}

/* the video memories first (t43): the games write their command lists there word by word. An access
 * stays inside its 64 KB page: it is aligned */
#define VRAM_RD(expr) do { \
        uint32_t *q, now; \
        uint8_t *m = vram_at(a, &q, &now); \
        if (m) return (expr); \
    } while (0)
#define VRAM_WR(stmt) do { \
        uint32_t *q, now; \
        uint8_t *m = vram_at(a, &q, &now); \
        if (m) { stmt; q[(a & 0x7FFFF) / VRAM_PAGE] = now; return; } \
    } while (0)
uint32_t mmio_read8(SH2 *c, uint32_t a) { VRAM_RD(m[0]); return dev_read(c, a, 1) & 0xFF; }
uint32_t mmio_read16(SH2 *c, uint32_t a) { VRAM_RD(__builtin_bswap16(*(uint16_t *)(void *)m)); return dev_read(c, a, 2) & 0xFFFF; }
uint32_t mmio_read32(SH2 *c, uint32_t a) { VRAM_RD(__builtin_bswap32(*(uint32_t *)(void *)m)); return dev_read(c, a, 4); }
void mmio_write8(SH2 *c, uint32_t a, uint32_t v)
{
    VRAM_WR(m[0] = (uint8_t)v);
    mmio_ra = __builtin_return_address(0);
    dev_write(c, a, v & 0xFF, 1);
}
void mmio_write16(SH2 *c, uint32_t a, uint32_t v)
{
    VRAM_WR(*(uint16_t *)(void *)m = __builtin_bswap16((uint16_t)v));
    mmio_ra = __builtin_return_address(0);
    dev_write(c, a, v & 0xFFFF, 2);
}
void mmio_write32(SH2 *c, uint32_t a, uint32_t v)
{
    VRAM_WR(*(uint32_t *)(void *)m = __builtin_bswap32(v));
    mmio_ra = __builtin_return_address(0);
    dev_write(c, a, v, 4);
}

uint32_t bus_read8(uint32_t a) { return RD8(&cpu_master, a); }
uint32_t bus_read16(uint32_t a) { return RD16(&cpu_master, a); }
uint32_t bus_read32(uint32_t a) { return RD32(&cpu_master, a); }
void bus_write8(uint32_t a, uint32_t v) { WR8(&cpu_master, a, v); }
void bus_write16(uint32_t a, uint32_t v) { WR16(&cpu_master, a, v); }
void bus_write32(uint32_t a, uint32_t v) { WR32(&cpu_master, a, v); }

/* ---- logging -------------------------------------------------------------------------------- */
/* the log is opened, appended to and closed for every line: it survives a crash, and some
 * environments (Vita3K) only store a file's data when it is closed. A platform may take the lines
 * instead (rt_log_sink: the Vita writes them in a thread of its own, vita_main.c: there each line's
 * open / close cost the logging thread 10-25 ms) */
void (*rt_log_sink)(const char *dir, const char *line);

void rt_log(const char *fmt, ...)
{
    static int started;
    static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;   /* several threads log */
    char path[512], line[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (rt_log_sink) {
        rt_log_sink(host_data_path(), line);
        return;
    }
    snprintf(path, sizeof path, "%s/log.txt", host_data_path());
    pthread_mutex_lock(&log_lock);
    FILE *f = fopen(path, started ? "a" : "w");
    started = 1;
    if (f) {
        fputs(line, f);
        fputc('\n', f);
        fclose(f);
    }
    pthread_mutex_unlock(&log_lock);
}

#define UNK_MAX 512
static uint32_t unk_seen[UNK_MAX];
static int unk_n;

void rt_unknown(const char *dev, uint32_t a, uint32_t v, int size, int write)
{
    uint32_t key = (a & ~1u) | (uint32_t)write;
    for (int i = 0; i < unk_n; i++) if (unk_seen[i] == key) return;
    if (unk_n < UNK_MAX) unk_seen[unk_n++] = key;
    else {                                /* t37 (test 33: 925,000 lines, the log full): past 512, one in 65536 */
        static unsigned more;
        if ((more++ & 0xFFFFu) != 0) return;
        rt_log("unknown accesses: %u more past the first %d places (t37: one logged in 65536)", more, UNK_MAX);
    }
    rt_log("unknown %s %s%d %08X = %08X (master pc %08X)", dev, write ? "W" : "R", size * 8, a, v, cpu_master.pc);
}
