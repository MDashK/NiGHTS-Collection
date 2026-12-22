/* The BIOS services the games use, in C (no BIOS image is needed).
 *
 * The BIOS leaves a table of routine addresses in work RAM; the game calls through it:
 *   0x0600026C  return to the system (here: leave the game)
 *   0x06000300  set / 0x304 get the handler of an SCU interrupt (called by the BIOS's wrapper, which
 *               saves the registers: the handler is an ordinary function ending with rts)
 *   0x06000310  set / 0x314 get an SH-2 vector (raw: the handler ends with rte); vector 0x94 of the
 *               table is where the slave starts (0x06000250)
 *   0x06000320  change the system clock (320 / 352 dots), 0x324 the current setting
 *   0x06000330 / 0x334  semaphores
 *   0x06000340  set / 0x344 change ((mask & r4) | r5) the SCU interrupt mask, 0x348 the current mask
 *               (as the real BIOS has them: Mednafen's debugger, test 10; they were the other way
 *               round here, so the games' frame loop, which only ever clears bits through 0x344,
 *               masked VBlank-IN while it worked: no VBlank interrupt during a long load, and the
 *               loading screens, drawn by the VBlank handler, stood still)
 *   0x06000358  BUP_Init, 0x06000354 -> the backup library's routine table: +4 BUP_SelPart, +8 Format,
 *               +12 Stat, +16 Write, +20 Read, +24 Delete, +28 Dir, +32 Verify, +36 GetDate, +40 SetDate
 * Every entry holds an address in the BIOS ROM area (not mapped); rt_dispatch hands such calls here.
 */
#include <stdlib.h>
#include <string.h>

#include "saturn.h"
#include "game.h"

#define HLE_BASE 0x00000100u
#define HLE_SCU_WRAPPER 0x00000600u
#define HLE_UNHANDLED 0x00000A00u
#define HLE_BUP 0x00000E00u

static uint32_t scu_handler[32];
static uint32_t scu_mask = 0xFFFFFFFFu;

static void set_table(uint32_t slot) { bus_write32(slot, HLE_BASE + (slot & 0xFFF)); }

void bios_init(void)
{
    memset(scu_handler, 0, sizeof scu_handler);
    for (uint32_t v = 0; v < 256; v++) {
        uint32_t e = (v >= 0x40 && v < 0x60) ? HLE_SCU_WRAPPER + v * 4 : HLE_UNHANDLED + v * 4;
        bus_write32(0x06000000u + v * 4, e);
        bus_write32(0x06000400u + v * 4, HLE_UNHANDLED + v * 4);
    }
    /* the routine table: 0x06000300-0x06000358 (0x250 = slave entry, set by the game) */
    static const uint32_t slots[] = {0x0600026C, 0x06000300, 0x06000304, 0x06000310, 0x06000314,
                                     0x06000320, 0x06000330, 0x06000334, 0x06000340, 0x06000344,
                                     0x06000358};
    for (unsigned i = 0; i < sizeof slots / sizeof slots[0]; i++) set_table(slots[i]);
    bus_write32(0x06000324, 0);                     /* system clock: 320 */
    bus_write32(0x06000348, scu_mask);
    bus_write32(0x06000354, 0);
    bus_write8(0x06000CCC, 0);                      /* BIOS settings the game reads */
    bus_write8(0x06000CCD, 0);
    bus_write8(0x06000CCE, 0);
}

int bios_scu_handler(int vector, uint32_t *handler)
{
    if (vector < 0x40 || vector >= 0x60) return 0;
    *handler = scu_handler[vector - 0x40];
    return 1;
}

/* the new mask m, then as the BIOS's routines end (0x060007D6): IST written with the sign-extended
 * low half of v (r4 for set, r4 | r5 for change) and, when that is positive, the A-bus interrupt
 * acknowledged */
