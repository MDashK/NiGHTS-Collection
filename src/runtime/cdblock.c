/* The CD block, emulated at the level of its commands, on the data tracks of the disc (data.img:
 * raw 2352-byte sectors) and its track table (toc.txt).
 *
 * As the chip: the drive reads sectors (at 2x, 300 a second) into a pool of 200 blocks; each sector
 * goes from the CD device connection through the filters (FAD range, subheader file / channel /
 * submode / coding conditions, true / false connections) into one of 24 partitions, from which the
 * host takes it through the data port (0x25818000) with Get Sector Data. The CD block's own ISO9660
 * file system (change / read directory, file info, read file), the TOC, status reports (also the
 * periodic ones), the interrupt flags (HIRQ) and authentication are modelled. Audio tracks: the drive
 * position and status follow a CD-DA play; the sound is played by the audio code (phase 4) through
 * cdb_cdda_*().
 */
#include <stdlib.h>
#include <string.h>

#include "saturn.h"
#include "game.h"

/* HIRQ bits */
enum { CMOK = 1, DRDY = 2, CSCT = 4, BFUL = 8, PEND = 0x10, DCHG = 0x20, ESEL = 0x40, EHST = 0x80,
       ECPY = 0x100, EFLS = 0x200, SCDQ = 0x400 };
/* drive status */
enum { ST_BUSY = 0, ST_PAUSE = 1, ST_STANDBY = 2, ST_PLAY = 3, ST_SEEK = 4, ST_SCAN = 5, ST_OPEN = 6,
       ST_NODISC = 7, ST_RETRY = 8, ST_ERROR = 9, ST_FATAL = 10, ST_PERI = 0x20, ST_TRNS = 0x40, ST_WAIT = 0x80,
       ST_REJECT = 0xFF };

#define NBLOCKS 200
#define NPART 24
#define NFILT 24
#define SECTOR 2352

typedef struct {
    uint8_t data[SECTOR];
    uint32_t fad;
    uint8_t fn, cn, sm, ci;       /* subheader: file number, channel, submode, coding */
    int size;                     /* user data size: 2048 or 2324 */
    int used;
} Block;

typedef struct {
    int blk[NBLOCKS];
    int n;
} Partition;

typedef struct {
    uint32_t fad, range;
    uint8_t mode, fn, cn, smmask, smval, cimask, cival;
    uint8_t ctrue, cfalse;
} Filter;

typedef struct { uint32_t fad, size; uint8_t gap, ugap, fnum, attr; char name[32]; } FileEntry;

static uint16_t cr[4], hirq, hirq_mask;
static Block blocks[NBLOCKS];
static Partition part[NPART];
static Filter filt[NFILT];
static uint8_t cd_conn = 0xFF, last_dest = 0xFF;
static int status = ST_PAUSE;
static uint32_t cur_fad = 150, play_start, play_end, play_repeat, play_count;
static int results_read = 1;              /* the host has read CR4 since the last command */
static int playing, play_audio;
static int get_len = 2048, put_len = 2048;
static uint32_t actual_size;
static int periodic_cycles;
static int sector_cycles;
static int seek_cycles;          /* the drive still seeking to the start of a data read (cd_seek) */

/* data transfer */
enum { TR_NONE, TR_TOC, TR_FINFO, TR_SECTOR };
static int tr_kind;
static uint8_t tr_buf[12 * 256 + 512];
static uint32_t tr_pos, tr_len, tr_count;        /* bytes */
static int tr_part, tr_sect_first, tr_sect_n, tr_sect_cur, tr_sect_off, tr_delete;

/* disc */
static FILE *img;
static uint32_t img_sectors;
typedef struct { int num, audio; uint32_t fad, sectors; } Track;
static Track tracks[100];
static int ntracks;
static uint32_t leadout;
static FileEntry dirent[260];
static int ndir;
static uint32_t dir_fid_offset;
static uint32_t cur_dir_fad, cur_dir_size;
static int auth_done;

/* ---- disc access ---------------------------------------------------------------------------- */
static int read_raw(uint32_t fad, uint8_t *out)
{
    if (!img || fad < 150) return 0;
    uint32_t lba = fad - 150;
    if (lba >= img_sectors) return 0;
    if (fseek(img, (long)lba * SECTOR, SEEK_SET) != 0) return 0;
    return fread(out, 1, SECTOR, img) == SECTOR;
}

static void read_user(uint32_t lba, uint8_t *out)
{
    uint8_t raw[SECTOR];
    memset(out, 0, 2048);
    if (!read_raw(lba + 150, raw)) return;
    memcpy(out, raw + (raw[15] == 2 ? 24 : 16), 2048);
}

