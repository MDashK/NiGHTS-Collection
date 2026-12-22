/* Diagnostic captures (see diag.h): the files of a capture folder, the VDP1 recording, the CPU
 * pictures drawn from the captured snapshot and the comparisons a platform can make by itself.
 * Plain C and stdio on both platforms; nothing here runs unless a capture is asked for.
 */
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "diag.h"
#include "vdp2_int.h"

#define FB_BYTES 0x40000

/* ---- files ------------------------------------------------------------------------------------ */
static FILE *open_in(const char *dir, const char *name, const char *mode)
{
    char path[512];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    return fopen(path, mode);
}

int diag_write_file(const char *dir, const char *name, const void *p, size_t n)
{
    FILE *f = open_in(dir, name, "wb");
    if (!f) return -1;
    size_t k = fwrite(p, 1, n, f);
    return fclose(f) == 0 && k == n ? 0 : -1;
}

int diag_read_file(const char *dir, const char *name, void *p, size_t n)
{
    FILE *f = open_in(dir, name, "rb");
    if (!f) return -1;
    size_t k = fread(p, 1, n, f);
    fclose(f);
    return k == n ? 0 : -1;
}

/* a row at a time: one fwrite per dot is slow with the Vita's newlib (w up to 1024: the screen too) */
void diag_write_ppm(const char *dir, const char *name, const uint32_t *pix, int w, int h, int stride)
{
    static uint8_t row[1024 * 3];
    if (w > 1024) w = 1024;
    FILE *f = open_in(dir, name, "wb");
    if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (int y = 0; y < h; y++) {
        const uint32_t *s = pix + (size_t)y * (size_t)stride;
        for (int x = 0; x < w; x++) {
            row[3 * x] = (uint8_t)s[x];
            row[3 * x + 1] = (uint8_t)(s[x] >> 8);
            row[3 * x + 2] = (uint8_t)(s[x] >> 16);
        }
        fwrite(row, 1, (size_t)w * 3, f);
    }
    fclose(f);
}

void diag_header_init(DiagHeader *h, const char *game, int platform)
{
    memset(h, 0, sizeof *h);
    memcpy(h->magic, "NVDIAG", 6);
    h->version = DIAG_VERSION;
    h->header_bytes = (uint32_t)sizeof *h;
    h->reg_bytes = (uint32_t)sizeof(((Vdp2Snapshot *)0)->reg);
    h->vram_bytes = (uint32_t)sizeof(((Vdp2Snapshot *)0)->vram);
    h->cram_bytes = (uint32_t)sizeof(((Vdp2Snapshot *)0)->cram);
    h->fb_bytes = (uint32_t)sizeof(((Vdp2Snapshot *)0)->fb);
    snprintf(h->game, sizeof h->game, "%s", game ? game : "?");
    h->platform = platform;
    h->sizeof_long = (int32_t)sizeof(long);
    h->char_signed = CHAR_MIN < 0;               /* plain char (signed on x86 and with VitaSDK's gcc) */
}

int diag_write_snapshot(const char *dir, const DiagHeader *h, const Vdp2Snapshot *s)
{
    FILE *f = open_in(dir, "snapshot.bin", "wb");
    if (!f) return -1;
    int ok = fwrite(h, sizeof *h, 1, f) == 1 && fwrite(s->reg, sizeof s->reg, 1, f) == 1 &&
             fwrite(s->vram, sizeof s->vram, 1, f) == 1 && fwrite(s->cram, sizeof s->cram, 1, f) == 1 &&
             fwrite(s->fb, sizeof s->fb, 1, f) == 1;
    if (fclose(f) != 0) ok = 0;
    return ok ? 0 : -1;
}

int diag_read_snapshot(const char *dir, DiagHeader *h, Vdp2Snapshot *s)
{
    FILE *f = open_in(dir, "snapshot.bin", "rb");
    if (!f) return -1;
    int ok = fread(h, sizeof *h, 1, f) == 1 && !memcmp(h->magic, "NVDIAG", 6) && h->version == DIAG_VERSION &&
             h->header_bytes == sizeof *h && h->reg_bytes == sizeof s->reg && h->vram_bytes == sizeof s->vram &&
             h->cram_bytes == sizeof s->cram && h->fb_bytes == sizeof s->fb;
    ok = ok && fread(s->reg, sizeof s->reg, 1, f) == 1 && fread(s->vram, sizeof s->vram, 1, f) == 1 &&
         fread(s->cram, sizeof s->cram, 1, f) == 1 && fread(s->fb, sizeof s->fb, 1, f) == 1;
    fclose(f);
    s->tracked = 0;                              /* t43: no page numbers of the VRAM in the file */
    h->game[sizeof h->game - 1] = 0;
    return ok ? 0 : -1;
}

/* ---- the VDP1 recording ------------------------------------------------------------------------ */
void diag_rec_start(DiagRec *r)
{
    r->on = 1;
    r->nev = r->ncmd = r->ntex = r->lost = r->lost_mask = r->folded = 0;
}

