// The NintendoWare sound library as wii.py models it (nw4r::snd, from the ogws decompilation):
// the MML sequencer, the channels with envelope, LFO and sweep, and the DSP mixer. The Wii
// (wii.cpp) and the 3DS (ctr.cpp, nw::snd for CTR, the same library) both play on it.
#pragma once

#include <functional>
#include <memory>
#include <vector>

#include "../core/soundset.h"

namespace nw4r {

const int AX_RATE = 32000;
const double FRAME_MS = 3;
const int FRAMES_PER_BLOCK = 16;
const int MAX_VOICES = 96;
const size_t WAVE_CACHE = 32 << 20;
enum { ENV_ATTACK, ENV_DECAY, ENV_SUSTAIN, ENV_RELEASE, ENV_HOLD };
enum { LFO_PITCH, LFO_VOLUME, LFO_PAN };

// A decoded wave: one float array per channel.
struct Wave {
    std::vector<std::vector<float>> channels;
    long long rate = 0;
    bool loop = false;
    long long loop_start = 0, length = 0;   // the loop ends at `length`
    Wave(std::vector<std::vector<float>> c, long long r, int lp, long long ls, long long le)
        : channels(std::move(c)), rate(r), loop(lp && le > ls), loop_start(ls), length(le) {}
    size_t bytes() const {
        size_t n = 0;
        for (auto& c : channels) n += c.size() * 4;
        return n;
    }
};
using WaveRef = std::shared_ptr<Wave>;

// A decoded-wave cache of at most WAVE_CACHE bytes, least recently used out first.
template <class Key>
class WaveCache {
public:
    template <class Load>
    WaveRef get(const Key& key, Load load) {
        for (size_t i = 0; i < items_.size(); i++)
            if (items_[i].first == key) {
                auto item = items_[i];
                items_.erase(items_.begin() + i);
                items_.push_back(item);
                return item.second;
            }
        WaveRef wave = load();
        size_t size = wave ? wave->bytes() : 0;
        while (!items_.empty() && cached_ + size > WAVE_CACHE) {
            cached_ -= items_.front().second ? items_.front().second->bytes() : 0;
            items_.erase(items_.begin());
        }
        items_.push_back({key, wave});
        cached_ += size;
        return wave;
    }

private:
    std::vector<std::pair<Key, WaveRef>> items_;
    size_t cached_ = 0;
};

// DSP ADPCM frames as int16 samples.
std::vector<s16> decode_dsp_adpcm(const u8* data, size_t avail, long long samples, const int16_t coefs[16], int yn1, int yn2);

double volume_ratio(double db);
double pitch_ratio(long long pitch);
double pan_ratio(double pan, int curve);

struct EnvGenerator {
    double attack = 0, decay = 0, release = 0, value = 0, hold = 0, held = 0;
    int sustain = 127, status = ENV_ATTACK;
    EnvGenerator();
    void reset();
    void set_hold(int h);
    void set_attack(int a);
    void set_decay(int d) { decay = calc_release(d); }
    void set_release(int r) { release = calc_release(r); }
    static double calc_release(int r);
    double get() const;
    void update(double msec);
};

struct Lfo {
    double depth = 0.0, speed = 6.25, counter = 0.0, delay_counter = 0;
    long long range = 1, delay = 0;
    void update(double msec);
    double get() const;
};

struct AxVoice {
    WaveRef wave;
    const std::vector<float>* data;
    double pos = 0.0, step = 0.0, voice_pan;
    struct Segment {
        int offset, count;
        double pos, step, gi, gt, left, right;
    };
    std::vector<Segment> segments;
    bool have_prev = false;
    double prev_l = 0, prev_r = 0;
    bool done = false;
    long long laps = 0;
    bool pending = false;
    double p_gi = 0, p_gt = 0, p_left = 0, p_right = 0;
    AxVoice(WaveRef w, int channel, double pan) : wave(std::move(w)), data(&wave->channels[channel]), voice_pan(pan) {}
};

struct SeqTrack;

struct Channel {
    WaveRef wave;
    std::vector<std::shared_ptr<AxVoice>> voices;
    bool balance;
    int priority;
    SeqTrack* track;
    int part = -1;   // the number of the track it was started by (kept while the note dies away)
    long long length = 0;
    int key = 60, original_key = 60;
    double init_volume = 1.0, init_pan = 0.0, tune = 1.0, user_volume = 1.0, user_pitch = 0.0, user_pitch_ratio = 1.0;
    double user_pan = 0.0, main_send = 1.0, sweep_pitch = 0.0;
    long long sweep_length = 0;
    double sweep_counter = 0;
    bool auto_sweep = true;
    EnvGenerator env;
    Lfo lfo;
    int lfo_target = LFO_PITCH, pan_curve;
    bool active = true, release_fix = false;

