/* The SH-2's on-chip modules (0xFFFFFE00-0xFFFFFFFF), one set per CPU.
 *
 * Modelled: the free-running timer (FRC counts with the CPU time; input capture from MINIT / SINIT,
 * the way the two CPUs signal each other), the division unit (32/32 and 64/32, results at once),
 * the DMA controller (auto-request transfers done at once), BCR1 (which CPU is the slave) and plain
 * storage for the rest (interrupt priorities and vectors, cache control, watchdog, standby).
 */
#include <stdlib.h>
#include <string.h>

#include "saturn.h"

uint64_t rt_now(void);       /* rt.c: CPU cycles since boot */

typedef struct OnChip {
    uint8_t reg[0x200];
    uint64_t frc_base;       /* time at which FRC was 0 */
    uint32_t frc_write;      /* value written to FRC */
    uint32_t dvsr, dvdnth, dvdntl, dvcr;
} OnChip;

static OnChip oc[2];

#define R8(o, x) ((o)->reg[(x)])
#define R16(o, x) be16((o)->reg + (x))
#define R32(o, x) be32((o)->reg + (x))

void onchip_reset(SH2 *c)
{
    OnChip *o = &oc[c->id];
    memset(o, 0, sizeof *o);
    o->reg[0x10] = 0x01;            /* TIER */
    o->reg[0x16] = 0x00;            /* TCR */
    o->reg[0x17] = 0xE0;            /* TOCR */
    wbe16(o->reg + 0x14, 0xFFFF);
    wbe16(o->reg + 0x1E0, c->id ? 0x83F0 : 0x03F0);   /* BCR1: bit 15 = slave */
    o->frc_base = rt_now();
}

static uint32_t frc(OnChip *o)
{
    static const int shift[4] = {3, 5, 7, 3};
    uint64_t t = rt_now() - o->frc_base;
    return (o->frc_write + (uint32_t)(t >> shift[o->reg[0x16] & 3])) & 0xFFFF;
}

void onchip_frt_input(SH2 *c)
{
    OnChip *o = &oc[c->id];
    uint32_t v = frc(o);
    wbe16(o->reg + 0x18, v);        /* ICR */
    o->reg[0x11] |= 0x80;           /* FTCSR.ICF */
}

static void divide32(OnChip *o)
{
    int32_t n = (int32_t)o->dvdntl, d = (int32_t)o->dvsr;
    if (d == 0 || (n == INT32_MIN && d == -1)) {
        o->dvcr |= 1;
        o->dvdnth = (uint32_t)n;
        o->dvdntl = n < 0 ? 0x80000000u : 0x7FFFFFFFu;
        return;
    }
    o->dvdntl = (uint32_t)(n / d);
    o->dvdnth = (uint32_t)(n % d);
}

static void divide64(OnChip *o)
{
    int64_t n = (int64_t)(((uint64_t)o->dvdnth << 32) | o->dvdntl);
    int32_t d = (int32_t)o->dvsr;
    if (d == 0) {
        o->dvcr |= 1;
        o->dvdntl = n < 0 ? 0x80000000u : 0x7FFFFFFFu;
        return;
    }
    int64_t q = n / d, r = n % d;
    if (q > INT32_MAX || q < INT32_MIN) {
        o->dvcr |= 1;
        o->dvdntl = q < 0 ? 0x80000000u : 0x7FFFFFFFu;
        o->dvdnth = (uint32_t)r;
        return;
    }
    o->dvdntl = (uint32_t)q;
    o->dvdnth = (uint32_t)r;
}

static void dma_channel(SH2 *c, int ch)
{
    OnChip *o = &oc[c->id];
    uint32_t base = 0x180 + ch * 0x10;
    uint32_t chcr = R32(o, base + 0xC), dmaor = R32(o, 0x1B0);
    if (!(chcr & 1) || !(dmaor & 1) || (chcr & 2) || (dmaor & 6)) return;   /* DE, DME, TE, NMIF/AE */
    uint32_t sar = R32(o, base), dar = R32(o, base + 4), tcr = R32(o, base + 8) & 0xFFFFFF;
    int ts = (chcr >> 10) & 3, size = ts == 0 ? 1 : ts == 1 ? 2 : 4, units = ts == 3 ? 4 : 1;
    int sm = (chcr >> 12) & 3, dm = (chcr >> 14) & 3;
    if (tcr == 0) tcr = 0x1000000;
    LOGV("SH-2 %d DMA%d %08X -> %08X x%u size %d", c->id, ch, sar, dar, tcr, size * units);
    for (uint32_t i = 0; i < tcr; i++) {
        for (int u = 0; u < units; u++) {
            uint32_t v = size == 1 ? RD8(c, sar) : size == 2 ? RD16(c, sar) : RD32(c, sar);
            if (size == 1) WR8(c, dar, v); else if (size == 2) WR16(c, dar, v); else WR32(c, dar, v);
            if (ts == 3) { sar += 4; dar += 4; continue; }
            if (sm == 1) sar += size; else if (sm == 2) sar -= size;
            if (dm == 1) dar += size; else if (dm == 2) dar -= size;
        }
    }
    wbe32(o->reg + base, sar);
    wbe32(o->reg + base + 4, dar);
    wbe32(o->reg + base + 8, 0);
    wbe32(o->reg + base + 0xC, chcr | 2);     /* TE */
    if (chcr & 4) rt_log("SH-2 %d DMA%d end interrupt requested (not delivered)", c->id, ch);
}

