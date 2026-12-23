#include "gba_audio.h"

#include <algorithm>

namespace gba {

// ------------------------------------------------------------------ tables (tables.py)

const int TUNING_TABLE[128] = {
    8,     8,     9,     10,    10,    11,    12,    12,    13,    14,    15,    15,    16,    17,    18,    19,
    21,    22,    23,    25,    26,    28,    29,    31,    33,    35,    37,    39,    41,    44,    46,    49,
    52,    55,    58,    62,    65,    69,    73,    78,    82,    87,    92,    98,    104,   110,   117,   123,
    131,   139,   147,   156,   165,   175,   185,   196,   208,   220,   233,   247,   262,   277,   294,   311,
    330,   349,   370,   392,   415,   440,   466,   494,   523,   554,   587,   622,   659,   698,   740,   784,
    831,   880,   932,   988,   1047,  1109,  1175,  1245,  1319,  1397,  1480,  1568,  1661,  1760,  1865,  1976,
    2093,  2218,  2349,  2489,  2637,  2794,  2960,  3136,  3322,  3520,  3729,  3951,  4186,  4435,  4699,  4978,
    5274,  5588,  5920,  6272,  6645,  7040,  7459,  7902,  8372,  8870,  9397,  9956,  10548, 11175, 11840, 12544,
};

static long long STEP_FREQ_TABLE[14];
static const double STEP_FREQ_VALUES[14] = {0.0000000000, 0.0597076417, 0.1222991944, 0.1891937256, 0.2599029542,
                                            0.3349151612, 0.4142303467, 0.4983215333, 0.5871887208, 0.6817932129,
                                            0.7816467286, 0.8877105713, 1.0000000000, 1.1184844971};

static const int SINE_QUARTER[65] = {
    0,   6,   12,  18,  25,  31,  37,  43,  50,  56,  62,  68,  74,  80,  86,  92,  98,  103, 109, 115, 120, 126,
    131, 137, 142, 147, 152, 157, 162, 167, 172, 176, 181, 185, 190, 194, 198, 202, 206, 209, 213, 216, 220, 223,
    226, 229, 231, 234, 236, 239, 241, 243, 245, 247, 248, 250, 251, 252, 253, 254, 255, 255, 256, 256, 256,
};

static int sine_table[256];

const int PSG_NOISE_FREQ_TABLE[60] = {
    0xD7, 0xD6, 0xD5, 0xD4, 0xC7, 0xC6, 0xC5, 0xC4, 0xB7, 0xB6, 0xB5, 0xB4, 0xA7, 0xA6, 0xA5, 0xA4, 0x97, 0x96, 0x95, 0x94,
    0x87, 0x86, 0x85, 0x84, 0x77, 0x76, 0x75, 0x74, 0x67, 0x66, 0x65, 0x64, 0x57, 0x56, 0x55, 0x54, 0x47, 0x46, 0x45, 0x44,
    0x37, 0x36, 0x35, 0x34, 0x27, 0x26, 0x25, 0x24, 0x17, 0x16, 0x15, 0x14, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01, 0x00,
};
static const int PSG_WAVE_VOL_TABLE[4] = {3 << 13, 2 << 13, 4 << 13, 1 << 13};

static struct Tables {
    Tables() {
        for (int i = 0; i < 14; i++) STEP_FREQ_TABLE[i] = (long long)(STEP_FREQ_VALUES[i] * 0x10000);
        int half[128];
        for (int i = 0; i < 64; i++) half[i] = SINE_QUARTER[i];
        for (int i = 0; i < 64; i++) half[64 + i] = SINE_QUARTER[64 - i];
        for (int i = 0; i < 128; i++) {
            sine_table[i] = half[i];
            sine_table[128 + i] = -half[i];
        }
    }
} tables_init;

static const long long U32 = 0xFFFFFFFFLL;

static long long floordiv(long long a, long long b) {
    long long q = a / b;
    if ((a % b != 0) && ((a < 0) != (b < 0))) q--;
    return q;
}
static long long floormod(long long a, long long b) {
    long long r = a % b;
    if (r != 0 && ((r < 0) != (b < 0))) r += b;
    return r;
}
static double pymod(double a, double b) {
    double r = std::fmod(a, b);
    if (r != 0 && ((r < 0) != (b < 0))) r += b;
    return r;
}
static int s8(long long v) {
    v &= 0xFF;
    return (int)(v & 0x80 ? v - 0x100 : v);
}
static long long s16(long long v) {
    v &= 0xFFFF;
    return v & 0x8000 ? v - 0x10000 : v;
}

// numpy's mean of a short row (pairwise summation).
static double mean_of(const double* v, int n) {
    if (n < 8) {
        double s = 0.0;
        for (int i = 0; i < n; i++) s += v[i];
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

// ------------------------------------------------------------------ Sample

const std::vector<double>& Sample::hq_data() const {
    if (hq_.empty()) {
        size_t count = std::min<size_t>((size_t)(length + 1), data.size());
        std::vector<double> pcm(data.begin(), data.begin() + count);
        std::vector<double> body, tail;
        if (looped()) {
            size_t end = std::min<size_t>((size_t)loop_end, pcm.size());
            body.assign(pcm.begin(), pcm.begin() + end);
            size_t ls = std::min<size_t>((size_t)loop_start, end);
            std::vector<double> loop(pcm.begin() + ls, pcm.begin() + end);
            for (int i = 0; i < 4; i++) tail.push_back(loop.empty() ? 0.0 : loop[i % loop.size()]);
        } else {
            size_t end = std::min<size_t>((size_t)std::max<long long>(length, 1), pcm.size());
            body.assign(pcm.begin(), pcm.begin() + end);
            tail.assign(4, 0.0);
        }
        if (!body.empty()) hq_.push_back(body[0]);
        hq_.insert(hq_.end(), body.begin(), body.end());
        hq_.insert(hq_.end(), tail.begin(), tail.end());
    }
    return hq_;
}

// ------------------------------------------------------------------ PSG (psg.py)

static const double DUTY_CYCLES[4] = {0.125, 0.25, 0.5, 0.75};
static const double CHANNEL_FULL_SCALE = 0.25;

static const std::vector<double>& lfsr(int width) {
    static std::vector<double> seqs[2];
    auto& out = seqs[width == 7];
    if (out.empty()) {
        int x = width == 15 ? 0x4000 : 0x40;
        int tap = width == 15 ? 0x6000 : 0x60;
        for (int i = 0; i < (1 << width) - 1; i++) {
            int carry = x & 1;
            x >>= 1;
            if (carry) x ^= tap;
            out.push_back(carry ? 1.0 : -1.0);
        }
    }
    return out;
}

Psg::Psg(int rate) : rate_(rate) {
    oversample_ = std::max(1, (int)std::nearbyint(192000.0 / rate));
    internal_rate_ = (double)rate * oversample_;
    to_next_step_ = internal_rate_ / 512;
}

void Psg::write_env(int id, int value) {
    Channel& c = ch_[id];
    if (id == 2) {
        c.length = 256 - (value & 0xFF);
        if (value & 0x8000) wave_volume_ = 0.75;
        else {
            static const double v[4] = {0.0, 1.0, 0.5, 0.25};
            wave_volume_ = v[(value >> 13) & 3];
        }
        return;
    }
    c.length = 64 - (value & 0x3F);
    c.duty = (value >> 6) & 3;
    c.init_volume = (value >> 12) & 0xF;
    c.dac = (value & 0xF800) != 0;
    if (!c.dac) c.on = false;
}

void Psg::write_freq(int id, int value) {
    Channel& c = ch_[id];
    if (id == 3) noise_reg_ = value & 0xFF;
    else c.freq = value & 0x7FF;
    c.length_enabled = value & 0x4000;
    if (value & 0x8000) trigger(id);
}

void Psg::load_wavetable(const std::vector<int>& nibbles) {
    int target = wave_bank_ ^ 1;
    for (int i = 0; i < 32; i++) wave_banks_[target][i] = i < (int)nibbles.size() ? nibbles[i] : 0;
    wave_bank_ ^= 1;
    wave_enabled_ = true;
    ch_[2].dac = true;
}

void Psg::trigger(int id) {
    Channel& c = ch_[id];
    c.on = c.dac;
    c.volume = c.init_volume;
    if (c.length == 0) c.length = id == 2 ? 256 : 64;
    if (id == 0) {
        sweep_shadow_ = c.freq;
        int period = (sweep_reg_ >> 4) & 7, shift = sweep_reg_ & 7;
        sweep_timer_ = period ? period : 8;
        sweep_enabled_ = period != 0 || shift != 0;
        if (shift && sweep_target() > 2047) c.on = false;
    } else if (id >= 2) {
        c.phase = 0.0;
    }
}

int Psg::sweep_target() const {
    int delta = sweep_shadow_ >> (sweep_reg_ & 7);
    return sweep_reg_ & 8 ? sweep_shadow_ - delta : sweep_shadow_ + delta;
}

void Psg::clock_sweep() {
    if (!sweep_enabled_) return;
    sweep_timer_--;
    if (sweep_timer_ > 0) return;
    int period = (sweep_reg_ >> 4) & 7;
    sweep_timer_ = period ? period : 8;
    if (period == 0) return;
    int target = sweep_target();
    if (target > 2047) ch_[0].on = false;
    else if (sweep_reg_ & 7) {
        sweep_shadow_ = ch_[0].freq = target;
        if (sweep_target() > 2047) ch_[0].on = false;
    }
}

void Psg::clock_sequencer() {
    int step = sequencer_step_;
    sequencer_step_ = (step + 1) & 7;
    if (step % 2 == 0)
        for (auto& c : ch_)
            if (c.length_enabled && c.length > 0) {
                c.length--;
                if (c.length == 0) c.on = false;
            }
    if (step == 2 || step == 6) clock_sweep();
}

void Psg::generate(int id, int n, double* out) {
    Channel& c = ch_[id];
    if (id < 2) {
        double inc = (131072.0 / (2048 - c.freq)) / internal_rate_;
        double level = c.volume / 15.0, duty = DUTY_CYCLES[c.duty];
        for (int k = 0; k < n; k++) {
            double phase = pymod(c.phase + inc * k, 1.0);
            out[k] = (phase < duty ? 1.0 : -1.0) * level;
        }
        c.phase = pymod(c.phase + inc * n, 1.0);
        return;
    }
    if (id == 2) {
        double inc = (2097152.0 / (2048 - c.freq)) / internal_rate_;
        const int* table = wave_banks_[wave_bank_];
        for (int k = 0; k < n; k++) {
            long long index = floormod((long long)(c.phase + inc * k), 32);
            out[k] = ((double)table[index] - 7.5) / 7.5 * wave_volume_;
        }
        c.phase = pymod(c.phase + inc * n, 32.0);
        return;
    }
    int divider = noise_reg_ & 7, shift = noise_reg_ >> 4;
    const auto& seq = lfsr(noise_reg_ & 8 ? 7 : 15);
    double inc = shift >= 14 ? 0.0 : (524288.0 / (divider ? (double)divider : 0.5) / (double)(1 << (shift + 1))) / internal_rate_;
    long long len = (long long)seq.size();
    double level = c.volume / 15.0;
    for (int k = 0; k < n; k++) out[k] = seq[floormod((long long)(c.phase + inc * k), len)] * level;
    c.phase = pymod(c.phase + inc * n, (double)len);
}

void Psg::render(int n, std::vector<double>& out) {
    int total = n * oversample_;
    std::vector<double> left(total, 0.0), right(total, 0.0), signal;
    int done = 0;
    while (done < total) {
        int chunk = std::min(total - done, std::max(1, (int)std::ceil(to_next_step_)));
        signal.resize(chunk);
        for (int id = 0; id < 4; id++) {
            Channel& c = ch_[id];
            if (!c.on || (id == 2 && !wave_enabled_)) continue;
            int enable_l = soundcnt_l_ & (0x1000 << id), enable_r = soundcnt_l_ & (0x0100 << id);
            generate(id, chunk, signal.data());
            if (!(enable_l || enable_r)) continue;   // the oscillator still runs while panned off
            double gain_l = ((((soundcnt_l_ >> 4) & 7) + 1) / 8.0), gain_r = (((soundcnt_l_ & 7) + 1) / 8.0);
            for (int k = 0; k < chunk; k++) {
                double s = signal[k] * CHANNEL_FULL_SCALE;
                if (enable_l) left[done + k] += s * gain_l;
                if (enable_r) right[done + k] += s * gain_r;
            }
        }
        done += chunk;
        to_next_step_ -= chunk;
        if (to_next_step_ <= 0) {
            to_next_step_ += internal_rate_ / 512;
            clock_sequencer();
        }
    }
    for (int i = 0; i < n; i++) {
        out[2 * i] += mean_of(&left[(size_t)i * oversample_], oversample_);
        out[2 * i + 1] += mean_of(&right[(size_t)i * oversample_], oversample_);
    }
}

bool Psg::is_silent() const {
    for (auto& c : ch_)
        if (c.on) return false;
    return true;
}

// ------------------------------------------------------------------ mixers (mixer.py)

void Mixer::sampler_load(int id, Sample* sample) {
    SampleStream& s = streams[id];
    s.active = false;
    s.sample = sample;
    if ((sample->loop_start | sample->loop_end) != 0) {
        s.loop_start = sample->loop_start << 14;
        s.loop_end = sample->loop_end << 14;
    } else {
        s.loop_start = sample->length << 14;
        s.loop_end = sample->length << 14;
    }
    long long base = ((long long)AUDIO_SAMPLE_RATE * TUNING_TABLE[sample->pitch & 0x7F]) & U32;
    s.rate = ((((long long)sample->sample_rate << 28) + base - 1) / base) & U32;
}

void Mixer::sampler_start(int id) {
    SampleStream& s = streams[id];
    s.position = 0;
    s.fpos = 0.0;
    s.has_gain = false;
    s.active = true;
}

void Mixer::sampler_set_frequency(int id, long long frequency) {
    SampleStream& s = streams[id];
    if (frequency == 0) {
        s.frequency = 0x4000;
        s.has_frequency = false;
    } else {
        __int128 product = (__int128)s.rate * frequency;
        s.frequency = (long long)((product >> 14) & U32);
        s.has_frequency = s.frequency != 0x4000;
    }
}

void Mixer::equalizer_init() {
    eq_state_[0] = eq_state_[1] = 0;
    eq_position_ = 0;
    eq_prev_pos_ = 0;
    clear_eq_scratch();
}

void Mixer::equalizer_set(bool enable, int position, int gain) {
    if (eq_is_global_ != enable) {
        equalizer_init();
        eq_is_global_ = enable;
        eq_position_ = position;
        eq_high_gain_ = gain;
    }
}

FaithfulMixer::FaithfulMixer() : Mixer(12) {
    for (int i = 0; i < 0x400; i++) {
        int v = i < 0x200 ? i : i - 0x400;
        sample_table_[i] = std::max(-128, std::min(127, v));
    }
}

void FaithfulMixer::update_scratch(int n) {
    long long src_r[SCRATCH], src_l[SCRATCH];
    for (int i = 0; i < n; i++) {
        long long idx = i + write_pos_;
        src_r[i] = buf_r_[idx % SIZE];
        src_l[i] = buf_l_[(idx + reverb2_phase_ * 4) % SIZE];
    }
    int low_cut = reverb4_low_cut_, decay = reverb3_decay_;
    long long wet = reverb1_wet_ >> decay;
    long long r2 = reverb_scratch_[0], r3 = reverb_scratch_[1], r12 = reverb_scratch_[2], r4 = reverb_scratch_[3];
    if (wet == 0 && low_cut == 0 && decay == 0) {
        reverb_scratch_[0] = src_r[n - 1];
        reverb_scratch_[1] = 0;
        reverb_scratch_[2] = src_l[n - 1];
        reverb_scratch_[3] = 0;
        for (int i = 0; i < n; i++) scratch_r_[i] = scratch_l_[i] = 0;
        return;
    }
    for (int i = 0; i < n; i++) {
        long long x = src_r[i], y = src_l[i];
        r2 += x - (r2 >> low_cut);
        r3 += x - (r2 >> low_cut) - (r3 >> decay);
        scratch_r_[i] = wet * r3;
        r12 += y - (r12 >> low_cut);
        r4 += y - (r12 >> low_cut) - (r4 >> decay);
        scratch_l_[i] = wet * r4;
    }
    reverb_scratch_[0] = r2;
    reverb_scratch_[1] = r3;
    reverb_scratch_[2] = r12;
    reverb_scratch_[3] = r4;
}

void FaithfulMixer::read_pcm(SampleStream& st, int n, int sampler_gain) {
    long long volume = st.volume + sampler_gain;
    long long vol_r = (st.right_bias * volume) >> 7;
    long long vol_l = (st.left_bias * volume) >> 7;
    const std::vector<int>& wave = st.sample->data;
    long long wave_len = (long long)wave.size();
    long long start = st.loop_start, end = st.loop_end;
    long long s[SCRATCH];
    int count = n;
    if (!st.has_frequency) {
        long long pos = st.position >> 14;
        start >>= 14;
        end >>= 14;
        long long idx[SCRATCH];
        for (int k = 0; k < n; k++) idx[k] = pos + k;
        if (start < end) {
            for (int k = 0; k < n; k++)
                if (idx[k] >= end) idx[k] = start + floormod(idx[k] - end, end - start);
            pos += n;
            if (pos >= end) pos = start + floormod(pos - end, end - start);
        } else {
            if (pos + n >= end) {
                count = (int)std::min<long long>(n, std::max<long long>(end - pos, 1));
                st.active = false;
            }
            pos += count;
        }
        st.position = pos << 14;
        for (int k = 0; k < count; k++) s[k] = wave[(size_t)std::min(idx[k], wave_len - 1)];
    } else {
        long long step = st.frequency & 0x3FFFFF;
        long long pos = st.position;
        long long p[SCRATCH];
        for (int k = 0; k < n; k++) p[k] = pos + step * k;
        if (start < end) {
            for (int k = 0; k < n; k++)
                if (p[k] >= end) p[k] = start + floormod(p[k] - end, end - start);
            pos += step * n;
            if (pos >= end) pos = start + floormod(pos - end, end - start);
        } else {
            if (pos + step * n >= end) {
                int below = 0;
                while (below < n && p[below] < end) below++;   // searchsorted (p rises)
                count = std::max(below, 1);
                st.active = false;
            }
            pos += step * count;
        }
        st.position = pos;
        for (int k = 0; k < count; k++) {
            long long idx = std::min(p[k] >> 14, wave_len - 2);
            long long v = wave[(size_t)idx];
            if (!st.fast_read) v = v + (((wave[(size_t)idx + 1] - v) * (p[k] & 0x3FC0)) >> 14);
            s[k] = v;
        }
    }
    for (int k = 0; k < count; k++) {
        scratch_r_[k] += s[k] * vol_r;
        scratch_l_[k] += s[k] * vol_l;
    }
}

void FaithfulMixer::apply_eq(int n) {
    int position = eq_position_ & 0xFF;
    long long* scratches[2] = {scratch_r_, scratch_l_};
    for (int ch = 0; ch < 2; ch++) {
        long long* x = scratches[ch];
        long long prev = eq_state_[ch];
        if (position < 0x80) {
            long long a = position << 1, b = 0x100 - a;
            for (int i = 0; i < n; i++) prev = x[i] = (b * x[i] + a * prev) >> 8;
        } else {
            long long a = (position - 0x80) << 1, b = 0x100 - a;
            for (int i = 0; i < n; i++) {
                prev = (b * x[i] + a * prev) >> 8;
                x[i] -= prev;
            }
        }
        eq_state_[ch] = prev;
    }
}

void FaithfulMixer::render(int n, std::vector<double>& out) {
    out.assign((size_t)n * 2, 0.0);
    int done = 0;
    const int half = SCRATCH / 2 - 1;
    int eq_position = eq_position_ & 0xFF;
    if (eq_prev_pos_ >= 0 && eq_position > 127) {
        eq_state_[0] = eq_state_[1] = 0;
    } else if (eq_prev_pos_ < 0 && eq_position <= 127) {
        eq_state_[0] = scratch_r_[half];
        eq_state_[1] = scratch_l_[half];
    }
    eq_prev_pos_ = eq_position > 127 ? eq_position - 0x100 : eq_position;

    while (done < n) {
        int batch = std::min(SCRATCH, n - done);
        update_scratch(batch);
        bool none = true, eq_used = false;
        int eq_gain = 0;
        for (auto& s : streams)
            if (s.active && (s.equalize || eq_is_global_)) {
                none = false;
                eq_used = true;
                if (eq_position > 127) eq_gain = eq_high_gain_for(s, eq_position);
                read_pcm(s, batch, eq_gain);
            }
        if (eq_used) apply_eq(batch);
        for (auto& s : streams)
            if (s.active && !s.equalize && !eq_is_global_) {
                none = false;
                read_pcm(s, batch, 0);
            }
        for (int side = 0; side < 2; side++) {
            long long* scratch = side == 0 ? scratch_r_ : scratch_l_;
            long long* buf = side == 0 ? buf_r_ : buf_l_;
            int column = side == 0 ? 1 : 0;
            for (int i = 0; i < batch; i++) {
                int index = (int)((scratch[i] >> 7) & 0x3FF);
                int pcm = sample_table_[index];
                if (none && index == 0x3FF) pcm = 0;
                buf[(i + write_pos_) % SIZE] = pcm;
                out[2 * (size_t)(done + i) + column] = pcm;
            }
        }
        write_pos_ = (write_pos_ + batch) % SIZE;
        done += batch;
    }
    for (auto& v : out) v /= 128.0;
}

// The one-pole y[n] = (1 - k) y[n-1] + k x[n], as scipy's lfilter computes it.
static double one_pole(const double* x, double* y, int n, double k, double state) {
    if (k >= 1.0) {
        for (int i = 0; i < n; i++) y[i] = x[i];
        return n ? x[n - 1] : state;
    }
    double z = (1.0 - k) * state;
    for (int i = 0; i < n; i++) {
        y[i] = z + k * x[i];
        z = (1.0 - k) * y[i];
    }
    return n ? y[n - 1] : state;
}

HqMixer::HqMixer(int rate_, int voices) : Mixer(voices) {
    rate = rate_;
    scale_ = (double)rate / AUDIO_SAMPLE_RATE;
    hist_len_ = (int)(1568 * scale_) + 2;
    hist_[0].assign(hist_len_, 0.0);
    hist_[1].assign(hist_len_, 0.0);
    max_block_ = std::max(16, (int)((1568 - 127 * 4) * scale_) - 1);
}

void HqMixer::equalizer_init() {
    Mixer::equalizer_init();
    eq_state_f_[0] = eq_state_f_[1] = 0.0;
}

void HqMixer::reverb(int n, double* acc_r, double* acc_l) {
    int low_cut = reverb4_low_cut_, decay = reverb3_decay_;
    int wet = reverb1_wet_ >> decay;
    long long delays[2] = {(long long)std::nearbyint(1568 * scale_),
                           (long long)std::nearbyint((1568 - reverb2_phase_ * 4) * scale_)};
    double k1 = 1.0 - rate_coeff(1.0 - std::pow(2.0, -low_cut));
    double k2 = 1.0 - rate_coeff(1.0 - std::pow(2.0, -decay));
    double gain = wet * std::pow(2.0, decay) / 128.0;
    std::vector<double> x(n), low(n), diff(n), y(n);
    for (int ch = 0; ch < 2; ch++) {
        double* acc = ch == 0 ? acc_r : acc_l;
        for (int i = 0; i < n; i++) x[i] = hist_[ch][(size_t)floormod(i + hist_pos_ - delays[ch], hist_len_)];
        reverb_state_[ch * 2] = one_pole(x.data(), low.data(), n, k1, reverb_state_[ch * 2]);
        for (int i = 0; i < n; i++) diff[i] = x[i] - low[i];
        reverb_state_[ch * 2 + 1] = one_pole(diff.data(), y.data(), n, k2, reverb_state_[ch * 2 + 1]);
        if (gain)
            for (int i = 0; i < n; i++) acc[i] += gain * y[i];
    }
}

void HqMixer::read_pcm(SampleStream& st, int n, double* acc_r, double* acc_l, int sampler_gain, const double* ramp) {
    const Sample& sample = *st.sample;
    const std::vector<double>& wave = sample.hq_data();
    double step = st.has_frequency ? (st.frequency & 0x3FFFFF) / 16384.0 : sample.fixed_step;
    step /= scale_;
    std::vector<double> p(n);
    for (int k = 0; k < n; k++) p[k] = st.fpos + step * k;
    double next = st.fpos + step * n;
    int count = n;
    if (sample.looped()) {
        double start = (double)sample.loop_start, end = (double)sample.loop_end;
        for (int k = 0; k < n; k++)
            if (p[k] >= end) p[k] = start + pymod(p[k] - end, end - start);
        if (next >= end) next = start + pymod(next - end, end - start);
    } else {
        long long e = (sample.loop_start | sample.loop_end) ? sample.loop_end : sample.length;
        e = std::min<long long>(std::max<long long>(e, 1), (long long)wave.size() - 5);
        double end = (double)e;
        if (next >= end) {
            int below = 0;
            while (below < n && p[below] < end) below++;
            count = below;
            st.active = false;
        }
    }
    st.fpos = next;
    long long volume = st.volume + sampler_gain;
    double target[2] = {st.right_bias * volume / 16384.0, st.left_bias * volume / 16384.0};
    double previous[2] = {st.has_gain ? st.gain[0] : target[0], st.has_gain ? st.gain[1] : target[1]};
    st.gain[0] = target[0];
    st.gain[1] = target[1];
    st.has_gain = true;
    if (count == 0) return;
    std::vector<double> s(count);
    for (int k = 0; k < count; k++) {
        long long i = (long long)p[k];
        double t = p[k] - (double)i;
        i += 1;   // the leading guard sample
        double v;
        if (st.fast_read) {
            v = wave[(size_t)i];
        } else {
            double y0 = wave[(size_t)(i - 1)], y1 = wave[(size_t)i], y2 = wave[(size_t)(i + 1)], y3 = wave[(size_t)(i + 2)];
            double c1 = 0.5 * (y2 - y0);
            double c2 = y0 - 2.5 * y1 + 2.0 * y2 - 0.5 * y3;
            double c3 = 0.5 * (y3 - y0) + 1.5 * (y1 - y2);
            v = ((c3 * t + c2) * t + c1) * t + y1;
        }
        s[k] = v / 128.0;
    }
    double* accs[2] = {acc_r, acc_l};
    for (int side = 0; side < 2; side++) {
        double g0 = previous[side], g1 = target[side];
        double* acc = accs[side];
        if (g0 == g1)
            for (int k = 0; k < count; k++) acc[k] += s[k] * g1;
        else
            for (int k = 0; k < count; k++) acc[k] += s[k] * (g0 + (g1 - g0) * ramp[k]);
    }
}

void HqMixer::apply_eq(int n, double* acc_r, double* acc_l) {
    int position = eq_position_ & 0xFF;
    bool high_pass = position >= 0x80;
    double feedback = (((high_pass ? position - 0x80 : position)) << 1) / 256.0;
    double k = 1.0 - rate_coeff(feedback);
    std::vector<double> low(n);
    double* accs[2] = {acc_r, acc_l};
    for (int ch = 0; ch < 2; ch++) {
        double* acc = accs[ch];
        eq_state_f_[ch] = one_pole(acc, low.data(), n, k, eq_state_f_[ch]);
        if (high_pass)
            for (int i = 0; i < n; i++) acc[i] -= low[i];
        else
            for (int i = 0; i < n; i++) acc[i] = low[i];
    }
}

void HqMixer::render(int n, std::vector<double>& out) {
    out.assign((size_t)n * 2, 0.0);
    int done = 0;
    int eq_position = eq_position_ & 0xFF;
    if (eq_prev_pos_ >= 0 && eq_position > 127) {
        eq_state_f_[0] = eq_state_f_[1] = 0.0;
    } else if (eq_prev_pos_ < 0 && eq_position <= 127) {
        eq_state_f_[0] = last_out_[0];
        eq_state_f_[1] = last_out_[1];
    }
    eq_prev_pos_ = eq_position > 127 ? eq_position - 0x100 : eq_position;
    std::vector<double> acc_r, acc_l, ramp;
    while (done < n) {
        int batch = std::min(max_block_, n - done);
        acc_r.assign(batch, 0.0);
        acc_l.assign(batch, 0.0);
        ramp.resize(batch);
        for (int i = 0; i < batch; i++) ramp[i] = (double)(i + 1) / batch;
        reverb(batch, acc_r.data(), acc_l.data());
        bool eq_used = false;
        int eq_gain = 0;
        for (auto& s : streams)
            if (s.active && (s.equalize || eq_is_global_)) {
                eq_used = true;
                if (eq_position > 127) eq_gain = eq_high_gain_for(s, eq_position);
                read_pcm(s, batch, acc_r.data(), acc_l.data(), eq_gain, ramp.data());
            }
        if (eq_used) apply_eq(batch, acc_r.data(), acc_l.data());
        for (auto& s : streams)
            if (s.active && !s.equalize && !eq_is_global_) read_pcm(s, batch, acc_r.data(), acc_l.data(), 0, ramp.data());
        for (int i = 0; i < batch; i++) {
            size_t idx = (size_t)((i + hist_pos_) % hist_len_);
            hist_[0][idx] = std::min(1.0, std::max(-1.0, acc_r[i]));
            hist_[1][idx] = std::min(1.0, std::max(-1.0, acc_l[i]));
        }
        hist_pos_ = (hist_pos_ + batch) % hist_len_;
        last_out_[0] = acc_r[batch - 1];
        last_out_[1] = acc_l[batch - 1];
        for (int i = 0; i < batch; i++) {
            out[2 * (size_t)(done + i)] = acc_l[i];
            out[2 * (size_t)(done + i) + 1] = acc_r[i];
        }
        done += batch;
    }
}

// ------------------------------------------------------------------ sequencer (engine.py)

enum { MOD_VIBRATO, MOD_TREMOLO, MOD_PANNING };
enum { ADSR_ATTACK, ADSR_DECAY, ADSR_SUSTAIN, ADSR_RELEASE, ADSR_FORCE_STOP };
enum { LFO_DISABLED, LFO_PRE_DELAY, LFO_ATTACK, LFO_SUSTAIN };
enum { LFO_MODE_DISABLED, LFO_MODE_KEYPRESS, LFO_MODE_CONSTANT };
enum { FADE_RESET, FADE_IN, FADE_OUT_CLEAR, FADE_OUT_PAUSE };
enum { META_OTHER, META_TRACK_END, META_LOOP_START, META_LOOP_END };
enum { READER_CONTINUE, READER_STOP, READER_LOOP };
const int PSG_NOISE = 3, SOUND_RESET = 1 << 15, TIMED_SOUND = 1 << 14, SWEEP_DECREASE = 1 << 3;
const long long ENVELOPE_MAX = 127LL << 16;

static long long clocks_per_frame(long long tempo, long long speed, long long quarter) {
    return ((tempo * speed * quarter) & U32) / 3600;
}
static int bias_r(int panning) { return panning >= 64 ? 127 : panning * 2; }
static int bias_l(int panning) { return panning < 64 ? 127 : (127 - panning) * 2; }
static long long key_to_freq(int key) {
    key &= 0xFF;
    if (key > 127) key = key < 191 ? 127 : 0;
    return TUNING_TABLE[key];
}
static int psg_frequency(long long freq) {
    if (freq == 0) return 0;
    return (int)std::max<long long>(0, std::min<long long>(0x7FF, 0x800 - (floordiv(0x400000, freq) >> 5)));
}
static int psg_volume(long long vol) {
    long long env = vol >> 3;
    env += env >> 1;
    return (int)std::min<long long>(env, 0xF);
}

void Engine::MidiChannel::init() {
    int wheel = volume_wheel;
    *this = MidiChannel();
    volume_wheel = wheel;
}

void Engine::MidiBus::init() {
    volume_a = volume_b = 100;
    volume_track_map = key = panning = pitch = 0;
    total_channels = (int)channels.size();
    for (auto& c : channels) c.init();
    priority = 0;
    for (int& k : key_mod_scale) k = 0;
}

Engine::Engine(const GameData& data, Mixer& mixer, Psg& psg) : data_(data), mixer_(mixer), psg_(psg) {
    voices_ = (int)mixer.streams.size();
    pool_.resize(voices_);
    static const int tracks[13] = {15, 12, 12, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5};
    for (int i = 0; i < 13; i++) {
        SoundPlayer p;
        p.index = i;
        p.total_tracks = tracks[i];
        p.priority_enabled = i >= 3;
        p.bus.channels.resize(tracks[i]);
        p.bus.init();
        p.readers.resize(tracks[i]);
        players.push_back(std::move(p));
    }
}

int Engine::midi_random(int range) {
    random_state_ = (random_state_ * 109 + 1021) & 0xFFFF;
    return (int)(((long long)(range & 0xFFFF) * random_state_) >> 16);
}

void Engine::lfo_init(int delay, int attack, int period, int offset, int end_pos) {
    lfo_.stage = LFO_DISABLED;
    lfo_.output = 0;
    lfo_.clocks = 0;
    lfo_.delay = delay;
    lfo_.attack = attack;
    lfo_.rate = period ? ((1 << 16) / period) & 0xFFFF : 0;
    lfo_.offset = offset;
    lfo_.end_pos = end_pos;
}
void Engine::lfo_start() {
    lfo_.stage = LFO_PRE_DELAY;
    lfo_.clocks = 0;
    lfo_.output = 0;
}
void Engine::lfo_stop() {
    lfo_.stage = LFO_DISABLED;
    lfo_.clocks = 0;
    lfo_.output = 0;
}
void Engine::lfo_update(long long clocks) {
    Lfo& l = lfo_;
    if (l.stage == LFO_DISABLED) {
        l.output = 0;
    } else if (l.stage == LFO_PRE_DELAY) {
        l.clocks += clocks;
        l.output = 0;
        if ((l.clocks >> 8) >= l.delay) {
            l.clocks = 0;
            l.stage = LFO_ATTACK;
        }
    } else {
        l.clocks += clocks;
        long long total = l.clocks >> 8;
        long long cycle = ((total * l.rate) & U32) >> 8;
        if (l.end_pos != 0 && cycle > l.end_pos) cycle = l.end_pos;
        cycle += l.offset;
        int output = sine_table[cycle & 0xFF] >> 1;
        output = std::max(-0x80, std::min(0x7F, output));
        if (l.stage == LFO_ATTACK) {
            if (total < l.attack) output = (int)((double)(output * total) / l.attack);
            else l.stage = LFO_SUSTAIN;
        }
        l.output = output;
    }
}

void Engine::channel_update_mod(MidiBus& bus, int track) {
    MidiChannel& ch = bus.channels[track];
    if (ch.mod_delay_count != 0) {
        ch.mod_delay_count--;
        ch.mod_count = 0;
    } else {
        ch.mod_count = (ch.mod_count + ch.mod_speed) & 0xFFFF;
    }
    ch.mod_result = s8(((long long)ch.mod_depth * sine_table[ch.mod_count >> 8]) >> 8);
    long long mod_volume = 128;
    if (ch.mod_type == MOD_TREMOLO) mod_volume = std::max(0LL, std::min(160LL, mod_volume + ch.mod_result));
    if (ch.mod_type == MOD_PANNING) channel_update_panning(bus, track);
    long long bus_volume = (bus.volume_track_map >> track) & 1 ? bus.volume_b : bus.volume_a;
    long long result = (bus_volume * ch.volume * ch.expression * mod_volume) >> 21;
    ch.volume_wheel = (int)std::min<long long>(result, 0xFF);
    if (ch.key_mod_depth != 0 && ch.key_mod_interval != 0) {
        if (ch.key_mod_count == 0) ch.key_mod_count = ch.key_mod_interval;
        ch.key_mod_count--;
    }
}

void Engine::channel_cut(MidiBus& bus, int track) {
    MidiChannel* ch = &bus.channels[track];
    if (ch->volume_wheel == 0) {
        channel_stop(bus, track);
        return;
    }
    for (auto& sc : pool_)
        if (sc.active && sc.channel == ch) sc.adsr_stage = ADSR_FORCE_STOP;
    for (auto& sc : psg_pool_)
        if (sc.active && sc.channel == ch) sc.adsr_stage = ADSR_FORCE_STOP;
}

void Engine::channel_stop(MidiBus& bus, int track) {
    MidiChannel* ch = &bus.channels[track];
    for (int i = 0; i < voices_; i++) {
        auto& sc = pool_[i];
        if (sc.active && sc.channel == ch) {
            sc.active = false;
            mixer_.sampler_stop(i);
        }
    }
    for (auto& sc : psg_pool_)
        if (sc.active && sc.channel == ch) {
            sc.adsr_stage = ADSR_RELEASE;
            sc.adsr_envelope = 0;
        }
}

void Engine::channel_set_priority(MidiBus& bus, int track, int priority) {
    bus.channels[track].priority = (priority + bus.priority) & 0x3FF;
}

void Engine::channel_set_panning(MidiBus& bus, int track, int panning) {
    bus.channels[track].panning = panning & 0x7F;
    channel_update_panning(bus, track);
}

int Engine::channel_get_panning(MidiBus& bus, int track) {
    MidiChannel& ch = bus.channels[track];
    int panning = ch.panning + (bus.panning >> 1);
    if (ch.mod_type == MOD_PANNING) panning += ch.mod_result >> 1;
    return std::max(0, std::min(127, panning));
}

void Engine::channel_update_panning(MidiBus& bus, int track) {
    int panning = channel_get_panning(bus, track);
    MidiChannel* ch = &bus.channels[track];
    int stereo = ch->phase_stereo ? -1 : 1;
    for (int i = 0; i < voices_; i++) {
        auto& sc = pool_[i];
        if (sc.active && sc.channel == ch) {
            // (sic) the per-note offset accumulates across this channel's notes.
            panning = std::max(0, std::min(127, panning + sc.panning));
            mixer_.sampler_set_stereo_bias(i, bias_l(panning), bias_r(panning) * stereo);
        }
    }
}

void Engine::channel_set_bankselect(MidiBus& bus, int track, int args) {
    MidiChannel& ch = bus.channels[track];
    if (args & 0x8000) ch.bank_select = ((ch.bank_select & 0x3F80) | (args << 7)) & 0x3FFF;
    else ch.bank_select = (ch.bank_select & 0x7F) | args;
}

void Engine::channel_set_random_pitch(MidiBus& bus, int track, int range) {
    MidiChannel& ch = bus.channels[track];
    long long lo = floordiv(0x8000, 0x80 + range);
    long long hi = floordiv(0x10000, 0x100 - range);
    ch.random_pitch_floor = (int)lo;
    ch.random_pitch_range = (int)((hi - lo) & 0xFFFF);
    ch.random_pitch_result = 0x100;
}

long long Engine::note_update_pitch(SoundChannel& sc) {
    if (sc.instrument->type == INSTRUMENT_PCM_FIXED) return 0;
    MidiBus& bus = *sc.bus;
    MidiChannel& ch = *sc.channel;
    long long out = sc.frequency;
    if (ch.fixed_pitch) return out;
    int depth = ch.key_mod_depth;
    if (depth != 0 && ch.key_mod_interval != 0 && ch.key_mod_count == 0) {
        int key = sc.key + midi_random(depth * 2 + 1) - depth + bus.key;
        key += bus.key_mod_scale[floormod(key, 12)];
        while (key < 0) key += 12;
        while (key > 127) key -= 12;
        out = key_to_freq(key);
        sc.frequency = out;
        int range = ch.pitch_range;
        sc.pitch_dec_freq = (sc.frequency - key_to_freq(key - range)) & 0xFFFF;
        sc.pitch_inc_freq = (key_to_freq(key + range) - sc.frequency) & 0xFFFF;
        sc.mod_step_freq = s16(key_to_freq(key + ch.mod_range) - sc.frequency);
    }
    long long wheel = ch.pitch_wheel;
    if (wheel != 0x2000) {
        long long range;
        if (wheel < 0x2000) {
            range = sc.pitch_dec_freq;
            out -= range;
        } else {
            range = sc.pitch_inc_freq;
            wheel -= 0x2000;
        }
        long long key = wheel / (0x2000 / 12);
        long long sub = wheel - key * (0x2000 / 12);
        long long kf = STEP_FREQ_TABLE[key];
        long long inc = STEP_FREQ_TABLE[key + 1] - kf;
        inc = kf + floordiv(inc * sub, 0x2000 / 12);
        out += ((inc * range) & U32) >> 16;
    }
    if (bus.pitch != 0) {
        long long key = bus.pitch >> 8, sub = bus.pitch & 0xFF;
        while (key < 0 || key >= 12) {
            if (key < 0) {
                out >>= 1;
                key += 12;
            } else {
                out <<= 1;
                key -= 12;
            }
        }
        long long kf = STEP_FREQ_TABLE[key];
        long long inc = STEP_FREQ_TABLE[key + 1] - kf;
        inc = kf + ((inc * sub) >> 8);
        out += ((inc * (out & U32)) & U32) >> 16;
    }
    if (ch.mod_type == MOD_VIBRATO) out += ((long long)ch.mod_result * sc.mod_step_freq * 8) >> 8;
    if (ch.random_pitch_result != (1 << 8)) out = (out * ch.random_pitch_result) >> 8;
    return out & U32;
}

void Engine::set_sampler_pitch(int id, SoundChannel& sc) { mixer_.sampler_set_frequency(id, note_update_pitch(sc)); }

long long Engine::note_update_volume(const SoundChannel& sc) const {
    if (mute_mask && sc.channel && sc.bus) {
        ptrdiff_t track = sc.channel - sc.bus->channels.data();
        if (track >= 0 && track < 32 && (mute_mask >> track & 1)) return 0;
    }
    if (!sc.channel) return ((long long)sc.velocity * (sc.adsr_envelope >> 16)) >> 7;
    return ((long long)sc.channel->volume_wheel * sc.velocity * (sc.adsr_envelope >> 16)) >> 14;
}

bool Engine::note_update_adsr(SoundChannel& sc) {
    bool finished = false;
    const Instrument& inst = *sc.instrument;
    long long env = sc.adsr_envelope;
    switch (sc.adsr_stage) {
        case ADSR_ATTACK:
            env += inst.attack;
            if (env >= ENVELOPE_MAX) {
                env = ENVELOPE_MAX;
                sc.adsr_stage = ADSR_DECAY;
            }
            break;
        case ADSR_DECAY:
            env -= inst.decay;
            if (env <= inst.sustain) {
                env = inst.sustain;
                sc.adsr_stage = ADSR_SUSTAIN;
            }
            break;
        case ADSR_SUSTAIN:
            env -= inst.fade;
            if (env >= ENVELOPE_MAX) env = ENVELOPE_MAX;
            else if (env <= 0) {
                env = 0;
                finished = true;
            }
            break;
        case ADSR_RELEASE:
            env -= inst.release;
            if (env <= 0) {
                env = 0;
                finished = true;
            }
            break;
        case ADSR_FORCE_STOP:
            env -= inst.release != 0 ? inst.release : (6LL << 16);
            if (env <= 0) {
                env = 0;
                finished = true;
            }
            break;
    }
    sc.adsr_envelope = env & 0xFFFFFF;
    return finished;
}

void Engine::note_update_id(int id) {
    SoundChannel& sc = pool_[id];
    if (!sc.active) return;
    if (mixer_.sampler_is_active(id)) {
        sc.just_started = false;
        if (!sc.channel->fixed_pitch) set_sampler_pitch(id, sc);
        mixer_.sampler_set_volume(id, note_update_volume(sc));
        if (!note_update_adsr(sc)) return;
        mixer_.sampler_stop(id);
    }
    sc.active = false;
}

int Engine::note_get_first_active(MidiChannel* ch, int key) {
    for (int i = 0; i < voices_; i++) {
        auto& sc = pool_[i];
        if (sc.active && sc.channel == ch && sc.key == key && sc.adsr_stage != ADSR_RELEASE) return i;
    }
    return -1;
}

int Engine::note_get_quietest_released() {
    int index = -1;
    long long lowest = 0x10000;
    for (int i = 0; i < voices_; i++) {
        auto& sc = pool_[i];
        if (sc.active && sc.adsr_stage == ADSR_RELEASE) {
            long long v = (long long)sc.channel->volume_wheel * sc.velocity;
            if (v < lowest) {
                lowest = v;
                index = i;
            }
        }
    }
    return index;
}

int Engine::note_get_least_significant(MidiBus& bus, int track, int velocity_in) {
    MidiChannel& ch = bus.channels[track];
    int channel_priority = (ch.priority << 4) + (15 - track);
    long long velocity = (long long)velocity_in * ch.volume_wheel;
    int lowest_priority = channel_priority;
    long long lowest_volume = 0;
    int index = -1;
    for (int i = 0; i < voices_; i++) {
        auto& sc = pool_[i];
        if (!sc.active || sc.priority > lowest_priority) continue;
        long long volume = (long long)sc.velocity * sc.channel->volume_wheel;
        if (sc.priority == lowest_priority) {
            if (lowest_priority == channel_priority && sc.just_started && volume > velocity) continue;
            if (index < 0 || lowest_volume > volume) {
                lowest_volume = volume;
                index = i;
            }
        } else {
            lowest_priority = sc.priority;
            lowest_volume = volume;
            index = i;
        }
    }
    return index;
}

void Engine::note_stop(MidiBus& bus, int track, int key) {
    MidiChannel* ch = &bus.channels[track];
    for (;;) {
        int i = note_get_first_active(ch, key);
        if (i < 0) break;
        pool_[i].adsr_stage = ADSR_RELEASE;
    }
    for (auto& sc : psg_pool_)
        if (sc.active && sc.channel == ch && sc.key == key) sc.adsr_stage = ADSR_RELEASE;
}

void Engine::note_start(MidiBus& bus, int track, int note_key, int velocity) {
    if (velocity == 0) {
        note_stop(bus, track, note_key);
        return;
    }
    MidiChannel& ch = bus.channels[track];
    if (ch.disabled) return;
    Bank* bank = bus.sound_bank;
    if (!bank || ch.inst_patch >= (int)bank->size()) return;
    const Instrument* inst = (*bank)[ch.inst_patch];
    if (!inst) return;
    bool sub_rhythm = false;
    if (inst->type == INSTRUMENT_SUB_RHYTHM || inst->type == INSTRUMENT_SUB_SPLIT) {
        int index = note_key - inst->base_key;
        if (inst->type == INSTRUMENT_SUB_RHYTHM) {
            sub_rhythm = true;
        } else {
            if (index < 0 || index >= (int)inst->key_split.size()) return;
            index = inst->key_split[index];
        }
        if (!inst->sub_bank || index < 0 || index >= (int)inst->sub_bank->size()) return;
        inst = (*inst->sub_bank)[index];
        if (!inst) return;
        if (inst->type == INSTRUMENT_SUB_RHYTHM || inst->type == INSTRUMENT_SUB_SPLIT) return;
    }
    bool is_psg = inst->is_psg();
    int channel_index = -1;
    SoundChannel* sc;
    if (is_psg) {
        sc = &psg_pool_[inst->channel & 3];
    } else {
        channel_index = -1;
        int free = -1;
        for (int i = 0; i < voices_; i++)
            if (!pool_[i].active) {
                free = i;
                break;
            }
        if (free < 0) free = note_get_quietest_released();
        if (free < 0) free = note_get_least_significant(bus, track, velocity);
        channel_index = free;
        if (channel_index < 0) return;
        sc = &pool_[channel_index];
    }
    int key, panning;
    if (!sub_rhythm) {
        key = note_key + bus.key;
        panning = 0;
    } else {
        key = inst->key;
        panning = inst->panning;
        if (panning == 127) panning = 0;
    }
    if (key < 0 || key > 127) return;
    if (!is_psg && inst->type == INSTRUMENT_PCM_FIXED) key = inst->sample->pitch;
    sc->active = false;
    int depth = ch.key_mod_depth;
    if (depth != 0) {
        key += midi_random(depth * 2 + 1) - depth;
        int random_key = key;
        while (random_key < 0) random_key += 12;
        key += bus.key_mod_scale[random_key % 12];
        while (key < 0) key += 12;
        while (key > 127) key -= 12;
    }
    sc->frequency = key_to_freq(key);
    if (is_psg && inst->channel == PSG_NOISE) sc->frequency = key;
    int range = ch.pitch_range;
    sc->pitch_dec_freq = (sc->frequency - key_to_freq(key - range)) & 0xFFFF;
    sc->pitch_inc_freq = (key_to_freq(range + key) - sc->frequency) & 0xFFFF;
    sc->mod_step_freq = s16(key_to_freq(key + ch.mod_range) - sc->frequency);
    sc->key = note_key;
    sc->play_key = key;
    sc->velocity = velocity;
    sc->channel = &ch;
    sc->panning = panning;
    sc->priority = ((ch.priority << 4) + (15 - track)) & 0x7FFF;
    sc->just_started = true;
    sc->bus = &bus;
    sc->adsr_stage = ADSR_ATTACK;
    sc->adsr_envelope = inst->initial & 0xFFFFFF;
    sc->instrument = inst;
    if (ch.random_pitch_range != 0)
        ch.random_pitch_result = (ch.random_pitch_floor + midi_random(ch.random_pitch_range)) & 0xFFFF;
    if (is_psg) {
        psg_start_id(inst->channel & 3);
    } else {
        mixer_.sampler_stop(channel_index);
        mixer_.sampler_load(channel_index, inst->sample);
        mixer_.sampler_set_volume(channel_index, note_update_volume(*sc));
        int phase = ch.phase_stereo ? -1 : 1;
        panning += channel_get_panning(bus, track);
        panning = std::max(0, std::min(127, panning));
        mixer_.sampler_set_stereo_bias(channel_index, bias_l(panning), bias_r(panning) * phase);
        set_sampler_pitch(channel_index, *sc);
        mixer_.sampler_set_enable_fast_resample(channel_index, inst->fast_read);
        mixer_.sampler_set_enable_eq(channel_index, ch.filter_eq);
        mixer_.sampler_start(channel_index);
    }
    ch.mod_delay_count = ch.mod_delay;
    sc->active = true;
}

void Engine::psg_start_id(int id) {
    psg_just_started_[id] = true;
    psg_prev_vol_[id] = 0xFFFF;
    psg_prev_freq_[id] = 0xFFFF;
}

void Engine::psg_silence(int id, SoundChannel& sc) {
    psg_prev_vol_[id] = 0;
    psg_.write_env(id, 0);
    psg_prev_freq_[id] = SOUND_RESET;
    psg_.write_freq(id, SOUND_RESET);
    sc.active = false;
}

void Engine::psg_update_id(int id) {
    SoundChannel& sc = psg_pool_[id];
    if (!sc.active) return;
    const Instrument& inst = *sc.instrument;
    bool just_started = psg_just_started_[id];
    if (inst.length != 0 && !just_started) {
        if (!psg_.channel_on(id)) psg_silence(id, sc);
        return;
    }
    int frequency;
    if (id != PSG_NOISE) {
        frequency = psg_frequency(note_update_pitch(sc));
        if (inst.length != 0) frequency |= TIMED_SOUND;
    } else {
        long long noise = std::max<long long>(21, std::min<long long>(80, sc.frequency));
        frequency = PSG_NOISE_FREQ_TABLE[noise - 21] | (inst.duty_noise << 3);
    }
    int volume = psg_volume(note_update_volume(sc));
    int reset = volume != psg_prev_vol_[id] ? SOUND_RESET : 0;
    if (volume != psg_prev_vol_[id] || frequency != psg_prev_freq_[id]) {
        if (id == 0) {
            int env = (volume << 12) | (inst.duty_tone << 6) | inst.length;
            if (just_started) {
                psg_.write_sweep(inst.sweep != 0 ? inst.sweep : SWEEP_DECREASE);
                psg_.write_env(id, env);
                psg_.write_freq(id, reset | frequency);
                psg_.write_freq(id, frequency | SOUND_RESET);
            } else if (inst.sweep == 0) {
                psg_.write_env(id, env);
                psg_.write_freq(id, reset | frequency);
            }
        } else if (id == 1) {
            psg_.write_env(id, (volume << 12) | (inst.duty_tone << 6) | inst.length);
            psg_.write_freq(id, reset | frequency);
        } else if (id == 2) {
            if (just_started) {
                psg_.write_soundcnt_l(0xFF77);
                frequency |= SOUND_RESET;
                if (inst.wavetable) psg_.load_wavetable(*inst.wavetable);
            }
            psg_.write_env(id, PSG_WAVE_VOL_TABLE[volume >> 2] | inst.length);
            psg_.write_freq(id, frequency);
        } else {
            psg_.write_env(id, (volume << 12) | inst.length);
            psg_.write_freq(id, reset | frequency);
        }
        psg_prev_vol_[id] = volume;
        psg_prev_freq_[id] = frequency;
    }
    psg_just_started_[id] = false;
    if (note_update_adsr(sc)) psg_silence(id, sc);
}

void Engine::psg_update() {
    int controls = 0;
    for (int i = 0; i < 4; i++) {
        psg_update_id(i);
        controls >>= 1;
        SoundChannel& sc = psg_pool_[i];
        if (sc.active) {
            if (sc.channel->panning <= 64) controls |= 1 << 15;
            if (sc.channel->panning >= 64) controls |= 1 << 11;
        }
    }
    psg_.write_soundcnt_l(controls | 0x77);
}

long long Engine::variable_length(const SoundPlayer& p, size_t& pos) const {
    long long time = 0;
    for (;;) {
        if (pos >= p.midi->size()) return time;
        int current = (*p.midi)[pos++];
        time = (time << 7) | (current & 0x7F);
        if (!(current & 0x80)) return time;
    }
}

void Engine::play_header(SoundPlayer& p, const SongHeader& song) {
    if (player_is_playing(p) && p.priority_enabled && !p.is_paused && p.song->priority > song.priority) return;
    MidiBus& bus = p.bus;
    for (int i = 0; i < bus.total_channels; i++) channel_stop(bus, i);
    bus.init();
    bus.sound_bank = song.bank < (int)data_.banks.size() ? data_.banks[song.bank] : nullptr;
    bus.volume_a = song.volume;
    bus.priority = song.priority & 0xFF;
    for (int i = 0; i < bus.total_channels; i++) channel_set_priority(bus, i, 0);
    p.song = &song;
    p.song_volume = song.volume;
    p.midi = &song.midi;
    const Bytes& data = song.midi;
    auto be32_at = [&](size_t at) -> long long {
        long long v = 0;
        for (size_t i = at; i < at + 4 && i < data.size(); i++) v = v << 8 | data[i];
        return v;
    };
    auto be16_at = [&](size_t at) -> long long {
        long long v = 0;
        for (size_t i = at; i < at + 2 && i < data.size(); i++) v = v << 8 | data[i];
        return v;
    };
    size_t pos = 4;
    long long chunk = be32_at(pos);
    pos += 4;
    long long track_total = be16_at(pos + 2);
    p.used_tracks = (int)std::min<long long>(track_total & 0x1F, p.total_tracks);
    p.midi_quarter_note = be16_at(pos + 4);
    pos += chunk;
    for (int i = 0; i < p.used_tracks; i++) {
        TrackReader& r = p.readers[i];
        pos += 4;
        chunk = be32_at(pos);
        pos += 4;
        size_t start = pos;
        pos += chunk;
        r.active = true;
        r.start_pos = start;
        size_t cur = start;
        long long clocks = variable_length(p, cur);
        r.current_pos = cur;
        r.clocks_this_frame = clocks << 8;
        r.clocks_passed = clocks;
        r.active_at_loop = false;
        r.within_loop = false;
    }
    p.within_loop = false;
    p.is_paused = false;
    p.clocks_per_frame = 1;
    p.volume_a = 1 << 8;
    p.player_speed = 1 << 8;
    p.volume_b = 1 << 8;
    p.volume_fade_type = FADE_RESET;
    p.volume_fade_env = 1 << 15;
    p.volume_fade_spd = 0;
    p.rvb1_wet = p.rvb2_phase = p.rvb3_decay = p.rvb4_low_cut = 64;
    p.clocks_passed_at_loop = 0;
    p.loop_count = 0;
}

Engine::SoundPlayer& Engine::play(const SongHeader& song) {
    SoundPlayer& p = players[std::min<int>(std::max(song.player, 0), (int)players.size() - 1)];
    play_header(p, song);
    return p;
}

void Engine::player_stop(SoundPlayer& p) {
    for (int i = 0; i < p.bus.total_channels; i++) channel_cut(p.bus, i);
    p.song = nullptr;
}

void Engine::player_set_pause(SoundPlayer& p, bool pause) {
    p.is_paused = pause;
    if (pause)
        for (int i = 0; i < p.bus.total_channels; i++) channel_stop(p.bus, i);
}

bool Engine::player_is_playing(const SoundPlayer& p) const {
    if (!p.song) return false;
    for (int i = 0; i < p.used_tracks; i++)
        if (p.readers[i].active) return true;
    return false;
}

void Engine::midi_player_set_speed(SoundPlayer& p, long long speed) {
    p.player_speed = speed & 0xFFFF;
    long long cpf = clocks_per_frame(p.midi_tempo, p.player_speed, p.midi_quarter_note);
    p.clocks_per_frame = std::max<long long>(cpf, 1);
}

void Engine::set_volume_fade(SoundPlayer& p, int type, long long duration) {
    if (type == FADE_RESET) {
        p.volume_fade_env = 1 << 15;
        p.volume_fade_spd = 0;
    } else if (type == FADE_IN) {
        duration = std::max<long long>(duration, 1);
        if (p.volume_fade_type == FADE_RESET) p.volume_fade_env = 0;
        p.volume_fade_spd = (1 << 15) / duration;
        p.is_paused = false;
    } else {
        if (p.volume_fade_type == FADE_RESET) p.volume_fade_env = 1 << 15;
        if (duration > 0) {
            p.volume_fade_spd = (1 << 15) / duration;
        } else {
            p.volume_fade_env = 0;
            p.volume_fade_spd = 1;
            if (type == FADE_OUT_CLEAR) {
                type = FADE_RESET;
                player_stop(p);
            } else {
                player_set_pause(p, true);
            }
        }
    }
    p.volume_fade_type = type;
}

void Engine::midi_player_fade_out_to_stop(SoundPlayer& p, long long duration) { set_volume_fade(p, FADE_OUT_CLEAR, duration); }

void Engine::parse_sysex(SoundPlayer& p, size_t pos) {
    int type = at(p, pos);
    pos++;
    if (type == 0) {
        mixer_.equalizer_reset();
        lfo_mode_ = LFO_MODE_DISABLED;
        lfo_depth_ = (at(p, pos) * 2) & 0xFF;
        int v[5];
        for (int i = 1; i <= 5; i++) v[i - 1] = (at(p, pos + i) * 2) & 0xFF;
        lfo_init(v[0], v[1], v[2], v[3], v[4]);
        mixer_.equalizer_set_high_gain(at(p, pos + 6));
        lfo_player_ = &p;
    } else if (type == 1) {
        for (int i = 0; i < 12; i++) p.bus.key_mod_scale[i] = s8(at(p, pos + i) - 64);
    }
}

int Engine::parse_meta(SoundPlayer& p, size_t& pos) {
    int event = at(p, pos);
    size_t start = pos + 1;
    long long length = variable_length(p, start);
    size_t end = start + (size_t)length;
    int result = META_OTHER;
    if (event == 0x06) {
        if (length == 1 && at(p, start) == '[' && start < p.midi->size()) result = META_LOOP_START;
        else if (length == 1 && at(p, start) == ']' && start < p.midi->size()) result = META_LOOP_END;
    } else if (event == 0x2F) {
        result = META_TRACK_END;
    } else if (event == 0x51) {
        long long value = (long long)at(p, start) << 16 | at(p, start + 1) << 8 | at(p, start + 2);
        long long tempo = value ? 60000000 / value : 0;
        p.midi_tempo = (int)(tempo & 0x1FF);
        new_delta_time_ = clocks_per_frame(tempo, p.player_speed, p.midi_quarter_note);
    }
    pos = end;
    return result;
}

void Engine::parse_controller(SoundPlayer& p, int track, int controller, int value) {
    MidiBus& bus = p.bus;
    MidiChannel& ch = bus.channels[track];
    switch (controller) {
        case 0x00: channel_set_bankselect(bus, track, value | 0x8000); break;
        case 0x01: ch.mod_depth = value & 0x7F; break;
        case 0x07: ch.volume = value & 0x7F; break;
        case 0x0A: channel_set_panning(bus, track, value); break;
        case 0x0B: ch.expression = value & 0x7F; break;
        case 0x14: ch.pitch_range = value; break;
        case 0x15: ch.mod_speed = (value << 8) & 0xFFFF; break;
        case 0x16: ch.mod_type = value & 3; break;
        case 0x1A: ch.mod_delay = value; break;
        case 0x20: channel_set_bankselect(bus, track, value); break;
        case 0x21: channel_set_priority(bus, track, value); break;
        case 0x0E: comm_var_current_ = value; break;
        case 0x10:
            if (comm_var_current_ < 4) comm_vars_[comm_var_current_] = value;
            break;
        case 0x48: ch.filter_eq = value & 1; break;
        case 0x49:
            lfo_mode_ = value;
            if (value == LFO_MODE_DISABLED || value == LFO_MODE_KEYPRESS) lfo_stop();
            else if (value == LFO_MODE_CONSTANT) {
                mixer_.equalizer_reset();
                lfo_start();
            }
            break;
        case 0x4A:
            lfo_mode_ = LFO_MODE_DISABLED;
            lfo_stop();
            mixer_.equalizer_reset();
            mixer_.equalizer_set_position(value * 2 - 0x80);
            break;
        case 0x4C: lfo_depth_ = (value * 2) & 0xFF; break;
        case 0x4D: mixer_.equalizer_set_high_gain(value); break;
        case 0x4B:
            ch.phase_stereo = value & 1;
            channel_set_panning(bus, track, ch.panning);
            break;
        case 0x4E: p.rvb1_wet = s8(value); break;
        case 0x4F: p.rvb2_phase = s8(value); break;
        case 0x50: p.rvb3_decay = s8(value); break;
        case 0x51: p.rvb4_low_cut = s8(value); break;
        case 0x52: channel_set_random_pitch(bus, track, value); break;
        case 0x53: ch.key_mod_depth = value; break;
        case 0x54:
            ch.key_mod_interval = value;
            ch.key_mod_count = value;
            break;
    }
}

int Engine::read_track(SoundPlayer& p, int track) {
    int end_type = READER_CONTINUE;
    TrackReader& reader = p.readers[track];
    size_t pos = reader.current_pos;
    int command = at(p, pos);
    if (command & 0x80) {
        reader.command = command;
        pos++;
    }
    command = reader.command;
    if (command >= 0xF0) {
        int low = command & 0x0F;
        if (low == 0x0F) {
            int event = parse_meta(p, pos);
            if (event == META_TRACK_END) {
                p.bus.channels[track].mod_speed = 0;
                return READER_STOP;
            }
            if (event == META_LOOP_START) {
                if (!p.within_loop) {
                    reader.active_at_loop = reader.active;
                    reader.command_at_loop = reader.command;
                    reader.loop_start_pos = pos;
                    reader.within_loop = true;
                    p.clocks_passed_at_loop = reader.clocks_passed;
                    p.within_loop = true;
                }
            } else if (event == META_LOOP_END) {
                if (p.within_loop) {
                    for (int i = 0; i < p.used_tracks; i++) {
                        TrackReader& r = p.readers[i];
                        r.active = r.active_at_loop;
                        r.command = r.command_at_loop;
                        if (&r == &reader) pos = reader.loop_start_pos;
                        else {
                            r.current_pos = r.loop_start_pos;
                            r.clocks_this_frame = reader.clocks_this_frame;
                        }
                        channel_cut(p.bus, i);
                    }
                    end_type = READER_LOOP;
                    p.loop_count++;
                }
            }
        } else {
            long long length = variable_length(p, pos);
            if (low == 0x00) parse_sysex(p, pos);
            pos += (size_t)length;
        }
    } else {
        int message = command & 0xF0;
        switch (message) {
            case 0x80:
                if (note_queue_.size() < 20) note_queue_.push_back({track & 0xF, at(p, pos) & 0x7F, 0});
                pos += 2;
                break;
            case 0x90:
                if (note_queue_.size() < 20) note_queue_.push_back({track & 0xF, at(p, pos) & 0x7F, at(p, pos + 1) & 0x7F});
                pos += 2;
                break;
            case 0xA0: pos += 2; break;
            case 0xB0:
                parse_controller(p, track, at(p, pos), at(p, pos + 1));
                pos += 2;
                break;
            case 0xC0:
                p.bus.channels[track].inst_patch = at(p, pos) & 0x7F;
                pos += 1;
                break;
            case 0xD0: pos += 1; break;
            case 0xE0:
                p.bus.channels[track].pitch_wheel = (at(p, pos) & 0x7F) | ((at(p, pos + 1) & 0x7F) << 7);
                pos += 2;
                break;
        }
    }
    reader.current_pos = pos;
    return end_type;
}

void Engine::update_track(SoundPlayer& p, int track) {
    TrackReader& reader = p.readers[track];
    if (!reader.active) return;
    MidiBus& bus = p.bus;
    bool any_note = false;
    note_queue_.clear();
    while (reader.clocks_this_frame < p.clocks_per_frame) {
        if (p.within_loop && !reader.within_loop && reader.clocks_passed >= p.clocks_passed_at_loop) {
            reader.active_at_loop = reader.active;
            reader.command_at_loop = reader.command;
            reader.loop_start_pos = reader.current_pos;
            reader.within_loop = true;
        }
        if (read_track(p, track) == READER_STOP) {
            reader.active = false;
            channel_cut(bus, track);
            return;
        }
        if (reader.current_pos >= p.midi->size() + 16) {   // ran off the end (Python would raise)
            reader.active = false;
            channel_cut(bus, track);
            return;
        }
        size_t cur = reader.current_pos;
        long long clocks = variable_length(p, cur);
        reader.current_pos = cur;
        if (clocks != 0) {
            for (auto& n : note_queue_) {
                if (n.velocity != 0) {
                    note_start(bus, n.track, n.key, n.velocity);
                    any_note = true;
                } else {
                    note_stop(bus, n.track, n.key);
                }
            }
            note_queue_.clear();
        }
        reader.clocks_this_frame += clocks << 8;
        reader.clocks_passed += clocks;
    }
    reader.clocks_this_frame -= p.clocks_per_frame;
    if (any_note && bus.channels[track].filter_eq && lfo_mode_ == LFO_MODE_KEYPRESS) {
        mixer_.equalizer_reset();
        lfo_start();
    }
}

void Engine::update_volume_fade(SoundPlayer& p) {
    int fade = p.volume_fade_type;
    if (fade == FADE_IN) {
        p.volume_fade_env = (p.volume_fade_env + p.volume_fade_spd) & 0xFFFF;
        if (p.volume_fade_env >= (1 << 15)) {
            p.volume_fade_type = FADE_RESET;
            p.volume_fade_env = 1 << 15;
            p.volume_fade_spd = 0;
        }
    } else if (fade == FADE_OUT_CLEAR) {
        if (p.volume_fade_env < p.volume_fade_spd) {
            p.volume_fade_type = FADE_RESET;
            p.volume_fade_env = 0;
            player_stop(p);
        } else {
            p.volume_fade_env -= p.volume_fade_spd;
        }
    } else if (fade == FADE_OUT_PAUSE) {
        if (p.volume_fade_env < p.volume_fade_spd) {
            p.volume_fade_env = 0;
            player_set_pause(p, true);
        } else {
            p.volume_fade_env -= p.volume_fade_spd;
        }
    }
    MidiBus& bus = p.bus;
    long long product = ((p.song_volume * p.volume_a * p.volume_fade_env) & U32) >> 8;
    bus.volume_a = std::min<long long>(product >> 15, 0xFF);
    bus.volume_b = std::min<long long>((((product >> 8) * p.volume_b) & U32) >> 15, 0xFF);
    bus.volume_track_map = p.volume_track_map;
}

void Engine::update_sequence(SoundPlayer& p) {
    if (!p.song || p.is_paused) return;
    new_delta_time_ = 0;
    for (int i = 0; i < p.used_tracks; i++) update_track(p, i);
    if (new_delta_time_ != 0) p.clocks_per_frame = new_delta_time_;
    bool any = false;
    for (int i = 0; i < p.used_tracks; i++) any |= p.readers[i].active;
    if (!any) p.song = nullptr;
}

void Engine::midi_sound_main() {
    int r0 = reverb_controls_[0], r1 = reverb_controls_[1], r2 = reverb_controls_[2], r3 = reverb_controls_[3];
    for (auto& p : players) {
        update_volume_fade(p);
        update_sequence(p);
        for (int i = 0; i < p.bus.total_channels; i++) channel_update_mod(p.bus, i);
        if (p.song) {
            r0 -= (64 * 2) - (p.rvb1_wet * 2);
            r1 -= 64 - p.rvb2_phase;
            r2 -= 64 - p.rvb3_decay;
            r3 -= 64 - p.rvb4_low_cut;
        }
    }
    if (lfo_player_ && lfo_mode_ != LFO_MODE_DISABLED) {
        long long clocks = clocks_per_frame(lfo_player_->midi_tempo, lfo_player_->player_speed, 24);
        lfo_update(clocks);
        mixer_.equalizer_set_position((lfo_.output * lfo_depth_) >> 8);
    }
    for (int i = 0; i < voices_; i++) note_update_id(i);
    psg_update();
    auto clamp = [](int v) { return std::max(0, std::min(127, v)); };
    mixer_.set_reverb(clamp(r0), clamp(r1), clamp(r2), clamp(r3));
}

bool Engine::is_idle() const {
    for (auto& p : players)
        if (p.song && !p.is_paused) return false;
    for (auto& sc : pool_)
        if (sc.active) return false;
    for (auto& sc : psg_pool_)
        if (sc.active) return false;
    return true;
}

// ------------------------------------------------------------------ Player (render.py)

Player::Player(const GameData& data, bool hq_, bool reverb) : hq(hq_) {
    if (hq) mixer = std::make_unique<HqMixer>(48000, 12);
    else mixer = std::make_unique<FaithfulMixer>();
    rate = mixer->rate;
    psg = std::make_unique<Psg>(rate);
    engine = std::make_unique<Engine>(data, *mixer, *psg);
    if (reverb) engine->midi_player_set_reverb(35, 2, 2, 4);
    else engine->midi_player_set_reverb(0, 0, 0, 0);
}

Engine::SoundPlayer& Player::play(const SongHeader& song, std::optional<long long> game_speed) {
    Engine::SoundPlayer& p = engine->play(song);
    if (game_speed) engine->midi_player_set_speed(p, *game_speed);
    return p;
}

void Player::frame(std::vector<double>& out) {
    engine->midi_sound_main();
    owed_ += rate / GBA_FPS;
    int n = (int)owed_;
    if (!hq) n &= ~3;
    owed_ -= n;
    mixer->render(n, out);
    psg->render(n, out);
    if (!hq)
        for (auto& v : out) v = std::min(1.0, std::max(-1.0, v));
}

}  // namespace gba
