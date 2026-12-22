/* SH-2 CPU state, guest memory access and instruction semantics.
 *
 * Shared by the code that tools/recomp.py generates and by the interpreter (sh2_interp.c), so that
 * both execute every instruction with the same definition.
 *
 * Non-local returns (the games' tasks reset the stack and return into an outer frame, or resume
 * in the middle of a function): a call that comes back to another address than the one after it
 * makes the native frame return at once ("unwinding"); the first caller that expects that address
 * goes on, and if none does, the top level (rt_run) dispatches it with an empty native stack. Every
 * call return address and every mova target inside a function is a resume point: rt_dispatch enters
 * the function with c->resume set and its prologue jumps to that point.
 *
 * Contract of a generated function  void f(SH2 *c):
 *   on entry the guest state is in *c (r[], t, ...);
 *   on exit  the guest state is in *c and c->pc is the next guest address to execute (the return
 *   address after rts / rte, or wherever control went).
 * A guest call (bsr / jsr) sets c->pr to the return address R and calls the target; if c->pc is not
 * R afterwards (the callee returned somewhere else: task switch, longjmp-like code) the caller
 * continues with rt_dispatch(c, c->pc) and returns.
 *
 * Guest memory is big-endian, as on the Saturn; 16/32-bit accesses swap bytes (one "rev" on ARM).
 */
#ifndef SH2_H
#define SH2_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LIKELY(x)   __builtin_expect(!!(x), 1)
#define UNLIKELY(x) __builtin_expect(!!(x), 0)

typedef struct SH2 {
    uint32_t r[16];
    uint32_t t;          /* SR.T, kept apart from the other SR bits */
    uint32_t s, q, m;    /* SR.S, SR.Q, SR.M */
    uint32_t imask;      /* SR.I3-I0 */
    uint32_t gbr, vbr, mach, macl, pr, pc;
    int32_t  cycles;     /* budget left until the next scheduler event (counts down) */
    volatile uint32_t irq_pending;   /* set by the runtime: an interrupt may be accepted */
    uint32_t resume;     /* nonzero: the called function starts at this address inside its body */
    int      id;         /* 0 master, 1 slave */
    void    *user;       /* runtime data */
} SH2;

static inline uint32_t sh2_get_sr(const SH2 *c)
{
    return (c->m << 9) | (c->q << 8) | (c->imask << 4) | (c->s << 1) | c->t;
}

static inline void sh2_set_sr(SH2 *c, uint32_t v)
{
    c->m = (v >> 9) & 1;
    c->q = (v >> 8) & 1;
    c->imask = (v >> 4) & 15;
    c->s = (v >> 1) & 1;
    c->t = v & 1;
}

/* ---- memory ---------------------------------------------------------------------------------
 * mem_page[a >> 16]: host pointer to the 64 KB guest page holding a (big-endian bytes), or NULL
 * when the page is not plain memory (registers, BIOS HLE area...): then the mmio_* handlers. */
extern uint8_t *mem_page[65536];

uint32_t mmio_read8(SH2 *c, uint32_t a);
uint32_t mmio_read16(SH2 *c, uint32_t a);
uint32_t mmio_read32(SH2 *c, uint32_t a);
void mmio_write8(SH2 *c, uint32_t a, uint32_t v);
void mmio_write16(SH2 *c, uint32_t a, uint32_t v);
void mmio_write32(SH2 *c, uint32_t a, uint32_t v);

/* Debug / test builds: a misaligned 16/32-bit access is an address error, as on the SH-2 (and it
 * would otherwise touch the bytes after a 64 KB page) */
#ifdef SH2_CHECK_ALIGN
#define ALIGN_CHECK(c, a, m) do { if (UNLIKELY((a) & (m))) rt_illegal((c), (a)); } while (0)
#else
#define ALIGN_CHECK(c, a, m) do { } while (0)
#endif
void rt_illegal(SH2 *c, uint32_t addr);