static void load_dir(uint32_t lba, uint32_t size)
{
    uint8_t buf[2048];
    ndir = 0;
    cur_dir_fad = lba + 150;
    cur_dir_size = size;
    for (uint32_t s = 0; s < (size + 2047) / 2048 && ndir < 256; s++) {
        read_user(lba + s, buf);
        uint32_t i = 0;
        while (i < 2048 && ndir < 256) {
            uint8_t len = buf[i];
            if (!len) break;
            FileEntry *e = &dirent[ndir++];
            e->fad = (uint32_t)(buf[i + 2] | buf[i + 3] << 8 | buf[i + 4] << 16 | (uint32_t)buf[i + 5] << 24) + 150;
            e->size = (uint32_t)(buf[i + 10] | buf[i + 11] << 8 | buf[i + 12] << 16 | (uint32_t)buf[i + 13] << 24);
            e->attr = buf[i + 25];
            e->ugap = buf[i + 26];
            e->gap = buf[i + 27];
            uint8_t nl = buf[i + 32];
            memset(e->name, 0, sizeof e->name);
            memcpy(e->name, buf + i + 33, nl < 31 ? nl : 31);
            uint32_t xa = i + 33 + nl + ((nl & 1) ? 0 : 1);
            e->fnum = (xa + 14 <= i + len && buf[xa + 6] == 'X' && buf[xa + 7] == 'A') ? buf[xa + 8] : 0;
            /* the CD block's attribute byte: directory bit 1, plus the XA mode bits */
            if (xa + 14 <= i + len && buf[xa + 6] == 'X') {
                uint8_t xh = buf[xa + 4];
                e->attr = (uint8_t)((e->attr & 2) | ((xh & 0x08) ? 0x08 : 0) | ((xh & 0x10) ? 0x10 : 0) |
                                    ((xh & 0x20) ? 0x20 : 0) | ((xh & 0x40) ? 0x40 : 0) | ((xh & 0x80) ? 0x80 : 0));
            }
            i += len;
        }
    }
    LOGV("CD: directory at FAD %u: %d entries", cur_dir_fad, ndir);
}

static void load_root(void)
{
    uint8_t pvd[2048];
    read_user(16, pvd);
    uint32_t lba = (uint32_t)(pvd[156 + 2] | pvd[156 + 3] << 8 | pvd[156 + 4] << 16 | (uint32_t)pvd[156 + 5] << 24);
    uint32_t size = (uint32_t)(pvd[156 + 10] | pvd[156 + 11] << 8 | pvd[156 + 12] << 16 | (uint32_t)pvd[156 + 13] << 24);
    load_dir(lba, size);
    dir_fid_offset = 0;
}

int cdb_open(const char *data_img, const char *toc_path)
{
    img = fopen(data_img, "rb");
    if (!img) { rt_log("CD: %s missing", data_img); return 0; }
    fseek(img, 0, SEEK_END);
    img_sectors = (uint32_t)(ftell(img) / SECTOR);
    FILE *t = fopen(toc_path, "r");
    ntracks = 0;
    if (t) {
        char kind[16];
        int num;
        unsigned fad, n;
        char line[128];
        while (fgets(line, sizeof line, t)) {
            if (sscanf(line, "end %u", &fad) == 1) { leadout = fad; continue; }
            if (sscanf(line, "%d %15s %u %u", &num, kind, &fad, &n) == 4 && ntracks < 99) {
                tracks[ntracks].num = num;
                tracks[ntracks].audio = !strcmp(kind, "audio");
                tracks[ntracks].fad = fad;
                tracks[ntracks].sectors = n;
                ntracks++;
            }
        }
        fclose(t);
    } else {
        rt_log("CD: %s missing: no audio tracks, no music", toc_path);
    }
    load_root();
    LOGI("CD: %u data sectors, %d tracks, lead-out FAD %u, root %d entries", img_sectors, ntracks, leadout, ndir);
    return 1;
}

static const Track *track_at(uint32_t fad)
{
    const Track *r = NULL;
    for (int i = 0; i < ntracks; i++) if (fad >= tracks[i].fad) r = &tracks[i];
    return r;
}

/* ---- buffers -------------------------------------------------------------------------------- */
static int free_blocks(void)
{
    int n = 0;
    for (int i = 0; i < NBLOCKS; i++) n += !blocks[i].used;
    return n;
}

static int alloc_block(void)
{
    for (int i = 0; i < NBLOCKS; i++) if (!blocks[i].used) { blocks[i].used = 1; return i; }
    return -1;
}

static void part_clear(int p)
{
    for (int i = 0; i < part[p].n; i++) blocks[part[p].blk[i]].used = 0;
    part[p].n = 0;
}

static void part_delete(int p, int first, int n)
{
    Partition *pp = &part[p];
    if (first < 0 || first >= pp->n) return;
    if (n <= 0 || first + n > pp->n) n = pp->n - first;
    for (int i = 0; i < n; i++) blocks[pp->blk[first + i]].used = 0;
    memmove(pp->blk + first, pp->blk + first + n, sizeof(int) * (size_t)(pp->n - first - n));
    pp->n -= n;
}

static int filter_pass(const Filter *f, const Block *b)
{
    int ok = 1;
    if (f->mode & 0x40) ok = ok && b->fad >= f->fad && b->fad < f->fad + f->range;
    int sub = 1;
    if (f->mode & 1) sub = sub && b->fn == f->fn;
    if (f->mode & 2) sub = sub && b->cn == f->cn;
    if (f->mode & 4) sub = sub && (b->sm & f->smmask) == f->smval;
    if (f->mode & 8) sub = sub && (b->ci & f->cimask) == f->cival;
    if (f->mode & 0x10) sub = !sub;
    return ok && sub;
}