    Channel(WaveRef w, int priority, SeqTrack* track, int pan_mode, int pan_curve);
    void release();
    void stop();
    void update_sweep(double count) { sweep_counter = std::min((double)sweep_length, sweep_counter + count); }
    double sweep_value() const;
    void update(int out_rate, double msec);
};

class Mixer;

// What plays: a sequence, a wave sound or (3DS) a stream.
struct Engine {
    virtual ~Engine() = default;
    virtual void update() {}
    virtual long long loop_count() = 0;
    virtual bool finished() = 0;
    // Streams render themselves (no channels): count frames of stereo into out.
    virtual bool renders() const { return false; }
    virtual void render(int, int, std::vector<double>&) {}
};

// An instrument's note: the wave and its settings, as a bank gives them.
struct Inst {
    WaveRef wave;
    int a, d, s, r, org, vol, pan;
    double tune;
    int hold = 0;
};
using Instruments = std::function<bool(long long prg, int key, int velocity, Inst& out)>;

class SeqPlayer;

struct SeqTrack {
    SeqPlayer* player;
    int no;
    bool opened = false;
    std::vector<Channel*> channels;
    long long variables[16];
    long long loops = 0;
    size_t base = 0, pos = 0;
    bool has_pos = false;
    long long prg = 0, wait = 0;
    int priority = 64;
    bool mute = false, note_finish_wait = false, porta = false, damper = false;
    double volume = 127, volume2 = 127, pan = 0, pitch_bend = 0, main_send = 127;
    int init_pan = 0;
    int attack = 0xFF, decay = 0xFF, sustain = 0xFF, release = 0xFF;
    int bend_range = 2;
    long long porta_key = 60, porta_time = 0;
    double sweep_pitch = 0.0;
    long long transpose = 0;
    double lfo_depth = 0.0, lfo_speed = 6.25;
    long long lfo_range = 1, lfo_delay = 0;
    int lfo_target = LFO_PITCH;
    bool note_wait = true, tie = false, cmp = true;
    struct Frame {
        bool call;
        size_t pos;
        long long count;
    };
    std::vector<Frame> stack;
    struct Move {
        int attr;   // 0 volume, 1 volume2, 2 pan, 3 pitch_bend, 4 main_send
        double* holder;
        double start, target;
        long long ticks, done;
    };
    std::vector<Move> moves;

    SeqTrack(SeqPlayer* p, int n);
    void init();
    void open(size_t base, size_t offset);
    void close();
    void remove(Channel* c);
    void release_all(int release);
    void free_all();
    void update_channel_length();
    void update_channel_param();
    int r8();
    int r16();
    int r24();
    long long rvar();
    long long arg(int kind, int prefix);
    int parse_next_tick();
    bool parse();
    long long time_arg(int timed);
    void start_move(int cmd, long long target, long long ticks);
    void update_moves();
    void command(int cmd, long long a);
    void ex_command(int ex, int var, long long value);
    void stop_all();
    void note_on(int key, int velocity, long long length);
};

class SeqPlayer : public Engine {
public:
    struct Params {
        long long alloc_track = 1, data_offset = 0;
        int channel_priority = 64, vol = 127, pan_mode = 0, pan_curve = 0;
    };
    SeqPlayer(Mixer& mixer, std::vector<u8> data, size_t base, const Params& params, Instruments instruments);
    void update() override;
    long long loop_count() override;
    bool finished() override;

    Mixer& mixer;
    std::vector<u8> data;
    Params params;
    Instruments instruments;
    long long tempo = 120, timebase = 48;
    double volume = 127, ext_volume;
    int priority;
    long long local[16];
    std::vector<std::unique_ptr<SeqTrack>> tracks;   // 16, null where not allocated
    double tick_fraction = 0.0;
    bool active = true;

    long long random();
    long long* variable(SeqTrack& track, int idx);
    Channel* note_on(SeqTrack& track, int key, int velocity, long long length, int priority);

private:
    bool parse_next_tick();
    void finish();
};

struct WsdParams {
    double pitch = 1.0;
    int pan = 64, main_send = 127;
    int attack = 127, decay = 127, sustain = 127, release = 127, hold = 0;
};

class WsdPlayer : public Engine {
public:
    WsdPlayer(Mixer& mixer, WaveRef wave, const WsdParams& p, int channel_priority, int vol, int pan_mode, int pan_curve);
    long long loop_count() override;
    bool finished() override;

private:
    Mixer& mixer_;
    Channel* channel_;
    std::vector<std::shared_ptr<AxVoice>> voices_;
};

// The DSP: channels, the sound frames, the voices mixed with 4-point interpolation.
class Mixer {
public:
    Mixer(int rate, double frame_ms) : rate(rate), frame_ms(frame_ms) {
        for (auto& g : globals) g = -1;
    }
    int rate;
    double frame_ms;
    std::vector<std::unique_ptr<Channel>> channels;
    long long globals[16];
    std::unique_ptr<Engine> engine;
    u32 mute = 0;          // bit i: the channels of sequence track i are not heard
    bool muted_heard = false;   // set when a channel turned off was sounding
    double speed = 1.0;    // the window's tempo (only the sequence runs faster)

    long long random() {
        rand_ = (rand_ * 0x19660DULL + 0x3C6EF35FULL) & 0xFFFFFFFFULL;
        return (long long)((rand_ >> 16) & 0xFFFF);
    }
    Channel* alloc(WaveRef wave, int priority, SeqTrack* track, int pan_mode, int pan_curve);
    void frame(std::vector<double>& out);

private:
    unsigned long long rand_ = 0x12345678;
    double phase_ = 0.0;
    void remove(Channel* c);
    static void advance(AxVoice& v, int count);
    static void mix(AxVoice& v, std::vector<double>& out);
};

// blocks(): fades after the loops (or 300 s), ends when the engine does or after 10 s of quiet.
class NwRenderer : public Renderer {
public:
    NwRenderer(int rate_, double frame_ms, const Options& options) : mixer(rate_, frame_ms), options_(options) {
        rate = rate_;
        hq = options.hq;
    }
    bool next(std::vector<float>& out) override;
    Mixer mixer;

private:
    Options options_;
    bool fading_ = false, done_ = false;
    double fade_at_ = 0, elapsed_ = 0, quiet_ = 0;
};

}  // namespace nw4r
