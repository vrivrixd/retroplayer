// Wii games' sound archives (.brsar, taken from the game's disc), as wii.py reads them: their
// sequences and wave sounds, played by the NintendoWare engine of nw4r.cpp.
#include <cmath>
#include <map>

#include "nw4r.h"

namespace wii {

using namespace nw4r;

namespace {

long long s16v(long long v) {
    v &= 0xFFFF;
    return v & 0x8000 ? v - 0x10000 : v;
}

float be_float(const u8* p) {
    u32 v = be32(p);
    float f;
    memcpy(&f, &v, 4);
    return f;
}

bool is_sfx(const std::string& name) {
    static const char* tokens[5] = {"SE", "SFX", "SYS", "VOICE", "VO"};
    std::string up = upper(name);
    for (size_t pos = 0; pos <= up.size(); pos++) {
        if (pos > 0 && up[pos - 1] != '_') continue;
        for (const char* t : tokens) {
            size_t n = strlen(t);
            if (up.compare(pos, n, t) != 0) continue;
            size_t next = pos + n;
            if (next == up.size() || up[next] == '_' || isdigit((unsigned char)up[next])) return true;
        }
    }
    return false;
}

long long dsp_sample(long long address, int fmt) {
    if (fmt == 2) return (address / 16) * 14 + address % 16 - 2;
    return address;
}

// Bounds-checked reading of the mapped archive (Python raises on a short read; here it is 0).
struct Raw {
    const u8* p;
    size_t n;
    u8 at(size_t i) const { return i < n ? p[i] : 0; }
    u32 u32_at(size_t i) const { return i + 4 <= n ? be32(p + i) : 0; }
    u16 u16_at(size_t i) const { return i + 2 <= n ? be16(p + i) : 0; }
    int s32_at(size_t i) const { return (int)u32_at(i); }
    float f32_at(size_t i) const { return i + 4 <= n ? be_float(p + i) : 0.0f; }
};

WaveRef read_rwav(const Raw& raw, size_t at) {
    size_t info = at + raw.u32_at(at + 0x10) + 8;
    size_t data_block = at + raw.u32_at(at + 0x18);
    int fmt = raw.at(info), loop = raw.at(info + 1), nch = raw.at(info + 2);
    long long rate = (raw.at(info + 3) << 16) + raw.u16_at(info + 4);
    long long loop_start = std::max(0LL, dsp_sample(raw.u32_at(info + 8), fmt));
    long long loop_end = dsp_sample(raw.u32_at(info + 0xC), fmt) + 1;
    size_t table = info + raw.u32_at(info + 0x10);
    size_t base = data_block + 8;
    std::vector<std::vector<float>> channels;
    for (int c = 0; c < nch; c++) {
        size_t ci = info + raw.u32_at(table + 4 * c);
        size_t start = base + raw.u32_at(ci);
        std::vector<float> pcm;
        size_t avail = start < raw.n ? raw.n - start : 0;
        if (fmt == 2) {
            size_t adpcm = info + raw.u32_at(ci + 4);
            int16_t coefs[16];
            for (int k = 0; k < 16; k++) coefs[k] = (int16_t)raw.u16_at(adpcm + 2 * k);
            int yn1 = (int)s16v(raw.u16_at(adpcm + 0x24)), yn2 = (int)s16v(raw.u16_at(adpcm + 0x26));
            for (s16 v : decode_dsp_adpcm(raw.p + std::min(start, raw.n), avail, loop_end, coefs, yn1, yn2))
                pcm.push_back((float)v / 32768.0f);
        } else if (fmt == 1) {
            size_t n = std::min<size_t>(avail / 2, (size_t)std::max(0LL, loop_end));
            for (size_t i = 0; i < n; i++) pcm.push_back((float)(s16)be16(raw.p + start + 2 * i) / 32768.0f);
        } else {
            size_t n = std::min<size_t>(avail, (size_t)std::max(0LL, loop_end));
            for (size_t i = 0; i < n; i++) pcm.push_back((float)(int8_t)raw.p[start + i] / 128.0f);
        }
        if ((long long)pcm.size() < loop_end + 3) pcm.resize((size_t)(loop_end + 3), 0.0f);
        channels.push_back(std::move(pcm));
    }
    return std::make_shared<Wave>(std::move(channels), rate, loop, loop_start, loop_end);
}

struct Location {
    size_t at, size, waves, wsize;
};

class Rsar {
public:
    Raw raw;
    std::string name;
    size_t sb = 0, ib = 0, strings = 0;
    u32 nstrings = 0;
    std::vector<long long> sounds, banks, files, groups;   // -1: none
    WaveCache<std::pair<size_t, long long>> waves;