/* a sector from the drive goes through the filters */
static int deliver(uint32_t fad)
{
    if (cd_conn == 0xFF) return 1;
    int bi = alloc_block();
    if (bi < 0) { hirq |= BFUL; return 0; }
    Block *b = &blocks[bi];
    if (!read_raw(fad, b->data)) memset(b->data, 0, SECTOR);
    b->fad = fad;
    if (b->data[15] == 2) {
        b->fn = b->data[16]; b->cn = b->data[17]; b->sm = b->data[18]; b->ci = b->data[19];
        b->size = (b->sm & 0x20) ? 2324 : 2048;
    } else {
        b->fn = b->cn = b->sm = b->ci = 0;
        b->size = 2048;
    }
    int f = cd_conn;
    for (int guard = 0; guard < NFILT && f != 0xFF; guard++) {
        if (filter_pass(&filt[f], b)) {
            int p = filt[f].ctrue;
            if (p == 0xFF || p >= NPART) break;
            part[p].blk[part[p].n++] = bi;
            last_dest = (uint8_t)p;
            hirq |= CSCT;
            if (free_blocks() == 0) hirq |= BFUL;
            return 1;
        }
        f = filt[f].cfalse;
    }
    b->used = 0;                    /* rejected by every filter */
    LOGV("CD: sector %u (fn %u cn %u sm %02X) rejected by the filters", fad, b->fn, b->cn, b->sm);
    return 1;
}

/* A request for sectors that have not arrived yet: on the console the transfer waits for the drive
 * and goes on as the sectors come in. Here the drive reads them at once (while it is playing). */
static void ensure_sectors(int p, int need)
{
    for (int guard = 0; guard < NBLOCKS && part[p].n < need && playing && !play_audio; guard++) {
        if (cur_fad >= play_end) {
            playing = 0;
            status = ST_PAUSE;
            hirq |= PEND;
            break;
        }
        if (!deliver(cur_fad)) break;
        cur_fad++;
    }
}

/* ---- reports -------------------------------------------------------------------------------- */
static void report(int st)
{
    const Track *t = track_at(cur_fad);
    int tno = t ? t->num : 1;
    cr[0] = (uint16_t)((st & 0xFF) << 8 | (play_repeat & 0xF));
    cr[1] = (uint16_t)(((t && t->audio) ? 0x01 : 0x41) << 8 | tno);
    cr[2] = (uint16_t)(0x01 << 8 | ((cur_fad >> 16) & 0xFF));
    cr[3] = (uint16_t)(cur_fad & 0xFFFF);
}

static int cur_status(void) { return status | (tr_kind != TR_NONE ? ST_TRNS : 0); }

static void done(uint16_t flags) { hirq |= CMOK | flags; }

static uint32_t pos_to_fad(uint32_t pos)
{
    if (pos & 0x800000) return pos & 0x7FFFFF;
    int tno = (int)((pos >> 8) & 0xFF);
    for (int i = 0; i < ntracks; i++) if (tracks[i].num == tno) return tracks[i].fad;
    return cur_fad;
}

/* mode: the repeat count in bits 0-3; 0x7F in bits 0-6 keeps the current count. resume: go on from
 * the current position with the same start (the Play command's "no change" start position). */
/* cd_seek: a data read waits for the drive to get to its start, as the Saturn's does (the Vita's
 * cd_speed=1: test 11 asked for longer loadings, the stage card showing for ~1 s against the
 * Saturn's ~4.5 s; Spring Valley's load is 11 reads, 5 of them far from the one before). Where the
 * head is (the read before ended there): about half a revolution at 2x to find the sector again,
 * 100 ms; else 250 ms plus 6 ms per thousand sectors of distance, at most 900 ms (Spring Valley:
 * +2.5 s; the Saturn's load stays longer, its CPU decompressing the stage more slowly). */
int cd_seek;
int cd_audio_seek;               /* ms of silence before an audio track starts (the Vita: 500; about the Saturn's drive) */
static int seek_time(uint32_t from, uint32_t to)
{
    uint32_t d = to > from ? to - from : from - to;
    double s = d <= 2 ? 0.100 : 0.250 + 0.000006 * d;
    if (s > 0.900) s = 0.900;
    return (int)((double)game_cpu_hz() * s);
}