/* recorded event d drawn into fb in software */
static void rec_apply(const DiagRec *r, const DiagEvent *d, uint8_t *fb)
{
    if (d->type == VQ_ERASE) {
        VqEvent e;
        memset(&e, 0, sizeof e);
        e.type = VQ_ERASE;
        e.buf = d->buf;
        e.x1 = d->x1; e.y1 = d->y1; e.x2 = d->x2; e.y2 = d->y2;
        e.word = (uint16_t)d->word;
        vdp1_replay_erase(&e, fb);
    } else {
        Vdp1List l;
        memset(&l, 0, sizeof l);
        l.buf = d->buf;
        l.ncmd = l.cap_cmd = d->ncmd;
        l.cmd = r->cmd + d->cmd0;
        l.ntex = l.cap_tex = d->ntex;
        l.texels = r->tex + d->tex0;   /* the commands' texel indices count from the list's first */
        l.overflow = d->overflow;
        vdp1_replay_list(&l, fb);
    }
}

/* room for one more event of ncmd commands and ntex texels: the oldest events drawn into the start
 * buffers (their contents when the events after them begin) and dropped. The events own the
 * commands and texels in their order, so the first k events own the first ones. */
static void rec_fold(DiagRec *r, int ncmd, int ntex)
{
    int k = 0, fc = 0, ft = 0;
    while (k < r->nev && (r->nev - k >= DIAG_MAX_EVENTS || r->ncmd - fc + ncmd > DIAG_MAX_CMDS ||
                          r->ntex - ft + ntex > DIAG_MAX_TEXELS)) {
        const DiagEvent *d = &r->ev[k++];
        rec_apply(r, d, r->fb0[d->buf & 1]);
        fc += d->ncmd;
        ft += d->ntex;
    }
    if (!k) return;
    r->nev -= k;
    memmove(r->ev, r->ev + k, sizeof(DiagEvent) * (size_t)r->nev);
    for (int i = 0; i < r->nev; i++) {
        r->ev[i].cmd0 -= fc;
        r->ev[i].tex0 -= ft;
    }
    r->ncmd -= fc;
    r->ntex -= ft;
    memmove(r->cmd, r->cmd + fc, sizeof(Vdp1Cmd) * (size_t)r->ncmd);
    memmove(r->tex, r->tex + ft, sizeof(uint32_t) * (size_t)r->ntex);
    r->folded += k;
}

void diag_rec_event(DiagRec *r, const VqEvent *e)
{
    if (!r->on || (e->type != VQ_ERASE && e->type != VQ_DRAW)) return;
    const Vdp1List *l = e->type == VQ_DRAW ? e->list : NULL;
    if (e->type == VQ_DRAW && !l) return;
    int nc = l ? l->ncmd : 0, nt = l ? l->ntex : 0;
    if (nc > DIAG_MAX_CMDS || nt > DIAG_MAX_TEXELS) {      /* larger than the whole recording */
        r->lost++;
        r->lost_mask |= 1 << (e->buf & 1);
        return;
    }
    if (r->nev == DIAG_MAX_EVENTS || r->ncmd + nc > DIAG_MAX_CMDS || r->ntex + nt > DIAG_MAX_TEXELS) rec_fold(r, nc, nt);
    DiagEvent *d = &r->ev[r->nev++];
    memset(d, 0, sizeof *d);
    d->type = e->type;
    d->buf = e->buf;
    if (!l) {
        d->x1 = e->x1; d->y1 = e->y1; d->x2 = e->x2; d->y2 = e->y2;
        d->word = e->word;
        return;
    }
    d->ncmd = l->ncmd;
    d->overflow = l->overflow;
    d->cmd0 = r->ncmd;
    d->tex0 = r->ntex;
    d->ntex = vdp1_list_pack(l, r->cmd + r->ncmd, r->tex + r->ntex);   /* t43: only the texels it uses */
    r->ncmd += l->ncmd;
    r->ntex += d->ntex;
}

int diag_rec_replay(const DiagRec *r, int buf, uint8_t *fb)
{
    buf &= 1;
    memcpy(fb, r->fb0[buf], FB_BYTES);
    for (int i = 0; i < r->nev; i++)
        if ((r->ev[i].buf & 1) == buf) rec_apply(r, &r->ev[i], fb);
    return !((r->lost_mask >> buf) & 1);
}

/* vdp1.bin: magic, 8 words (version, events, commands, texels, lost, lost mask, sizeof(Vdp1Cmd),
 * sizeof(DiagEvent)), both starting frame buffers, the events, the commands, the texels */
