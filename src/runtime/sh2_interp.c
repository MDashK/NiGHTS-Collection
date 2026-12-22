/* SH-2 interpreter.
 *
 * Runs guest code that has no recompiled function (code the analysis did not find, code copied to
 * RAM at run time) and is the reference the recompiled code is tested against. It works like a
 * generated function: sh2_interp_function() runs from c->pc until the code executes rts / rte, with
 * calls made as nested calls, so that it can be mixed freely with recompiled code.
 */
#include "sh2.h"

uint64_t sh2_interp_count;
int32_t rt_ws_x;                 /* gen.h: widescreen culling margin (here: linked into every build) */
int rt_ws_cull_off;               /* t32 (vita_main.c debug modes): the games' culling left as in 4:3 */
/* t34 (tools/recomp.py, the slave's job allocator): the slave's polygon places left (a word at the
 * slave GBR + 74, rt.c sets its address; 0: not known); fewer than 192 and the allocator answers
 * "busy", the master transforms the model itself (as on the Saturn, where the slave is busy with the
 * ground then) */
uint32_t rt_slave_room_at;
unsigned rt_slave_full_n;         /* times it answered "busy" (the Vita's log) */
int rt_slave_full(SH2 *c)
{
    int full = rt_slave_room_at && (int16_t)RD16(c, rt_slave_room_at) < 192;
    rt_slave_full_n += (unsigned)full;
    return full;
}
/* t37 (test 33, NiGHTS' Stick Canyon: the game hung, an indirect SCU DMA writing 925,000 times to no
 * memory at every vblank): the games' table of DMA transfers (two of 0x400 bytes, 060F0800 and
 * 060F0C00, 12 bytes an entry, the length a word at GBR + 4 / + 6, run by an indirect DMA at the
 * vblank; 060F1000 on is the game's other data) has no bound where entries are added (060045BC NiGHTS,
 * 060046E0 / 060046DC Christmas NiGHTS: tools/recomp.py 'dmacap'). A length past 84 entries (or below
 * 0) is kept at the 85th place: that entry is replaced, nothing is written past the table. The most
 * seen and the ones replaced go to the log (vita_main.c's sound line, the host's at the exit) */
unsigned rt_sort_far;             /* t40 (recomp.py 'sortcap'): polygons past the depth-sorted lists' 512 buckets, dropped */
int rt_dmatab_max[2];
unsigned rt_dmatab_capped[2];
uint32_t rt_dmatab_len(SH2 *c, uint32_t len, int which)
{
    (void)c;
    int32_t v = (int32_t)len;
    if (v > rt_dmatab_max[which & 1]) rt_dmatab_max[which & 1] = v;
    if (v < 0 || v > 0x3F0) {
        rt_dmatab_capped[which & 1]++;
        return 0x3F0u;
    }
    return len;
}

/* t43 (recomp.py 'movieskip'): START in NiGHTS' ending movies. The parts 4 and 6 become the next one, as
 * at their end: the movie program goes on to the credits from the parts 5, 7 and 8 only. The number is
 * the program's (060D908F) and the main program's copy (060FFF97) */
void rt_movie_skip(SH2 *c)
{
    uint8_t part = (uint8_t)RD8(c, 0x060D908Fu);
    if (part == 4 || part == 6) {
        WR8(c, 0x060D908Fu, part + 1u);
        WR8(c, 0x060FFF97u, part + 1u);
    }
    if (part >= 4) {
        extern void rt_log(const char *, ...);
        rt_log("movie %d skipped with START", part);
    }
}

#define RN c->r[n]
#define RM c->r[m]
#define R0 c->r[0]
#define T  c->t

/* Executes one instruction that is not a branch. Returns 0 when done, 1 for a branch / call /
 * return (handled by the caller), 2 for an instruction that ends the step for the scheduler
 * (SR written, SLEEP, TRAPA: c->pc already set). */
