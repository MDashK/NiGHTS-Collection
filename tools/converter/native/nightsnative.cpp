// nightsnative.dll - the converter's native part (NightsConv.exe calls it, Native.cs):
//  - nc_ogg_*:  CD audio to OGG Vorbis, with the reference encoder (libvorbis)
//  - nc_sound:  one sound of the game, played by the game's own sound driver (SDDRVS.TSK, 68000 code)
//               on this port's sound chip (src/audio/scsp.cpp) and 68000 (Musashi): the launcher's
//               cursor and select sounds come from the user's disc this way, nothing of them is here
//
// Built by build.cmd (Visual Studio, x64).
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>

#include <vorbis/codec.h>
#include <vorbis/vorbisenc.h>

#include "scsp.h"

extern "C" {
#include "m68k.h"
}

#define NC_API extern "C" __declspec(dllexport)

// ---- OGG Vorbis ------------------------------------------------------------------------------
struct NcOgg {
    FILE *f = nullptr;
    vorbis_info vi;
    vorbis_comment vc;
    vorbis_dsp_state vd;
    vorbis_block vb;
    ogg_stream_state os;
    bool failed = false;
};

static void write_page(NcOgg *o, const ogg_page &p) {
    if (fwrite(p.header, 1, (size_t)p.header_len, o->f) != (size_t)p.header_len ||
        fwrite(p.body, 1, (size_t)p.body_len, o->f) != (size_t)p.body_len)
        o->failed = true;
}

static void write_blocks(NcOgg *o) {
    ogg_packet op;
    ogg_page og;
    while (vorbis_analysis_blockout(&o->vd, &o->vb) == 1) {
        vorbis_analysis(&o->vb, nullptr);
        vorbis_bitrate_addblock(&o->vb);
        while (vorbis_bitrate_flushpacket(&o->vd, &op)) {
            ogg_stream_packetin(&o->os, &op);
            while (ogg_stream_pageout(&o->os, &og)) write_page(o, og);
        }
    }
}

// 16-bit stereo at rate; quality 0.5 = ffmpeg's -q:a 5 (what the port was tested with)
NC_API NcOgg *nc_ogg_open(const wchar_t *path, int rate, float quality, int serial) {
    auto o = std::make_unique<NcOgg>();
    vorbis_info_init(&o->vi);
    if (vorbis_encode_init_vbr(&o->vi, 2, rate, quality)) {
        vorbis_info_clear(&o->vi);
        return nullptr;
    }
    if (_wfopen_s(&o->f, path, L"wb") || !o->f) {
        vorbis_info_clear(&o->vi);
        return nullptr;
    }
    vorbis_comment_init(&o->vc);
    vorbis_analysis_init(&o->vd, &o->vi);
    vorbis_block_init(&o->vd, &o->vb);
    ogg_stream_init(&o->os, serial);
    ogg_packet h, hc, hb;
    vorbis_analysis_headerout(&o->vd, &o->vc, &h, &hc, &hb);
    ogg_stream_packetin(&o->os, &h);
    ogg_stream_packetin(&o->os, &hc);
    ogg_stream_packetin(&o->os, &hb);
    ogg_page og;
    while (ogg_stream_flush(&o->os, &og)) write_page(o.get(), og);   // the audio starts on a page of its own
    return o.release();
}

NC_API int nc_ogg_write(NcOgg *o, const int16_t *pcm, int frames) {
    while (frames > 0 && !o->failed) {
        int n = frames > 1024 ? 1024 : frames;
        float **b = vorbis_analysis_buffer(&o->vd, n);
        for (int i = 0; i < n; i++) {
            b[0][i] = pcm[2 * i] / 32768.0f;
            b[1][i] = pcm[2 * i + 1] / 32768.0f;
        }
        vorbis_analysis_wrote(&o->vd, n);
        write_blocks(o);
        pcm += 2 * n;
        frames -= n;
    }
    return o->failed ? 0 : 1;
}

// finish != 0: the end of the stream is written (the file then has exactly the frames given to
// nc_ogg_write). Returns 1 when everything reached the file
NC_API int nc_ogg_close(NcOgg *o, int finish) {
    if (finish) {
        vorbis_analysis_wrote(&o->vd, 0);
        write_blocks(o);
        ogg_page og;
        while (ogg_stream_flush(&o->os, &og)) write_page(o, og);
    }
    if (fclose(o->f)) o->failed = true;
    int ok = !o->failed;
    ogg_stream_clear(&o->os);
    vorbis_block_clear(&o->vb);
    vorbis_dsp_clear(&o->vd);
    vorbis_comment_clear(&o->vc);
    vorbis_info_clear(&o->vi);
    delete o;
    return ok;
}

// ---- a sound of the game ---------------------------------------------------------------------
// The 68000's map as in the port (src/audio/snd_saturn.cpp): sound RAM, then the SCSP's registers.
static const unsigned RAM_SIZE = 0x80000;
static uint8_t *g_ram;
static Scsp *g_scsp;

