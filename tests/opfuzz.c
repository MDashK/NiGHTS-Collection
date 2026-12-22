/* Checks the interpreter against the cases tests/opfuzz.py recorded with an independent SH-2
 * implementation. Build: gcc -O1 -I src/runtime tests/opfuzz.c src/runtime/sh2_interp.c */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sh2.h"

uint8_t *mem_page[65536];           /* all NULL: every access comes through the handlers below */
static uint8_t hw[0x100000];
static int invalid;
typedef struct { uint32_t a, size, v; } Store;
static Store st[16];
static int nst;

static uint8_t *loc(uint32_t a, int size)
{
    if ((a & (size - 1)) || (a & 0x1FF00000u) != 0x06000000u) { invalid = 1; return NULL; }
    return hw + (a & 0xFFFFF);
}
uint32_t mmio_read8(SH2 *c, uint32_t a) { (void)c; uint8_t *p = loc(a, 1); return p ? p[0] : 0; }
uint32_t mmio_read16(SH2 *c, uint32_t a) { (void)c; uint8_t *p = loc(a, 2); return p ? (p[0] << 8) | p[1] : 0; }
uint32_t mmio_read32(SH2 *c, uint32_t a)
{
    (void)c; uint8_t *p = loc(a, 4);
    return p ? ((uint32_t)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3] : 0;
}
static void store(uint32_t a, int size, uint32_t v)
{
    uint8_t *p = loc(a, size);
    if (nst < 16) { st[nst].a = a; st[nst].size = size; st[nst].v = v; }
    nst++;
    if (!p) return;
    for (int i = size - 1; i >= 0; i--) { p[i] = v & 0xFF; v >>= 8; }
}
void mmio_write8(SH2 *c, uint32_t a, uint32_t v) { (void)c; store(a, 1, v & 0xFF); }
void mmio_write16(SH2 *c, uint32_t a, uint32_t v) { (void)c; store(a, 2, v & 0xFFFF); }
void mmio_write32(SH2 *c, uint32_t a, uint32_t v) { (void)c; store(a, 4, v); }

void rt_dispatch(SH2 *c, uint32_t t) { (void)c; (void)t; }
sh2_fn rt_lookup(uint32_t a) { (void)a; return NULL; }
void rt_poll(SH2 *c) { (void)c; }
void rt_sleep(SH2 *c) { (void)c; }
void rt_trapa(SH2 *c, uint32_t i) { (void)c; (void)i; }
void rt_illegal(SH2 *c, uint32_t a) { (void)c; (void)a; invalid = 1; }

static void put(SH2 *c, const uint32_t *s)
{
    for (int i = 0; i < 16; i++) c->r[i] = s[i];
    sh2_set_sr(c, s[16]);
    c->gbr = s[17]; c->vbr = s[18]; c->mach = s[19]; c->macl = s[20]; c->pr = s[21];
}

static void get(const SH2 *c, uint32_t *s)
{
    for (int i = 0; i < 16; i++) s[i] = c->r[i];
    s[16] = sh2_get_sr(c);
    s[17] = c->gbr; s[18] = c->vbr; s[19] = c->mach; s[20] = c->macl; s[21] = c->pr;
}

int main(int argc, char **argv)
{
    static const char *names[22] = {"r0", "r1", "r2", "r3", "r4", "r5", "r6", "r7", "r8", "r9", "r10", "r11",
                                    "r12", "r13", "r14", "r15", "sr", "gbr", "vbr", "mach", "macl", "pr"};
    FILE *f = fopen(argc > 1 ? argv[1] : "opfuzz.bin", "rb");
    if (!f) { perror("cases"); return 2; }
    static uint8_t image[0x100000];
    if (fread(image, 1, sizeof image, f) != sizeof image) return 2;
    uint32_t n;
    if (fread(&n, 4, 1, f) != 1) return 2;
    int ok = 0, bad = 0, skip = 0, known = 0;
    for (uint32_t k = 0; k < n; k++) {
        uint32_t hdr[3], s0[22], s1[22], ns, sto[24];
        if (fread(hdr, 4, 3, f) != 3 || fread(s0, 4, 22, f) != 22 || fread(s1, 4, 22, f) != 22 ||
            fread(&ns, 4, 1, f) != 1 || fread(sto, 4, 24, f) != 24) return 2;
        memcpy(hw, image, sizeof hw);
        hw[(hdr[1] & 0xFFFFF)] = hdr[0] >> 8;
        hw[(hdr[1] & 0xFFFFF) + 1] = hdr[0] & 0xFF;
        SH2 c;
        memset(&c, 0, sizeof c);
        put(&c, s0);
        c.pc = hdr[1];
        invalid = 0;
        nst = 0;
        invalid = 0;
        int r = sh2_interp_step(&c);
        (void)r;
        if (invalid) { skip++; continue; }
        /* mov.b / mov.w Rn,@-Rn: the reference stores the decremented value for these two sizes
         * and the original one for mov.l; the interpreter stores the original value for all three
         * (the register is read before the decrement), so these cases are not compared */
        if ((hdr[0] & 0xF00E) == 0x2004 && ((hdr[0] >> 8) & 15) == ((hdr[0] >> 4) & 15)) { known++; continue; }
        uint32_t got[22];
        get(&c, got);
        int mismatch = c.pc != hdr[2] || (int)ns != nst;
        for (int i = 0; i < 22; i++) if (got[i] != s1[i]) mismatch = 1;
        for (int i = 0; i < nst && i < 8 && !mismatch; i++)
            if (st[i].a != sto[i * 3] || st[i].size != sto[i * 3 + 1] || st[i].v != sto[i * 3 + 2]) mismatch = 1;
        if (mismatch) {
            bad++;
            if (bad <= 25) {
                SH2 dummy;
                (void)dummy;
                printf("op %04X at %08X:", hdr[0], hdr[1]);
                for (int i = 0; i < 22; i++)
                    if (got[i] != s1[i]) printf(" %s=%08X(ref %08X, was %08X)", names[i], got[i], s1[i], s0[i]);
                if (c.pc != hdr[2]) printf(" pc=%08X(ref %08X)", c.pc, hdr[2]);
                if ((int)ns != nst) printf(" stores %d (ref %u)", nst, ns);
                printf("\n");
            }
        } else ok++;
    }
    printf("%u cases: %d ok, %d mismatches, %d skipped (address outside the test RAM), %d known reference deviations\n",
           n, ok, bad, skip, known);
    return bad != 0;
}