static int exec(SH2 *c, uint32_t pc, uint32_t op)
{
    const uint32_t n = (op >> 8) & 15, m = (op >> 4) & 15, i8 = op & 0xFF;
    switch (op >> 12) {
    case 0x0:
        switch (op & 0xF) {
        case 0x2:
            if (m == 0) { RN = sh2_get_sr(c); return 0; }
            if (m == 1) { RN = c->gbr; return 0; }
            if (m == 2) { RN = c->vbr; return 0; }
            break;
        case 0x3:
            if (m == 0 || m == 2) return 1;          /* bsrf / braf */
            break;
        case 0x4: WR8(c, R0 + RN, RM); return 0;
        case 0x5: WR16(c, R0 + RN, RM); return 0;
        case 0x6: WR32(c, R0 + RN, RM); return 0;
        case 0x7: c->macl = RN * RM; return 0;
        case 0x8:
            if (op == 0x0008) { T = 0; return 0; }
            if (op == 0x0018) { T = 1; return 0; }
            if (op == 0x0028) { c->mach = c->macl = 0; return 0; }
            break;
        case 0x9:
            if (op == 0x0009) return 0;
            if (op == 0x0019) { OP_DIV0U(c, T); return 0; }
            if ((op & 0xFF) == 0x29) { RN = T; return 0; }
            break;
        case 0xA:
            if (m == 0) { RN = c->mach; return 0; }
            if (m == 1) { RN = c->macl; return 0; }
            if (m == 2) { RN = c->pr; return 0; }
            break;
        case 0xB:
            if (op == 0x000B || op == 0x002B) return 1;   /* rts / rte */
            if (op == 0x001B) { c->pc = pc + 2; rt_sleep(c); return 2; }
            break;
        case 0xC: RN = SX8(RD8(c, R0 + RM)); return 0;
        case 0xD: RN = SX16(RD16(c, R0 + RM)); return 0;
        case 0xE: RN = RD32(c, R0 + RM); return 0;
        case 0xF: sh2_macl(c, &RN, &RM); return 0;
        }
        break;
    case 0x1: WR32(c, RN + (op & 15) * 4, RM); return 0;
    case 0x2:
        switch (op & 0xF) {
        case 0x0: WR8(c, RN, RM); return 0;
        case 0x1: WR16(c, RN, RM); return 0;
        case 0x2: WR32(c, RN, RM); return 0;
        case 0x4: { uint32_t v = RM, a = RN - 1; WR8(c, a, v); RN = a; return 0; }
        case 0x5: { uint32_t v = RM, a = RN - 2; WR16(c, a, v); RN = a; return 0; }
        case 0x6: { uint32_t v = RM, a = RN - 4; WR32(c, a, v); RN = a; return 0; }
        case 0x7: OP_DIV0S(c, RN, RM, T); return 0;
        case 0x8: T = (RN & RM) == 0; return 0;
        case 0x9: RN &= RM; return 0;
        case 0xA: RN ^= RM; return 0;
        case 0xB: RN |= RM; return 0;
        case 0xC: OP_CMPSTR(RN, RM, T); return 0;
        case 0xD: OP_XTRCT(RN, RM); return 0;
        case 0xE: c->macl = (RN & 0xFFFF) * (RM & 0xFFFF); return 0;
        case 0xF: c->macl = (uint32_t)((int32_t)(int16_t)RN * (int32_t)(int16_t)RM); return 0;
        }
        break;
    case 0x3:
        switch (op & 0xF) {
        case 0x0: T = RN == RM; return 0;
        case 0x2: T = RN >= RM; return 0;
        case 0x3: T = (int32_t)RN >= (int32_t)RM; return 0;
        case 0x4: sh2_div1(c, &RN, &RM, &T); return 0;
        case 0x5: OP_DMULU(c, RN, RM); return 0;
        case 0x6: T = RN > RM; return 0;
        case 0x7: T = (int32_t)RN > (int32_t)RM; return 0;
        case 0x8: RN -= RM; return 0;
        case 0xA: OP_SUBC(RN, RM, T); return 0;
        case 0xB: OP_SUBV(RN, RM, T); return 0;
        case 0xC: RN += RM; return 0;
        case 0xD: OP_DMULS(c, RN, RM); return 0;
        case 0xE: OP_ADDC(RN, RM, T); return 0;
        case 0xF: OP_ADDV(RN, RM, T); return 0;
        }
        break;
    case 0x4:
        if ((op & 0xF) == 0xF) { sh2_macw(c, &RN, &RM); return 0; }
        switch (op & 0xFF) {
        case 0x00: case 0x20: OP_SHLL(RN, T); return 0;
        case 0x01: OP_SHLR(RN, T); return 0;
        case 0x02: RN -= 4; WR32(c, RN, c->mach); return 0;
        case 0x03: { uint32_t v = sh2_get_sr(c); RN -= 4; WR32(c, RN, v); return 0; }
        case 0x04: OP_ROTL(RN, T); return 0;
        case 0x05: OP_ROTR(RN, T); return 0;
        case 0x06: c->mach = RD32(c, RN); RN += 4; return 0;
        case 0x07: { uint32_t v = RD32(c, RN); RN += 4; sh2_set_sr(c, v); c->pc = pc + 2; return 2; }
        case 0x08: RN <<= 2; return 0;
        case 0x09: RN >>= 2; return 0;
        case 0x0A: c->mach = RN; return 0;
        case 0x0B: return 1;                                   /* jsr */
        case 0x0E: sh2_set_sr(c, RN); c->pc = pc + 2; return 2;
        case 0x10: RN -= 1; T = RN == 0; return 0;
        case 0x11: T = (int32_t)RN >= 0; return 0;
        case 0x12: RN -= 4; WR32(c, RN, c->macl); return 0;
        case 0x13: RN -= 4; WR32(c, RN, c->gbr); return 0;
        case 0x15: T = (int32_t)RN > 0; return 0;
        case 0x16: c->macl = RD32(c, RN); RN += 4; return 0;
        case 0x17: c->gbr = RD32(c, RN); RN += 4; return 0;
        case 0x18: RN <<= 8; return 0;
        case 0x19: RN >>= 8; return 0;
        case 0x1A: c->macl = RN; return 0;
        case 0x1B: OP_TAS(c, RN, T); return 0;
        case 0x1E: c->gbr = RN; return 0;
        case 0x21: OP_SHAR(RN, T); return 0;
        case 0x22: RN -= 4; WR32(c, RN, c->pr); return 0;
        case 0x23: RN -= 4; WR32(c, RN, c->vbr); return 0;
        case 0x24: OP_ROTCL(RN, T); return 0;
        case 0x25: OP_ROTCR(RN, T); return 0;
        case 0x26: c->pr = RD32(c, RN); RN += 4; return 0;
        case 0x27: c->vbr = RD32(c, RN); RN += 4; return 0;
        case 0x28: RN <<= 16; return 0;
        case 0x29: RN >>= 16; return 0;
        case 0x2A: c->pr = RN; return 0;
        case 0x2B: return 1;                                   /* jmp */
        case 0x2E: c->vbr = RN; return 0;
        }
        break;
    case 0x5: RN = RD32(c, RM + (op & 15) * 4); return 0;
    case 0x6:
        switch (op & 0xF) {
        case 0x0: RN = SX8(RD8(c, RM)); return 0;
        case 0x1: RN = SX16(RD16(c, RM)); return 0;
        case 0x2: RN = RD32(c, RM); return 0;
        case 0x3: RN = RM; return 0;
        case 0x4: { uint32_t v = SX8(RD8(c, RM)); if (n != m) RM += 1; RN = v; return 0; }
        case 0x5: { uint32_t v = SX16(RD16(c, RM)); if (n != m) RM += 2; RN = v; return 0; }
        case 0x6: { uint32_t v = RD32(c, RM); if (n != m) RM += 4; RN = v; return 0; }
        case 0x7: RN = ~RM; return 0;
        case 0x8: OP_SWAPB(RN, RM); return 0;
        case 0x9: OP_SWAPW(RN, RM); return 0;
        case 0xA: OP_NEGC(RN, RM, T); return 0;
        case 0xB: RN = 0u - RM; return 0;
        case 0xC: RN = RM & 0xFF; return 0;
        case 0xD: RN = RM & 0xFFFF; return 0;
        case 0xE: RN = SX8(RM); return 0;
        case 0xF: RN = SX16(RM); return 0;
        }
        break;
    case 0x7: RN += SX8(i8); return 0;
    case 0x8:
        switch (n) {
        case 0x0: WR8(c, RM + (op & 15), R0); return 0;
        case 0x1: WR16(c, RM + (op & 15) * 2, R0); return 0;
        case 0x4: R0 = SX8(RD8(c, RM + (op & 15))); return 0;
        case 0x5: R0 = SX16(RD16(c, RM + (op & 15) * 2)); return 0;
        case 0x8: T = R0 == SX8(i8); return 0;
        case 0x9: case 0xB: case 0xD: case 0xF: return 1;      /* bt bf bt/s bf/s */
        }
        break;
    case 0x9: RN = SX16(RD16(c, pc + 4 + i8 * 2)); return 0;
    case 0xA: case 0xB: return 1;                               /* bra bsr */
    case 0xC:
        switch (n) {
        case 0x0: WR8(c, c->gbr + i8, R0); return 0;
        case 0x1: WR16(c, c->gbr + i8 * 2, R0); return 0;
        case 0x2: WR32(c, c->gbr + i8 * 4, R0); return 0;
        case 0x3: c->pc = pc + 2; rt_trapa(c, i8); return 2;
        case 0x4: R0 = SX8(RD8(c, c->gbr + i8)); return 0;
        case 0x5: R0 = SX16(RD16(c, c->gbr + i8 * 2)); return 0;
        case 0x6: R0 = RD32(c, c->gbr + i8 * 4); return 0;
        case 0x7: R0 = ((pc + 4) & ~3u) + i8 * 4; return 0;
        case 0x8: T = (R0 & i8) == 0; return 0;
        case 0x9: R0 &= i8; return 0;
        case 0xA: R0 ^= i8; return 0;
        case 0xB: R0 |= i8; return 0;
        case 0xC: T = (RD8(c, c->gbr + R0) & i8) == 0; return 0;
        case 0xD: { uint32_t a = c->gbr + R0; WR8(c, a, RD8(c, a) & i8); return 0; }
        case 0xE: { uint32_t a = c->gbr + R0; WR8(c, a, RD8(c, a) ^ i8); return 0; }
        case 0xF: { uint32_t a = c->gbr + R0; WR8(c, a, RD8(c, a) | i8); return 0; }
        }
        break;
    case 0xD: RN = RD32(c, ((pc + 4) & ~3u) + i8 * 4); return 0;
    case 0xE: RN = SX8(i8); return 0;
    }
    c->pc = pc;
    rt_illegal(c, pc);
    return 2;
}

