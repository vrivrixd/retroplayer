#include "nes_apu.h"

#include <algorithm>
#include <cmath>

namespace nes {

const int CLOCK_NTSC = 1789773, CLOCK_PAL = 1662607;

static const int LENGTHS[32] = {10, 254, 20, 2,  40, 4,  80, 6,  160, 8,  60, 10, 14, 12, 26, 14,
                                12, 16,  24, 18, 48, 20, 96, 22, 192, 24, 72, 26, 16, 28, 32, 30};
static const double DUTY[4][8] = {{0, 1, 0, 0, 0, 0, 0, 0}, {0, 1, 1, 0, 0, 0, 0, 0},
                                  {0, 1, 1, 1, 1, 0, 0, 0}, {1, 0, 0, 1, 1, 1, 1, 1}};
static const int NOISE_NTSC[16] = {4, 8, 16, 32, 64, 96, 128, 160, 202, 254, 380, 508, 762, 1016, 2034, 4068};
static const int NOISE_PAL[16] = {4, 8, 14, 30, 60, 88, 118, 148, 188, 236, 354, 472, 708, 944, 1890, 3778};
static const int DMC_NTSC[16] = {428, 380, 340, 320, 286, 254, 226, 214, 190, 160, 142, 128, 106, 84, 72, 54};
static const int DMC_PAL[16] = {398, 354, 316, 298, 276, 236, 210, 198, 176, 148, 132, 118, 98, 78, 66, 50};

static double triangle(long long i) {
    int k = (int)(i & 31);
    return k < 16 ? 15 - k : k - 16;
}

static const std::vector<double>& noise_sequence(bool shorter) {
    static std::vector<double> seq[2];
    auto& s = seq[shorter];
    if (s.empty()) {
        int state = 1;
        for (int i = 0; i < (shorter ? 93 : 32767); i++) {
            int bit = (state ^ (state >> (shorter ? 6 : 1))) & 1;
            state = (state >> 1) | (bit << 14);
            s.push_back(state & 1 ? 0.0 : 1.0);
        }
    }
    return s;
}

static double pymod(double a, double b) {
    double r = std::fmod(a, b);
    if (r != 0 && ((r < 0) != (b < 0))) r += b;
    return r;
}

static long long floormod(long long a, long long b) {
    long long r = a % b;
    if (r != 0 && ((r < 0) != (b < 0))) r += b;
    return r;
}

// numpy's pairwise summation of n (4 or 16) values, then the mean.
static double mean_of(const double* v, int n) {
    if (n < 8) {
        double s = 0;   // numpy starts from the first value: -0.0 + ... is the same
        s = v[0];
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

Apu::Apu(int rate_, bool hq, const std::string& region, std::function<int(int)> read)
    : rate(rate_), hq_(hq), pal_(region == "pal"), read_(std::move(read)) {
    oversample_ = hq ? 16 : 4;
    cps_ = (double)(pal_ ? CLOCK_PAL : CLOCK_NTSC) / ((double)rate * oversample_);
    quarter_ = pal_ ? 8313.0 : 7457.5;
    next_tick_ = quarter_;
    hp_factor_ = std::exp(-2 * 3.141592653589793 * 37.0 / rate);
}

void Apu::write(int address, int value) {
    if (address >= 0x4000 && address <= 0x4007) {
        int i = (address - 0x4000) >> 2;
        Channel& c = pulse_[i];
        int reg = address & 3;
        if (reg == 0) {
            duty_[i] = value >> 6;
            c.halt = value & 0x20;
            c.constant = value & 0x10;
            c.volume = value & 15;
        } else if (reg == 1) {
            Sweep& s = sweep_[i];
            s.enabled = value & 0x80;
            s.period = (value >> 4) & 7;
            s.negate = value & 8;
            s.shift = value & 7;
            s.reload = true;
        } else if (reg == 2) {
            c.timer = (c.timer & 0x700) | value;
        } else {
            c.timer = (c.timer & 0xFF) | (value & 7) << 8;
            if (c.enabled) c.length = LENGTHS[value >> 3];
            c.env_start = true;
            c.pos = 0.0;
        }
    } else if (address >= 0x4008 && address <= 0x400B) {
        Channel& c = tri_;
        if (address == 0x4008) {
            c.halt = value & 0x80;
            linear_reload_ = value & 0x7F;
        } else if (address == 0x400A) {
            c.timer = (c.timer & 0x700) | value;
        } else if (address == 0x400B) {
            c.timer = (c.timer & 0xFF) | (value & 7) << 8;
            if (c.enabled) c.length = LENGTHS[value >> 3];
            linear_flag_ = true;
        }
    } else if (address >= 0x400C && address <= 0x400F) {
        Channel& c = noise_;
        if (address == 0x400C) {
            c.halt = value & 0x20;
            c.constant = value & 0x10;
            c.volume = value & 15;
        } else if (address == 0x400E) {
            noise_short_ = value & 0x80;
            noise_period_ = value & 15;
        } else if (address == 0x400F) {
            if (c.enabled) c.length = LENGTHS[value >> 3];
            c.env_start = true;
        }
    } else if (address == 0x4010) {
        dmc_rate_ = value & 15;
        dmc_loop_ = value & 0x40;
    } else if (address == 0x4011) {
        dmc_level_ = value & 0x7F;
        if (dmc_active_) dmc_stop();
    } else if (address == 0x4012) {
        dmc_address_ = 0xC000 + value * 64;
    } else if (address == 0x4013) {
        dmc_length_ = value * 16 + 1;
    } else if (address == 0x4015) {
        Channel* cs[4] = {&pulse_[0], &pulse_[1], &tri_, &noise_};
        for (int k = 0; k < 4; k++) {
            cs[k]->enabled = value & (1 << k);
            if (!cs[k]->enabled) cs[k]->length = 0;
        }
        if (value & 0x10) {
            if (!dmc_active_ || !dmc_playing()) dmc_begin();
        } else {
            dmc_stop();
        }
    } else if (address == 0x4017) {
        five_step_ = value & 0x80;
        step_ = 0;
        next_tick_ = cycle_ + quarter_;
        if (five_step_) {
            quarter();
            half();
        }
    }
}

// Decode the whole sample now: its bytes, as the DMC would fetch them, into levels.
void Apu::dmc_begin() {
    if (!read_) return;
    dmc_levels_.clear();
    int level = dmc_level_;
    for (int i = 0; i < dmc_length_; i++) {
        int byte = read_(0x8000 | ((dmc_address_ + i) & 0x7FFF));
        for (int bit = 0; bit < 8; bit++) {
            int s = (byte >> bit) & 1 ? 2 : -2;
            if (level + s >= 0 && level + s <= 127) level += s;   // the 7-bit counter stops at its ends
            dmc_levels_.push_back(level);
        }
    }
    dmc_active_ = true;
    dmc_start_ = cycle_;
}

bool Apu::dmc_playing() const {
    if (!dmc_active_) return false;
    int period = (pal_ ? DMC_PAL : DMC_NTSC)[dmc_rate_];
    return dmc_loop_ || (cycle_ - dmc_start_) / period < (double)dmc_levels_.size();
}

void Apu::dmc_stop() {
    if (dmc_active_) {
        int period = (pal_ ? DMC_PAL : DMC_NTSC)[dmc_rate_];
        long long done = (long long)((cycle_ - dmc_start_) / period);
        if (done > 0 && !dmc_loop_)
            dmc_level_ = (int)dmc_levels_[std::min<long long>(done, (long long)dmc_levels_.size()) - 1];
    }
    dmc_levels_.clear();
    dmc_active_ = false;
}

void Apu::quarter() {
    for (Channel* c : {&pulse_[0], &pulse_[1], &noise_}) {
        if (c->env_start) {
            c->env_start = false;
            c->env_decay = 15;
            c->env_divider = c->volume;
        } else if (c->env_divider == 0) {
            c->env_divider = c->volume;
            if (c->env_decay) c->env_decay--;
            else if (c->halt) c->env_decay = 15;
        } else {
            c->env_divider--;
        }
    }
    if (linear_flag_) linear_ = linear_reload_;
    else if (linear_) linear_--;
    if (!tri_.halt) linear_flag_ = false;
}

int Apu::sweep_target(int i) const {
    const Channel& c = pulse_[i];
    int change = c.timer >> sweep_[i].shift;
    if (sweep_[i].negate) return c.timer - change - (i == 0 ? 1 : 0);
    return c.timer + change;
}

void Apu::half() {
    for (Channel* c : {&pulse_[0], &pulse_[1], &tri_, &noise_})
        if (c->length && !c->halt) c->length--;
    for (int i = 0; i < 2; i++) {
        Sweep& s = sweep_[i];
        int target = sweep_target(i);
        if (s.divider == 0 && s.enabled && s.shift && pulse_[i].timer >= 8 && target <= 0x7FF)
            pulse_[i].timer = std::max(0, target);
        if (s.divider == 0 || s.reload) {
            s.divider = s.period;
            s.reload = false;
        } else {
            s.divider--;
        }
    }
}

void Apu::tick() {
    int step = step_;
    if (five_step_) {
        step_ = (step + 1) % 5;
        if (step != 3) quarter();
        if (step == 1 || step == 4) half();
    } else {
        step_ = (step + 1) % 4;
        quarter();
        if (step == 1 || step == 3) half();
    }
}

void Apu::segment(long long start, long long n, double until) {
    double elapsed = until - cycle_;
    auto offset = [&](long long k) { return (double)(samples_ + k) * cps_ - cycle_; };
    for (int i = 0; i < 2; i++) {
        Channel& c = pulse_[i];
        double period = (c.timer + 1) * 2;
        bool audible = c.length && c.timer >= 8 && sweep_target(i) <= 0x7FF && c.envelope();
        if (n > 0 && audible) {
            const double* duty = DUTY[duty_[i]];
            double env = c.envelope();
            for (long long k = 0; k < n; k++) {
                double position = c.pos + offset(k) / period;
                out_[i][start + k] = duty[(long long)position & 7] * env;
            }
        }
        c.pos = pymod(c.pos + elapsed / period, 8);
    }
    Channel& t = tri_;
    double period = t.timer + 1;
    if (t.length && linear_ && t.timer >= 2) {
        if (n > 0)
            for (long long k = 0; k < n; k++) {
                double position = t.pos + offset(k) / period;
                out_[2][start + k] = triangle((long long)position);
            }
        t.pos = pymod(t.pos + elapsed / period, 32);
    } else if (n > 0) {
        double held = triangle((long long)t.pos);   // holds its last step
        for (long long k = 0; k < n; k++) out_[2][start + k] = held;
    }
    Channel& c = noise_;
    const auto& sequence = noise_sequence(noise_short_);
    double nperiod = (pal_ ? NOISE_PAL : NOISE_NTSC)[noise_period_];
    long long len = (long long)sequence.size();
    if (n > 0 && c.length && c.envelope()) {
        double env = c.envelope();
        for (long long k = 0; k < n; k++) {
            double position = c.pos + offset(k) / nperiod;
            out_[3][start + k] = sequence[floormod((long long)position, len)] * env;
        }
    }
    c.pos = pymod(c.pos + elapsed / nperiod, (double)len);
    if (n > 0) {
        if (dmc_active_) {
            double rate = (pal_ ? DMC_PAL : DMC_NTSC)[dmc_rate_];
            long long count = (long long)dmc_levels_.size();
            for (long long k = 0; k < n; k++) {
                long long index = (long long)((cycle_ + offset(k) - dmc_start_) / rate);
                if (dmc_loop_) index = floormod(index, count);
                double v;
                if (index < 0) v = dmc_level_;
                else v = index < count ? dmc_levels_[index] : dmc_levels_[count - 1];
                out_[4][start + k] = v;
            }
        } else {
            for (long long k = 0; k < n; k++) out_[4][start + k] = dmc_level_;
        }
    }
    cycle_ = until;
    if (dmc_active_ && !dmc_playing()) {
        dmc_level_ = (int)dmc_levels_.back();
        dmc_levels_.clear();
        dmc_active_ = false;
    }
}

void Apu::advance(double until) {
    long long capacity = (long long)out_[0].size();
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
            next_tick_ += quarter_;
        } else {
            return;
        }
    }
}

void Apu::run(std::vector<Event> events, long long until, std::vector<double>& out) {
    long long total = (long long)((double)until / cps_) - samples_;
    total -= floormod(total, oversample_);
    double end_cycle = (double)(samples_ + total) * cps_;
    for (auto& o : out_) o.assign((size_t)std::max<long long>(total, 0), 0.0);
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
    std::vector<double> mixed(oversample_);
    out.resize((size_t)n * 2);
    double on[5];
    for (int c = 0; c < 5; c++) on[c] = mute >> c & 1 ? 0.0 : 1.0;
    for (long long s = 0; s < n; s++) {
        for (int k = 0; k < oversample_; k++) {
            size_t i = (size_t)(s * oversample_ + k);
            if (mute)
                for (int c = 0; c < 5; c++) out_[c][i] *= on[c];
            double p = out_[0][i] + out_[1][i];
            double pulse = p > 0 ? 95.88 / (8128.0 / std::max(p, 1e-9) + 100.0) : 0.0;
            double tnd_in = out_[2][i] / 8227.0 + out_[3][i] / 12241.0 + out_[4][i] / 22638.0;
            double tnd = tnd_in > 0 ? 159.79 / (1.0 / std::max(tnd_in, 1e-9) + 100.0) : 0.0;
            mixed[k] = pulse + tnd;
        }
        double x = mean_of(mixed.data(), oversample_);
        // A first-order high-pass (scipy's lfilter([1, -1], [1, -r])). The console's output has
        // been at this level since it was switched on: the filter starts settled there.
        if (!hp_primed_) {
            hp_primed_ = true;
            hp_state_ = -x;
        }
        double y = x + hp_state_;
        hp_state_ = -x + hp_factor_ * y;
        out[2 * s] = out[2 * s + 1] = y;
    }
}

bool Apu::muted_playing() const {
    for (int i = 0; i < 2; i++)
        if ((mute >> i & 1) && pulse_[i].enabled && pulse_[i].length > 0 && pulse_[i].envelope() > 0) return true;
    if ((mute >> 2 & 1) && tri_.enabled && tri_.length > 0 && linear_ > 0) return true;
    if ((mute >> 3 & 1) && noise_.enabled && noise_.length > 0 && noise_.envelope() > 0) return true;
    return (mute >> 4 & 1) && dmc_playing();
}

bool Apu::is_silent() const {
    bool any = false;
    for (const Channel* c : {&pulse_[0], &pulse_[1], &noise_}) any |= c->length && c->envelope();
    return !(any || (tri_.length && linear_) || dmc_active_);
}

}  // namespace nes
