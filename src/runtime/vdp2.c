/* VDP2: registers, the TV status (blanking, line counter, PAL) and colour RAM. The picture itself is
 * composed by vdp2_render.c. */
#include <string.h>

#include "saturn.h"
#include "game.h"

uint8_t vdp2_reg[0x200];
static int st_vblank, st_hblank, st_line, st_odd;

/* t41 (test 38: NiGHTS' Jackle and Reala, the floor copied onto the ceiling): registers the game changes
 * while the picture is drawn (its SCU timer 0 at the horizon writes RPTA, the rotation parameter table:
 * the ceiling's above that line, the floor's below; the vblank puts the ceiling's back). The snapshot
 * holds the registers at the vblank, so only the last value; each change made outside the vblank is
 * kept with its line and the value before (vdp2_snapshot copies them, vdp2_render.c uses RPTA's) */
#define RAS_MAX 16
static struct { uint16_t line, reg, old; } ras[RAS_MAX];
static int ras_n;
unsigned vdp2_ras_lost;

void vdp2_reset(void)
{
    memset(vdp2_reg, 0, sizeof vdp2_reg);
    st_vblank = 1;
}

int vdp2_pal(void) { return !game || !game->ntsc; }   /* the European games: 50 Hz; the USA disc: 60 Hz */

int vdp2_lines(void)
{
    int v = (vdp2_reg[1] >> 4) & 3;
    return v == 0 ? 224 : v == 1 ? 240 : 256;
}

void vdp2_set_status(int vblank, int hblank, int line)
{
    st_vblank = vblank;
    st_hblank = hblank;
    st_line = line;
    if (line == 0) { st_odd ^= 1; ras_n = 0; }
}

/* the changes of this picture so far, into a snapshot's free register bytes 0x180-0x1FB (vdp2_render.c
 * reads them): count, then line, register, value before (big-endian words) */
void vdp2_ras_store(uint8_t *reg)
{
    int n = ras_n < 20 ? ras_n : 20;
    reg[0x180] = (uint8_t)n;
    for (int i = 0; i < n; i++) {
        wbe16(reg + 0x182 + 6 * i, ras[i].line);
        wbe16(reg + 0x184 + 6 * i, ras[i].reg);
        wbe16(reg + 0x186 + 6 * i, ras[i].old);
    }
}

uint32_t vdp2_read(uint32_t a, int size)
{
    uint32_t v;
    a &= 0x1FE;
    switch (a) {
    case 0x04: v = (uint32_t)((st_vblank << 3) | (st_hblank << 2) | (st_odd << 1) | vdp2_pal()); break;
    case 0x08: v = 0; break;                    /* HCNT */
    case 0x0A: v = (uint32_t)st_line; break;    /* VCNT */
    default: v = be16(vdp2_reg + a);
    }
    if (size == 4) return v << 16 | vdp2_read(a + 2, 2);
    if (size == 1) return 0;
    return v;
}

void vdp2_write(uint32_t a, uint32_t v, int size)
{
    if (size == 4) { vdp2_write(a, v >> 16, 2); vdp2_write(a + 2, v & 0xFFFF, 2); return; }
    if (size == 1) { vdp2_reg[a & 0x1FF] = (uint8_t)v; return; }
    a &= 0x1FE;
    if (a == 0x04 || a == 0x08 || a == 0x0A) return;
    if (!st_vblank && a < 0x120 && be16(vdp2_reg + a) != (v & 0xFFFF)) {
        if (ras_n < RAS_MAX) {
            ras[ras_n].line = (uint16_t)st_line;
            ras[ras_n].reg = (uint16_t)a;
            ras[ras_n].old = (uint16_t)be16(vdp2_reg + a);
            ras_n++;
        } else {
            vdp2_ras_lost++;
        }
    }
    wbe16(vdp2_reg + a, v);
}

uint32_t cram_read(uint32_t a, int size)
{
    a &= 0xFFF;
    if (size == 1) return sat->vdp2_cram[a];
    if (size == 2) return be16(sat->vdp2_cram + (a & ~1u));
    return be32(sat->vdp2_cram + (a & ~3u));
}

void cram_write(uint32_t a, uint32_t v, int size)
{
    a &= 0xFFF;
    if (size == 1) sat->vdp2_cram[a] = (uint8_t)v;
    else if (size == 2) wbe16(sat->vdp2_cram + (a & ~1u), v);
    else wbe32(sat->vdp2_cram + (a & ~3u), v);
}