static void start_play(uint32_t start, uint32_t end_or_len, int len_mode, uint32_t mode, int resume)
{
    uint32_t head = cur_fad;
    if (!resume) play_start = start;
    play_end = len_mode ? start + end_or_len : end_or_len;
    if (play_end <= start) play_end = leadout;
    cur_fad = start;
    if ((mode & 0x7F) != 0x7F) {
        play_repeat = mode & 0xF;
        play_count = 0;
    }
    playing = 1;
    status = ST_PLAY;
    const Track *t = track_at(start);
    play_audio = t && t->audio;
    seek_cycles = 0;
    if (cd_seek && !play_audio && !resume) {
        seek_cycles = seek_time(head, start);
        sector_cycles = 0;
        status = ST_SEEK;
    }
    if (play_audio) {
        /* the repeats, played by cdda.c without a gap (the loop below only moves cur_fad back):
         * from play_start to play_end when it lies inside the track, else to the track's end */
        uint32_t tend = t->fad + t->sectors;
        uint32_t lend = play_end > play_start && play_end < tend ? (play_end - t->fad) * 588u : 0u;
        uint32_t lstart = (start - t->fad) * 588u;
        int repeats = 0;
        if (play_repeat && play_start >= t->fad && play_start < tend) {
            lstart = (play_start - t->fad) * 588u;
            repeats = play_repeat == 0xF ? -1 : (int)play_repeat;
        } else {
            lend = 0;
        }
        /* t43: the drive's seek (cd_audio_seek). The games send two plays in a row when the music
         * changes (test 40's log: track 21 twice, track 3 then 18): on the Saturn the first is never
         * heard, the drive being still on its way; here a moment of it was */
        int hold = cd_audio_seek > 0 && !resume;
        cdda_play(t->num, start - t->fad, lstart, lend, repeats, hold);
        if (hold) {
            seek_cycles = (int)((double)game_cpu_hz() * cd_audio_seek / 1000.0);
            sector_cycles = 0;
            status = ST_SEEK;
        }
    } else {
        cdda_stop();
    }
    LOGV("CD: play FAD %u..%u%s", play_start, play_end, play_audio ? " (audio)" : "");
    if (log_level >= 2 && cd_conn != 0xFF) {
        int f = cd_conn;
        for (int g = 0; g < 4 && f != 0xFF && f < NFILT; g++) {
            const Filter *fl = &filt[f];
            rt_log("CD:   filter %d mode %02X fad %u+%u fn %u cn %u sm %02X/%02X ci %02X/%02X -> true %d false %d", f, fl->mode,
                   fl->fad, fl->range, fl->fn, fl->cn, fl->smmask, fl->smval, fl->cimask, fl->cival, fl->ctrue, fl->cfalse);
            f = fl->cfalse;
        }
    }
}

/* ---- data transfer -------------------------------------------------------------------------- */
static void setup_bytes(int kind, uint32_t len)
{
    tr_kind = kind;
    tr_pos = 0;
    tr_len = len;
    tr_count = 0;
    hirq |= DRDY;
}

static void put_finfo(uint8_t *p, const FileEntry *e)
{
    wbe32(p, e->fad);
    wbe32(p + 4, e->size);
    p[8] = e->ugap;
    p[9] = e->gap;
    p[10] = e->fnum;
    p[11] = e->attr;
}

/* the sector being transferred: its bytes (get_len of them from the start the mode gives) and how
 * many, or NULL when the transfer has no sector left */
static const uint8_t *sector_data(int *len_out)
{
    Partition *pp = &part[tr_part];
    if (tr_sect_cur >= tr_sect_n || tr_sect_first + tr_sect_cur >= pp->n) return NULL;
    Block *b = &blocks[pp->blk[tr_sect_first + tr_sect_cur]];
    int len = get_len, start;
    if (len == 2048) { start = b->data[15] == 2 ? 24 : 16; len = b->size; }
    else if (len == 2336) start = 16;
    else if (len == 2340) start = 12;
    else start = 0;
    *len_out = len;
    return b->data + start;
}

static uint32_t sector_byte(void)
{
    for (;;) {
        int len;
        const uint8_t *p = sector_data(&len);
        if (!p) return 0;
        if (tr_sect_off < len) return p[tr_sect_off++];
        tr_sect_off = 0;
        tr_sect_cur++;
    }
}

static uint32_t transfer16(void)
{
    uint32_t v;
    if (tr_kind == TR_SECTOR) {
        int len;
        const uint8_t *p = sector_data(&len);
        if (p && tr_sect_off + 2 <= len) {             /* both bytes in this sector: sector_byte twice */
            v = (uint32_t)(p[tr_sect_off] << 8 | p[tr_sect_off + 1]);
            tr_sect_off += 2;
        } else {
            v = sector_byte() << 8;
            v |= sector_byte();
        }
    } else if (tr_kind != TR_NONE && tr_pos + 1 < tr_len) {
        v = (uint32_t)(tr_buf[tr_pos] << 8 | tr_buf[tr_pos + 1]);
        tr_pos += 2;
    } else {
        v = 0;
    }
    tr_count += 2;
    return v;
}

static void end_transfer(void)
{
    if (tr_kind == TR_SECTOR && tr_delete) {
        int n = tr_sect_n;
        part_delete(tr_part, tr_sect_first, n);
    }
    tr_kind = TR_NONE;
}

