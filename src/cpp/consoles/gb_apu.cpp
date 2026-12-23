#include "gb_apu.h"

#include <algorithm>
#include <cmath>

namespace gb {

static const int SEQUENCER_CYCLES = 8192;
static const double DUTY[4][8] = {{0, 0, 0, 0, 0, 0, 0, 1}, {1, 0, 0, 0, 0, 0, 0, 1},
                                  {1, 0, 0, 0, 0, 1, 1, 1}, {0, 1, 1, 1, 1, 1, 1, 0}};
static const int NOISE_DIVISORS[8] = {8, 16, 32, 48, 64, 80, 96, 112};
static const int WAVE_SHIFT[4] = {4, 0, 1, 2};

static const std::vector<double>& noise(int width) {
    static std::vector<double> tables[2];
    auto& out = tables[width == 7];
    if (out.empty()) {
        int state = 0x7FFF;
        int n = width == 15 ? 32767 : 127;
        for (int i = 0; i < n; i++) {
            int bit = (state ^ (state >> 1)) & 1;
            state = (state >> 1) | (bit << 14);
            if (width == 7) state = (state & ~0x40) | (bit << 6);
            out.push_back(state & 1 ? 0.0 : 1.0);
        }
    }
    return out;
}

static double pymod(double a, double b) {
    double r = std::fmod(a, b);
    if (r != 0 && ((r < 0) != (b < 0))) r += b;
    return r;
}

// numpy's mean of a row of 4 or 16 values (its pairwise summation).
static double mean_of(const double* v, int n) {
    if (n < 8) {
        double s = v[0];
        for (int i = 1; i < n; i++) s += v[i];
        return s / n;
    }
    double r[8];
    for (int k = 0; k < 8; k++) r[k] = v[k];
    int i = 8;
    for (; i + 8 <= n; i += 8)
        for (int k = 0; k < 8; k++) r[k] += v[i + k];
    double s = ((r[0] + r[1]) + (r[2] + r[3])) + ((r[4] + r[5]) + (r[6] + r[7]));
    for (; i < n; i++) s += v[i];
    return s / n;
}

Apu::Apu(int rate, bool hq) : rate_(rate), hq_(hq) {
    oversample_ = hq ? 16 : 4;
    cps_ = (double)CPU_HZ / ((double)rate * oversample_);
    hp_factor_ = std::pow(0.999958, (double)CPU_HZ / rate);
}

void Apu::write(int address, int value) {
    int reg = address - 0xFF10;
    if (!powered_ && address != 0xFF26 && address < 0xFF30) return;
    regs_[reg] = u8(value);
    if (address >= 0xFF30) {
        int i = (address - 0xFF30) * 2;
        wave_[i] = value >> 4;
        wave_[i + 1] = value & 15;
    } else if (address == 0xFF10) {
        sweep_period_ = (value >> 4) & 7;
        sweep_down_ = value & 8;
        sweep_shift_ = value & 7;
    } else if (address == 0xFF11 || address == 0xFF16) {
        ch[address == 0xFF11 ? 0 : 1].length = 64 - (value & 0x3F);
    } else if (address == 0xFF12 || address == 0xFF17 || address == 0xFF21) {
        Channel& c = ch[address == 0xFF12 ? 0 : address == 0xFF17 ? 1 : 3];
        c.dac = value & 0xF8;
        if (!c.dac) c.on = false;
    } else if (address == 0xFF13 || address == 0xFF18 || address == 0xFF1D) {
        Channel& c = ch[address == 0xFF13 ? 0 : address == 0xFF18 ? 1 : 2];
        c.freq = (c.freq & 0x700) | value;
    } else if (address == 0xFF14 || address == 0xFF19 || address == 0xFF1E || address == 0xFF23) {
        int index = address == 0xFF14 ? 0 : address == 0xFF19 ? 1 : address == 0xFF1E ? 2 : 3;
        Channel& c = ch[index];
        if (index < 3) c.freq = (c.freq & 0xFF) | (value & 7) << 8;
        c.length_on = value & 0x40;
        if (value & 0x80) trigger(index);
    } else if (address == 0xFF1A) {
        ch[2].dac = value & 0x80;
        if (!ch[2].dac) ch[2].on = false;
    } else if (address == 0xFF1B) {
        ch[2].length = 256 - value;
    } else if (address == 0xFF20) {
        ch[3].length = 64 - (value & 0x3F);
    } else if (address == 0xFF24) {
        nr50_ = value;
    } else if (address == 0xFF25) {
        nr51_ = value;
    } else if (address == 0xFF26) {
        bool powered = value & 0x80;
        if (powered_ && !powered) {
            for (int a = 0xFF10; a < 0xFF26; a++) write(a, 0);
            nr50_ = nr51_ = 0;
            for (auto& c : ch) c.on = false;
        }
        powered_ = powered;
    }
}

void Apu::trigger(int index) {
    Channel& c = ch[index];
    c.on = c.dac;
    if (c.length == 0) c.length = index == 2 ? 256 : 64;
    if (index == 2) {
        c.pos = 0.0;
        return;
    }
    static const int ENV[4] = {0x12, 0x17, 0, 0x21};
    int env = regs_[ENV[index] - 0x10];
    c.volume = env >> 4;
    c.env_up = env & 8;
    c.env_period = env & 7;
    c.env_timer = c.env_period ? c.env_period : 8;
    if (index == 3) {
        c.pos = 0.0;
    } else if (index == 0) {
        sweep_shadow_ = c.freq;
        sweep_timer_ = sweep_period_ ? sweep_period_ : 8;
        sweep_on_ = sweep_period_ || sweep_shift_;
        if (sweep_shift_ && sweep_target() > 2047) c.on = false;
    }
}

int Apu::sweep_target() const {
    int delta = sweep_shadow_ >> sweep_shift_;
    return sweep_down_ ? sweep_shadow_ - delta : sweep_shadow_ + delta;
}

void Apu::tick() {
    int step = step_;
    step_ = (step + 1) & 7;
    if (step % 2 == 0)
        for (auto& c : ch)
            if (c.length_on && c.length > 0) {
                c.length--;
                if (c.length == 0) c.on = false;
            }
    if ((step == 2 || step == 6) && sweep_on_) {
        sweep_timer_--;
        if (sweep_timer_ <= 0) {
            sweep_timer_ = sweep_period_ ? sweep_period_ : 8;
            if (sweep_period_) {
                int target = sweep_target();
                if (target > 2047) ch[0].on = false;
                else if (sweep_shift_) {
                    sweep_shadow_ = ch[0].freq = target;
                    if (sweep_target() > 2047) ch[0].on = false;
                }
            }
        }
    }
    if (step == 7)
        for (int i : {0, 1, 3}) {
            Channel& c = ch[i];
            if (c.env_period) {
                c.env_timer--;
                if (c.env_timer <= 0) {
                    c.env_timer = c.env_period;
                    if (c.env_up && c.volume < 15) c.volume++;
                    else if (!c.env_up && c.volume > 0) c.volume--;
                }
            }
        }
}

void Apu::segment(long long start, long long n, double until) {
    double elapsed = until - cycle_;
    for (int index = 0; index < 4; index++) {
        Channel& c = ch[index];
        int nr43 = regs_[0x12];
        double period;
        if (index == 2) period = (2048 - c.freq) * 2;
        else if (index == 3) period = NOISE_DIVISORS[nr43 & 7] << (nr43 >> 4);
        else period = (2048 - c.freq) * 4;
        const auto& table = noise(nr43 & 8 ? 7 : 15);
        if (n > 0 && c.on && c.dac && !(mute >> index & 1)) {
            int pan = nr51_ >> index;
            if (pan & 0x11) {
                bool to_left = pan & 0x10, to_right = pan & 0x01;
                const double* duty = index < 2 ? DUTY[regs_[index == 0 ? 0x01 : 0x06] >> 6] : nullptr;
                double level = c.volume / 15.0;
                int shift = WAVE_SHIFT[(regs_[0x0C] >> 5) & 3];
                long long len = (long long)table.size();
                for (long long k = 0; k < n; k++) {
                    double offset = (double)(samples_ + k) * cps_ - cycle_;
                    double position = c.pos + offset / period;
                    double signal;
                    if (index < 2) {
                        signal = duty[(long long)position & 7] * level;
                    } else if (index == 2) {
                        if (hq_) {
                            double whole = std::floor(position);
                            double frac = position - whole;
                            long long i = (long long)whole & 31;
                            signal = wave_[i] * (1 - frac) + wave_[(i + 1) & 31] * frac;
                            signal = signal / (15.0 * (1 << shift));
                        } else {
                            long long i = (long long)position & 31;
                            signal = std::floor(wave_[i] / (1 << shift)) / 15.0;
                        }
                    } else {
                        signal = table[(long long)position % len] * level;
                    }
                    if (to_left) left_[start + k] += signal;
                    if (to_right) right_[start + k] += signal;
                }
            }
        }
        if (c.on || index == 2) {
            double size = index == 2 ? 32 : index < 2 ? 8 : (double)table.size();
            c.pos = pymod(c.pos + elapsed / period, size);
        }
    }
    cycle_ = until;
}

void Apu::advance(double until) {
    long long capacity = (long long)left_.size();
    for (;;) {
        double stop = std::min(until, next_tick_);
        if (stop > cycle_) {
            long long n = std::min((long long)std::ceil(stop / cps_) - samples_, capacity - produced_);
            segment(produced_, n, stop);
            if (n > 0) {
                produced_ += n;
                samples_ += n;
            }
        }
        if (next_tick_ <= until) {
            tick();
            next_tick_ += SEQUENCER_CYCLES;
        } else {
            return;
        }
    }
}

void Apu::run(std::vector<Event> events, long long until, std::vector<double>& out) {
    long long total = (long long)((double)until / cps_) - samples_;
    long long r = total % oversample_;
    if (r < 0) r += oversample_;
    total -= r;
    double end_cycle = (double)(samples_ + total) * cps_;
    left_.assign((size_t)std::max<long long>(total, 0), 0.0);
    right_.assign(left_.size(), 0.0);
    produced_ = 0;
    std::stable_sort(events.begin(), events.end(), [](const Event& a, const Event& b) { return a.cycle < b.cycle; });
    for (auto& e : events) {
        advance(std::min((double)e.cycle, end_cycle));
        write(e.address, e.value);
    }
    advance(end_cycle);
    long long n = total / oversample_;
    out.clear();
    if (n <= 0) return;
    out.resize((size_t)n * 2);
    double gain_l = (((nr50_ >> 4) & 7) + 1) / 8.0 / 4.0;
    double gain_r = ((nr50_ & 7) + 1) / 8.0 / 4.0;
    for (long long s = 0; s < n; s++) {
        double xl = mean_of(&left_[(size_t)(s * oversample_)], oversample_) * gain_l;
        double xr = mean_of(&right_[(size_t)(s * oversample_)], oversample_) * gain_r;
        // The DC-blocking capacitor: y[n] = x[n] - x[n-1] + R y[n-1] (lfilter, state carried on).
        double yl = xl + hp_state_[0];
        hp_state_[0] = -xl + hp_factor_ * yl;
        double yr = xr + hp_state_[1];
        hp_state_[1] = -xr + hp_factor_ * yr;
        out[2 * s] = yl;
        out[2 * s + 1] = yr;
    }
}

}  // namespace gb
