/* Development (host build, VDP_CENSUS=1): which VDP1 / VDP2 features the game uses, to plan the
 * GPU renderer. Counts are written to the log every 500 frames and at exit. */
#include <stdlib.h>
#include <string.h>

#include "saturn.h"

int census_on = -1;

static struct {
    unsigned long cmd[16], cmode[8], ccalc[8], mesh, ecd_off, spd, mon, uclip, gouraud, nonpar;
    unsigned long plots, lists, quads_max, fb_reads, fb_writes, frames;
    unsigned long f_spwin, f_shadow_sdctl, f_msbshadow, f_spcc, f_excc, f_sfprmd, f_lncl, f_coff_spr, f_ccmode_add;
    unsigned long sptype[16], spclmd, f_spw_layer;
} C;
static unsigned long quads_now;

int census_enabled(void)
{
    if (census_on < 0) census_on = getenv("VDP_CENSUS") != NULL;
    return census_on;
}

void census_vdp1_cmd(int comm, uint16_t pmod, const int *px, const int *py)
{
    C.cmd[comm & 15]++;
    if (comm > 7) return;
    quads_now++;
    if (comm != 5 && comm != 6 && comm != 7 && comm != 4) C.cmode[(pmod >> 3) & 7]++;
    C.ccalc[pmod & 7]++;
    if (pmod & 0x100) C.mesh++;
    if (pmod & 0x80) C.ecd_off++;
    if (pmod & 0x40) C.spd++;
    if (pmod & 0x8000) C.mon++;
    if (pmod & 0x400) C.uclip++;
    if (pmod & 4) C.gouraud++;
    if ((comm == 2 || comm == 3 || comm == 4) && px) {
        /* not a parallelogram: A + C != B + D */
        if (px[0] + px[2] != px[1] + px[3] || py[0] + py[2] != py[1] + py[3]) C.nonpar++;
    }
}

void census_vdp1_plot(void) { C.plots++; }

void census_vdp1_list_end(void)
{
    C.lists++;
    if (quads_now > C.quads_max) C.quads_max = quads_now;
    quads_now = 0;
}

void census_fb_access(int write) { if (write) C.fb_writes++; else C.fb_reads++; }

static void dump(void)
{
    rt_log("CENSUS frames %lu lists %lu max cmds/list %lu plots/list %lu | FB by CPU: reads %lu writes %lu",
           C.frames, C.lists, C.quads_max, C.lists ? C.plots / C.lists : 0, C.fb_reads, C.fb_writes);
    rt_log("CENSUS VDP1 cmds: normal %lu scaled %lu dist %lu/%lu poly %lu polyline %lu/%lu line %lu uclip %lu sclip %lu local %lu",
           C.cmd[0], C.cmd[1], C.cmd[2], C.cmd[3], C.cmd[4], C.cmd[5], C.cmd[7], C.cmd[6], C.cmd[8] + C.cmd[11], C.cmd[9], C.cmd[10]);
    rt_log("CENSUS VDP1 colour modes: 4bank %lu 4lut %lu 8/64 %lu 8/128 %lu 8/256 %lu rgb %lu (5-7 %lu %lu)",
           C.cmode[0], C.cmode[1], C.cmode[2], C.cmode[3], C.cmode[4], C.cmode[5], C.cmode[6], C.cmode[7]);
    rt_log("CENSUS VDP1 ccalc: rep %lu shadow %lu halflum %lu halftr %lu | +gouraud %lu %lu %lu %lu | mesh %lu ecd-off %lu spd %lu mon %lu uclip %lu non-parallelogram %lu",
           C.ccalc[0], C.ccalc[1], C.ccalc[2], C.ccalc[3], C.ccalc[4], C.ccalc[5], C.ccalc[6], C.ccalc[7],
           C.mesh, C.ecd_off, C.spd, C.mon, C.uclip, C.nonpar);
    rt_log("CENSUS VDP2 frames with: sprite window %lu (used by a layer %lu) shadow SDCTL %lu MSB-shadow types %lu sprite CC %lu ext CC %lu special prio %lu line colour %lu sprite colour offset %lu CC add mode %lu sprite colour mode RGB+pal %lu",
           C.f_spwin, C.f_spw_layer, C.f_shadow_sdctl, C.f_msbshadow, C.f_spcc, C.f_excc, C.f_sfprmd, C.f_lncl, C.f_coff_spr, C.f_ccmode_add, C.spclmd);
    char b[256]; int n = 0;
    for (int i = 0; i < 16; i++) n += snprintf(b + n, sizeof b - n, " %d:%lu", i, C.sptype[i]);
    rt_log("CENSUS sprite types (frames):%s", b);
}

void census_vdp2_frame(const uint8_t *r)
{
#define RR(o) ((uint32_t)(r[o] << 8 | r[(o) + 1]))
    C.frames++;
    if (!(RR(0) & 0x8000)) return;          /* display off */
    uint32_t spctl = RR(0xE0), sdctl = RR(0xE2), ccctl = RR(0xEC), clofen = RR(0x110);
    C.sptype[spctl & 15]++;
    if (spctl & 0x20) C.spclmd++;
    if (spctl & 0x10) C.f_spwin++;
    uint32_t wc[3] = {RR(0xD0), RR(0xD2), RR(0xD4)};
    int spw = 0;
    for (int i = 0; i < 3; i++) if ((wc[i] & 0x0020) || (wc[i] & 0x2000)) spw = 1;   /* SWE of either byte */
    if (spw) C.f_spw_layer++;
    if (sdctl & 0x13F) C.f_shadow_sdctl++;
    if (sdctl & 0x100) C.f_msbshadow++;
    if (ccctl & 0x40) C.f_spcc++;
    if (ccctl & 0x400) C.f_excc++;
    if (RR(0xEA)) C.f_sfprmd++;
    if (RR(0xE8)) C.f_lncl++;
    if (clofen & 0x40) C.f_coff_spr++;
    if (ccctl & 0x100) C.f_ccmode_add++;
    if (C.frames % 500 == 0) dump();
#undef RR
}

void census_dump(void) { if (census_enabled()) dump(); }