static inline uint32_t RD8(SH2 *c, uint32_t a)
{
    uint8_t *p = mem_page[a >> 16];
    if (LIKELY(p)) return p[a & 0xFFFF];
    return mmio_read8(c, a);
}

static inline uint32_t RD16(SH2 *c, uint32_t a)
{
    ALIGN_CHECK(c, a, 1);
    uint8_t *p = mem_page[a >> 16];
    if (LIKELY(p)) return __builtin_bswap16(*(uint16_t *)(p + (a & 0xFFFF)));
    return mmio_read16(c, a);
}

static inline uint32_t RD32(SH2 *c, uint32_t a)
{
    ALIGN_CHECK(c, a, 3);
    uint8_t *p = mem_page[a >> 16];
    if (LIKELY(p)) return __builtin_bswap32(*(uint32_t *)(p + (a & 0xFFFF)));
    return mmio_read32(c, a);
}

#ifdef LOAD_TRACE
void lt_watch(SH2 *c, uint32_t a, uint32_t v, int size);
#define LT_WATCH(c, a, v, n) do { if (((a) & 0x07FFFFFCu) == 0x060FFC00u) lt_watch(c, a, v, n); } while (0)
#else
#define LT_WATCH(c, a, v, n) do { } while (0)
#endif

static inline void WR8(SH2 *c, uint32_t a, uint32_t v)
{
    LT_WATCH(c, a, v, 1);
    uint8_t *p = mem_page[a >> 16];
    if (LIKELY(p)) p[a & 0xFFFF] = (uint8_t)v;
    else mmio_write8(c, a, v);
}

static inline void WR16(SH2 *c, uint32_t a, uint32_t v)
{
    ALIGN_CHECK(c, a, 1);
    LT_WATCH(c, a, v, 2);
    uint8_t *p = mem_page[a >> 16];
    if (LIKELY(p)) *(uint16_t *)(p + (a & 0xFFFF)) = __builtin_bswap16((uint16_t)v);
    else mmio_write16(c, a, v);
}

static inline void WR32(SH2 *c, uint32_t a, uint32_t v)
{
    ALIGN_CHECK(c, a, 3);
    LT_WATCH(c, a, v, 4);
    uint8_t *p = mem_page[a >> 16];
    if (LIKELY(p)) *(uint32_t *)(p + (a & 0xFFFF)) = __builtin_bswap32(v);
    else mmio_write32(c, a, v);
}

#define SX8(x)  ((uint32_t)(int32_t)(int8_t)(x))
#define SX16(x) ((uint32_t)(int32_t)(int16_t)(x))

/* ---- runtime services used by generated code and the interpreter --------------------------- */
typedef void (*sh2_fn)(SH2 *c);

/* Run guest code at target as a jump from the current frame: a recompiled function if there is one
 * (in the module resident at that address), the interpreter otherwise. Returns with c->pc set. */
void rt_dispatch(SH2 *c, uint32_t target);
/* Recompiled function at addr in the resident module, or NULL. */
sh2_fn rt_lookup(uint32_t addr);
/* Scheduler point: called when c->cycles <= 0 or c->irq_pending. May run an interrupt handler
 * (as a guest exception: SR and PC pushed, c->pc = resume afterwards if it returns normally) or
 * hand over to the other CPU. c->pc holds the resume address on entry. */
void rt_poll(SH2 *c);
void rt_sleep(SH2 *c);                      /* SLEEP instruction */
void rt_trapa(SH2 *c, uint32_t imm);        /* TRAPA #imm: c->pc = address after it */
void rt_illegal(SH2 *c, uint32_t addr);     /* illegal instruction / address error */

/* ---- instruction semantics -------------------------------------------------------------------
 * Rn, Rm and T are lvalues (locals in generated code, c->r[] / c->t in the interpreter). */

#define OP_ADDC(Rn, Rm, T) do { uint32_t _a = (Rn), _b = (Rm), _s = _a + _b, _r = _s + (T); \
        (T) = (_a > _s) | (_s > _r); (Rn) = _r; } while (0)
