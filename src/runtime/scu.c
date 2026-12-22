/* SCU: DMA (3 levels, direct and indirect, started at once or by an event), the interrupt
 * controller in front of the master SH-2, the two timers and the DSP's ports (scu_dsp.c). */
#include <stdlib.h>
#include <string.h>

#include "saturn.h"

void scu_dsp_write(uint32_t a, uint32_t v);
uint32_t scu_dsp_read(uint32_t a);
void scu_dsp_reset(void);

static uint32_t reg[64];          /* register file, index = offset / 4 */
static uint32_t ist, ims = 0xBFFF;
static int dma_pending[3];        /* level waits for its start factor */

static const int level_of[16] = {15, 14, 13, 12, 11, 10, 9, 8, 8, 6, 6, 5, 3, 2, 0, 0};

void scu_reset(void)
{
    memset(reg, 0, sizeof reg);
    ist = 0;
    ims = 0xBFFF;
    memset(dma_pending, 0, sizeof dma_pending);
    reg[0xC8 / 4] = 4;            /* version */
    scu_dsp_reset();
}

uint32_t scu_ims(void) { return ims; }
#ifdef LOAD_TRACE
uint32_t scu_reg_lt(int o) { return reg[o / 4]; }
#endif

void scu_raise(int source)
{
    ist |= 1u << source;
    cpu_master.irq_pending = 1;
}

void scu_ack(int source) { ist &= ~(1u << source); }

int scu_pending(int *level, int *vector)
{
    uint32_t p = ist & ~ims & 0xFFFF;
    int best = -1, bl = 0;
    for (int i = 0; i < 14; i++)
        if ((p >> i) & 1 && level_of[i] > bl) { best = i; bl = level_of[i]; }
    if ((ist >> 16) && !(ims & 0x8000)) { /* A-bus: not used */ }
    if (best < 0) return -1;
    *level = bl;
    *vector = 0x40 + best;
    return best;
}

/* ---- DMA ------------------------------------------------------------------------------------ */
/* Fast paths of copy() (the same bytes, the same order): a transfer between two ranges of plain
 * memory (mem_page: RAM, sound RAM; vram_plain: the VRAMs; no device on either side) is copied with memcpy, 64 KB
 * page by page, and the CD block's data port is read in one go (cdb_read_data). Word by word through
 * bus_read / bus_write, the movies' decoded pictures (to VDP2 VRAM) and their sectors cost the
 * Vita's game thread several ms per frame. */
static uint8_t *plain(uint32_t a, uint32_t n, int write)
{
    uint8_t *p = mem_page[a >> 16];
    if (!p) return vram_plain(a, n, write);            /* t43: a VRAM (write: its pages marked), or NULL */
    return (a & 0xFFFF) + n <= 0x10000u ? p + (a & 0xFFFF) : NULL;
}

/* n bytes (whole units of `unit` bytes) from s to d, as the unit-by-unit loops below copy them
 * (where the two overlap, unit by unit forwards too); 0 (nothing copied) when a part is not plain */
static int copy_plain(uint32_t s, uint32_t d, uint32_t n, uint32_t unit)
{
    for (int pass = 0; pass < 2; pass++)
        for (uint32_t o = 0; o < n;) {
            uint32_t c = n - o, ls = 0x10000u - ((s + o) & 0xFFFF), ld = 0x10000u - ((d + o) & 0xFFFF);
            if (c > ls) c = ls;
            if (c > ld) c = ld;
            uint8_t *ps = plain(s + o, c, 0), *pd = plain(d + o, c, pass);
            if (!ps || !pd) return 0;                  /* only in the first pass */
            if (pass) {
                if (pd + c <= ps || ps + c <= pd) memcpy(pd, ps, c);
                else for (uint32_t i = 0; i < c; i += unit) memmove(pd + i, ps + i, unit);
            }
            o += c;
        }
    return 1;
}

