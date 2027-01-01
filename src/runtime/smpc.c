/* SMPC: system commands (slave / sound CPU on-off, clock change, reset enable) and INTBACK (system
 * status, clock and the pad). Commands complete at once. The pad on port 1 is a 3D control pad in
 * analog mode (host_pad gives the buttons, host_pad_analog the stick and triggers), or a digital
 * pad when host_pad_analog returns 0. */
#include <string.h>
#include <time.h>

#include "saturn.h"
#include "game.h"

static uint8_t ireg[7], oreg[32], comreg, sr, sf;
static uint8_t pdr[2], ddr[2], iosel, exle;
static int intback_pad_pending;

void smpc_reset(void)
{
    memset(ireg, 0, sizeof ireg);
    memset(oreg, 0, sizeof oreg);
    comreg = sr = sf = 0;
    pdr[0] = pdr[1] = 0x7F;
    intback_pad_pending = 0;
}

static uint8_t bcd(int v) { return (uint8_t)(((v / 10) << 4) | (v % 10)); }

/* ---- the code of the title screen (t45): X (the Vita's triangle) seven times ------------------
 * From then until the game is closed the stages' clock stands still, the alarm clock that hunts the
 * child on foot never comes (t48), and in Christmas NiGHTS every present is open (recomp.py WS_TUNE
 * 'cheatkeep', 'cheatground', 'cheatbits'). The title screen's own task
 * calls rt_title_tick() at each of its pictures: the presses count only while it does. */
int rt_cheat;
static int title_left, title_presses, title_sound;

static void title_code(uint32_t b)              /* at each read of the pad, once a field */
{
    static uint32_t before;
    uint32_t down = b & ~before;
    before = b;
    if (title_left <= 0) { title_presses = 0; return; }
    title_left--;
    if (rt_cheat || !(down & (1u << 6)) || ++title_presses < 7) return;
    rt_cheat = title_sound = 1;
    rt_log("the title screen's code: unlimited time, no alarm clock%s", game && !strncmp(game->id, "xmas", 4) ? ", all the presents" : "");
}

/* effect: the game's routine for the effects (r4 = 7, r5 = 1, r6 = 0: the sound of START) */
void rt_title_tick(SH2 *c, uint32_t effect)
{
    title_left = 30;
    if (!title_sound) return;
    title_sound = 0;
    uint32_t r[16], t = c->t, s = c->s, q = c->q, m = c->m, mach = c->mach, macl = c->macl, pr = c->pr, pc = c->pc;
    memcpy(r, c->r, sizeof r);
    c->r[4] = 7; c->r[5] = 1; c->r[6] = 0;
    c->pc = effect;
    sh2_interp_function(c, 1);
    memcpy(c->r, r, sizeof r);
    c->t = t; c->s = s; c->q = q; c->m = m; c->mach = mach; c->macl = macl; c->pr = pr; c->pc = pc;
}

static void pad_data(void)
{
    /* host_pad: bit 15 Right, 14 Left, 13 Down, 12 Up, 11 Start, 10 A, 9 C, 8 B, 7 R, 6 X, 5 Y,
     * 4 Z, 3 L (1 = pressed; the Saturn sends 0 for pressed) */
    uint32_t b = host_pad(), p = ~b & 0xFFFF;
    int ax, ay, al, ar;
    title_code(b);
    memset(oreg, 0, sizeof oreg);
    oreg[0] = 0xF1;                 /* port 1: one peripheral, direct */
    if (host_pad_analog(&ax, &ay, &al, &ar)) {
        /* 3D control pad in analog mode: ID 0x16 (analog device, 6 bytes): buttons, X, Y, R, L.
         * The 3D pad has one direction control, its thumb pad. In analog mode both games take the
         * menu directions from its axes and drop the direction bits (the dream select, SEL overlay
         * 060C0004, and the other menus: pad type 7 -> left / right / up / down = X / Y below 0x60
         * or from 0xA0), so a D-pad that only sets the bits does nothing there. The host's D-pad
         * is a second direction control: while the stick is centred (128, the host's dead zone
         * applied) it pushes the axes fully that way, as the thumb pad pushed to its edge; its
         * bits go out as well (where the games read the axes they drop them; the host runner's
         * scripts have always sent both, so their runs are unchanged). The stick, when it is off
         * centre, wins. */
        if (ax == 128 && ay == 128) {
            ax = (b & (1u << 15)) ? 255 : (b & (1u << 14)) ? 0 : 128;
            ay = (b & (1u << 13)) ? 255 : (b & (1u << 12)) ? 0 : 128;
        }
        oreg[1] = 0x16;
        oreg[2] = (uint8_t)(p >> 8);
        oreg[3] = (uint8_t)(p | 0x07);
        oreg[4] = (uint8_t)ax;
        oreg[5] = (uint8_t)ay;
        oreg[6] = (uint8_t)ar;
        oreg[7] = (uint8_t)al;
        oreg[8] = 0xF0;             /* port 2: nothing */
    } else {
        oreg[1] = 0x02;             /* digital pad, 2 bytes */
        oreg[2] = (uint8_t)(p >> 8);
        oreg[3] = (uint8_t)(p | 0x07);
        oreg[4] = 0xF0;             /* port 2: nothing */
    }
    oreg[31] = 0x10;
    sr = 0x80 | 0x40;               /* last peripheral data */
}