extern "C" {
int snd_int_ack(int) { return M68K_INT_ACK_AUTOVECTOR; }
unsigned int m68k_read_memory_8(unsigned int a) {
    a &= 0xFFFFFF;
    if (a < 0x100000) return g_ram[a & (RAM_SIZE - 1)];
    return a < 0x100EE4 ? g_scsp->read8(a & 0xFFFF) : 0;
}
unsigned int m68k_read_memory_16(unsigned int a) {
    a &= 0xFFFFFF;
    if (a < 0x100000) {
        const uint8_t *p = g_ram + (a & (RAM_SIZE - 2));
        return (unsigned)(p[0] << 8 | p[1]);
    }
    if (a >= 0x100EE4) return 0;
    unsigned v = g_scsp->read16(a & 0xFFFE);
    m68k_set_irq((unsigned)g_scsp->irq_level());
    return v;
}
unsigned int m68k_read_memory_32(unsigned int a) { return m68k_read_memory_16(a) << 16 | m68k_read_memory_16(a + 2); }
unsigned int m68k_read_disassembler_8(unsigned int a) { return m68k_read_memory_8(a); }
unsigned int m68k_read_disassembler_16(unsigned int a) { return m68k_read_memory_16(a); }
unsigned int m68k_read_disassembler_32(unsigned int a) { return m68k_read_memory_32(a); }
void m68k_write_memory_8(unsigned int a, unsigned int v) {
    a &= 0xFFFFFF;
    if (a < 0x100000) g_ram[a & (RAM_SIZE - 1)] = (uint8_t)v;
    else if (a < 0x100EE4) { g_scsp->write8(a & 0xFFFF, (uint8_t)v); m68k_set_irq((unsigned)g_scsp->irq_level()); }
}
void m68k_write_memory_16(unsigned int a, unsigned int v) {
    a &= 0xFFFFFF;
    if (a < 0x100000) {
        uint8_t *p = g_ram + (a & (RAM_SIZE - 2));
        p[0] = (uint8_t)(v >> 8);
        p[1] = (uint8_t)v;
    } else if (a < 0x100EE4) {
        g_scsp->write16(a & 0xFFFE, (uint16_t)v);
        m68k_set_irq((unsigned)g_scsp->irq_level());
    }
}
void m68k_write_memory_32(unsigned int a, unsigned int v) {
    m68k_write_memory_16(a, v >> 16);
    m68k_write_memory_16(a + 2, v & 0xFFFF);
}
}

static int g_over;
static void run_sound(int n, int16_t *out) {      // out: null to throw the samples away
    for (int i = 0; i < n; i++) {
        float l, r;
        g_scsp->render(l, r);
        if (out) {
            int il = (int)l, ir = (int)r;
            out[2 * i] = (int16_t)(il > 32767 ? 32767 : il < -32768 ? -32768 : il);
            out[2 * i + 1] = (int16_t)(ir > 32767 ? 32767 : ir < -32768 ? -32768 : ir);
        }
        g_scsp->tick_timers();
        m68k_set_irq((unsigned)g_scsp->irq_level());
        int budget = 256 - g_over;                // 11.2896 MHz / 44.1 kHz
        g_over = budget > 0 ? m68k_execute(budget) - budget : -budget;
    }
}

// The driver's command interface: eight blocks of 16 bytes at 0x700, taken when the first byte is
// not 0. Returns whether the driver took it.
static bool command(int b0, int b2, int b3, int b4) {
    uint8_t *q = g_ram + 0x700;
    memset(q, 0, 16);
    q[2] = (uint8_t)b2;
    q[3] = (uint8_t)b3;
    q[4] = (uint8_t)b4;
    q[0] = (uint8_t)b0;
    for (int i = 0; i < 4410 && q[0]; i++) run_sound(1, nullptr);
    return !q[0];
}

// Sound `number` of sequence bank `seq_bank`, frames stereo frames of it from the moment the driver
// has the command. driver: SDDRVS.TSK; bank: the sound file, unpacked (it begins with the driver's
// area map and goes to 0xA000 of the sound RAM, the map also to 0x500, as the game does it).
// Not for two threads at once. Returns 1, or 0 when the driver does not answer.
NC_API int nc_sound(const uint8_t *driver, int driver_len, const uint8_t *bank, int bank_len, int seq_bank, int number,
                    int16_t *out, int frames) {
    if (driver_len <= 0 || driver_len > 0xA000 || bank_len < 0x1000 || bank_len > (int)RAM_SIZE - 0xA000) return 0;
    auto ram = std::make_unique<uint8_t[]>(RAM_SIZE);   // zeroed
    auto chip = std::make_unique<Scsp>();
    g_ram = ram.get();
    g_scsp = chip.get();
    g_over = 0;
    memcpy(g_ram, driver, (size_t)driver_len);
    memcpy(g_ram + 0xA000, bank, (size_t)bank_len);
    g_scsp->init(g_ram, RAM_SIZE, true);
    m68k_init();
    m68k_set_cpu_type(M68K_CPU_TYPE_68000);
    m68k_pulse_reset();
    run_sound(22050, nullptr);                          // the driver starts (it clears its work area)
    memcpy(g_ram + 0x500, bank, 0x100);
    bool ok = command(0x08, 0, 0, 0)                    // area map 0
              && command(0x83, 0, 0, 0)                 // the effects program
              && command(0x87, 0, 0, 0);                // the mixer
    run_sound(22050, nullptr);
    ok = ok && command(0x01, 7, seq_bank, number);      // start a sequence
    if (ok) run_sound(frames, out);
    g_ram = nullptr;
    g_scsp = nullptr;
    return ok ? 1 : 0;
}
