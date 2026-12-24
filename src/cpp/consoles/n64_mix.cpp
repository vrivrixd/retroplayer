// The Nintendo 64 mixer and helpers (n64.py's N64Renderer); see n64_mix.h.
#include "n64_mix.h"

#include <algorithm>
#include <cmath>

#include "adpcm.h"

namespace n64 {

namespace {

double floormod(double a, double b) {
    double m = std::fmod(a, b);
    if (m != 0 && ((b < 0) != (m < 0))) m += b;
    return m;
}
long long floormod_i(long long a, long long b) {
    long long m = a % b;
    if (m != 0 && ((b < 0) != (m < 0))) m += b;
    return m;
}

}  // namespace

Bytes byte_order(Bytes raw) {
    if (raw.size() < 4) throw Error("this is not a Nintendo 64 ROM");
    const u8* h = raw.data();
    if (h[0] == 0x80 && h[1] == 0x37 && h[2] == 0x12 && h[3] == 0x40) return raw;
    if (h[0] == 0x37 && h[1] == 0x80 && h[2] == 0x40 && h[3] == 0x12) {
        raw.resize(raw.size() & ~(size_t)1);
        for (size_t i = 0; i < raw.size(); i += 2) std::swap(raw[i], raw[i + 1]);
        return raw;
    }
    if (h[0] == 0x40 && h[1] == 0x12 && h[2] == 0x37 && h[3] == 0x80) {
        raw.resize(raw.size() & ~(size_t)3);
        for (size_t i = 0; i < raw.size(); i += 4) {
            std::swap(raw[i], raw[i + 3]);
            std::swap(raw[i + 1], raw[i + 2]);
        }
        return raw;
    }
    throw Error("this is not a Nintendo 64 ROM");
}

Bytes yaz0(const u8* packed, size_t size) {
    if (size < 16 || memcmp(packed, "Yaz0", 4)) return {};
    u32 n = be32(packed + 4);
    Bytes out(n, 0);
    yaz0_decode(packed, (uint32_t)size, out.data(), n);
    return out;
}

std::vector<s16> vadpcm(const u8* data, size_t size, int frame_size, const std::vector<int16_t>& book, int npred) {
    size_t frames = size / frame_size;
    std::vector<s16> out(frames * 16, 0);
    if (frames) vadpcm_decode(data, (uint32_t)frames, frame_size, book.data(), npred, out.data());
    return out;
}

void MixRenderer::note(MixNote& n, long long offset, long long count, double step_scale, std::vector<std::shared_ptr<Voice>>& voices) {
    if (n.needs_init) {
        n.needs_init = false;
        n.pos = (double)n.start_sample;
        n.cur_l = n.cur_r = 0;
        n.cur_reverb = n.reverb_vol;
        n.cur_wet = n.wet;
        n.finished = false;
        n.voice.reset();
    }
    const Sample* sample = n.wave ? n.wave : (n.tuned ? n.tuned->sample : nullptr);
    if (!sample || n.freq <= 0 || n.finished) return;
    if (!n.voice || n.voice->sample != sample || n.voice->segments.empty()) {
        n.voice = std::make_shared<Voice>(Voice{sample, n.wave != nullptr || sample->loop_count != 0, {}});
        voices.push_back(n.voice);
    }
    Voice& voice = *n.voice;
    double step = n.freq * step_scale;
    int rv = n.reverb_index < (int)reverbs.size() ? n.reverb_index : -1;
    double wet0 = (n.cur_reverb & 0x7F) * 2 / 256.0, wet1 = (n.reverb_vol & 0x7F) * 2 / 256.0;
    if (n.wet >= 0) wet0 = n.cur_wet, wet1 = n.wet;
    n.cur_wet = n.wet;
    voice.segments.push_back({offset, count, n.pos, step, (double)n.cur_l, (double)n.vol_l, (double)n.cur_r, (double)n.vol_r, wet0, wet1, rv});
    n.cur_l = n.vol_l;
    n.cur_r = n.vol_r;
    n.cur_reverb = n.reverb_vol;
    double pos = n.pos + step * (double)count;
    if (voice.looped) {
        long long start = sample->loop_start, end = sample->loop_end;
        if (pos >= end) {
            long long span = std::max(1LL, end - start);
            pos = start + floormod(pos - start, (double)span);
        }
    } else if (pos >= sample->loop_end) {
        n.finished = true;
    }
    n.pos = pos;
}

void MixRenderer::mix(Voice& voice, std::vector<double>& dry, std::vector<std::vector<double>>& sends) {
    std::vector<Voice::Segment> seg;
    seg.swap(voice.segments);
    if (seg.empty()) return;
    const Sample& sample = *voice.sample;
    const std::vector<float>& data = sample.pcm;
    long long last = (long long)data.size() - 1;
    long long start = sample.loop_start, end = sample.loop_end;
    long long span = std::max(1LL, end - start);
    auto wrap = [&](long long k) { return std::min(k >= end ? start + floormod_i(k - start, span) : k, last); };
    for (const auto& s : seg) {
        bool use_send = s.reverb >= 0 && (s.wet0 || s.wet1);
        for (long long j = 0; j < s.count; j++) {
            double pos = s.pos + s.step * (double)j;
            double frac = (double)(j + 1) / (double)s.count;
            float y0, y1, y2, y3;
            long long i;
            bool valid = true;
            if (voice.looped) {
                if (pos >= end) pos = start + floormod(pos - start, (double)span);
                i = (long long)pos;
                y0 = data[std::max(i - 1, 0LL)];
                y1 = data[wrap(i)];
                y2 = data[wrap(i + 1)];
                y3 = data[wrap(i + 2)];
            } else {
                i = (long long)pos;
                y0 = data[std::min(last, std::max(0LL, i - 1))];
                y1 = data[std::min(i, last)];
                y2 = data[std::min(i + 1, last)];
                y3 = data[std::min(i + 2, last)];
                valid = pos < sample.loop_end;
            }
            double t = pos - (double)i;
            float c1 = 0.5f * (y2 - y0);
            float c2 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
            float c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
            double v = (((double)c3 * t + (double)c2) * t + (double)c1) * t + (double)y1;
            if (!valid) v = 0.0;
            double gl = (s.gl0 + (s.gl1 - s.gl0) * frac) / 65536.0;
            double gr = (s.gr0 + (s.gr1 - s.gr0) * frac) / 65536.0;
            double left = v * gl, right = v * gr;
            size_t o = (size_t)(s.offset + j);
            dry[2 * o] += left;
            dry[2 * o + 1] += right;
            if (use_send) {
                double ramp = s.wet0 + (s.wet1 - s.wet0) * frac;
                sends[s.reverb][2 * o] += left * ramp;
                sends[s.reverb][2 * o + 1] += right * ramp;
            }
        }
    }
}

void MixRenderer::apply_reverb(Reverb& rv, const std::vector<double>& send, std::vector<double>& dry) {
    size_t n = send.size() / 2, done = 0;
    while (done < n) {
        size_t pos = rv.pos;
        size_t k = std::min(n - done, rv.size - pos);
        for (size_t j = 0; j < k; j++)
            for (int c = 0; c < 2; c++) {
                double wet = rv.buf[2 * (pos + j) + c];
                dry[2 * (done + j) + c] += wet * rv.volume;
                rv.buf[2 * (pos + j) + c] = wet * rv.decay + send[2 * (done + j) + c];
            }
        rv.pos = (pos + k) % rv.size;
        done += k;
    }
}

void MixRenderer::frame(std::vector<double>& dry) {
    // a faster tempo: the sequencer updates come closer together (the notes keep their pitch)
    double per_update = rate / (updates_per_second_ * std::max(0.05, (double)tempo));
    u32 muted = mute;
    double step_scale = (double)RATE / rate;
    long long offset = 0;
    std::vector<std::shared_ptr<Voice>> voices;
    for (int k = 0; k < updates_per_block_; k++) {
        long long count = (long long)(phase_ + per_update);
        phase_ += per_update - (double)count;
        update();
        for_each_note([&](MixNote& n) {
            if (!n.enabled) return;
            int part = muted ? note_part(n) : -1;
            if (part >= 0 && part < 32 && (muted >> part & 1)) {
                // silent for now: the volume ramps down, and back up once heard again
                long long l = n.vol_l, r = n.vol_r, wet = n.reverb_vol;
                if (l || r || n.cur_l || n.cur_r) muted_heard_ = true;
                n.vol_l = n.vol_r = n.reverb_vol = 0;
                note(n, offset, count, step_scale, voices);
                n.vol_l = l, n.vol_r = r, n.reverb_vol = wet;
            } else {
                note(n, offset, count, step_scale, voices);
            }
        });
        offset += count;
    }
    dry.assign((size_t)offset * 2, 0.0);
    std::vector<std::vector<double>> sends(reverbs.size(), std::vector<double>((size_t)offset * 2, 0.0));
    for (auto& v : voices) mix(*v, dry, sends);
    for (size_t r = 0; r < reverbs.size(); r++) process_reverb(r, sends[r], dry);
}

bool MixRenderer::next(std::vector<float>& out) {
    out.clear();
    if (done_ || elapsed_ >= options_.max_seconds) return false;
    std::vector<double> block;
    frame(block);
    size_t n = block.size() / 2;
    double seconds = (double)n / rate;
    long long loops = loop_count();
    if (fading_) {
        double last_t = 0;
        for (size_t i = 0; i < n; i++) {
            double t = elapsed_ - fade_at_ + (double)i / rate;
            double g = std::min(1.0, std::max(0.0, 1.0 - t / fade_));
            block[2 * i] *= g;
            block[2 * i + 1] *= g;
            last_t = t;
        }
        if (last_t >= fade_) done_ = true;
    }
    out.resize(block.size());
    double peak = 0;
    for (size_t i = 0; i < block.size(); i++) {
        out[i] = (float)block[i];
        peak = std::max(peak, std::fabs(block[i]));
    }
    if (done_) return true;
    elapsed_ += seconds;
    // a channel turned off still counts as sound: the song is not over while it plays
    if (muted_heard_) peak = std::max(peak, 1.0);
    muted_heard_ = false;
    if (finished()) {
        done_ = true;
        return true;
    }
    if (effect) {
        // A sound effect ends when it falls silent; one that goes on is faded after 15 seconds.
        heard_ = heard_ || peak >= 0.0005;
        if (!fading_ && elapsed_ >= 15.0) {
            fade_ = 1.0;
            fading_ = true;
            fade_at_ = elapsed_;
        }
        quiet_ = peak >= 0.0005 ? 0.0 : quiet_ + seconds;
        if ((heard_ && quiet_ >= 0.5) || (!heard_ && quiet_ >= 3.0)) done_ = true;
        return true;
    }
    if (options_.loops && !fading_ && (loops >= options_.loops || elapsed_ >= 300.0)) {
        fading_ = true;
        fade_at_ = elapsed_;
        fade_ = options_.fade_seconds;
        if (!options_.fade) {
            ramp_out(out, rate);
            done_ = true;
        }
    }
    quiet_ = peak >= 0.0005 ? 0.0 : quiet_ + seconds;
    if (quiet_ >= 10.0 && elapsed_ > 1.0) done_ = true;
    return true;
}

}  // namespace n64
