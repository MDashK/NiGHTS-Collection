/* The SCU DSP: program and data RAM, run control. Phase 2: the program is stored and a start is
 * reported (and completes at once); the interpreter comes when the game needs its results. */
#include <string.h>

#include "saturn.h"

static uint32_t prog[256], data[4][64];
static uint32_t pc, data_addr, ctrl;

void scu_dsp_reset(void) { memset(prog, 0, sizeof prog); memset(data, 0, sizeof data); pc = data_addr = ctrl = 0; }

uint32_t scu_dsp_read(uint32_t a)
{
    if (a == 0x80) return ctrl & ~0x00810000u;      /* not running, no DMA */
    if (a == 0x8C) { uint32_t v = data[(data_addr >> 6) & 3][data_addr & 63]; data_addr++; return v; }
    return 0;
}

void scu_dsp_write(uint32_t a, uint32_t v)
{
    switch (a) {
    case 0x80:
        if (v & 0x8000) pc = v & 0xFF;              /* LE: load program counter */
        if (v & 0x10000) {
            static int told;
            if (!told++) rt_log("SCU DSP started at %02X (not emulated yet)", pc);
            scu_raise(SCU_DSP_END);
        }
        ctrl = v;
        break;
    case 0x84: prog[pc++ & 0xFF] = v; break;
    case 0x88: data_addr = v & 0xFF; break;
    case 0x8C: data[(data_addr >> 6) & 3][data_addr & 63] = v; data_addr++; break;
    }
}
