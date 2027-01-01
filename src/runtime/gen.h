/* Included by every file tools/recomp.py generates.
 *
 * Each generated function keeps the guest registers it uses in locals (rN, t) so that the compiler
 * can hold them in ARM registers; SAVE() writes them back to the SH2 context and LOAD() reads them
 * again around anything that can see or change the context (calls, interrupts, returns). Both are
 * defined per function by the generator.
 */
#ifndef GEN_H
#define GEN_H

#include "sh2.h"

/* Scheduler point on a backward branch to x (and after SR writes) */
#define POLL(x) do { \
        if (UNLIKELY(c->cycles <= 0 || c->irq_pending)) { \
            SAVE(); c->pc = (x); rt_poll(c); LOAD(); \
            if (UNLIKELY(c->pc != (uint32_t)(x))) return; \
        } } while (0)

/* Function entry: the budget may run out in call chains that have no loop. A function entered at one of
 * its resume points (sh2.h) keeps that point over the poll: an interrupt served there runs other
 * functions, and the first of them with resume points would take it (t48: the function then started
 * again at its beginning, a crash seen in Christmas NiGHTS when the alarm clock reached the child).
 * That point is also the address the interrupt returns to. */
#define ENTER(x) do { \
        if (UNLIKELY(c->cycles <= 0)) { \
            uint32_t _at = c->resume, _pc = _at ? _at : (uint32_t)(x); \
            c->resume = 0; c->pc = _pc; rt_poll(c); \
            if (UNLIKELY(c->pc != _pc)) return; \
            c->resume = _at; \
        } } while (0)

/* An idle loop (tools/recomp.py, Gen.idle_loop): a backward branch whose loop only reads memory and
 * computes the same at every pass (no register carried from one pass to the next), like the games'
 * waits for the flag their VBlank interrupt sets. Nothing else runs until the scheduler's next point
 * (the line's end, or an interrupt pending), so the passes left until then compute the same again:
 * they are skipped at once, the budget dropping to where the last of them would have left it (k
 * cycles per pass). The line then ends at the same cycle with the same registers as when every pass
 * is run. Only when every address the loop reads is memory without side effects whose value cannot
 * change within a line (RAM, the VDP2's registers): IDLE_READ_OK. */
static inline int IDLE_READ_OK(uint32_t a)
{
    return mem_page[a >> 16] != NULL || ((a >> 29) < 2 && (a & 0x07FC0000u) == 0x05F80000u);
}
#define IDLE_SKIP(k, ok) do { \
        if (LIKELY(!c->irq_pending) && c->cycles > 0 && (ok)) c->cycles -= (c->cycles + (k) - 1) / (k) * (k); \
    } while (0)

/* A call or a jump to another recompiled function. With DCALL_CHECK (host, development: -interp_range;
 * t32: the Vita too, its debug modes, vita_main.c): a callee with its entry in that range is run by
 * the interpreter instead (to find a function whose recompiled code behaves differently: bisecting
 * the range). The upper bound first: 0 (no range) ends the test at one load */
#ifdef DCALL_CHECK
extern uint32_t rt_interp_lo, rt_interp_hi;
#define DCALL(fn, a) do { if (UNLIKELY((a) < rt_interp_hi) && (a) >= rt_interp_lo) { c->pc = (a); sh2_interp_function(c, 1); } else fn(c); } while (0)
#else
#define DCALL(fn, a) fn(c)
#endif
#define DTAIL(fn, a) DCALL(fn, a)

/* widescreen: the margin (dots each side) the games' culling is widened by (recomp.py WS_TUNE; set
 * by vdp1.c each field, 0 in 4:3) */
extern int32_t rt_ws_x;

/* After a call: the callee returned to somewhere other than the instruction after the call */
void rt_ret_mismatch(SH2 *c, uint32_t expected);
#define CHECK_RET(x) do { if (UNLIKELY(c->pc != (uint32_t)(x))) { rt_ret_mismatch(c, (x)); return; } } while (0)

#define SR_GET() ((c->m << 9) | (c->q << 8) | (c->imask << 4) | (c->s << 1) | t)

#endif