/* ---- commands ------------------------------------------------------------------------------- */
static void command(void)
{
    int cmd = cr[0] >> 8;
    uint32_t p1 = (uint32_t)(cr[0] & 0xFF) << 16 | cr[1];       /* 24-bit parameter in CR1 low + CR2 */
    uint32_t p2 = (uint32_t)(cr[2] & 0xFF) << 16 | cr[3];       /* in CR3 low + CR4 */
    int fsel = cr[2] >> 8;
    LOGV("CD cmd %02X: %04X %04X %04X %04X", cmd, cr[0], cr[1], cr[2], cr[3]);
    switch (cmd) {
    case 0x00:                                                   /* get status */
        report(cur_status());
        done(0);
        break;
    case 0x01:                                                   /* get hardware info */
        cr[0] = (uint16_t)(cur_status() << 8);
        cr[1] = 0x0201;
        cr[2] = 0x0000;
        cr[3] = 0x0400;
        done(0);
        break;
    case 0x02: {                                                 /* get TOC */
        memset(tr_buf, 0xFF, 102 * 4);
        for (int i = 0; i < ntracks; i++) {
            uint8_t ctl = tracks[i].audio ? 0x01 : 0x41;
            wbe32(tr_buf + (tracks[i].num - 1) * 4, (uint32_t)ctl << 24 | tracks[i].fad);
        }
        if (ntracks) {
            wbe32(tr_buf + 99 * 4, (uint32_t)(tracks[0].audio ? 0x01 : 0x41) << 24 | (uint32_t)tracks[0].num << 16);
            wbe32(tr_buf + 100 * 4, (uint32_t)(tracks[ntracks - 1].audio ? 0x01 : 0x41) << 24 | (uint32_t)tracks[ntracks - 1].num << 16);
            wbe32(tr_buf + 101 * 4, 0x01000000u | leadout);
        }
        setup_bytes(TR_TOC, 102 * 4);
        cr[0] = (uint16_t)(cur_status() << 8);
        cr[1] = 0xCC;
        cr[2] = cr[3] = 0;
        done(DRDY);
        break;
    }
    case 0x03: {                                                 /* get session info */
        int sess = cr[0] & 0xFF;
        cr[0] = (uint16_t)(cur_status() << 8);
        cr[1] = 0;
        if (sess == 0) { cr[2] = (uint16_t)(0x0100 | ((leadout >> 16) & 0xFF)); cr[3] = (uint16_t)leadout; }   /* 1 session, its end */
        else { cr[2] = 0x0100; cr[3] = 0; }                                                                      /* session 1 starts at 0 */
        done(0);
        break;
    }
    case 0x04:                                                   /* initialize CD system */
        if (cr[0] & 1) {                                         /* soft reset */
            for (int i = 0; i < NPART; i++) part_clear(i);
            for (int i = 0; i < NFILT; i++) { memset(&filt[i], 0, sizeof filt[i]); filt[i].ctrue = (uint8_t)i; filt[i].cfalse = 0xFF; }
            cd_conn = 0xFF;
        }
        playing = 0;
        cdda_stop();
        status = ST_PAUSE;
        report(cur_status());
        done(ESEL | EHST | ECPY | EFLS);
        break;
    case 0x05:                                                   /* open tray */
        report(cur_status());
        done(0);
        break;
    case 0x06:                                                   /* end data transfer */
        cr[0] = (uint16_t)(cur_status() << 8 | (tr_kind != TR_NONE || tr_count ? (tr_count / 2 >> 16) & 0xFF : 0xFF));
        cr[1] = (uint16_t)(tr_count / 2);
        cr[2] = cr[3] = 0;
        if (tr_kind == TR_NONE && !tr_count) cr[1] = 0xFFFF;
        end_transfer();
        tr_count = 0;
        done(EHST);
        break;
    case 0x10: {                                                 /* play disc */
        uint32_t start = p1, end = p2, mode = cr[2] >> 8;
        int resume = start == 0xFFFFFF;                          /* 0xFFFFFF: no change */
        uint32_t s = resume ? cur_fad : pos_to_fad(start);
        if (end == 0xFFFFFF) start_play(s, play_end > s ? play_end : leadout, 0, mode, resume);
        else if (end & 0x800000) start_play(s, end & 0x7FFFF, 1, mode, resume);
        else if (end == 0) start_play(s, leadout, 0, mode, resume);
        else {                                                   /* track / index end */
            int tno = (int)((end >> 8) & 0xFF);
            uint32_t e = leadout;
            for (int i = 0; i < ntracks; i++) if (tracks[i].num == tno) e = tracks[i].fad + tracks[i].sectors;
            start_play(s, e, 0, mode, resume);
        }
        report(cur_status());
        done(0);
        break;
    }
    case 0x11:                                                   /* seek */
        playing = 0;
        cdda_stop();
        if (p1 == 0xFFFFFF) status = ST_PAUSE;
        else if (p1 == 0) { status = ST_STANDBY; }
        else { cur_fad = pos_to_fad(p1); status = ST_PAUSE; }
        report(cur_status());
        done(0);
        break;
    case 0x20:                                                   /* get subcode */
        cr[0] = (uint16_t)(cur_status() << 8);
        cr[1] = 5;
        cr[2] = cr[3] = 0;
        memset(tr_buf, 0, 10);
        setup_bytes(TR_TOC, 10);
        done(DRDY);
        break;
    case 0x30:                                                   /* set CD device connection */
        cd_conn = (uint8_t)fsel;
        report(cur_status());
        done(ESEL);
        break;
    case 0x31:
        cr[0] = (uint16_t)(cur_status() << 8); cr[1] = 0; cr[2] = (uint16_t)(cd_conn << 8); cr[3] = 0;
        done(0);
        break;
    case 0x32:
        cr[0] = (uint16_t)(cur_status() << 8); cr[1] = 0; cr[2] = (uint16_t)(last_dest << 8); cr[3] = 0;
        done(0);
        break;
    case 0x40:                                                   /* set filter range */
        filt[fsel % NFILT].fad = p1;
        filt[fsel % NFILT].range = p2;
        report(cur_status());
        done(ESEL);
        break;
    case 0x41:
        cr[0] = (uint16_t)(cur_status() << 8 | ((filt[fsel % NFILT].fad >> 16) & 0xFF));
        cr[1] = (uint16_t)filt[fsel % NFILT].fad;
        cr[2] = (uint16_t)((filt[fsel % NFILT].range >> 16) & 0xFF);
        cr[3] = (uint16_t)filt[fsel % NFILT].range;
        done(0);
        break;
    case 0x42: {                                                 /* set filter subheader conditions */
        Filter *f = &filt[fsel % NFILT];
        f->cn = (uint8_t)cr[0];
        f->smmask = (uint8_t)(cr[1] >> 8);
        f->cimask = (uint8_t)cr[1];
        f->fn = (uint8_t)cr[2];
        f->smval = (uint8_t)(cr[3] >> 8);
        f->cival = (uint8_t)cr[3];
        report(cur_status());
        done(ESEL);
        break;
    }
    case 0x43: {
        Filter *f = &filt[fsel % NFILT];
        cr[0] = (uint16_t)(cur_status() << 8 | f->cn);
        cr[1] = (uint16_t)(f->smmask << 8 | f->cimask);
        cr[2] = f->fn;
        cr[3] = (uint16_t)(f->smval << 8 | f->cival);
        done(0);
        break;
    }
    case 0x44: {                                                 /* set filter mode */
        Filter *f = &filt[fsel % NFILT];
        uint8_t m = (uint8_t)cr[0];
        if (m & 0x80) { f->mode = 0; f->fad = f->range = 0; f->fn = f->cn = f->smmask = f->smval = f->cimask = f->cival = 0; }
        else f->mode = m;
        report(cur_status());
        done(ESEL);
        break;
    }
    case 0x45:
        cr[0] = (uint16_t)(cur_status() << 8 | filt[fsel % NFILT].mode); cr[1] = 0; cr[2] = 0; cr[3] = 0;
        done(0);
        break;
    case 0x46: {                                                 /* set filter connection */
        Filter *f = &filt[fsel % NFILT];
        if (cr[0] & 1) f->ctrue = (uint8_t)(cr[1] >> 8);
        if (cr[0] & 2) f->cfalse = (uint8_t)cr[1];
        report(cur_status());
        done(ESEL);
        break;
    }
    case 0x47: {
        Filter *f = &filt[fsel % NFILT];
        cr[0] = (uint16_t)(cur_status() << 8); cr[1] = (uint16_t)(f->ctrue << 8 | f->cfalse); cr[2] = cr[3] = 0;
        done(0);
        break;
    }
    case 0x48: {                                                 /* reset selector */
        int flags = cr[0] & 0xFF;
        if (flags == 0) {
            if (fsel < NPART) part_clear(fsel);
        } else {
            if (flags & 4) for (int i = 0; i < NPART; i++) part_clear(i);
            for (int i = 0; i < NFILT; i++) {
                if (flags & 8) filt[i].ctrue = (uint8_t)i;           /* true connections */
                if (flags & 0x10) filt[i].cfalse = 0xFF;             /* false connections */
                if (flags & 0x20) { filt[i].mode = 0; filt[i].fad = filt[i].range = 0; }
                if (flags & 0x40) { filt[i].fn = filt[i].cn = filt[i].smmask = filt[i].smval = filt[i].cimask = filt[i].cival = 0; }
            }
            if (flags & 0x80) cd_conn = 0xFF;
        }
        report(cur_status());
        done(ESEL);
        break;
    }
    case 0x50:                                                   /* get buffer size */
        cr[0] = (uint16_t)(cur_status() << 8);
        cr[1] = (uint16_t)free_blocks();
        cr[2] = (uint16_t)(NFILT << 8);
        cr[3] = NBLOCKS;
        done(0);
        break;
    case 0x51:                                                   /* get sector number */
        cr[0] = (uint16_t)(cur_status() << 8); cr[1] = 0; cr[2] = 0;
        cr[3] = (uint16_t)(fsel < NPART ? part[fsel].n : 0);
        LOGV("CD: partition %d holds %d (free %d, fad %u, status %d)", fsel, cr[3], free_blocks(), cur_fad, status);
        done(0);
        break;
    case 0x52: {                                                 /* calculate actual size */
        int first = cr[1], n = cr[3];
        actual_size = 0;
        if (fsel < NPART && first != 0xFFFF && n != 0xFFFF) ensure_sectors(fsel, first + n);
        if (fsel < NPART) {
            if (first == 0xFFFF) first = 0;
            if (n == 0xFFFF) n = part[fsel].n - first;
            for (int i = first; i < first + n && i < part[fsel].n; i++)
                actual_size += (uint32_t)(get_len == 2048 ? blocks[part[fsel].blk[i]].size : get_len) / 2;
        }
        report(cur_status());
        done(ESEL);
        break;
    }
    case 0x53:                                                   /* get actual size */
        cr[0] = (uint16_t)(cur_status() << 8 | ((actual_size >> 16) & 0xFF));
        cr[1] = (uint16_t)actual_size;
        cr[2] = cr[3] = 0;
        done(0);
        break;
    case 0x54: {                                                 /* get sector info */
        int s = cr[1];
        if (fsel < NPART && s < part[fsel].n) {
            Block *b = &blocks[part[fsel].blk[s]];
            cr[0] = (uint16_t)(cur_status() << 8 | ((b->fad >> 16) & 0xFF));
            cr[1] = (uint16_t)b->fad;
            cr[2] = (uint16_t)(b->fn << 8 | b->cn);
            cr[3] = (uint16_t)(b->sm << 8 | b->ci);
        } else {
            cr[0] = (uint16_t)(ST_REJECT << 8);
        }
        done(0);
        break;
    }
    case 0x60:                                                   /* set sector length */
    {
        static const int lens[4] = {2048, 2336, 2340, 2352};
        if ((cr[0] & 0xFF) != 0xFF) get_len = lens[cr[0] & 3];
        if ((cr[1] >> 8) != 0xFF) put_len = lens[(cr[1] >> 8) & 3];
        report(cur_status());
        done(ESEL);
        break;
    }
    case 0x61: case 0x63: {                                      /* get (then delete) sector data */
        int first = cr[1], n = cr[3];
        if (fsel >= NPART) { cr[0] = (uint16_t)(ST_REJECT << 8); done(0); break; }
        if (first != 0xFFFF && n != 0xFFFF) ensure_sectors(fsel, first + n);
        if (first == 0xFFFF) first = part[fsel].n - 1;
        if (n == 0xFFFF) n = part[fsel].n - first;
        tr_kind = TR_SECTOR;
        tr_part = fsel;
        tr_sect_first = first;
        tr_sect_n = n;
        tr_sect_cur = 0;
        tr_sect_off = 0;
        tr_delete = cmd == 0x63;
        tr_count = 0;
        report(cur_status());
        done(DRDY | EHST);
        break;
    }
    case 0x62: {                                                 /* delete sector data */
        int first = cr[1], n = cr[3];
        if (fsel < NPART) {
            if (first == 0xFFFF) first = part[fsel].n - 1;
            if (n == 0xFFFF) n = part[fsel].n - first;
            part_delete(fsel, first, n);
        }
        report(cur_status());
        done(EHST);
        break;
    }
    case 0x67:                                                   /* get copy error */
        cr[0] = (uint16_t)(cur_status() << 8); cr[1] = cr[2] = cr[3] = 0;
        done(0);
        break;
    case 0x70: {                                                 /* change directory */
        uint32_t fid = p2;
        if (fid == 0xFFFFFF) load_root();
        else {
            int i = (int)(fid - dir_fid_offset);
            if (i >= 0 && i < ndir && (dirent[i].attr & 2)) {
                if (i == 0) { /* current */ }
                else load_dir(dirent[i].fad - 150, dirent[i].size);
                dir_fid_offset = 0;
            }
        }
        report(cur_status());
        done(EFLS);
        break;
    }
    case 0x71: {                                                 /* read directory (from file id) */
        uint32_t fid = p2;
        dir_fid_offset = fid >= 2 ? fid - 2 : 0;
        dir_fid_offset = 0;
        report(cur_status());
        done(EFLS);
        break;
    }
    case 0x72:                                                   /* get file system scope */
        cr[0] = (uint16_t)(cur_status() << 8);
        cr[1] = (uint16_t)(ndir > 2 ? ndir - 2 : 0);
        cr[2] = 0x0100;                                          /* end of directory */
        cr[3] = 0x0002;                                          /* first file id */
        done(EFLS);
        break;
    case 0x73: {                                                 /* get file info */
        uint32_t fid = p2;
        if (fid == 0xFFFFFF) {
            int n = ndir > 2 ? ndir - 2 : 0;
            if (n > 254) n = 254;
            for (int i = 0; i < n; i++) put_finfo(tr_buf + i * 12, &dirent[i + 2]);
            setup_bytes(TR_FINFO, (uint32_t)n * 12);
            cr[1] = (uint16_t)(n * 6);
        } else {
            int i = (int)(fid - dir_fid_offset);
            if (i < 0 || i >= ndir) i = 0;
            put_finfo(tr_buf, &dirent[i]);
            setup_bytes(TR_FINFO, 12);
            cr[1] = 6;
        }
        cr[0] = (uint16_t)(cur_status() << 8);
        cr[2] = cr[3] = 0;
        done(DRDY);
        break;
    }
    case 0x74: {                                                 /* read file */
        uint32_t fid = p2, off = p1;
        int i = (int)(fid - dir_fid_offset);
        if (i >= 0 && i < ndir) {
            cd_conn = (uint8_t)fsel;
            filt[fsel % NFILT].mode = 0x40;
            filt[fsel % NFILT].fad = dirent[i].fad + off;
            filt[fsel % NFILT].range = (dirent[i].size + 2047) / 2048 - off;
            start_play(dirent[i].fad + off, (dirent[i].size + 2047) / 2048 - off, 1, 0, 0);
            LOGV("CD: read file %s (%u bytes) into filter %d", dirent[i].name, dirent[i].size, fsel);
        }
        report(cur_status());
        done(0);
        break;
    }
    case 0x75:                                                   /* abort file */
        playing = 0;
        cdda_stop();
        status = ST_PAUSE;
        report(cur_status());
        done(EFLS);
        break;
    case 0xE0:                                                   /* authenticate device */
        auth_done = 1;
        report(cur_status());
        done(EFLS | CSCT);
        break;
    case 0xE1:                                                   /* get device authentication status */
        cr[0] = (uint16_t)(cur_status() << 8);
        cr[1] = (uint16_t)((cr[1] & 0xFF) ? 2 : 4);              /* 4: Saturn disc */
        cr[2] = cr[3] = 0;
        done(0);
        break;
    default:
        rt_log("CD: command %02X not handled (%04X %04X %04X %04X)", cmd, cr[0], cr[1], cr[2], cr[3]);
        report(cur_status());
        done(0);
    }
}