int diag_rec_write(const DiagRec *r, const char *path)
{
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    uint32_t hd[8] = {DIAG_VERSION, (uint32_t)r->nev, (uint32_t)r->ncmd, (uint32_t)r->ntex, (uint32_t)r->lost,
                      (uint32_t)r->lost_mask, (uint32_t)sizeof(Vdp1Cmd), (uint32_t)sizeof(DiagEvent)};
    int ok = fwrite("NVDIAGV1", 8, 1, f) == 1 && fwrite(hd, sizeof hd, 1, f) == 1 &&
             fwrite(r->fb0[0], FB_BYTES, 1, f) == 1 && fwrite(r->fb0[1], FB_BYTES, 1, f) == 1 &&
             fwrite(r->ev, sizeof(DiagEvent), (size_t)r->nev, f) == (size_t)r->nev &&
             fwrite(r->cmd, sizeof(Vdp1Cmd), (size_t)r->ncmd, f) == (size_t)r->ncmd &&
             fwrite(r->tex, sizeof(uint32_t), (size_t)r->ntex, f) == (size_t)r->ntex;
    if (fclose(f) != 0) ok = 0;
    return ok ? 0 : -1;
}

int diag_rec_read(DiagRec *r, const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    char magic[8];
    uint32_t hd[8];
    int ok = fread(magic, 8, 1, f) == 1 && !memcmp(magic, "NVDIAGV1", 8) && fread(hd, sizeof hd, 1, f) == 1 &&
             hd[0] == DIAG_VERSION && hd[1] <= DIAG_MAX_EVENTS && hd[2] <= DIAG_MAX_CMDS && hd[3] <= DIAG_MAX_TEXELS &&
             hd[6] == sizeof(Vdp1Cmd) && hd[7] == sizeof(DiagEvent);
    if (ok) {
        r->nev = (int)hd[1]; r->ncmd = (int)hd[2]; r->ntex = (int)hd[3]; r->lost = (int)hd[4]; r->lost_mask = (int)hd[5];
        ok = fread(r->fb0[0], FB_BYTES, 1, f) == 1 && fread(r->fb0[1], FB_BYTES, 1, f) == 1 &&
             fread(r->ev, sizeof(DiagEvent), (size_t)r->nev, f) == (size_t)r->nev &&
             fread(r->cmd, sizeof(Vdp1Cmd), (size_t)r->ncmd, f) == (size_t)r->ncmd &&
             fread(r->tex, sizeof(uint32_t), (size_t)r->ntex, f) == (size_t)r->ntex;
    }
    fclose(f);
    r->on = 0;
    return ok ? 0 : -1;
}

/* ---- buffers ------------------------------------------------------------------------------------ */
int diag_alloc(DiagBufs *b, DiagRec *r)
{
    const size_t pic = (size_t)DIAG_PW * DIAG_PH * 4;
    memset(b, 0, sizeof *b);
    b->snap = (Vdp2Snapshot *)malloc(sizeof(Vdp2Snapshot));
    b->cpu_fb = (uint8_t *)malloc(FB_BYTES);
    b->shown_fb = (uint8_t *)malloc(FB_BYTES);
    b->shown = (uint32_t *)malloc(pic);
    b->planes = (uint32_t *)malloc(pic * 2);
    b->full = (uint32_t *)malloc(pic);
    b->t1 = (uint32_t *)malloc(pic);
    b->t2 = (uint32_t *)malloc(pic);
    b->bt1 = (uint32_t *)malloc(pic);
    b->bt2 = (uint32_t *)malloc(pic);
    b->tmp = (uint32_t *)malloc(pic);
    b->line = (uint8_t *)malloc((size_t)VDP2G_LINE_W * VDP2G_LINE_H * 4);
    b->cram = (uint32_t *)malloc(2048 * 4);
    b->pic = (Vdp2GpuPic *)malloc(sizeof(Vdp2GpuPic));
    b->mp = (MergeParams *)malloc(sizeof(MergeParams));
    b->bmp = (MergeParams *)malloc(sizeof(MergeParams));
    int ok = b->snap && b->cpu_fb && b->shown_fb && b->shown && b->planes && b->full && b->t1 && b->t2 && b->bt1 &&
             b->bt2 && b->tmp && b->line && b->cram && b->pic && b->mp && b->bmp;
    if (r) {
        memset(r, 0, sizeof *r);
        r->fb0[0] = (uint8_t *)malloc(FB_BYTES);
        r->fb0[1] = (uint8_t *)malloc(FB_BYTES);
        r->cmd = (Vdp1Cmd *)malloc(sizeof(Vdp1Cmd) * DIAG_MAX_CMDS);
        r->tex = (uint32_t *)malloc(sizeof(uint32_t) * DIAG_MAX_TEXELS);
        ok = ok && r->fb0[0] && r->fb0[1] && r->cmd && r->tex;
    }
    return ok ? 0 : -1;
}

/* ---- comparisons -------------------------------------------------------------------------------- */
static void diff_add(DiagDiff *d, int x, int y, uint32_t a, uint32_t b)
{
    if (d->nfirst < 8) {
        d->x[d->nfirst] = x; d->y[d->nfirst] = y; d->a[d->nfirst] = a; d->b[d->nfirst] = b;
        d->nfirst++;
    }
    d->n++;
    d->band[(y >> 4) & 15]++;
}

void diag_diff(const uint32_t *a, int as, const uint32_t *b, int bs, int w, int h, uint32_t mask, DiagDiff *d)
{
    memset(d, 0, sizeof *d);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint32_t va = a[(size_t)y * as + x], vb = b[(size_t)y * bs + x];
            if ((va ^ vb) & mask) diff_add(d, x, y, va, vb);
        }
}

