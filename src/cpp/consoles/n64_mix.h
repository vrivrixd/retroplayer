// What the Nintendo 64 players share (n64.py's N64Renderer, which sm64.py reuses): samples, the
// cartridge's byte order, Yaz0 and VADPCM, and the mixer that reads each note's sample with a
// 4-point interpolation, ramps its volume across each update and feeds the delay-line reverbs.
#pragma once

#include <functional>
#include <memory>
#include <vector>

#include "../core/soundset.h"

namespace n64 {

const int RATE = 32000;

struct Sample {
    std::vector<float> pcm;   // -1..1
    long long loop_start = 0, loop_end = 0, loop_count = 0;
    int codec = 0;
};

struct TunedSample {
    const Sample* sample = nullptr;
    double tuning = 1.0;
};

struct Voice {
    const Sample* sample;
    bool looped;
    struct Segment {
        long long offset, count;
        double pos, step, gl0, gl1, gr0, gr1, wet0, wet1;
        int reverb;
    };
    std::vector<Segment> segments;
};

// What the mixer reads from a note (both engines' notes have these).
struct MixNote {
    bool enabled = false, needs_init = false, finished = false;
    double pos = 0.0, freq = 0.0;
    long long cur_l = 0, cur_r = 0, cur_reverb = 0, vol_l = 0, vol_r = 0, reverb_vol = 0;
    int reverb_index = 0;
    long long start_sample = 0;
    double wet = -1, cur_wet = 0;          // >= 0: the reverb send as a share of the dry sound (instead of reverb_vol)
    const Sample* wave = nullptr;          // a synthetic wave
    const TunedSample* tuned = nullptr;
    std::shared_ptr<Voice> voice;
};

struct Reverb {
    std::vector<double> buf;   // stereo frames
    size_t size = 0, pos = 0;
    double decay = 0, volume = 0;
    Reverb(size_t frames, double d, double v) : buf(frames * 2, 0.0), size(frames), decay(d), volume(v) {}
};

// The cartridge in big-endian order (.z64), from .v64 or .n64 too.
Bytes byte_order(Bytes raw);
// A Yaz0 file unpacked (empty if it is not one).
Bytes yaz0(const u8* packed, size_t size);
// A VADPCM sample (frames of 16 samples) decoded to int16.
std::vector<s16> vadpcm(const u8* data, size_t size, int frame_size, const std::vector<int16_t>& book, int npred);

class MixRenderer : public Renderer {
public:
    MixRenderer(const Options& options, double updates_per_second, int updates_per_block)
        : options_(options), updates_per_second_(updates_per_second), updates_per_block_(updates_per_block) {
        hq = options.hq;
        rate = hq ? 48000 : RATE;
    }
    bool next(std::vector<float>& out) override;

protected:
    virtual void update() = 0;
    virtual void for_each_note(const std::function<void(MixNote&)>& fn) = 0;
    virtual long long loop_count() = 0;
    virtual bool finished() = 0;
    virtual int note_part(MixNote&) { return -1; }   // the sequence channel a note plays for
    // Adds reverb r's output (from what the notes sent it) to the dry sound; a delay line by default.
    virtual void process_reverb(size_t r, const std::vector<double>& send, std::vector<double>& dry) { apply_reverb(reverbs[r], send, dry); }

    Options options_;
    std::vector<Reverb> reverbs;
    bool effect = false;

private:
    double updates_per_second_;
    int updates_per_block_;
    double phase_ = 0.0;
    bool heard_ = false, fading_ = false, done_ = false, muted_heard_ = false;
    double fade_ = 8.0, fade_at_ = 0, elapsed_ = 0, quiet_ = 0;
    void frame(std::vector<double>& dry);
    void note(MixNote& n, long long offset, long long count, double step_scale, std::vector<std::shared_ptr<Voice>>& voices);
    static void mix(Voice& v, std::vector<double>& dry, std::vector<std::vector<double>>& sends);
    static void apply_reverb(Reverb& rv, const std::vector<double>& send, std::vector<double>& dry);
};

}  // namespace n64