    Rsar(Raw r, const std::string& n) : raw(r), name(n) {
        if (raw.n < 4 || memcmp(raw.p, "RSAR", 4)) throw Error(n + " is not a BRSAR sound archive");
        u32 symb = raw.u32_at(0x10), info = raw.u32_at(0x18);
        sb = symb + 8;
        ib = info + 8;
        if (symb) {
            strings = sb + raw.u32_at(sb);
            nstrings = raw.u32_at(strings);
        }
        sounds = table(ref(ib + 0x00));
        banks = table(ref(ib + 0x08));
        files = table(ref(ib + 0x18));
        groups = table(ref(ib + 0x20));
    }

    long long ref(size_t at) const { return raw.at(at) == 1 ? (long long)(ib + raw.u32_at(at + 4)) : -1; }
    std::vector<long long> table(long long at) const {
        std::vector<long long> out;
        if (at < 0) return out;
        for (u32 i = 0, c = raw.u32_at(at); i < c; i++) out.push_back(ref(at + 4 + 8 * i));
        return out;
    }

    // "" stands for None.
    std::string string(u32 index, bool* ok = nullptr) const {
        if (ok) *ok = false;
        if (index >= nstrings) return "";
        size_t at = sb + raw.u32_at(strings + 4 + 4 * index);
        size_t end = at;
        while (end < raw.n && end < at + 256 && raw.p[end]) end++;
        if (ok) *ok = true;
        return at < raw.n ? latin1_to_utf8(raw.p + at, end - at) : "";
    }

    bool locate(long long file_id, Location& out) const {
        if (file_id < 0 || (size_t)file_id >= files.size() || files[file_id] < 0) return false;
        long long positions = ref(files[file_id] + 0x14);
        if (positions < 0 || !raw.u32_at(positions)) return false;
        long long pos = ref(positions + 4);
        u32 group = raw.u32_at(pos), index = raw.u32_at(pos + 4);
        if (group >= groups.size() || groups[group] < 0) return false;
        size_t g = groups[group];
        auto items = table(ref(g + 0x20));
        if (index >= items.size() || items[index] < 0) return false;
        size_t it = items[index];
        out = {raw.u32_at(g + 0x10) + raw.u32_at(it + 4), raw.u32_at(it + 8), raw.u32_at(g + 0x18) + raw.u32_at(it + 0xC),
               raw.u32_at(it + 0x10)};
        return true;
    }

    WaveRef wave(size_t arc_at, long long index) {
        return waves.get({arc_at, index}, [&]() -> WaveRef {
            size_t table_at = arc_at + raw.u32_at(arc_at + 0x10);
            size_t data = arc_at + raw.u32_at(arc_at + 0x18);
            if (index >= 0 && index < (long long)raw.u32_at(table_at + 8))
                return read_rwav(raw, data + raw.u32_at(table_at + 0xC + 12 * index + 4));
            return nullptr;
        });
    }
};

class Bank {
public:
    Bank(Rsar& rsar, long long file_id) : rsar_(rsar) {
        Location loc;
        if (!rsar.locate(file_id, loc)) throw Error(fmt("bank file %lld is not in the archive", file_id));
        at_ = loc.at;
        waves_at = loc.waves;
        table_ = at_ + rsar.raw.u32_at(at_ + 0x10) + 8;
        count_ = rsar.raw.u32_at(table_);
    }
    size_t waves_at;