void diag_diff_fb(const uint8_t *a, const uint8_t *b, DiagDiff *d)
{
    memset(d, 0, sizeof *d);
    for (int i = 0; i < 512 * 256; i++)
        if (a[2 * i] != b[2 * i] || a[2 * i + 1] != b[2 * i + 1])
            diff_add(d, i % 512, i / 512, be16(a + 2 * i), be16(b + 2 * i));
}

void diag_diff_text(const DiagDiff *d, char *out, size_t n)
{
    size_t k = (size_t)snprintf(out, n, "%d differ", d->n);
    for (int i = 0; i < d->nfirst && i < 4 && k < n; i++)
        k += (size_t)snprintf(out + k, n - k, "%s%d,%d: %08X / %08X", i ? "; " : " (first at ", d->x[i], d->y[i],
                              (unsigned)d->a[i], (unsigned)d->b[i]);
    if (d->nfirst && k < n) k += (size_t)snprintf(out + k, n - k, ")");
    if (d->n && k < n) {
        k += (size_t)snprintf(out + k, n - k, ", per 16 lines:");
        for (int i = 0; i < 16 && k < n; i++) k += (size_t)snprintf(out + k, n - k, " %d", d->band[i]);
    }
}

void diag_layer_counts(const uint32_t *t1, int stride, int w, int h, int count[8], int rbg_band[16])
{
    memset(count, 0, sizeof(int) * 8);
    memset(rbg_band, 0, sizeof(int) * 16);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int layer = (int)((t1[(size_t)y * stride + x] >> 28) & 7);
            count[layer]++;
            if (layer == 4) rbg_band[(y >> 4) & 15]++;
        }
}

void diag_pic_words(const Vdp2GpuPic *p, uint32_t *out)
{
    int k = 0;
    out[k++] = (uint32_t)p->w; out[k++] = (uint32_t)p->h; out[k++] = (uint32_t)p->display_on; out[k++] = (uint32_t)p->nlayers;
    for (int i = 0; i < 5; i++) {
        const Vdp2GpuLayer *g = &p->layer[i];
        int used = i < p->nlayers;               /* the unused ones are not written by the preparation */
        out[k++] = used ? (uint32_t)g->n : 0;
        out[k++] = used ? (uint32_t)g->bitmap : 0;
        for (int j = 0; j < VDP2G_NLU; j++)
            for (int c = 0; c < 4; c++) {
                uint32_t v = 0;
                if (used) memcpy(&v, &g->u[j][c], 4);
                out[k++] = v;
            }
    }
    for (int j = 0; j < VDP2G_NCU; j++)
        for (int c = 0; c < 4; c++) memcpy(&out[k++], &p->cu[j][c], 4);
}

/* ---- params.txt ----------------------------------------------------------------------------------- */
/* int64 in decimal without printf's %lld (not every newlib build has it) */
static void put_i64(FILE *f, int64_t v)
{
    char b[24];
    int n = 0;
    uint64_t u = v < 0 ? (uint64_t)0 - (uint64_t)v : (uint64_t)v;
    do { b[n++] = (char)('0' + (int)(u % 10)); u /= 10; } while (u);
    if (v < 0) fputc('-', f);
    while (n) fputc(b[--n], f);
}

/* a double: readable, and its exact bits (the comparison between platforms is on the bits) */
static void put_dbl(FILE *f, const char *name, double v)
{
    uint64_t bits;
    memcpy(&bits, &v, sizeof bits);
    fprintf(f, " %s=%.6f[%08X%08X]", name, v, (unsigned)(bits >> 32), (unsigned)bits);
}

static uint32_t fnv32(const void *p, size_t n)
{
    const uint8_t *s = (const uint8_t *)p;
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) h = (h ^ s[i]) * 16777619u;
    return h;
}

static const char *const rot_names[VDP2_ROT_NVAL] = {
    "Xst", "Yst", "Zst", "dXst", "dYst", "dX", "dY", "A", "B", "C", "D", "E", "F",
    "Px", "Py", "Pz", "Cx", "Cy", "Cz", "Mx", "My", "kx", "ky", "KAst", "dKAst", "dKAx"};

