// Modified version of the SCSP of SegaRally2Native, copyright (c) 2026 snicolast, under the MIT License
// with additional terms.
// Changed for the NiGHTS Collection: one Saturn chip in step with the SH-2s; the LFOs, the envelope,
// the key scaling and the noise source were written after Mednafen's SCSP source (GPL v2 or later).
// Yamaha SCSP (YMF292): 32 PCM slots with envelopes, LFOs and FM, plus the
// effects DSP. Behaviour follows docs/sound_spec.md sections 3 and 4.
#pragma once
#include <cstdint>

extern unsigned scsp_keys, scsp_cuts;   // notes begun; those that took a voice still loud (the log)

class Scsp {
public:
    void init(uint8_t* ram, uint32_t ram_size, bool master);

    // Register window access from the 68000 (offset = address & 0xFFFF)
    uint16_t read16(uint32_t off);
    uint8_t read8(uint32_t off);
    void write16(uint32_t off, uint16_t v);
    void write8(uint32_t off, uint8_t v);

    // One 44.1 kHz output sample (slots, DSP and effect returns), on the
    // 16-bit scale but without dropping the bits below it
    void render(float& left, float& right);
    // The same sample in two parts (render() is render_dry then finish, to the bit), so the effects
    // DSP can run in another thread (the Vita): render_dry makes the slots' direct mix (l, r, before
    // the effects and the clamp) and the 16 effect sends (mix), finish adds the sends to the DSP's
    // inputs, runs the DSP (if dsp and it is enabled) and makes the output. Without dsp, finish also
    // leaves the DSP's state alone (the sound thread finishing a block the DSP thread did not get to)
    // and adds no effect return.
    void render_dry(int32_t& l, int32_t& r, int32_t* mix);
    void finish(int32_t l, int32_t r, const int32_t* mix, bool dsp, float& left, float& right);
    void tick_timers();
    int irq_level();
    // Without the effects DSP (most of the cost), e.g. while the silent boot
    // screens are skipped at full speed
    void set_dsp_enabled(bool on) { dsp_on_ = on; }
    // Sample interpolation of both chips: linear as the hardware, or 4-point
    // cubic (smoother low-pitched samples, less high-frequency grit)
    static void set_cubic(bool on) { cubic_ = on; }
    // The plain per-sample code for everything (the reference the fast paths are compared with:
    // the same output to the bit)
    static void set_reference(bool on) { ref_ = on; }
    // FM depth (development, host SCSP_FM): 2 (default) the manual's table: none for MDL 0-4, then
    // pi/16 .. 64 pi (the offset >> 26 - MDL); 1 the same without the MDL 0-4 cut (MAME); 0 the
    // earlier one (MDL & 0xE, >> 24 - MDL: 2 to 4 times too deep: NiGHTS's FM sounds, the stars, the
    // ideyas, the stage card's spinning ideyas, came out noisy; test 13, against the user's Mednafen
    // recording of a load: 1.6 dB from the Saturn's spectrum with 2, 4.1 with 0)
    static void set_fm_mode(int m) { fm_mode_ = m; }
    // Key-ons on stopped slots that the Supermodel rule would have ignored (diagnostics)
    static uint32_t restarted() { return restarted_; }

    void midi_in(uint8_t b);
    bool midi_pending() const { return midi_r_ != midi_w_; }

    // Game states (sound_board.cpp): all of `from` but this chip's RAM and DSP switch
    void load_state(const Scsp& from) {
        uint8_t* ram = ram_;
        bool dsp = dsp_on_;
        *this = from;
        ram_ = ram;
        dsp_on_ = dsp;
    }

private:
    enum EgState { ATTACK, DECAY1, DECAY2, RELEASE };
    struct Slot {
        bool active = false, back = false;
        int32_t cur = 0, nxt = 0;
        uint32_t base = 0, step = 0;
        // the envelope as Mednafen's SCSP (t24): an attenuation, 0 full, 0x40 = 6 dB, 0x3FF silent
        uint16_t env = 0x3FF;
        EgState state = RELEASE;
        uint16_t plfo_phase = 0, alfo_phase = 0, plfo_step = 0, alfo_step = 0;
        // the LFOs as Mednafen's SCSP (t23): an 8-bit counter stepped every lfo_time samples, the
        // frequency number (0x400 ^ FNS) and the octave shift (OCT + 2) the pitch is made from
        uint8_t lfo_cnt = 0;
        int32_t lfo_time = 1;
        uint32_t fn = 0x400;
        int oct_e = 2;
    };