    bool instrument(long long prg, int key, int velocity, Inst& out) {
        if (prg < 0 || prg >= (long long)count_) return false;
        const Raw& raw = rsar_.raw;
        long long r = table_ + 4 + 8 * prg;
        for (int split : {key, velocity}) {
            if (raw.at(r + 1) == 0) return false;
            if (raw.at(r + 1) != 1) {
                r = region(r, split);
                if (r < 0) return false;
            }
        }
        if (raw.at(r + 1) != 1) return false;
        size_t p = table_ + raw.u32_at(r + 4);
        int wave = raw.s32_at(p);
        if (wave < 0) return false;
        double tune = raw.f32_at(p + 0x10);
        if (!(0.01 < tune && tune < 100)) tune = 1.0;
        out.wave = rsar_.wave(waves_at, wave);
        out.a = raw.at(p + 4);
        out.d = raw.at(p + 5);
        out.s = raw.at(p + 6);
        out.r = raw.at(p + 7);
        out.org = raw.at(p + 0xC);
        out.vol = raw.at(p + 0xD);
        out.pan = raw.at(p + 0xE);
        out.tune = tune;
        out.hold = 0;
        return true;
    }

private:
    Rsar& rsar_;
    size_t at_, table_;
    u32 count_;

    long long region(size_t ref_at, int split) {
        const Raw& raw = rsar_.raw;
        int kind = raw.at(ref_at + 1);
        size_t target = table_ + raw.u32_at(ref_at + 4);
        if (kind == 1) return ref_at;
        if (kind == 2) {
            int size = raw.at(target);
            int i = 0;
            while (split > raw.at(target + 1 + i)) {
                i++;
                if (i >= size) return -1;
            }
            return target + ((size + 1 + 3) & ~3) + 8 * i;
        }
        if (kind == 3) {
            int lo = raw.at(target), hi = raw.at(target + 1);
            if (split < lo || split > hi) return -1;
            return target + 4 + 8 * (split - lo);
        }
        return -1;
    }
};

struct WiiSong : Song {
    Rsar* rsar;
    int index;
    long long file_id, player_id;
    int vol, player_priority, sound_type, pan_mode, pan_curve, channel_priority = 64;
    int source;   // 0 seq, 1 wsd, 2 strm
    long long data_offset = 0, bank_id = -1, alloc_track = 1, sub_no = 0;
    bool located;
    Location location{};

    // (wave, (info, note)) of a wave sound.
    WaveRef wsd(WsdParams* params = nullptr) const {
        if (!located) return nullptr;
        const Raw& raw = rsar->raw;
        size_t at = location.at, wv = location.waves;
        size_t block = at + raw.u32_at(at + 0x10);
        size_t base = block + 8;
        u32 count = raw.u32_at(base);
        if (sub_no >= count) return nullptr;
        size_t w = base + raw.u32_at(base + 4 + 8 * sub_no + 4);
        size_t winfo = base + raw.u32_at(w + 4);
        size_t notes = base + raw.u32_at(w + 0x14);
        size_t note = base + raw.u32_at(notes + 4 + 4);
        if (params) {
            params->pitch = raw.f32_at(winfo);
            params->pan = raw.at(winfo + 4);
            params->main_send = raw.u16_at(at + 6) >= 0x102 ? raw.at(winfo + 9) : 127;
            params->attack = raw.at(note + 4);
            params->decay = raw.at(note + 5);
            params->sustain = raw.at(note + 6);
            params->release = raw.at(note + 7);
            params->hold = 0;
        }
        if (wv + 4 > raw.n || memcmp(raw.p + wv, "RWAR", 4)) return nullptr;
        return rsar->wave(wv, raw.s32_at(note));
    }

    // The channel count and loop of a wave sound's wave, from its RWAV header (no decoding).
    bool wsd_header(int& channels, bool& loop) const {
        if (!located) return false;
        const Raw& raw = rsar->raw;
        size_t at = location.at, wv = location.waves;
        size_t base = at + raw.u32_at(at + 0x10) + 8;
        if (sub_no >= raw.u32_at(base)) return false;
        size_t w = base + raw.u32_at(base + 4 + 8 * sub_no + 4);
        size_t notes = base + raw.u32_at(w + 0x14);
        size_t note = base + raw.u32_at(notes + 4 + 4);
        if (wv + 4 > raw.n || memcmp(raw.p + wv, "RWAR", 4)) return false;
        long long index = raw.s32_at(note);
        size_t table_at = wv + raw.u32_at(wv + 0x10), data = wv + raw.u32_at(wv + 0x18);
        if (index < 0 || index >= (long long)raw.u32_at(table_at + 8)) return false;
        size_t rw = data + raw.u32_at(table_at + 0xC + 12 * index + 4);
        size_t info = rw + raw.u32_at(rw + 0x10) + 8;
        int fmt_ = raw.at(info);
        channels = raw.at(info + 2);
        long long ls = std::max(0LL, dsp_sample(raw.u32_at(info + 8), fmt_)), le = dsp_sample(raw.u32_at(info + 0xC), fmt_) + 1;
        loop = raw.at(info + 1) && le > ls;
        return true;
    }
};

class WiiSet : public SoundSet {
public:
    std::unique_ptr<MappedFile> file_;
    std::unique_ptr<Rsar> rsar;