static void intback(void)
{
    if (ireg[0] & 1) {              /* status */
        time_t now = time(NULL);
        struct tm *t = localtime(&now);
        memset(oreg, 0, sizeof oreg);
        oreg[0] = 0x80;             /* STE: clock set */
        oreg[1] = bcd((t->tm_year + 1900) / 100);
        oreg[2] = bcd(t->tm_year % 100);
        oreg[3] = (uint8_t)((t->tm_wday << 4) | (t->tm_mon + 1));
        oreg[4] = bcd(t->tm_mday);
        oreg[5] = bcd(t->tm_hour);
        oreg[6] = bcd(t->tm_min);
        oreg[7] = bcd(t->tm_sec);
        oreg[8] = 0;                /* no cartridge */
        oreg[9] = game && game->ntsc ? 0x04 : 0x0C;   /* area: North America (NTSC) / Europe (PAL) */
        oreg[10] = 0x34;            /* system status 1 */
        oreg[11] = 0;
        oreg[31] = 0x10;
        intback_pad_pending = (ireg[1] & 0x08) != 0;
        sr = (uint8_t)(0x40 | (intback_pad_pending ? 0x20 : 0) | 0x0F);
        if (intback_pad_pending) sr |= 0x80;
    } else if (ireg[1] & 0x08) {
        pad_data();
        intback_pad_pending = 0;
    }
    scu_raise(SCU_SMPC);
}

static void command(uint8_t cmd)
{
    LOGV("SMPC command %02X", cmd);
    switch (cmd) {
    case 0x02: rt_slave_on(1); break;               /* SSHON */
    case 0x03: rt_slave_on(0); break;               /* SSHOFF */
    case 0x06: scsp_sound_cpu(1); break;            /* SNDON */
    case 0x07: scsp_sound_cpu(0); break;            /* SNDOFF */
    case 0x0E: case 0x0F: rt_slave_on(0); break;    /* clock change stops the slave */
    case 0x10: intback(); break;
    case 0x00: case 0x08: case 0x09: case 0x16: case 0x17: case 0x19: case 0x1A: break;
    default: rt_log("SMPC: command %02X not handled", cmd);
    }
    oreg[31] = cmd;
    if (cmd == 0x10) oreg[31] = 0x10;
    sf = 0;
}

uint32_t smpc_read(uint32_t a)
{
    a &= 0x7F;
    if (a >= 0x21 && a <= 0x5F) return oreg[(a - 0x21) >> 1];
    switch (a) {
    case 0x61: return sr;
    case 0x63: return sf;
    case 0x75: return pdr[0];
    case 0x77: return pdr[1];
    case 0x1F: return comreg;
    }
    if (a >= 0x01 && a <= 0x0D) return ireg[(a - 1) >> 1];
    return 0;
}

void smpc_write(uint32_t a, uint32_t v)
{
    a &= 0x7F;
    v &= 0xFF;
    if (a >= 0x01 && a <= 0x0D) {
        ireg[(a - 1) >> 1] = (uint8_t)v;
        /* INTBACK continue / break */
        if (a == 0x01 && intback_pad_pending && (v & 0x80)) { pad_data(); intback_pad_pending = 0; scu_raise(SCU_SMPC); }
        if (a == 0x01 && (v & 0x40)) { intback_pad_pending = 0; sr &= 0x0F; }
        return;
    }
    switch (a) {
    case 0x1F: comreg = (uint8_t)v; command((uint8_t)v); return;
    case 0x63: sf = (uint8_t)v; return;
    case 0x75: pdr[0] = (uint8_t)v; return;
    case 0x77: pdr[1] = (uint8_t)v; return;
    case 0x79: ddr[0] = (uint8_t)v; return;
    case 0x7B: ddr[1] = (uint8_t)v; return;
    case 0x7D: iosel = (uint8_t)v; return;
    case 0x7F: exle = (uint8_t)v; return;
    }
    rt_unknown("smpc", 0x20100000u + a, v, 1, 1);
}