/* ---- registers ------------------------------------------------------------------------------ */
void cdb_reset(void)
{
    memset(blocks, 0, sizeof blocks);
    memset(part, 0, sizeof part);
    for (int i = 0; i < NFILT; i++) { memset(&filt[i], 0, sizeof filt[i]); filt[i].ctrue = (uint8_t)i; filt[i].cfalse = 0xFF; }
    cd_conn = 0xFF;
    status = ST_PAUSE;
    cur_fad = 150;
    playing = 0;
    tr_kind = TR_NONE;
    hirq = CMOK | ESEL | EHST | ECPY | EFLS;
    hirq_mask = 0;
    results_read = 1;
    report(status);
}

int cdb_data_port(uint32_t a) { return (a >= 0x10000 && a < 0x20000) || (a & 0xFFFFC) == 0x98000; }

/* n bytes (n even) read from the data port into dst, as n / 2 16-bit reads would (SCU DMA, scu.c) */
void cdb_read_data(uint8_t *dst, uint32_t n)
{
    for (uint32_t i = 0; i + 1 < n; i += 2) {
        uint32_t v = transfer16();
        dst[i] = (uint8_t)(v >> 8);
        dst[i + 1] = (uint8_t)v;
    }
}

uint32_t cdb_read(uint32_t a, int size)
{
    if (cdb_data_port(a)) {                                            /* data port (0x25818000 / 0x25898000) */
        if (size == 4) { uint32_t hi = transfer16(); return hi << 16 | transfer16(); }
        return transfer16();
    }
    switch (a & 0xFFFFC) {
    case 0x90008: return hirq;
    case 0x9000C: return hirq_mask;
    case 0x90018: return cr[0];
    case 0x9001C: return cr[1];
    case 0x90020: return cr[2];
    case 0x90024: results_read = 1; return cr[3];
    }
    rt_unknown("cdblock", 0x25800000u + a, 0, size, 0);
    return 0;
}