#define OP_ADDV(Rn, Rm, T) do { uint32_t _a = (Rn), _b = (Rm), _r = _a + _b; \
        (T) = (((_a ^ _r) & (_b ^ _r)) >> 31); (Rn) = _r; } while (0)
#define OP_SUBC(Rn, Rm, T) do { uint32_t _a = (Rn), _b = (Rm), _s = _a - _b, _r = _s - (T); \
        (T) = (_a < _s) | (_s < _r); (Rn) = _r; } while (0)
#define OP_SUBV(Rn, Rm, T) do { uint32_t _a = (Rn), _b = (Rm), _r = _a - _b; \
        (T) = (((_a ^ _b) & (_a ^ _r)) >> 31); (Rn) = _r; } while (0)
#define OP_NEGC(Rn, Rm, T) do { uint32_t _s = 0u - (Rm), _r = _s - (T); \
        (T) = (0u < _s) | (_s < _r); (Rn) = _r; } while (0)
#define OP_CMPSTR(Rn, Rm, T) do { uint32_t _x = (Rn) ^ (Rm); \
        (T) = !(_x & 0xFF000000u) || !(_x & 0x00FF0000u) || !(_x & 0x0000FF00u) || !(_x & 0xFFu); } while (0)
#define OP_DIV0S(c, Rn, Rm, T) do { (c)->q = (Rn) >> 31; (c)->m = (Rm) >> 31; (T) = (c)->q ^ (c)->m; } while (0)
#define OP_DIV0U(c, T) do { (c)->q = 0; (c)->m = 0; (T) = 0; } while (0)
#define OP_ROTL(Rn, T)  do { (T) = (Rn) >> 31; (Rn) = ((Rn) << 1) | (T); } while (0)
#define OP_ROTR(Rn, T)  do { (T) = (Rn) & 1; (Rn) = ((Rn) >> 1) | ((T) << 31); } while (0)
#define OP_ROTCL(Rn, T) do { uint32_t _o = (Rn) >> 31; (Rn) = ((Rn) << 1) | (T); (T) = _o; } while (0)
#define OP_ROTCR(Rn, T) do { uint32_t _o = (Rn) & 1; (Rn) = ((Rn) >> 1) | ((T) << 31); (T) = _o; } while (0)
#define OP_SHLL(Rn, T)  do { (T) = (Rn) >> 31; (Rn) <<= 1; } while (0)
#define OP_SHLR(Rn, T)  do { (T) = (Rn) & 1; (Rn) >>= 1; } while (0)
#define OP_SHAR(Rn, T)  do { (T) = (Rn) & 1; (Rn) = (uint32_t)((int32_t)(Rn) >> 1); } while (0)
#define OP_SWAPB(Rn, Rm) do { uint32_t _v = (Rm); \
        (Rn) = (_v & 0xFFFF0000u) | ((_v & 0xFF) << 8) | ((_v >> 8) & 0xFF); } while (0)
#define OP_SWAPW(Rn, Rm) do { uint32_t _v = (Rm); (Rn) = (_v << 16) | (_v >> 16); } while (0)
#define OP_XTRCT(Rn, Rm) do { (Rn) = ((Rm) << 16) | ((Rn) >> 16); } while (0)
#define OP_DMULS(c, Rn, Rm) do { int64_t _p = (int64_t)(int32_t)(Rn) * (int32_t)(Rm); \
        (c)->mach = (uint32_t)((uint64_t)_p >> 32); (c)->macl = (uint32_t)_p; } while (0)
#define OP_DMULU(c, Rn, Rm) do { uint64_t _p = (uint64_t)(Rn) * (uint32_t)(Rm); \
        (c)->mach = (uint32_t)(_p >> 32); (c)->macl = (uint32_t)_p; } while (0)
#define OP_TAS(c, Rn, T) do { uint32_t _a = (Rn), _v = RD8((c), _a); (T) = (_v == 0); \
        WR8((c), _a, _v | 0x80); } while (0)