int diag_write_params(const char *dir, const char *name, const Vdp2Snapshot *s)
{
    static MergeParams mp;
    FILE *f = open_in(dir, name, "w");
    if (!f) return -1;
    fprintf(f, "# NiGHTS diag params v%d: the compositor's state of one snapshot (vdp2_render.c)\n", DIAG_VERSION);
    fprintf(f, "hash vram %08X cram %08X fb %08X reg %08X\n", (unsigned)fnv32(s->vram, sizeof s->vram),
            (unsigned)fnv32(s->cram, sizeof s->cram), (unsigned)fnv32(s->fb, sizeof s->fb), (unsigned)fnv32(s->reg, sizeof s->reg));
    for (int r = 0; r < 0x200; r += 32) {
        fprintf(f, "reg %03X:", r);
        for (int i = 0; i < 32; i += 2) fprintf(f, " %04X", (unsigned)be16(s->reg + r + i));
        fputc('\n', f);
    }
    vdp2_int_setup(s);
    const Vdp2Frame *F = vdp2_int_frame();
    const Vdp2Layer *L = vdp2_int_layers();
    fprintf(f, "frame w %d h %d hires %d off %d\n", F->w, F->h, F->hires, F->off);
    if (F->off) {                                    /* render_setup stops there: the rest is stale */
        fprintf(f, "display off\n");
        return fclose(f) == 0 ? 0 : -1;
    }
    fprintf(f, "frame sptype %d spclmd %d add_mode %d back_per_line %d bka %05X clofen %04X clofsl %04X ccctl %04X "
            "spr_cram_off %03X no_sprites %d\n", F->sptype, F->spclmd, F->add_mode, F->back_per_line, (unsigned)F->bka,
            (unsigned)F->clofen, (unsigned)F->clofsl, (unsigned)F->ccctl, (unsigned)F->spr_cram_off, F->no_sprites);
    fprintf(f, "frame wctl %02X %02X %02X %02X %02X %02X lw_on %u %u lwta %05X %05X wreg %d %d %d %d / %d %d %d %d\n",
            (unsigned)F->wctl[0], (unsigned)F->wctl[1], (unsigned)F->wctl[2], (unsigned)F->wctl[3], (unsigned)F->wctl[4],
            (unsigned)F->wctl[5], (unsigned)F->lw_on[0], (unsigned)F->lw_on[1], (unsigned)F->lwta[0], (unsigned)F->lwta[1],
            F->wreg[0][0], F->wreg[0][1], F->wreg[0][2], F->wreg[0][3], F->wreg[1][0], F->wreg[1][1], F->wreg[1][2], F->wreg[1][3]);
    fprintf(f, "frame coff A %d %d %d B %d %d %d\n", F->coff[0][0], F->coff[0][1], F->coff[0][2], F->coff[1][0], F->coff[1][1],
            F->coff[1][2]);
    for (int n = 0; n < 5; n++) {
        const Vdp2Layer *l = &L[n];
        fprintf(f, "layer %d on %d prio %d tp %d cc_en %d cc_ratio %d coff_en %d coff_sel %d palbank %u colors %d chsz %d "
                "onew %d cnsm %d sup %03X bitmap %d bmw %d bmh %d bmaddr %05X bmpal %02X\n", n, l->on, l->prio, l->tp, l->cc_en,
                l->cc_ratio, l->coff_en, l->coff_sel, (unsigned)l->palbank, l->colors, l->chsz, l->onew, l->cnsm,
                (unsigned)l->sup, l->bitmap, l->bmw, l->bmh, (unsigned)l->bmaddr, (unsigned)l->bmpal);
        fprintf(f, "layer %d pw %d ph %d nplanes_x %d page_bytes %u csh %u plsh %u plhsh %u nplsh %u nsh %u mapmw %X mapmh %X "
                "scx %d scy %d zx %d zy %d lsx %d lsy %d lzm %d lsh %d ls_tab %05X over %d win %d\n", n, l->pw, l->ph,
                l->nplanes_x, (unsigned)l->page_bytes, (unsigned)l->csh, (unsigned)l->plsh, (unsigned)l->plhsh,
                (unsigned)l->nplsh, (unsigned)l->nsh, (unsigned)l->mapmw, (unsigned)l->mapmh, l->scx, l->scy, l->zx, l->zy,
                l->lsx, l->lsy, l->lzm, l->lsh, (unsigned)l->ls_tab, l->over, l->win);
        fprintf(f, "layer %d planes", n);
        for (int k = 0; k < 16; k++) fprintf(f, " %05X", (unsigned)l->plane[k]);
        fputc('\n', f);
    }
    int act[5], nact = vdp2_int_order(act);
    fprintf(f, "order");
    for (int i = 0; i < nact; i++) fprintf(f, " %d", act[i]);
    fputc('\n', f);
    vdp2_int_merge_params(&mp);
    fprintf(f, "merge w %d h %d hires %d display_on %d sptype %d spclmd %d sp_cc_en %d sp_coff %d add_mode %d rgb_sprite_prio %d"
               " sp_cc_cond %d sp_cc_num %d\n",
            mp.w, mp.h, mp.hires, mp.display_on, mp.sptype, mp.spclmd, mp.sp_cc_en, mp.sp_coff, mp.add_mode, mp.rgb_sprite_prio,
            mp.sp_cc_cond, mp.sp_cc_num);
    fprintf(f, "merge sp_prio %d %d %d %d %d %d %d %d sp_ratio %d %d %d %d %d %d %d %d layer_ratio %d %d %d %d %d %d\n",
            mp.sp_prio[0], mp.sp_prio[1], mp.sp_prio[2], mp.sp_prio[3], mp.sp_prio[4], mp.sp_prio[5], mp.sp_prio[6], mp.sp_prio[7],
            mp.sp_ratio[0], mp.sp_ratio[1], mp.sp_ratio[2], mp.sp_ratio[3], mp.sp_ratio[4], mp.sp_ratio[5], mp.sp_ratio[6],
            mp.sp_ratio[7], mp.layer_ratio[0], mp.layer_ratio[1], mp.layer_ratio[2], mp.layer_ratio[3], mp.layer_ratio[4],
            mp.layer_ratio[5]);
    fprintf(f, "merge coff A %d %d %d B %d %d %d cram %08X cram_rgb %08X\n", mp.coff[0][0], mp.coff[0][1], mp.coff[0][2],
            mp.coff[1][0], mp.coff[1][1], mp.coff[1][2], (unsigned)fnv32(mp.cram, sizeof mp.cram),
            (unsigned)fnv32(vdp2_int_cram(), 2048 * 4));
    /* RBG0's rotation parameter tables as read from VRAM, then as rbg_line uses them */
    uint32_t rpta = ((((uint32_t)be16(s->reg + 0xBC) & 7) << 16 | be16(s->reg + 0xBE)) * 2) & 0x7FF7C;
    fprintf(f, "rot RPMD %04X RPRCTL %04X KTCTL %04X KTAOF %04X OVPNR %04X %04X RPTA %05X\n", (unsigned)be16(s->reg + 0xB0),
            (unsigned)be16(s->reg + 0xB2), (unsigned)be16(s->reg + 0xB4), (unsigned)be16(s->reg + 0xB6),
            (unsigned)be16(s->reg + 0xB8), (unsigned)be16(s->reg + 0xBA), (unsigned)rpta);
    for (int p = 0; p < 2; p++) {
        fprintf(f, "rot %c table", p ? 'B' : 'A');
        for (int i = 0; i < 32; i++) fprintf(f, " %08X", (unsigned)be32(s->vram + ((rpta + 0x80u * (unsigned)p + 4u * (unsigned)i) & 0x7FFFC)));
        fputc('\n', f);
        double v[VDP2_ROT_NVAL];
        vdp2_int_rot(p, v);
        fprintf(f, "rot %c", p ? 'B' : 'A');
        for (int i = 0; i < VDP2_ROT_NVAL; i++) put_dbl(f, rot_names[i], v[i]);
        fputc('\n', f);
    }
    /* every line: NBG scroll set-up, RBG0 (rbg_line_setup: 1 = X Y dX dY in 16.16, 0 transparent,
     * -1 per-dot coefficients), windows, back screen */
    for (int y = 0; y < F->h; y++) {
        fprintf(f, "line %3d", y);
        for (int n = 0; n < 4; n++) {
            int sx = 0, zx = 0;
            uint32_t ay = 0;
            if (L[n].on && L[n].prio) vdp2_int_nbg_line(n, y, &sx, &zx, &ay);
            fprintf(f, " | n%d %d %d %u", n, sx, zx, (unsigned)ay);
        }
        int64_t v[4] = {0, 0, 0, 0};
        int k = vdp2_int_rbg_line(y, v);
        fprintf(f, " | r %d", k);
        for (int i = 0; i < 4; i++) { fputc(' ', f); put_i64(f, v[i]); }
        if (k > 0) {
            fprintf(f, " ix0 ");
            put_i64(f, v[0] >> 16);
            fprintf(f, " iy0 ");
            put_i64(f, v[1] >> 16);
        }
        int wr[2][4];
        vdp2_int_windows(y, wr);
        fprintf(f, " | w %d %d %d %d / %d %d %d %d | back %08X\n", wr[0][0], wr[0][1], wr[0][2], wr[0][3], wr[1][0], wr[1][1],
                wr[1][2], wr[1][3], (unsigned)vdp2_int_back(y));
    }
    return fclose(f) == 0 ? 0 : -1;
}