/* The instruction in a delay slot: anything but a branch. */
static void exec_slot(SH2 *c, uint32_t pc)
{
    uint32_t op = RD16(c, pc);
    sh2_interp_count++;
    c->cycles--;
    if (exec(c, pc, op) == 1) {
        c->pc = pc;
        rt_illegal(c, pc);       /* slot illegal instruction */
    }
}

/* in the runtime (native): BIOS entries and recompiled code go through the dispatcher */
static int dispatchable(uint32_t target)
{
    return (target & 0x07FFFFFFu) < 0x00100000u || rt_lookup(target) != NULL;
}

static void call(SH2 *c, uint32_t target, int native)
{
    if (c->cycles <= 0) {
        c->pc = target;
        rt_poll(c);
        target = c->pc;
    }
    if (native && dispatchable(target)) {
        rt_dispatch(c, target);
    } else {
        c->pc = target;
        sh2_interp_function(c, native);
    }
}

#ifdef INTERP_PROF
/* development (host): the instructions run per entry into the interpreter, the 12 biggest at exit */
#include <stdio.h>
#include <stdlib.h>
static struct { uint32_t pc, pr; uint64_t n; } iprof[4096];
static void iprof_dump(void)
{
    for (int k = 0; k < 12; k++) {
        int b = -1;
        for (int i = 0; i < 4096; i++) if (iprof[i].n && (b < 0 || iprof[i].n > iprof[b].n)) b = i;
        if (b < 0) break;
        fprintf(stderr, "INTERP_PROF %08X (called from %08X): %llu instructions\n", iprof[b].pc, iprof[b].pr, (unsigned long long)iprof[b].n);
        iprof[b].n = 0;
    }
}
#endif
#ifdef INTERP_PROF
static void interp_function(SH2 *c, int native);
void sh2_interp_function(SH2 *c, int native)
{
    static int reg;
    if (!reg) { reg = 1; atexit(iprof_dump); }
    uint32_t e = c->pc, h = (e * 2654435761u) >> 20;
    while (iprof[h].n && iprof[h].pc != e) h = (h + 1) & 4095;
    iprof[h].pc = e;
    iprof[h].pr = c->pr;
    uint64_t n0 = sh2_interp_count;
    interp_function(c, native);
    iprof[h].n += sh2_interp_count - n0 + 1;
}
static void interp_function(SH2 *c, int native)
#else
void sh2_interp_function(SH2 *c, int native)
#endif
{
    for (;;) {
        uint32_t pc = c->pc;
        uint32_t op = RD16(c, pc);
        sh2_interp_count++;
        c->cycles--;
        int r = exec(c, pc, op);
        if (r == 0) {
            c->pc = pc + 2;
        } else if (r == 1) {
            uint32_t target = 0, n = (op >> 8) & 15;
            int kind;   /* 0 jump, 1 call, 2 return, 3 conditional not taken */
            switch (op >> 12) {
            case 0x0:
                if (op == 0x000B) {                         /* rts */
                    target = c->pr; exec_slot(c, pc + 2); c->pc = target; return;
                }
                if (op == 0x002B) {                         /* rte */
                    target = RD32(c, c->r[15]); c->r[15] += 4;
                    uint32_t sr = RD32(c, c->r[15]); c->r[15] += 4;
                    sh2_set_sr(c, sr);
                    exec_slot(c, pc + 2); c->pc = target; return;
                }
                target = pc + 4 + c->r[n];
                kind = ((op >> 4) & 15) == 0 ? 1 : 0;       /* bsrf : braf */
                break;
            case 0x4:
                target = c->r[n];
                kind = (op & 0xFF) == 0x0B ? 1 : 0;         /* jsr : jmp */
                break;
            case 0x8: {
                uint32_t d = pc + 4 + SX8(op & 0xFF) * 2;
                int taken = (n == 0x9 || n == 0xD) ? (c->t != 0) : (c->t == 0);
                if (n == 0xD || n == 0xF) {                 /* bt/s bf/s */
                    exec_slot(c, pc + 2);
                    c->pc = taken ? d : pc + 4;
                } else {
                    c->pc = taken ? d : pc + 2;
                }
                if (taken && d <= pc && (c->cycles <= 0 || c->irq_pending)) rt_poll(c);
                continue;
            }
            case 0xA: case 0xB: {
                int32_t disp = (int32_t)((op & 0xFFF) << 20) >> 19;
                target = pc + 4 + disp;
                kind = (op >> 12) == 0xB;
                break;
            }
            default:
                kind = 0;
            }
            /* t39: a slot that writes PR (lds / lds.l to PR) keeps its value: the call is a tail call
             * (recomp.py, the same); a slot that reads PR reads the old one (it runs first) */
            uint32_t sop = kind == 1 ? RD16(c, pc + 2) : 0;
            exec_slot(c, pc + 2);
            if (kind == 1) {
                if ((sop & 0xF0FFu) != 0x4026u && (sop & 0xF0FFu) != 0x402Au) c->pr = pc + 4;
                call(c, target, native);
                /* continues wherever the callee returned to */
            } else {
                if (native && dispatchable(target)) { rt_dispatch(c, target); return; }
                c->pc = target;
                if (target <= pc && (c->cycles <= 0 || c->irq_pending)) rt_poll(c);
            }
            continue;
        }
        /* r == 2: c->pc already set */
        if (c->cycles <= 0 || c->irq_pending) rt_poll(c);
    }
}

int sh2_interp_step(SH2 *c)
{
    uint32_t pc = c->pc;
    uint32_t op = RD16(c, pc);
    int r = exec(c, pc, op);
    if (r == 0) c->pc = pc + 2;
    return r;
}