    uint16_t& sreg(int slot, int word) { return slot_regs_[slot][word]; }
    void key_on_off();
    void start_slot(int s);
    void stop_slot(int s);
    void update_pitch(int s);
    void update_lfo(int s);
    int32_t slot_sample(int s);
    int eg_run(int s, uint16_t w4, uint16_t w5);   // one sample of the envelope: the attenuation it gives
    int plfo(int s);
    int alfo(int s);
    int plfo_add(int s, uint32_t noise) const;      // the PLFO's addition to the frequency number
    int alfo_att(int s, uint32_t noise) const;      // the ALFO's attenuation (64 = 6 dB)
    void lfo_tick(int s);
    uint16_t ram16(uint32_t byte_addr) const;
    void dsp_step();
    void write_common(int word, uint16_t v);

    void render_fast(float& left, float& right);
    void loop_fast(int s, int lpctl, int32_t lsa, int32_t lea, int32_t& x);
    void dsp_fast();

    static inline bool cubic_ = false;   // outside the state: game states keep their size
    static inline bool ref_ = false;
    static inline int fm_mode_ = 2;
    int fm_offset(int32_t m, int mdl4) const;
    static inline uint32_t restarted_ = 0;

    uint8_t* ram_ = nullptr;
    uint32_t ram_mask_ = 0;
    bool master_ = false;

    uint16_t slot_regs_[32][16] = {};
    uint16_t common_[0x18] = {};
    Slot slots_[32];
    int16_t stack_[64] = {};
    uint32_t lfsr_ = 1;    // the noise generator (SSCTL = 1), 17 bits
    uint32_t eg_ctr_ = 0;  // samples made: the envelopes' clock (Mednafen's SampleCounter)
    int stack_ptr_ = 0;
    bool dsp_on_ = true;

    // Timers (8.8 counters, 0xFFFF = expired) and MIDI
    uint32_t timer_[3] = {0xFFFF, 0xFFFF, 0xFFFF};
    uint8_t midi_fifo_[256] = {};
    uint8_t midi_r_ = 0, midi_w_ = 0;
    uint32_t midi_dropped_ = 0;   // bytes lost to a full FIFO (diagnostics)
    int monitor_slot_ = 0;

    // DSP
    int16_t coef_[64] = {};
    uint16_t madrs_[32] = {};
    uint16_t mpro_[128 * 4] = {};
    int32_t temp_[128] = {}, mems_[32] = {}, mixs_[16] = {};
    int16_t efreg_[16] = {};
    uint32_t dec_ = 0;
    bool dsp_running_ = false;
    // The DSP program decoded once when the 68000 writes it (not at every sample), and the last
    // step that is not all zero (all-zero steps write nothing anywhere, the program can stop there)
    struct DStep {
        uint8_t tra, twt, twa, xsel, ysel, ira, iwt, iwa, table, mwt, mrd, ewt, ewa, adrl, frcl, shift,
            yrl, negb, zero, bsel, nofl, coef, masa, adreb, nxadr;
    };
    DStep dstep_[128] = {};
    int dsteps_ = 0;
    bool dsp_dirty_ = true;
    void dsp_decode();
    // The same program for dsp_fast, when it uses none of FRCL, ADRL, YRL, Y = YREG, the shifts 2
    // and 3 or a source past EXTS (the games' programs): per step the few fields it reads, and flags
    enum { F_XSEL = 1, F_BSEL = 2, F_ZERO = 4, F_NEGB = 8, F_YCOEF = 16, F_SH1 = 32, F_TWT = 64, F_IWT = 128,
           F_MEM = 256, F_EWT = 512 };
    struct FStep {
        uint16_t fl;
        uint8_t tra, twa, coef, ira, iwa, ewa;
    };
    FStep fstep_[128] = {};
    bool dsp_simple_ = false;
};