static void set_mask(uint32_t m, uint32_t v)
{
    scu_mask = m;
    bus_write32(0x06000348, m);
    scu_write(0xA0, m, 4);                          /* SCU IMS */
    uint32_t x = (uint32_t)(int32_t)(int16_t)v;
    scu_write(0xA4, x, 4);                          /* IST */
    if (!(x & 0x80000000u)) scu_write(0xA8, 1, 4);  /* A-bus acknowledge */
}

/* ---- backup library on host files -------------------------------------------------------------
 * One file per game: <data>/backup.bin, "NBUP" + count + entries (34-byte directory entry + data). */
enum { BUP_OK = 0, BUP_NON = 1, BUP_UNFORMAT = 2, BUP_WRITE_PROTECT = 3, BUP_NOT_ENOUGH_MEMORY = 4,
       BUP_NOT_FOUND = 5, BUP_FOUND = 6, BUP_NO_MATCH = 7, BUP_BROKEN = 8 };
#define BUP_TOTAL 32768u
#define BUP_BLOCK 64u
#define BUP_MAXF 64

typedef struct { uint8_t dir[34]; uint8_t *data; uint32_t size; } BupFile;
static BupFile bup[BUP_MAXF];
static int nbup, bup_loaded;

static void bup_path(char *out, size_t n) { snprintf(out, n, "%s/backup.bin", host_data_path()); }

/* reads a backup.bin into v (*nv entries); 0 when the file is missing or not a backup */
static int bup_read(const char *path, BupFile *v, int *nv)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    uint8_t h[8];
    int ok = fread(h, 1, 8, f) == 8 && !memcmp(h, "NBUP", 4);
    if (ok) {
        int n = (int)be32(h + 4);
        for (int i = 0; i < n && *nv < BUP_MAXF; i++) {
            BupFile *b = &v[*nv];
            if (fread(b->dir, 1, 34, f) != 34) break;
            b->size = be32(b->dir + 28);
            if (b->size > BUP_TOTAL) break;                      /* damaged */
            b->data = (uint8_t *)malloc(b->size ? b->size : 1);
            if (!b->data) break;
            if (fread(b->data, 1, b->size, f) != b->size) { free(b->data); break; }
            (*nv)++;
        }
    }
    fclose(f);
    return ok;
}

static void bup_load(void)
{
    char path[600], tmp[610];
    bup_loaded = 1;
    bup_path(path, sizeof path);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    if (bup_read(path, bup, &nbup)) return;
    /* the application stopped between removing the old file and renaming the new one */
    if (bup_read(tmp, bup, &nbup)) {
        rt_log("backup: recovered %s", tmp);
        rename(tmp, path);
    }
}

static void bup_save(void)
{
    char path[600], tmp[610];
    bup_path(path, sizeof path);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return;
    uint8_t h[8];
    memcpy(h, "NBUP", 4);
    wbe32(h + 4, (uint32_t)nbup);
    int ok = fwrite(h, 1, 8, f) == 8;
    for (int i = 0; i < nbup && ok; i++) {
        ok = fwrite(bup[i].dir, 1, 34, f) == 34;
        if (ok && bup[i].size) ok = fwrite(bup[i].data, 1, bup[i].size, f) == bup[i].size;
    }
    if (fclose(f) != 0) ok = 0;
    if (!ok) {                                                   /* card full / I/O error: keep the old save */
        rt_log("backup: could not write %s, the previous save is kept", tmp);
        remove(tmp);
        return;
    }
    remove(path);
    rename(tmp, path);
}

static uint32_t blocks(uint32_t size) { return (size + 34 + BUP_BLOCK - 1) / BUP_BLOCK + 1; }

static uint32_t used_blocks(void)
{
    uint32_t n = 0;
    for (int i = 0; i < nbup; i++) n += blocks(bup[i].size);
    return n;
}

static void read_name(uint32_t a, char *name)
{
    for (int i = 0; i < 12; i++) name[i] = (char)bus_read8(a + i);
    name[11] = 0;
}

