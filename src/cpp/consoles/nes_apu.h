// The NES's sound hardware (the 2A03 APU), as nesapu.py models it: two pulse channels with sweep,
// the triangle, the noise channel and the DMC, the frame sequencer and the non-linear mixer, driven
// by register writes stamped with CPU cycles. hq=False samples 4 times per output sample, hq=True 16.
#pragma once

#include "nes_cpu.h"

namespace nes {

extern const int CLOCK_NTSC, CLOCK_PAL;

class Apu {
public:
    Apu(int rate, bool hq, const std::string& region, std::function<int(int)> read);
    // Applies the events in order and renders up to cycle `until`: interleaved stereo (mono).
    void run(std::vector<Event> events, long long until, std::vector<double>& out);
    bool is_silent() const;
    bool muted_playing() const;   // a channel turned off is still playing a note
    int rate;
    u32 mute = 0;   // bit i: pulse 1, pulse 2, triangle, noise, DMC not heard

private:
    struct Channel {
        bool enabled = false;
        int length = 0;
        bool halt = false, constant = false;
        int volume = 0;
        bool env_start = false;
        int env_divider = 0, env_decay = 0;
        int timer = 0;
        double pos = 0;
        int envelope() const { return constant ? volume : env_decay; }
    };
    struct Sweep {
        bool enabled = false;
        int period = 0;
        bool negate = false;
        int shift = 0, divider = 0;
        bool reload = false;
    };
    bool hq_, pal_;
    int oversample_;
    double cps_;   // CPU cycles per internal sample
    std::function<int(int)> read_;
    Channel pulse_[2], tri_, noise_;
    Sweep sweep_[2];
    int duty_[2] = {0, 0};
    int linear_ = 0, linear_reload_ = 0;
    bool linear_flag_ = false;
    bool noise_short_ = false;
    int noise_period_ = 0;
    int dmc_rate_ = 0;
    bool dmc_loop_ = false;
    int dmc_level_ = 0, dmc_address_ = 0xC000, dmc_length_ = 1;
    std::vector<double> dmc_levels_;
    bool dmc_active_ = false;    // dmc_levels is not None
    double dmc_start_ = 0;
    bool five_step_ = false;
    int step_ = 0;
    double cycle_ = 0;
    long long samples_ = 0;
    double next_tick_;
    double quarter_;
    double hp_state_ = 0, hp_factor_;
    bool hp_primed_ = false;
    std::vector<double> out_[5];
    long long produced_ = 0;

    void write(int address, int value);
    void dmc_begin();
    bool dmc_playing() const;
    void dmc_stop();
    void quarter();
    int sweep_target(int i) const;
    void half();
    void tick();
    void segment(long long start, long long n, double until);
    void advance(double until);
};

}  // namespace nes