uint32_t onchip_read(SH2 *c, uint32_t a, int size)
{
    OnChip *o = &oc[c->id];
    uint32_t x = a & 0x1FF;
    if (x >= 0x120 && x < 0x140) x -= 0x20;   /* DIVU mirror */
    switch (x) {
    case 0x12: return size == 1 ? frc(o) >> 8 : frc(o);
    case 0x13: return frc(o) & 0xFF;
    case 0x100: return o->dvsr;
    case 0x104: return o->dvdntl;
    case 0x108: return o->dvcr;
    case 0x110: return o->dvdnth;
    case 0x114: return o->dvdntl;
    case 0x118: return o->dvdnth;
    case 0x11C: return o->dvdntl;
    }
    if (size == 1) return o->reg[x];
    if (size == 2) return R16(o, x & ~1u);
    return R32(o, x & ~3u);
}

void onchip_write(SH2 *c, uint32_t a, uint32_t v, int size)
{
    OnChip *o = &oc[c->id];
    uint32_t x = a & 0x1FF;
    if (x >= 0x120 && x < 0x140) x -= 0x20;
#ifdef LOAD_TRACE
    if ((x >= 0x10 && x <= 0x17) || (x >= 0x60 && x <= 0x69) || (x >= 0x80 && x <= 0x83) || (x >= 0xE0 && x <= 0xE5)) {
        static int from = -1, to;
        if (from < 0) { const char *e = getenv("LT_FROM"); from = e ? atoi(e) : 0; e = getenv("LT_TO"); to = e ? atoi(e) : 1 << 30; }
        if (rt_frame_count() >= from && rt_frame_count() <= to && !(x == 0x11 && c->id))
            rt_log("LT onchip cpu %d write %03X = %08X (size %d) frame %d pc %08X", c->id, (unsigned)x, v, size, rt_frame_count(), c->pc);
    }
#endif
    switch (x) {
    case 0x11:                                  /* FTCSR: flags are cleared by writing 0 */
        o->reg[0x11] = (uint8_t)((o->reg[0x11] & v & 0x8E) | (v & 1));
        return;
    case 0x12:
        if (size == 2) { o->frc_write = v & 0xFFFF; o->frc_base = rt_now(); }
        else { o->frc_write = (v & 0xFF) << 8 | (frc(o) & 0xFF); o->frc_base = rt_now(); }
        return;
    case 0x13:
        o->frc_write = (frc(o) & 0xFF00) | (v & 0xFF); o->frc_base = rt_now();
        return;
    case 0x92:                                  /* CCR: CP (purge) reads back 0 */
        o->reg[0x92] = (uint8_t)(v & ~0x10u);
        return;
    case 0x100: o->dvsr = v; return;
    case 0x104: o->dvdntl = v; o->dvdnth = (int32_t)v < 0 ? 0xFFFFFFFFu : 0; divide32(o); return;
    case 0x108: o->dvcr = v; return;
    case 0x110: o->dvdnth = v; return;
    case 0x114: o->dvdntl = v; divide64(o); return;
    case 0x80: case 0x82:                       /* watchdog: 16-bit writes with a key in the high byte */
        if (size == 2) o->reg[x + 1] = (uint8_t)v;
        return;
    }
    if (size == 1) o->reg[x] = (uint8_t)v;
    else if (size == 2) wbe16(o->reg + (x & ~1u), v);
    else wbe32(o->reg + (x & ~3u), v);
    if (x == 0x18C || x == 0x19C || x == 0x1B0) {
        dma_channel(c, 0);
        dma_channel(c, 1);
    }
}