/* ---- a capture ------------------------------------------------------------------------------------ */
static void cmp_line(FILE *f, const char *what, const DiagDiff *d)
{
    char t[400];
    diag_diff_text(d, t, sizeof t);
    fprintf(f, "%s: %s\n", what, t);
}

static void counts_line(FILE *f, const char *what, const uint32_t *t1, int stride, int w, int h, int *rbg_total)
{
    int c[8], band[16];
    diag_layer_counts(t1, stride, w, h, c, band);
    fprintf(f, "%s T1 dots per layer: NBG0 %d NBG1 %d NBG2 %d NBG3 %d RBG0 %d back %d; RBG0 per 16 lines:", what, c[0], c[1],
            c[2], c[3], c[4], c[5]);
    for (int i = 0; i < (h + 15) / 16 && i < 16; i++) fprintf(f, " %d", band[i]);
    fputc('\n', f);
    if (rbg_total) *rbg_total = c[4];
}

int diag_capture(const char *dir, DiagHeader *h, const Vdp2Snapshot *s, DiagRec *rec, DiagBufs *b, DiagBandFn bands,
                 char *summary, size_t nsummary)
{
    uint64_t t0 = host_time_us();
    int err = 0;
    /* the VDP1 frame buffer the CPU pictures are merged with */
    h->shown_w = b->shown_w;
    h->shown_h = b->shown_h;
    h->rec_events = rec ? rec->nev : 0;
    h->rec_lost = rec ? rec->lost : 0;
    h->rec_folded = rec ? rec->folded : 0;
    if (rec && diag_rec_replay(rec, h->display_buf, b->cpu_fb)) h->fb_source = 1;
    else if (h->platform == 1) { memcpy(b->cpu_fb, b->shown_fb, FB_BYTES); h->fb_source = 2; }
    else { memcpy(b->cpu_fb, s->fb, FB_BYTES); h->fb_source = 3; }
    memcpy(b->snap, s, sizeof *s);
    memcpy(b->snap->fb, b->cpu_fb, FB_BYTES);

    /* the CPU's pictures of the snapshot: in one go, split by one worker, split in bands */
    const size_t pic = (size_t)DIAG_PW * DIAG_PH * 4;
    int w = 0, hh = 0;
    memset(b->full, 0, pic);
    memset(b->t1, 0, pic); memset(b->t2, 0, pic);
    memset(b->bt1, 0, pic); memset(b->bt2, 0, pic);
    vdp2_render_snapshot(b->snap, b->full, &w, &hh);
    vdp2_render_begin_split(b->snap, b->t1, b->t2, b->mp);
    if (b->mp->display_on) vdp2_render_part(1, 0, b->mp->h);
    bands(b->snap, b->bt1, b->bt2, b->bmp);
    static MergeParams prep_mp;
    int prep_mp_same = -1;
    if (!b->prep_have) {
        memset(b->line, 0, (size_t)VDP2G_LINE_W * VDP2G_LINE_H * 4);
        h->prep_ok = vdp2_gpu_prepare(s, b->pic, b->line, b->cram, &prep_mp);
        prep_mp_same = !memcmp(&prep_mp, b->mp, sizeof prep_mp);
    }
    uint64_t t1 = host_time_us();

    /* the files */
    char path[512];
    err |= diag_write_snapshot(dir, h, s);
    if (rec) { snprintf(path, sizeof path, "%s/vdp1.bin", dir); err |= diag_rec_write(rec, path); }
    err |= diag_write_file(dir, "cpu_fb.bin", b->cpu_fb, FB_BYTES);
    err |= diag_write_file(dir, "shown_fb.bin", b->shown_fb, FB_BYTES);
    err |= diag_write_file(dir, "shown_planes.bin", b->planes, pic * 2);
    err |= diag_write_file(dir, "shown.bin", b->shown, (size_t)b->shown_w * (size_t)b->shown_h * 4);
    diag_write_ppm(dir, "shown.ppm", b->shown, b->shown_w, b->shown_h, b->shown_w);
    diag_write_ppm(dir, "shown_planes_t1.ppm", b->planes, w, hh, DIAG_PW);
    diag_write_ppm(dir, "shown_planes_t2.ppm", b->planes + (size_t)256 * DIAG_PW, w, hh, DIAG_PW);
    err |= diag_write_file(dir, "cpu_full.bin", b->full, (size_t)w * (size_t)hh * 4);
    diag_write_ppm(dir, "cpu_full.ppm", b->full, w, hh, w);
    int mw = b->mp->w, mh = b->mp->h;
    if (!b->mp->display_on) mw = mh = 0;
    err |= diag_write_file(dir, "cpu_split1_t1.bin", b->t1, (size_t)mw * (size_t)mh * 4);
    err |= diag_write_file(dir, "cpu_split1_t2.bin", b->t2, (size_t)mw * (size_t)mh * 4);
    err |= diag_write_file(dir, "cpu_splitband_t1.bin", b->bt1, (size_t)mw * (size_t)mh * 4);
    err |= diag_write_file(dir, "cpu_splitband_t2.bin", b->bt2, (size_t)mw * (size_t)mh * 4);
    err |= diag_write_file(dir, "prep_line.bin", b->line, (size_t)VDP2G_LINE_W * VDP2G_LINE_H * 4);
    {
        static uint32_t pw[DIAG_PIC_WORDS];
        diag_pic_words(b->pic, pw);
        err |= diag_write_file(dir, "prep_pic.bin", pw, sizeof pw);
    }
    err |= diag_write_params(dir, "params.txt", s);

    /* the comparisons this platform can make by itself */
    FILE *f = open_in(dir, "info.txt", "w");
    int rbg_shown = -1, rbg_cpu = -1;
    DiagDiff dp1 = {0}, dp2 = {0}, db1 = {0}, db2 = {0};
    if (f) {
        fprintf(f, "NiGHTS diag capture v%d: game %s, platform %s (sizeof long %d, plain char %s)\n", DIAG_VERSION, h->game,
                h->platform == 1 ? "Vita" : "host", h->sizeof_long, h->char_signed ? "signed" : "unsigned");
        fprintf(f, "picture %d, game frame %d, display buffer %d\n", h->picture, h->frame, h->display_buf);
        fprintf(f, "settings: vdp2_gpu %d vdp1_exact %d polygon_scale %d helpers %d gpu_check %d; this picture's backgrounds: %s\n",
                h->vdp2_gpu, h->vdp1_exact, h->polygon_scale, h->helpers, h->gpu_check,
                !h->on_gpu ? "CPU" : h->from_cache ? "GPU, from the cell cache (cache_line.bin, cache_pic.bin)" : "GPU, passes L / C");
        fprintf(f, "VDP1 recording: %d events (%d older ones drawn into the start buffers), %d lost; cpu_fb = %s\n",
                h->rec_events, h->rec_folded, h->rec_lost,
                h->fb_source == 1 ? "software replay of vdp1.bin" : h->fb_source == 2 ? "shown_fb (recording incomplete)" : "the snapshot's fb");
        fprintf(f, "picture %dx%d, split %dx%d display %s; %sGPU preparation (passes L / C) %s%s\n", w, hh, b->mp->w, b->mp->h,
                b->mp->display_on ? "on" : "off", h->from_cache ? "not what the GPU drew from: diag's own " : "",
                h->prep_ok ? "ok" : "fell back to the CPU",
                prep_mp_same < 0 ? "" : prep_mp_same ? " (its merge parameters = the split's)" : " (its merge parameters DIFFER from the split's)");
        fprintf(f, "time: CPU pictures %.1f ms\n", (double)(t1 - t0) / 1000.0);
        if (b->mp->display_on && mw > 0 && mw <= DIAG_PW && mh <= DIAG_PH) {
            DiagDiff d;
            vdp2_merge_ref(b->mp, b->t1, b->t2, b->cpu_fb, b->tmp);
            diag_write_ppm(dir, "cpu_split1.ppm", b->tmp, mw, mh, mw);
            diag_diff(b->tmp, mw, b->full, w, mw, mh, 0xFFFFFFFFu, &d);
            cmp_line(f, "cpu split1 merged vs cpu full", &d);
            vdp2_merge_ref(b->bmp, b->bt1, b->bt2, b->cpu_fb, b->tmp);
            diag_write_ppm(dir, "cpu_splitband.ppm", b->tmp, mw, mh, mw);
            diag_diff(b->bt1, mw, b->t1, mw, mw, mh, 0xFFFFFFFFu, &db1);
            diag_diff(b->bt2, mw, b->t2, mw, mw, mh, 0xFFFFFFFFu, &db2);
            cmp_line(f, "cpu splitband T1 vs split1", &db1);
            cmp_line(f, "cpu splitband T2 vs split1", &db2);
            diag_diff(b->planes, DIAG_PW, b->t1, mw, mw, mh, 0xFFFFFFFFu, &dp1);
            diag_diff(b->planes + (size_t)256 * DIAG_PW, DIAG_PW, b->t2, mw, mw, mh, 0xFFFFFFFFu, &dp2);
            cmp_line(f, "shown planes T1 vs cpu split1", &dp1);
            cmp_line(f, "shown planes T2 vs cpu split1", &dp2);
            if (b->shown_w == mw && b->shown_h == mh) {
                vdp2_merge_ref(b->mp, b->t1, b->t2, b->shown_fb, b->tmp);
                diag_diff(b->shown, mw, b->tmp, mw, mw, mh, 0xFFFFFFu, &d);
                cmp_line(f, "shown picture vs merge(cpu split1, shown fb)", &d);
                diag_diff(b->shown, mw, b->full, w, mw, mh, 0xFFFFFFu, &d);
                cmp_line(f, "shown picture vs cpu full", &d);
            } else {
                fprintf(f, "shown picture %dx%d: not the split's size\n", b->shown_w, b->shown_h);
            }
            counts_line(f, "cpu split1   ", b->t1, mw, mw, mh, &rbg_cpu);
            counts_line(f, "cpu splitband", b->bt1, mw, mw, mh, NULL);
            counts_line(f, "shown planes ", b->planes, DIAG_PW, mw, mh, &rbg_shown);
        }
        if (h->fb_source == 1) {
            DiagDiff d;
            diag_diff_fb(b->shown_fb, b->cpu_fb, &d);
            cmp_line(f, "shown fb vs cpu fb (GPU VDP1 vs software replay)", &d);
        }
        fprintf(f, "files: %s\n", err ? "some could not be written" : "all written");
        if (fclose(f) != 0) err = -1;
    } else {
        err = -1;
    }
    snprintf(summary, nsummary, "picture %d frame %d (%s backgrounds): shown planes vs CPU T1 %d T2 %d, bands vs one worker T1 %d T2 %d, "
             "RBG0 dots shown %d CPU %d; CPU pictures %.0f ms, files %.0f ms%s", h->picture, h->frame, h->on_gpu ? "GPU" : "CPU",
             dp1.n, dp2.n, db1.n, db2.n, rbg_shown, rbg_cpu, (double)(t1 - t0) / 1000.0, (double)(host_time_us() - t1) / 1000.0,
             err ? ", SOME FILES FAILED" : "");
    return err ? -1 : 0;
}