static void copy(int lvl, uint32_t src, uint32_t dst, uint32_t count, uint32_t add, int *src_out, int *dst_out)
{
    static const int wadd_tab[8] = {0, 2, 4, 8, 16, 32, 64, 128};
    int radd = (add >> 8) & 1 ? 4 : 0;
    int wadd = wadd_tab[add & 7];
    uint32_t s = src, d = dst;
    int bbus = (dst & 0x07F00000u) >= 0x05A00000u && (dst & 0x07F00000u) < 0x06000000u;
    if (!bbus && wadd == 2) wadd = 4;   /* on the A-bus / work RAM the unit is a long */
    if (radd && wadd == 2 && !((s | d) & 1) && copy_plain(s, d, (count + 1) & ~1u, 2)) {
        *src_out = (int)(s + ((count + 3) & ~3u));
        *dst_out = (int)(d + ((count + 1) & ~1u));
        return;
    }
    if (wadd == 4 && !((s | d) & 3)) {
        uint32_t n = (count + 3) & ~3u;
        if (radd && copy_plain(s, d, n, 4)) {
            *src_out = (int)(s + n);
            *dst_out = (int)(d + n);
            return;
        }
        /* the CD block's data port, read 32 bits at a time from one address, into plain memory */
        uint32_t p = s & 0x07FFFFFFu;
        if (!radd && (s >> 29) < 2 && p >= 0x05800000u && p < 0x05900000u && cdb_data_port(p & 0xFFFFF)) {
            int ok = 1;
            for (uint32_t o = 0; o < n && ok;) {      /* plain memory all the way, checked first */
                uint32_t c = n - o, l = 0x10000u - ((d + o) & 0xFFFF);
                if (c > l) c = l;
                ok = plain(d + o, c, 0) != NULL;
                o += c;
            }
            if (ok) {
                for (uint32_t o = 0; o < n;) {
                    uint32_t c = n - o, l = 0x10000u - ((d + o) & 0xFFFF);
                    if (c > l) c = l;
                    cdb_read_data(plain(d + o, c, 1), c);
                    o += c;
                }
                *src_out = (int)s;
                *dst_out = (int)(d + n);
                return;
            }
        }
    }
    if (wadd == 2) {
        for (uint32_t i = 0; i < count; i += 2) {
            uint32_t v = bus_read16(s + (radd ? (i & ~1u) : (i & 2)));
            bus_write16(d, v);
            d += 2;
        }
        if (radd) s += (count + 3) & ~3u;
    } else {
        for (uint32_t i = 0; i < count; i += 4) {
            uint32_t v = bus_read32(s);
            if (radd) s += 4;
            if (wadd == 4 || wadd == 0) bus_write32(d, v);
            else { bus_write16(d, v >> 16); bus_write16(d + wadd, v & 0xFFFF); }
            d += wadd == 4 ? 4 : wadd == 0 ? 0 : 2 * (uint32_t)wadd;
        }
    }
    *src_out = (int)s;
    *dst_out = (int)d;
    (void)lvl;
}

static void dma_run(int lvl)
{
    uint32_t b = (uint32_t)lvl * 8;          /* index of DxR */
    uint32_t r = reg[b], w = reg[b + 1], cnt = reg[b + 2], add = reg[b + 3], md = reg[b + 5];
    int s_end, d_end;
    if (md & 0x01000000u) {                  /* indirect: table at DxW of (count, dst, src | end) */
        uint32_t t = w;
        for (int guard = 0; guard < 4096; guard++) {
            uint32_t c = bus_read32(t), d = bus_read32(t + 4), s = bus_read32(t + 8);
            /* t37 (test 33: a table of garbage, 925,000 writes to no memory at every vblank, the game
             * hung): an entry that writes nowhere a DMA can write (the VDP1, the VDP2, the sound,
             * the work RAMs, the SCU's DSP) or a count past 20 bits ends the transfer, logged (a table
             * the game built right never has one) */
            uint32_t dp = d & 0x07FFFFFFu, n = c ? c : (lvl ? 0x1000u : 0x100000u);
            int dst_ok = (dp >= 0x05A00000u && dp < 0x05C00000u) || (dp >= 0x05C00000u && dp < 0x05D80000u) ||
                         (dp >= 0x05E00000u && dp < 0x05FC0000u) || (dp >= 0x06000000u && dp < 0x08000000u) ||
                         (dp >= 0x00200000u && dp < 0x00300000u) || (dp >= 0x05FE0000u && dp < 0x05FF0000u);
            if (!dst_ok || (c & 0xFFF00000u)) {
                static unsigned bad;
                if (bad++ < 16 || (bad & 1023) == 0)
                    rt_log("SCU DMA%d indirect table %08X: entry %d (count %08X, to %08X, from %08X) writes nowhere: the transfer "
                           "stopped there (t37, %u so far; frame %d, words at 060FFC04 %04X %04X, at 060FFB04 %04X %04X)",
                           lvl, w, guard, c, d, s, bad, rt_frame_count(), bus_read16(0x060FFC04u), bus_read16(0x060FFC06u),
                           bus_read16(0x060FFB04u), bus_read16(0x060FFB06u));
                break;
            }
            copy(lvl, s & 0x07FFFFFFu, d, n, add, &s_end, &d_end);
            t += 12;
            if (s & 0x80000000u) break;
        }
        if (md & 0x10000u) reg[b + 1] = t;   /* WUP: table address updated */
        LOGV("SCU DMA%d indirect table %08X", lvl, w);
    } else {
        uint32_t c = cnt & (lvl ? 0xFFFu : 0xFFFFFu);
        if (!c) c = lvl ? 0x1000u : 0x100000u;
        copy(lvl, r, w, c, add, &s_end, &d_end);
        if (md & 0x10000u) reg[b] = (uint32_t)s_end;
        if (md & 0x100u) reg[b + 1] = (uint32_t)d_end;
        LOGV("SCU DMA%d %08X -> %08X x%X add %03X mode %08X", lvl, r, w, c, add, md);
    }
    scu_raise(lvl == 0 ? SCU_DMA0_END : lvl == 1 ? SCU_DMA1_END : SCU_DMA2_END);
}

