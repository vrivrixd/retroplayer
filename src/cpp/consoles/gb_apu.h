// The Game Boy's sound hardware (gbapu.py): two pulse channels (the first with a sweep), the wave
// channel and the noise channel, with their length counters, envelopes, NR51 panning and NR50
// master volume, driven by register writes stamped with CPU cycles. hq=False samples 4 times per
// output sample, hq=True 16 times and smooths the wave channel.
#pragma once

#include "gb_cpu.h"

namespace gb {

class Apu {
public:
    Apu(int rate, bool hq);
    void run(std::vector<Event> events, long long until, std::vector<double>& out);   // interleaved stereo

    struct Channel {
        bool on = false, dac = false;
        int length = 0;
        bool length_on = false;
        int volume = 0;
        bool env_up = false;
        int env_period = 0, env_timer = 0;
        int freq = 0;
        double pos = 0;
    };
    Channel ch[4];
    u32 mute = 0;   // bit i: channel i is not heard (it still runs)

private:
    int rate_;
    bool hq_;
    int oversample_;
    double cps_;
    u8 regs_[0x30] = {};
    double wave_[32] = {};
    bool powered_ = true;
    int nr50_ = 0x77, nr51_ = 0xFF;
    int sweep_period_ = 0, sweep_shift_ = 0, sweep_timer_ = 0;
    bool sweep_down_ = false, sweep_on_ = false;
    int sweep_shadow_ = 0;
    double cycle_ = 0;
    long long samples_ = 0;
    int step_ = 0;
    double next_tick_ = 8192;
    double hp_state_[2] = {0, 0};
    double hp_factor_;
    std::vector<double> left_, right_;
    long long produced_ = 0;

    void write(int address, int value);
    void trigger(int index);
    int sweep_target() const;
    void tick();
    void segment(long long start, long long n, double until);
    void advance(double until);
};

}  // namespace gb