    explicit WiiSet(const std::string& p) {
        path = p;
        kind = "wii";
        file_ = std::make_unique<MappedFile>(p);
        rsar = std::make_unique<Rsar>(Raw{file_->data(), file_->size()}, path_name(p));
        title = path_stem(p);
        int counts[3] = {0, 0, 0};
        for (size_t i = 0; i < rsar->sounds.size(); i++) {
            long long at = rsar->sounds[i];
            if (at < 0) continue;
            auto song = make((int)i, (size_t)at);
            if (!song->located || song->source == 2) continue;
            counts[song->source]++;
            add(std::move(song));
        }
        int number = 0, music = 0;
        for (auto& s : songs) {
            s->number = ++number;
            music += s->is_music;
        }
        log.push_back(path_name(p) + fmt(": %d sequences and %d wave sounds (%d music, %d sound effects) - NintendoWare for Wii "
                                         "sound library",
                                         counts[0], counts[1], music, (int)songs.size() - music));
    }

    std::unique_ptr<WiiSong> make(int index, size_t at) {
        const Raw& r = rsar->raw;
        auto s = std::make_unique<WiiSong>();
        s->rsar = rsar.get();
        s->index = index;
        s->name = rsar->string(r.u32_at(at));
        if (s->name.empty()) s->name = fmt("SOUND_%04d", index);
        s->file_id = r.u32_at(at + 4);
        s->player_id = r.u32_at(at + 8);
        s->vol = r.at(at + 0x14);
        s->player_priority = r.at(at + 0x15);
        s->sound_type = r.at(at + 0x16);
        long long detail = rsar->ref(at + 0x18);
        s->pan_mode = r.at(at + 0x28);
        s->pan_curve = r.at(at + 0x29);
        if (!s->vol) s->vol = 127;
        if (s->sound_type == 1) {
            s->source = 0;
            s->data_offset = r.u32_at(detail);
            s->bank_id = r.u32_at(detail + 4);
            s->alloc_track = r.u32_at(detail + 8);
            s->channel_priority = r.at(detail + 0xC);
            s->bank = std::to_string(s->bank_id);
        } else {
            s->source = s->sound_type == 3 ? 1 : 2;
            s->sub_no = detail >= 0 ? r.s32_at(detail) : 0;
            s->alloc_track = detail >= 0 ? r.u32_at(detail + 4) : 1;
            s->channel_priority = detail >= 0 ? r.at(detail + 8) : 64;
            s->bank = "None";
        }
        s->is_music = !is_sfx(s->name);
        s->located = rsar->locate(s->file_id, s->location);
        s->size = s->located ? s->location.size : 0;
        if (s->source == 0) {
            int bits = 0;
            for (long long m = s->alloc_track; m; m >>= 1) bits += m & 1;
            s->tracks = bits ? bits : 1;
            s->loops = s->is_music;
        } else if (s->source == 1 && s->located) {
            int ch = 1;
            bool lp = false;
            if (s->wsd_header(ch, lp)) {
                s->tracks = ch;
                s->loops = lp;
            } else {
                s->tracks = 1;
            }
        }
        return s;
    }

    std::string player_name(const Song& song) override { return static_cast<const WiiSong&>(song).source == 0 ? "Sequence" : "Wave"; }

