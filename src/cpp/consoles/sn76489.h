// The SN76489 sound chip of the Master System and the Mega Drive (Sega's version, inside the video
// chip): three square-wave tone channels and a noise channel, each with a 4-bit attenuation in
// 2 dB steps. The chip counts down at its clock / 16; each sample here is the average of the
// chip's output over the sample's time, so the high notes do not alias.
#pragma once

#include <cmath>

#include "../core/common.h"

namespace sega {

class Sn76489 {
public:
    u32 mute = 0;   // bit 0..2: tone channels, bit 3: noise
    double unmuted = 0;   // the last sample as if no channel were muted (to tell silence)

    Sn76489() {
        for (int i = 0; i < 16; i++) volume_[i] = i == 15 ? 0.0 : std::pow(10.0, -0.1 * i);   // -2 dB a step
        for (int i = 0; i < 4; i++) {
            attenuation_[i] = 15;
            period_[i] = 0;
            counter_[i] = 0;
            output_[i] = 1;
        }
    }

    void write(u8 value) {
        if (value & 0x80) {
            latch_ = (value >> 5) & 3;
            bool volume = value & 0x10;
            latched_volume_ = volume;
            if (volume) attenuation_[latch_] = value & 15;
            else if (latch_ < 3) period_[latch_] = (period_[latch_] & 0x3F0) | (value & 15);
            else set_noise(value & 7);
        } else {
            if (latched_volume_) attenuation_[latch_] = value & 15;
            else if (latch_ < 3) period_[latch_] = (period_[latch_] & 15) | ((value & 0x3F) << 4);
            else set_noise(value & 7);
        }
    }

    // `ticks` chip ticks (clock / 16) make up this sample: the channels' average levels, 0..4
    // times `amplitude` each (one per channel), into left/right (the Game Gear's stereo is not
    // modelled: both sides alike).
    double sample(double ticks, double amplitude) {
        owed_ += ticks;
        int n = (int)owed_;
        owed_ -= n;
        if (n <= 0) n = 1;
        double sum[4] = {0, 0, 0, 0};
        for (int t = 0; t < n; t++) {
            for (int c = 0; c < 3; c++) {
                if (--counter_[c] <= 0) {
                    counter_[c] = period_[c] ? period_[c] : 0x400;
                    // a period of 0 or 1 holds the output high (used to play samples)
                    output_[c] = period_[c] <= 1 ? 1 : -output_[c];
                    // the noise shifts on the rising edges of its counter (or of tone 3's)
                    if (c == 2 && (noise_mode_ & 3) == 3 && output_[c] > 0) clock_noise();
                }
                sum[c] += output_[c];
            }
            if ((noise_mode_ & 3) != 3 && --counter_[3] <= 0) {
                counter_[3] = 0x10 << (noise_mode_ & 3);
                noise_edge_ = !noise_edge_;
                if (noise_edge_) clock_noise();
            }
            sum[3] += (lfsr_ & 1) ? 1.0 : -1.0;
        }
        double out = 0, all = 0;
        for (int c = 0; c < 4; c++) {
            double v = sum[c] / n * volume_[attenuation_[c]];
            all += v;
            if (!(mute >> c & 1)) out += v;
        }
        unmuted = all * amplitude;
        return out * amplitude;
    }

    // Whether any channel is audible (for the end of a sound).
    bool sounding() const {
        for (int c = 0; c < 4; c++)
            if (attenuation_[c] != 15 && !(mute >> c & 1)) return true;
        return false;
    }

private:
    double volume_[16];
    int attenuation_[4], period_[4], counter_[4], output_[4];
    int latch_ = 0;
    bool latched_volume_ = false, noise_edge_ = false;
    int noise_mode_ = 0;
    u32 lfsr_ = 0x8000;
    double owed_ = 0;

    void set_noise(int value) {
        noise_mode_ = value;
        lfsr_ = 0x8000;
    }

    void clock_noise() {
        // Sega's chip: a 16-bit register, white noise from bits 0 and 3
        u32 bit = (noise_mode_ & 4) ? ((lfsr_ & 1) ^ ((lfsr_ >> 3) & 1)) : (lfsr_ & 1);
        lfsr_ = (lfsr_ >> 1) | (bit << 15);
    }
};

}  // namespace sega