void cdb_write(uint32_t a, uint32_t v, int size)
{
    switch (a & 0xFFFFC) {
    case 0x90008: hirq &= (uint16_t)v; return;
    case 0x9000C: hirq_mask = (uint16_t)v; return;
    case 0x90018: cr[0] = (uint16_t)v; hirq &= (uint16_t)~CMOK; return;
    case 0x9001C: cr[1] = (uint16_t)v; return;
    case 0x90020: cr[2] = (uint16_t)v; return;
    case 0x90024: cr[3] = (uint16_t)v; results_read = 0; command(); return;
    }
    rt_unknown("cdblock", 0x25800000u + a, v, size, 1);
}

/* ---- the drive ------------------------------------------------------------------------------ */
int cd_sectors_per_second = 300;

void cdb_tick(int cycles)
{
    /* periodic status report while no command is pending */
    periodic_cycles += cycles;
    if (periodic_cycles >= game_cpu_hz() / 75) {     /* every 1/75 s, whatever the commands do */
        periodic_cycles = 0;
        /* not before the answer to the last command has been read (CR4 is read last) */
        if ((hirq & CMOK) && results_read) report(cur_status() | ST_PERI);
        hirq |= SCDQ;
    }
    if (!playing) return;
    if (seek_cycles > 0) {
        seek_cycles -= cycles;
        if (seek_cycles > 0) return;
        status = ST_PLAY;
        if (play_audio) cdda_go();
    }
    sector_cycles += cycles;
    int per = game_cpu_hz() / (play_audio ? 75 : cd_sectors_per_second);
    while (sector_cycles >= per && playing) {
        sector_cycles -= per;
        if (cur_fad >= play_end) {
            if (play_audio && play_repeat && (play_repeat == 0xF || play_count < play_repeat)) {
                /* the audio repeats by itself (cdda_loop, set at the start of the play): only the
                 * drive's position goes back */
                play_count++;
                cur_fad = play_start;
                continue;
            }
            playing = 0;
            if (play_audio) cdda_stop();
            status = ST_PAUSE;
            hirq |= PEND;
            break;
        }
        if (!play_audio) {
            if (!deliver(cur_fad)) break;                        /* buffer full: wait */
        }
        cur_fad++;
    }
}

/* for the audio code: the CD-DA position (0 when not playing audio) */
uint32_t cdb_cdda_fad(void) { return playing && play_audio ? cur_fad : 0; }

/* development: the drive position, high bit set while reading */
uint32_t cdb_debug_fad(void) { return cur_fad | (playing ? 0x80000000u : 0); }