static int find(const char *name, int prefix)
{
    for (int i = 0; i < nbup; i++) {
        const char *fn = (const char *)bup[i].dir;
        if (prefix ? !strncmp(fn, name, strlen(name)) : !strncmp(fn, name, 11)) return i;
    }
    return -1;
}

/* On the Saturn both games save in the same memory, and Christmas NiGHTS reads NiGHTS' A-LIFE data
 * (NIGHTS___02) for two of its presents, the Melody Box and the Nightopian Collection; it never writes
 * it. Here each game has a file of its own: a name Christmas NiGHTS has not saved itself is read from
 * NiGHTS' file, <data>/../nightsu or nights, the one saved last (the entry's date) when both have it.
 * 1: *out holds the entry (the caller frees its data). */
static int nights_save(const char *name, BupFile *out)
{
    static const char *const from[2] = {"nightsu", "nights"};
    static BupFile v[BUP_MAXF];
    if (strncmp(game->id, "xmas", 4)) return 0;
    char dir[500], path[600];
    snprintf(dir, sizeof dir, "%s", host_data_path());
    char *cut = strrchr(dir, '/');
    if (!cut) return 0;
    *cut = 0;
    const char *got = NULL;
    for (int g = 0; g < 2; g++) {
        int n = 0;
        snprintf(path, sizeof path, "%s/%s/backup.bin", dir, from[g]);
        if (!bup_read(path, v, &n)) {
            strncat(path, ".tmp", sizeof path - strlen(path) - 1);     /* as in bup_load */
            bup_read(path, v, &n);
        }
        for (int i = 0; i < n; i++) {
            if (!strncmp((const char *)v[i].dir, name, 11) && (!got || be32(v[i].dir + 24) > be32(out->dir + 24))) {
                if (got) free(out->data);
                *out = v[i];
                got = from[g];
            } else {
                free(v[i].data);
            }
        }
    }
    if (got) rt_log("backup: %s read from NiGHTS' save (%s, %u bytes)", name, got, out->size);
    else rt_log("backup: no %s in a save of NiGHTS", name);
    return got != NULL;
}

static void put_dir(uint32_t a, const BupFile *b)
{
    for (int i = 0; i < 34; i++) bus_write8(a + i, b->dir[i]);
    bus_write16(a + 32, blocks(b->size));
}