/* events that start DMA (factor = DxMD bits 2-0) */
void scu_dma_event(int factor)
{
    for (int l = 0; l < 3; l++) {
        uint32_t md = reg[l * 8 + 5], en = reg[l * 8 + 4];
        if ((en & 0x100) && (int)(md & 7) == factor) dma_run(l);
    }
}

/* ---- registers ------------------------------------------------------------------------------ */
uint32_t scu_read(uint32_t a, int size)
{
    uint32_t v;
    uint32_t o = a & 0xFC;
    switch (o) {
    case 0x7C: v = 0; break;                        /* DSTA: nothing in progress */
    case 0x80: case 0x8C: v = scu_dsp_read(o); break;
    case 0xA0: v = ims; break;
    case 0xA4: v = ist; break;
    default: v = reg[o / 4];
    }
    if (size == 4) return v;
    if (size == 2) return (a & 2) ? v & 0xFFFF : v >> 16;
    return (v >> (24 - 8 * (a & 3))) & 0xFF;
}

void scu_write(uint32_t a, uint32_t v, int size)
{
    uint32_t o = a & 0xFC;
    if (size != 4) {                                /* merge narrow writes */
        uint32_t old = reg[o / 4];
        if (size == 2) v = (a & 2) ? (old & 0xFFFF0000u) | (v & 0xFFFF) : (old & 0xFFFF) | (v << 16);
        else { int sh = 24 - 8 * (int)(a & 3); v = (old & ~(0xFFu << sh)) | ((v & 0xFF) << sh); }
    }
#ifdef LOAD_TRACE
    if (o >= 0x90 && o <= 0xA0) {
        static int from = -1, to;
        if (from < 0) { const char *e = getenv("LT_FROM"); from = e ? atoi(e) : 0; e = getenv("LT_TO"); to = e ? atoi(e) : 1 << 30; }
        if (rt_frame_count() >= from && rt_frame_count() <= to)
            rt_log("LT scu write %02X = %08X (size %d) frame %d pc %08X pr %08X", o, v, size, rt_frame_count(), cpu_master.pc, cpu_master.pr);
    }
#endif
    switch (o) {
    case 0x80: case 0x84: case 0x88: case 0x8C:
        scu_dsp_write(o, v);
        return;
    case 0xA0:
        ims = v;
        cpu_master.irq_pending = 1;
        return;
    case 0xA4:
        ist &= v;
        return;
    }
    reg[o / 4] = v;
#ifdef LOOP_TRACE
    if (o == 0x98) {   /* the main loop of both games sets T1MD once per pass, after its wait for VBlank */
        static int n, f0;
        n++;
        if (rt_frame_count() - f0 >= 250) {
            fprintf(stderr, "LOOP_TRACE: frames %d-%d: %d main-loop passes\n", f0, rt_frame_count(), n);
            f0 = rt_frame_count();
            n = 0;
        }
    }
#endif
    if (o == 0x10 || o == 0x30 || o == 0x50) {      /* DxEN */
        int l = (int)o / 0x20;
        uint32_t md = reg[l * 8 + 5];
        if ((v & 0x100) && (v & 1) && (md & 7) == 7) dma_run(l);
        else if ((v & 0x100) && (md & 7) != 7) dma_pending[l] = 1;
    }
}

/* ---- timers --------------------------------------------------------------------------------- */
void scu_line(int line, int vblank_line)
{
    uint32_t t1md = reg[0x98 / 4];
    (void)vblank_line;
    if (!(t1md & 1)) return;
    uint32_t t0c = reg[0x90 / 4] & 0x3FF;
    if ((uint32_t)line == t0c) scu_raise(SCU_TIMER0);
    if (!(t1md & 0x100) || (uint32_t)line == t0c) scu_raise(SCU_TIMER1);
}