    Lines describe(const Song& song) override {
        auto& s = static_cast<const WiiSong&>(song);
        Rsar& r = *rsar;
        Lines lines{s.name, ""};
        if (s.source == 0) {
            std::string bank_name;
            if (s.bank_id < (long long)r.banks.size() && r.banks[s.bank_id] >= 0) bank_name = r.string(r.raw.u32_at(r.banks[s.bank_id]));
            lines.push_back(fmt("Sequence sound %d: RSEQ file %lld, ", s.index, s.file_id) + thousands(s.location.size) +
                            fmt(" bytes at 0x%zX, starting at offset 0x%llX", s.location.at, s.data_offset));
            lines.push_back(fmt("%d track(s); instrument bank %lld", s.tracks, s.bank_id) + (bank_name.empty() ? "" : " (" + bank_name + ")"));
        } else {
            WaveRef wave = s.wsd();
            lines.push_back(fmt("Wave sound %d: RWSD file %lld, entry %lld; waves at 0x%zX (", s.index, s.file_id, s.sub_no, s.location.waves) +
                            thousands(s.location.wsize) + " bytes)");
            if (wave) {
                double rate = (double)wave->rate;
                lines.push_back(fmt("%zu channel(s), %lld Hz, %.1f seconds", wave->channels.size(), wave->rate, wave->length / rate) +
                                (wave->loop ? fmt(", loops from %.1f s", wave->loop_start / rate) : std::string(", plays once")));
            }
        }
        lines.push_back(fmt("Volume %d, player %lld, priority %d", s.vol, s.player_id, s.player_priority));
        lines.push_back("");
        lines.push_back(r.name + ": played by a model of the Wii's NintendoWare sound library (nw4r::snd); names from the archive's own symbol table.");
        return lines;
    }

    // sequence tracks by number (the bits of the sequence's track mask)
    std::vector<std::string> parts(const Song& song) override {
        auto& s = static_cast<const WiiSong&>(song);
        if (s.source != 0) return {};
        int top = 0;
        for (int b = 0; b < 16; b++)
            if (s.alloc_track >> b & 1) top = b + 1;
        return numbered_parts("Track", top ? top : 1);
    }
    bool can_tempo(const Song& song) override { return static_cast<const WiiSong&>(song).source == 0; }
    std::unique_ptr<Renderer> render(const Song& song, const Options& options) override {
        auto& s = static_cast<const WiiSong&>(song);
        int rate = options.hq ? 48000 : AX_RATE;
        auto r = std::make_unique<NwRenderer>(rate, FRAME_MS, options);
        Mixer& mixer = r->mixer;
        if (s.source == 0) {
            const Raw& raw = rsar->raw;
            size_t at = s.location.at, size = s.location.size;
            size_t block = at + raw.u32_at(at + 0x10);
            size_t base = block + raw.u32_at(block + 8);
            std::vector<u8> data;
            if (at < raw.n) data.assign(raw.p + at, raw.p + std::min(raw.n, at + size));
            base -= at;
            std::shared_ptr<Bank> bank;
            if (s.bank_id < (long long)rsar->banks.size() && rsar->banks[s.bank_id] >= 0)
                bank = std::make_shared<Bank>(*rsar, raw.u32_at(rsar->banks[s.bank_id] + 4));
            SeqPlayer::Params params;
            params.alloc_track = s.alloc_track;
            params.data_offset = s.data_offset;
            params.channel_priority = s.channel_priority;
            params.vol = s.vol;
            params.pan_mode = s.pan_mode;
            params.pan_curve = s.pan_curve;
            Instruments inst;
            if (bank) inst = [bank](long long prg, int key, int vel, Inst& out) { return bank->instrument(prg, key, vel, out); };
            mixer.engine = std::make_unique<SeqPlayer>(mixer, std::move(data), base, params, inst);
        } else {
            WsdParams params;
            WaveRef wave = s.wsd(&params);
            if (!wave) throw Error(s.name + ": its wave is missing");
            mixer.engine = std::make_unique<WsdPlayer>(mixer, wave, params, s.channel_priority, s.vol, s.pan_mode, s.pan_curve);
        }
        return r;
    }
};

}  // namespace

bool is_brsar(const Bytes& head) { return head.size() >= 4 && !memcmp(head.data(), "RSAR", 4); }

std::unique_ptr<SoundSet> open_wii(const std::string& path) { return std::make_unique<WiiSet>(path); }

}  // namespace wii