static uint32_t bup_call(SH2 *c, int fn)
{
    if (!bup_loaded) bup_load();
    uint32_t dev = c->r[4];
    if (fn != 9 && fn != 10 && dev != 0) return BUP_NON;    /* only the console's own memory */
    switch (fn) {
    case 1: return BUP_OK;                                   /* SelPart */
    case 2:                                                   /* Format */
        for (int i = 0; i < nbup; i++) free(bup[i].data);
        nbup = 0;
        bup_save();
        return BUP_OK;
    case 3: {                                                 /* Stat(dev, datasize, stat) */
        uint32_t total = BUP_TOTAL / BUP_BLOCK, used = used_blocks(), st = c->r[6];
        uint32_t freeb = total > used + 2 ? total - used - 2 : 0;
        bus_write32(st + 0, BUP_TOTAL);
        bus_write32(st + 4, total);
        bus_write32(st + 8, BUP_BLOCK);
        bus_write32(st + 12, freeb * BUP_BLOCK);
        bus_write32(st + 16, freeb);
        bus_write32(st + 20, c->r[5] ? freeb / blocks(c->r[5]) : 0);
        return BUP_OK;
    }
    case 4: {                                                 /* Write(dev, dir, data, mode) */
        uint8_t d[34];
        for (int i = 0; i < 34; i++) d[i] = (uint8_t)bus_read8(c->r[5] + i);
        char name[12];
        memcpy(name, d, 11);
        name[11] = 0;
        int k = find(name, 0);
        if (k >= 0 && c->r[7] & 0xFF) return BUP_FOUND;
        uint32_t size = be32(d + 28);
        if (k < 0) {
            if (nbup >= BUP_MAXF) return BUP_NOT_ENOUGH_MEMORY;
            if (used_blocks() + blocks(size) + 2 > BUP_TOTAL / BUP_BLOCK) return BUP_NOT_ENOUGH_MEMORY;
            k = nbup++;
            bup[k].data = NULL;
        }
        BupFile *b = &bup[k];
        free(b->data);
        memcpy(b->dir, d, 34);
        b->size = size;
        b->data = (uint8_t *)malloc(size ? size : 1);
        for (uint32_t i = 0; i < size; i++) b->data[i] = (uint8_t)bus_read8(c->r[6] + i);
        bup_save();
        LOGI("backup: wrote %s (%u bytes)", name, size);
        return BUP_OK;
    }
    case 5: {                                                 /* Read(dev, name, data) */
        char name[12];
        read_name(c->r[5], name);
        int k = find(name, 0);
        BupFile o;
        if (k < 0 && !nights_save(name, &o)) return BUP_NOT_FOUND;
        const BupFile *b = k < 0 ? &o : &bup[k];
        for (uint32_t i = 0; i < b->size; i++) bus_write8(c->r[6] + i, b->data[i]);
        if (k < 0) free(o.data);
        return BUP_OK;
    }
    case 6: {                                                 /* Delete(dev, name) */
        char name[12];
        read_name(c->r[5], name);
        int k = find(name, 0);
        if (k < 0) return BUP_NOT_FOUND;
        free(bup[k].data);
        bup[k] = bup[--nbup];
        bup_save();
        return BUP_OK;
    }
    case 7: {                                                 /* Dir(dev, name, tbsize, dir[]): number found */
        char name[12];
        read_name(c->r[5], name);
        uint32_t n = 0, max = c->r[6] & 0xFFFF;
        for (int i = 0; i < nbup; i++) {
            if (strncmp((const char *)bup[i].dir, name, strlen(name))) continue;
            if (n < max) put_dir(c->r[7] + n * 36, &bup[i]);
            n++;
        }
        return n;
    }
    case 8: {                                                 /* Verify(dev, name, data) */
        char name[12];
        read_name(c->r[5], name);
        int k = find(name, 0);
        if (k < 0) return BUP_NOT_FOUND;
        for (uint32_t i = 0; i < bup[k].size; i++)
            if (bup[k].data[i] != bus_read8(c->r[6] + i)) return BUP_NO_MATCH;
        return BUP_OK;
    }
    case 9: {                                                 /* GetDate(code, date) */
        uint32_t code = c->r[4], t = c->r[5];
        uint32_t days = code / 1440, min = code % 1440, y = 1980;
        for (;;) {
            uint32_t yd = (y % 4 == 0) ? 366 : 365;
            if (days < yd) break;
            days -= yd;
            y++;
        }
        static const int ml[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
        uint32_t m = 0;
        while (m < 11 && days >= (uint32_t)(ml[m] + (m == 1 && y % 4 == 0))) { days -= ml[m] + (m == 1 && y % 4 == 0); m++; }
        bus_write8(t + 0, y - 1980);
        bus_write8(t + 1, m + 1);
        bus_write8(t + 2, days + 1);
        bus_write8(t + 3, min / 60);
        bus_write8(t + 4, min % 60);
        bus_write8(t + 5, (code / 1440 + 2) % 7);
        return 0;
    }
    case 10: {                                                /* SetDate(date) -> code */
        uint32_t t = c->r[4];
        uint32_t y = 1980 + bus_read8(t), m = bus_read8(t + 1), d = bus_read8(t + 2);
        static const int ml[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
        uint32_t days = 0;
        for (uint32_t i = 1980; i < y; i++) days += (i % 4 == 0) ? 366 : 365;
        for (uint32_t i = 1; i < m && i <= 12; i++) days += ml[i - 1] + (i == 2 && y % 4 == 0);
        days += d - 1;
        return days * 1440 + bus_read8(t + 3) * 60 + bus_read8(t + 4);
    }
    }
    return BUP_NON;
}

/* ---- dispatch ------------------------------------------------------------------------------- */
int bios_call(SH2 *c, uint32_t addr)
{
    uint32_t a = addr & 0x07FFFFFFu;
    if (a >= 0x00100000u) return 0;
    uint32_t ret = c->pr;
    if (a >= HLE_BUP && a < HLE_BUP + 44) {
        c->r[0] = bup_call(c, (int)(a - HLE_BUP) / 4);
    } else if (a >= HLE_UNHANDLED && a < HLE_UNHANDLED + 0x400) {
        rt_log("FATAL: unhandled exception, vector %02X (pc %08X)", (a - HLE_UNHANDLED) / 4, c->pc);
        host_exit(5);
    } else if (a == HLE_BASE + 0x26C) {
        rt_log("the game returned to the system (pr %08X)", c->pr);
        host_exit(0);
    } else if (a == HLE_BASE + 0x300) {
        uint32_t v = c->r[4];
        if (v >= 0x40 && v < 0x60) scu_handler[v - 0x40] = c->r[5];
        LOGV("BIOS: SCU interrupt %02X -> %08X", v, c->r[5]);
    } else if (a == HLE_BASE + 0x304) {
        uint32_t v = c->r[4];
        c->r[0] = (v >= 0x40 && v < 0x60) ? scu_handler[v - 0x40] : 0;
    } else if (a == HLE_BASE + 0x310) {
        uint32_t v = c->r[4] & 0xFF, h = c->r[5];
        bus_write32(0x06000000u + v * 4, h ? h : HLE_UNHANDLED + v * 4);
        LOGV("BIOS: SH-2 vector %02X -> %08X", v, h);
    } else if (a == HLE_BASE + 0x314) {
        c->r[0] = bus_read32(0x06000000u + (c->r[4] & 0xFF) * 4);
    } else if (a == HLE_BASE + 0x320) {
        bus_write32(0x06000324, c->r[4]);
        LOGI("BIOS: system clock %s", c->r[4] ? "352" : "320");
    } else if (a == HLE_BASE + 0x330) {
        uint32_t s = 0x06000B00u + (c->r[4] & 0xFF);
        c->r[0] = bus_read8(s) ? 0 : 1;
        bus_write8(s, 1);
    } else if (a == HLE_BASE + 0x334) {
        bus_write8(0x06000B00u + (c->r[4] & 0xFF), 0);
    } else if (a == HLE_BASE + 0x340) {                       /* set */
        set_mask(c->r[4], c->r[4]);
    } else if (a == HLE_BASE + 0x344) {                       /* change: from the variable, as the BIOS reads it */
        set_mask((bus_read32(0x06000348) & c->r[4]) | c->r[5], c->r[4] | c->r[5]);
    } else if (a == HLE_BASE + 0x358) {                       /* BUP_Init(lib, work, config[3]) */
        uint32_t lib = c->r[4], cfg = c->r[6];
        for (int i = 0; i < 11; i++) bus_write32(lib + i * 4, HLE_BUP + i * 4);
        bus_write32(0x06000354, lib);
        bus_write16(cfg + 0, 1); bus_write16(cfg + 2, 1);   /* internal memory: unit 1, 1 partition */
        bus_write16(cfg + 4, 0); bus_write16(cfg + 6, 0);   /* no cartridge */
        bus_write16(cfg + 8, 0); bus_write16(cfg + 10, 0);  /* no floppy */
        if (!bup_loaded) bup_load();
    } else {
        rt_log("FATAL: unknown BIOS call %08X (pr %08X)", addr, c->pr);
        host_exit(6);
    }
    c->pc = ret;
    return 1;
}

/* the backup RAM itself (0x00180000, one byte at every odd address): the games use the library above;
 * direct accesses only see this array */
uint32_t backup_read(uint32_t a) { return (a & 1) ? sat->backup[(a >> 1) & 0x7FFF] : 0xFF; }
void backup_write(uint32_t a, uint32_t v) { if (a & 1) sat->backup[(a >> 1) & 0x7FFF] = (uint8_t)v; }