static inline void sh2_div1(SH2 *c, uint32_t *rn, const uint32_t *rm, uint32_t *t)
{
    uint32_t old_q = c->q, tmp0, tmp1;
    c->q = (*rn >> 31) & 1;
    *rn = (*rn << 1) | *t;
    tmp0 = *rn;
    if (old_q == c->m) {      /* subtract */
        *rn -= *rm;
        tmp1 = *rn > tmp0;
    } else {                  /* add */
        *rn += *rm;
        tmp1 = *rn < tmp0;
    }
    if (old_q == 0)
        c->q = (c->m == 0) ? (c->q ? !tmp1 : tmp1) : (c->q ? tmp1 : !tmp1);
    else
        c->q = (c->m == 0) ? (c->q ? !tmp1 : tmp1) : (c->q ? tmp1 : !tmp1);
    *t = (c->q == c->m);
}

/* MAC.W @Rm+,@Rn+ */
static inline void sh2_macw(SH2 *c, uint32_t *rn, uint32_t *rm)
{
    int32_t a = (int16_t)RD16(c, *rn); *rn += 2;
    int32_t b = (int16_t)RD16(c, *rm); *rm += 2;
    int64_t p = (int64_t)a * b;
    if (c->s) {
        int64_t sum = (int64_t)(int32_t)c->macl + p;
        if (sum > 0x7FFFFFFFLL) { c->macl = 0x7FFFFFFFu; c->mach |= 1; }
        else if (sum < -0x80000000LL) { c->macl = 0x80000000u; c->mach |= 1; }
        else c->macl = (uint32_t)sum;
    } else {
        uint64_t acc = ((uint64_t)c->mach << 32) | c->macl;
        acc += (uint64_t)p;
        c->mach = (uint32_t)(acc >> 32);
        c->macl = (uint32_t)acc;
    }
}

/* MAC.L @Rm+,@Rn+ */
static inline void sh2_macl(SH2 *c, uint32_t *rn, uint32_t *rm)
{
    int64_t a = (int32_t)RD32(c, *rn); *rn += 4;
    int64_t b = (int32_t)RD32(c, *rm); *rm += 4;
    int64_t acc = (int64_t)(((uint64_t)c->mach << 32) | c->macl), prod = a * b, sum;
    if (!c->s) {
        acc = (int64_t)((uint64_t)acc + (uint64_t)prod);   /* 64-bit, wraps */
    } else {
        if (__builtin_add_overflow(acc, prod, &sum))       /* only with garbage in MACH */
            sum = prod < 0 ? INT64_MIN : INT64_MAX;
        acc = sum;
        if (acc > 0x00007FFFFFFFFFFFLL) acc = 0x00007FFFFFFFFFFFLL;
        else if (acc < -0x0000800000000000LL) acc = -0x0000800000000000LL;
    }
    c->mach = (uint32_t)((uint64_t)acc >> 32);
    c->macl = (uint32_t)acc;
}

/* Exceptions and interrupts as the SH-2 takes them: push SR then PC, jump through VBR.
 * Returns the handler address. */
static inline uint32_t sh2_exception(SH2 *c, uint32_t vector, uint32_t ret_pc)
{
    c->r[15] -= 4; WR32(c, c->r[15], sh2_get_sr(c));
    c->r[15] -= 4; WR32(c, c->r[15], ret_pc);
    return RD32(c, c->vbr + vector * 4);
}

/* Interpreter: run guest code from c->pc as one function: until it executes rts / rte (c->pc =
 * where that goes). Calls to addresses with a recompiled function call it, unless native == 0. */
void sh2_interp_function(SH2 *c, int native);
/* Executes the one instruction at c->pc if it is not a branch (returns 0, c->pc advanced);
 * returns 1 without doing anything for a branch, 2 for SR writes / SLEEP / TRAPA (c->pc set). */
int sh2_interp_step(SH2 *c);
/* Number of instructions the interpreter has executed (statistics / tests). */
extern uint64_t sh2_interp_count;

#ifdef __cplusplus
}
#endif
#endif
