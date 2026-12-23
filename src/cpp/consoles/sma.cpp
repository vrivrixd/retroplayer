// GBA games whose own sound code is run on the ARM emulator (gba_arm): Super Mario Advance 2's
// driver (smadriver.py) and Rare's engine in Donkey Kong Country (raregba.py). What comes out is
// what the game's code mixes, sample for sample.
#include <algorithm>
#include <cmath>

#include "../core/soundset.h"
#include "gba_arm.h"

namespace gba {

namespace {

const u32 ROM_BASE = 0x08000000;

std::string hex8(u64 v) { return fmt("0x%08llX", (unsigned long long)v); }

// Cubic (Catmull-Rom) interpolation of the game's output to the HQ rate, carrying history across
// frames - both modules' _resample.
class Resampler {
public:
    Resampler(int from, int to) : step_((double)from / to) {}
    void run(const std::vector<double>& block, std::vector<double>& out) {
        size_t n = block.size() / 2;
        std::vector<double> data(history_, history_ + 8);
        data.insert(data.end(), block.begin(), block.end());
        size_t frames = data.size() / 2;
        // np.arange(phase, n, step): ceil((n - phase) / step) values phase + i * delta.
        double span = ((double)n - phase_) / step_;
        long long count = span > 0 ? (long long)std::ceil(span) : 0;
        double delta = (phase_ + step_) - phase_;
        out.assign((size_t)count * 2, 0.0);
        double last = 0;
        for (long long k = 0; k < count; k++) {
            double position = k == 0 ? phase_ : phase_ + (double)k * delta;
            last = position;
            long long i = (long long)position;
            double t = position - (double)i;
            i += 2;
            for (int c = 0; c < 2; c++) {
                double y0 = data[(i - 1) * 2 + c], y1 = data[i * 2 + c], y2 = data[(i + 1) * 2 + c];
                double y3 = data[std::min<long long>(i + 2, frames - 1) * 2 + c];
                double c1 = 0.5 * (y2 - y0);
                double c2 = y0 - 2.5 * y1 + 2.0 * y2 - 0.5 * y3;
                double c3 = 0.5 * (y3 - y0) + 1.5 * (y1 - y2);
                out[k * 2 + c] = ((c3 * t + c2) * t + c1) * t + y1;
            }
        }
        phase_ = count ? last + step_ - (double)n : phase_ - (double)n;
        std::copy(data.end() - 8, data.end(), history_);
    }

private:
    double step_, phase_ = 0.0;
    double history_[8] = {};
};

// ================================================================== Super Mario Advance 2

const int SMA_RATE = 10512, SMA_SPF = 176;
const char* SMA_INIT = "30b522490860224900200870802008700439204a101c08800231"
                       "0d2008701e4a1188";
const int PLAYER_SIZE = 0x44, MUSIC_PLAYER = 0x13, EFFECT_PLAYER = 0;

int argument_bytes(int cmd) {
    switch (cmd) {
        case 0xC2: case 0xC3: case 0xC4: case 0xC7: case 0xCA: case 0xE0: case 0xE1: case 0xE2: case 0xE3:
        case 0xE4: case 0xE5: case 0xE6: case 0xE7: case 0xE9: return 1;
        case 0xF4: return 2;
        case 0xF8: return 3;
    }
    return 0;
}

struct LoopTarget {
    bool ok = false;
    long long start = 0, end = 0;
};

// (loop start, address of the final jump) for a track whose final jump (F0, relative to the song
// header) goes back.
LoopTarget loop_target(const Bytes& rom, u32 song_address, u32 track) {
    long long at = (long long)track - ROM_BASE;
    long long size = (long long)rom.size();
    for (int n = 0; n < 20000; n++) {
        if (!(0 <= at && at < size)) return {};
        int cmd = rom[at++];
        if (cmd < 0x60 || cmd == 0xC0) continue;
        if (cmd < 0xC0 || cmd == 0xC1) {
            if (at >= size) return {};
            at += rom[at] & 0x80 ? 2 : 1;
            if (cmd < 0xC0) at += 1;
        } else if ((cmd & 0xF0) == 0xD0) {
            at += cmd & 1 ? 3 : 2;
        } else if (cmd == 0xF0) {
            if (at + 2 > size) return {};
            long long target = (long long)song_address + le16(&rom[at]);
            if (target - ROM_BASE < at) return {true, target, ROM_BASE + at - 1};
            return {};
        } else if (cmd == 0xFF) {
            return {};
        } else {
            at += argument_bytes(cmd);
        }
    }
    return {};
}

struct SmaSong : Song {
    bool effect = false;
    u32 header_address = 0;
    std::vector<u32> track_list;
    int effect_bank = 0, effect_index = 0, player = 0;
    std::vector<LoopTarget> targets;
};

class SmaRom : public SoundSet {
public:
    Bytes rom;
    u32 init = 0, header = 0;
    u32 f_frame, f_vblank, f_queue_song, f_queue_effect, f_queue_fade, f_commit;
    u32 buffers_a, buffers_b, buffer_index, players;

    SmaRom(const std::string& p) {
        path = p;
        kind = "sma";
        rom = read_file(p);
        {
            std::string t;
            for (size_t i = 0xA0; i < 0xAC && i < rom.size(); i++) t += (char)rom[i];
            while (!t.empty() && t.back() == 0) t.pop_back();
            title = t;
        }
        Bytes sig = from_hex(SMA_INIT);
        long at = find_bytes(rom, sig.data(), sig.size());
        if (at < 0 || at % 2) throw Error("no Super Mario Advance sound driver in this ROM");
        init = ROM_BASE + (u32)at;
        f_frame = init + 0xD8;
        f_vblank = init + 0xCC;
        f_queue_song = init + 0x1E98;
        f_queue_effect = init + 0x1EBC;
        f_queue_fade = init + 0x1EE4;
        f_commit = init + 0x1E84;
        auto lit = [&](size_t off) { return at + off + 4 <= rom.size() ? le32(&rom[at + off]) : 0u; };
        buffers_a = lit(0x164);
        buffers_b = lit(0x168);
        buffer_index = lit(0x174);
        players = lit(0x1B28);
        header = find_header((size_t)at);
        if (!header) throw Error("found the Super Mario Advance sound driver, but not its sound data");
        log.push_back(fmt("sound driver at 0x%08x, sound data at 0x%08x", init, header));
        read_songs();
        int effects = 0;
        for (auto& s : songs) effects += static_cast<SmaSong&>(*s).effect;
        log.push_back(fmt("%d songs and %d sound effects, %d Hz (the game's own driver, emulated)",
                          (int)songs.size() - effects, effects, SMA_RATE));
    }

    u32 u32_at(size_t off) const { return off + 4 <= rom.size() ? le32(&rom[off]) : 0; }

    u32 find_header(size_t init_offset) const {
        size_t n = rom.size() / 2;
        auto half = [&](size_t k) -> u32 { return le16(&rom[2 * k]); };
        for (size_t k = 0; k + 1 < n; k++) {
            u32 a = half(k), b = half(k + 1);
            if ((a & 0xF800) != 0xF000 || (b & 0xF800) != 0xF800) continue;
            long long offset = ((long long)(a & 0x7FF) << 12) | ((b & 0x7FF) << 1);
            if (offset & 0x400000) offset -= 0x800000;
            if ((long long)k * 2 + 4 + offset != (long long)init_offset) continue;
            for (size_t back = 1; back < 4 && back <= k; back++) {
                u32 ins = half(k - back);
                if ((ins & 0xF800) == 0x4800) {
                    size_t literal = (((k - back) * 2 + 4) & ~(size_t)3) + (ins & 0xFF) * 4;
                    u32 h = u32_at(literal);
                    if ((h >> 25) == 4) return h;
                }
            }
        }
        return 0;
    }

    std::vector<u32> table(u32 address) const {
        size_t base = address - ROM_BASE;
        std::vector<u32> entries;
        long long end = -1;
        for (size_t i = 0; end < 0 || (long long)(base + 4 * i) < end; i++) {
            u32 offset = u32_at(base + 4 * i);
            if (offset == 0 || base + offset >= rom.size() || entries.size() > 4096) break;
            entries.push_back(address + offset);
            end = end < 0 ? (long long)(base + offset) : std::min<long long>(end, base + offset);
        }
        return entries;
    }

    void read_songs() {
        u32 h[7];
        for (int i = 0; i < 7; i++) h[i] = u32_at(header - ROM_BASE + 4 * i);
        auto songs_table = table(h[2]);
        for (size_t number = 0; number < songs_table.size(); number++) {
            u32 address = songs_table[number];
            size_t off = address - ROM_BASE;
            int count = (s8)rom[off];
            if (count < 1 || count > 10) continue;
            auto s = std::make_unique<SmaSong>();
            for (int i = 0; i < count; i++) {
                u32 o = le16(&rom[off + 2 + 2 * i]);
                if (o) s->track_list.push_back(address + o);
            }
            s->name = fmt("song_%02zu", number);
            s->number = (int)number;
            s->address = address;
            s->header_address = address;
            s->player = MUSIC_PLAYER;
            s->bank = "-";
            s->is_music = true;
            s->tracks = (int)s->track_list.size();
            for (u32 t : s->track_list) s->targets.push_back(loop_target(rom, address, t));
            s->loops = std::any_of(s->targets.begin(), s->targets.end(), [](auto& t) { return t.ok; });
            add(std::move(s));
        }
        auto banks = table(h[3]);
        for (size_t bank = 0; bank < banks.size(); bank++) {
            u32 address = banks[bank];
            size_t base = address - ROM_BASE;
            long long end = -1;
            size_t i = 0;
            while (end < 0 || (long long)(2 * i) < end) {
                u32 value = base + 2 * i + 2 <= rom.size() ? le16(&rom[base + 2 * i]) : 0;
                if (value == 0 || i > 2048) break;
                end = end < 0 ? value : std::min<long long>(end, value);
                i++;
            }
            for (size_t index = 0; index < i; index++) {
                u32 where = address + le16(&rom[base + 2 * index]);
                auto s = std::make_unique<SmaSong>();
                s->effect = true;
                s->name = fmt("sfx_%zu_%03zu", bank, index);
                s->number = -1;
                s->address = where;
                s->header_address = where;
                s->track_list = {where};
                s->tracks = 1;
                s->effect_bank = (int)bank;
                s->effect_index = (int)index;
                s->player = EFFECT_PLAYER;
                s->bank = std::to_string(bank);
                s->is_music = false;
                s->loops = false;
                add(std::move(s));
            }
        }
    }

    std::string player_name(const Song& song) override {
        auto& s = static_cast<const SmaSong&>(song);
        return s.effect ? fmt("Effects (bank %d)", s.effect_bank) : "Music";
    }

    Lines describe(const Song& song) override {
        auto& s = static_cast<const SmaSong&>(song);
        Lines lines{s.name, ""};
        if (!s.effect) {
            lines.push_back(fmt("Song %d of the song table, header at ", s.number) + hex8(s.address) +
                            fmt(" (file offset 0x%06llX), %zu tracks", (unsigned long long)(s.address - ROM_BASE), s.track_list.size()));
            for (size_t i = 0; i < s.track_list.size(); i++) lines.push_back(fmt("  track %2zu at ", i + 1) + hex8(s.track_list[i]));
        } else {
            lines.push_back(fmt("Sound effect %d of bank %d, sequence at ", s.effect_index, s.effect_bank) + hex8(s.address));
        }
        lines.push_back("");
        lines.push_back("Sound driver: Super Mario Advance's own (not MusicPlayer2000), initialised at " + hex8(init) +
                        ", sound data at " + hex8(header) + fmt("; %d Hz.", SMA_RATE));
        lines.push_back("Played by running the game's driver code on an emulated ARM processor.");
        return lines;
    }

    std::unique_ptr<Renderer> render(const Song& song, const Options& options) override;
};

class SmaRenderer : public Renderer {
public:
    SmaRenderer(SmaRom& d, const SmaSong& song, const Options& options)
        : data_(d), song_(song), options_(options), psg_(SMA_RATE), machine_(d.rom, psg_), resampler_(SMA_RATE, 48000) {
        hq = options.hq;
        rate = hq ? 48000 : SMA_RATE;
        fps_ = (double)SMA_RATE / SMA_SPF;
        machine_.call(d.init, {d.header});
        if (!song.effect) machine_.call(d.f_queue_song, {(u32)song.player, (u32)song.number});
        else machine_.call(d.f_queue_effect, {(u32)song.player, (u32)song.effect_bank, (u32)song.effect_index});
        machine_.call(d.f_commit);
    }

    bool next(std::vector<float>& out) override {
        out.clear();
        if (done_ || elapsed_ >= options_.max_seconds) return false;
        std::vector<double> block;
        frame(block);
        double seconds = (double)(block.size() / 2) / rate;
        elapsed_ += seconds;
        double peak = 0;
        out.resize(block.size());
        for (size_t i = 0; i < block.size(); i++) {
            out[i] = (float)block[i];
            peak = std::max(peak, std::fabs(block[i]));
        }
        if (options_.loops && !fading_ && (loop_count_ >= options_.loops || elapsed_ >= 300)) {
            fading_ = true;
            if (!options_.fade) {
                ramp_out(out, rate);
                done_ = true;
            } else {
                machine_.call(data_.f_queue_fade, {(u32)song_.player, (u32)(int)(options_.fade_seconds * fps_)});
                machine_.call(data_.f_commit);
            }
        }
        if (ended_) {
            quiet_ = peak < 1.5 / 128 ? quiet_ + seconds : 0.0;
            tail_ -= seconds;
            if (quiet_ >= 0.5 || tail_ <= 0) done_ = true;
        }
        return true;
    }

private:
    SmaRom& data_;
    const SmaSong& song_;
    Options options_;
    Psg psg_;
    ArmMachine machine_;
    Resampler resampler_;
    double fps_;
    bool fading_ = false, done_ = false, ended_ = false, has_target_ = false;
    LoopTarget target_;
    long long last_pointer_ = 0;
    int loop_count_ = 0;
    double elapsed_ = 0, quiet_ = 0, tail_ = 4.0;

    void frame(std::vector<double>& result) {
        machine_.call(data_.f_frame);
        int index = machine_.read(data_.buffer_index, 1)[0];
        machine_.call(data_.f_vblank);
        Bytes left = machine_.read(machine_.u32_at(data_.buffers_a + 4 * index), SMA_SPF);
        Bytes right = machine_.read(machine_.u32_at(data_.buffers_b + 4 * index), SMA_SPF);
        std::vector<double> out(SMA_SPF * 2, 0.0), chip(SMA_SPF * 2, 0.0);
        psg_.render(SMA_SPF, chip);
        for (int i = 0; i < SMA_SPF; i++) {
            out[2 * i] = (s8)left[i] / 128.0 + chip[2 * i] * machine_.psg_volume;
            out[2 * i + 1] = (s8)right[i] / 128.0 + chip[2 * i + 1] * machine_.psg_volume;
        }
        // (still playing?, read position of the track with the longest loop body)
        u32 base = data_.players + PLAYER_SIZE * song_.player;
        int active = machine_.read(base + 0x41, 1)[0];
        long long pointer = 0;
        int best = -1;
        long long best_len = 0;
        for (size_t i = 0; i < song_.targets.size(); i++) {
            const LoopTarget& t = song_.targets[i];
            if (!t.ok) continue;
            long long len = t.end - t.start;
            if (best < 0 || len > best_len || (len == best_len && (int)i > best)) {
                best = (int)i;
                best_len = len;
            }
        }
        if (best >= 0) {
            u32 track = machine_.u32_at(base + 8 + 4 * best);
            pointer = track ? machine_.u32_at(track) : 0;
            target_ = song_.targets[best];
            has_target_ = true;
        }
        if (!active) ended_ = true;
        else if (has_target_) {
            double start = (double)target_.start, body = (double)(target_.end - target_.start);
            if (pointer < last_pointer_ && last_pointer_ >= start + 0.75 * body && start <= pointer &&
                pointer < start + 0.25 * body + 8)
                loop_count_++;
        }
        last_pointer_ = pointer;
        if (hq) resampler_.run(out, result);
        else {
            result = out;
            for (auto& v : result) v = std::min(1.0, std::max(-1.0, v));
        }
    }
};

std::unique_ptr<Renderer> SmaRom::render(const Song& song, const Options& options) {
    return std::make_unique<SmaRenderer>(*this, static_cast<const SmaSong&>(song), options);
}

// ================================================================== Rare (Donkey Kong Country)

const int RARE_RATE = 13379, RARE_SPF = 224;
const double TICK_SLOWDOWN = 60 / 59.7275;
const int ARGUMENTS[13] = {3, 1, 2, 3, 3, 3, 3, 3, 2, 2, 3, 0, 0};
const int EFFECT_VOLUME = 127, EFFECT_PITCH = 0x10000;
const char* TITLES[39] = {
    "Simian Segue 1", "Simian Segue 2", "DK Theme", "Bonus Winner", "Life Lost", "Bonus Loser", "Bonus Room Blitz",
    "Cranky's Theme", "Cave Dweller Concert", "Aquatic Ambiance", "Candy's Love Song", "Bad Boss Boogie",
    "Mine Cart Madness", "DK Island Swing", "Life in the Mines", "Forest Frenzy", "Into the Room",
    "Voices of the Temple", "Level Complete", "Treetop Rock", "Fear Factory", "Gang-Plank Galleon 1",
    "Gang-Plank Galleon 2", "Game Over", "The Credits Concerto", "Ice Cave Chant", "Candy Dance 1", "Candy Dance 3",
    "Northern Hemispheres", "Candy Dance 2", "Candy Dance 4", "Candy Dance 5", "Candy Dance 6", "Funky's Fugue",
    "Funky Fishing", "Story Intro", "Misty Menace", "Warp Tune", "Warp Tune, Short",
};

struct RareSong : Song {
    bool effect = false;
    long long ticks = 0;
    std::vector<u32> track_list;
    bool has_loop = false;
    double loop_start = 0, loop_end = 0;
};

class RareRom : public SoundSet {
public:
    Bytes rom;
    std::string game_code;
    u32 init = 0, f_play, f_flip, f_frame, f_effect;
    u32 buffer_pointers[2] = {0, 0}, buffer_state = 0;

    u32 u32_at(size_t at) const { return at + 4 <= rom.size() ? le32(&rom[at]) : 0; }
    bool literal(size_t at, u32& value) const {
        if (at + 2 > rom.size()) return false;
        u32 ins = le16(&rom[at]);
        if ((ins & 0xF800) != 0x4800) return false;
        value = u32_at(((at + 4) & ~(size_t)3) + (ins & 0xFF) * 4);
        return true;
    }

    RareRom(const std::string& p) {
        path = p;
        kind = "sma";
        rom = read_file(p);
        for (size_t i = 0xAC; i < 0xB0 && i < rom.size(); i++) game_code += (char)rom[i];
        if (starts_with(game_code, "A5N")) title = "Donkey Kong Country";
        else {
            std::string t;
            for (size_t i = 0xA0; i < 0xAC && i < rom.size(); i++) t += (char)rom[i];
            while (!t.empty() && t.back() == 0) t.pop_back();
            title = trim(t);
        }
        Bytes sig = from_hex("f0b543464c4655465e466746f8b481b0");
        long at = find_bytes(rom, sig.data(), sig.size());
        if (at < 0 || at % 2 || find_bytes(rom, std::string("AUDIO ERROR, ")) < 0) throw Error("no Rare GBA sound engine in this ROM");
        init = ROM_BASE + (u32)at;
        f_play = init - 0x4C;
        f_flip = init - 0x28;
        f_frame = init + 0xE8;
        f_effect = init + 0x522;
        size_t flip = (size_t)at - 0x28;
        bool ok0 = literal(flip + 8, buffer_pointers[0]), ok1 = literal(flip + 14, buffer_pointers[1]);
        literal(flip, buffer_state);
        std::vector<size_t> tables;
        for (size_t a = (size_t)at; a < (size_t)at + 0xF0; a += 2) {
            u32 value = 0, second = 0;
            if (literal(a, value) && value && value >> 24 == 0x03 && literal(a + 2, second) && second && second >> 24 == 0x08 &&
                a + 6 <= rom.size() && le16(&rom[a + 4]) == 0x6001)
                tables.push_back(second - ROM_BASE);
        }
        if (tables.empty() || !ok0 || !ok1) throw Error("found Rare's GBA sound engine, but not its tables");
        size_t table = tables[0];
        long long count = ((long long)u32_at(table) - ROM_BASE - (long long)table) / 4;
        bool named = starts_with(game_code, "A5N") && count == 39;
        for (long long number = 0; number < count; number++) {
            size_t header = u32_at(table + 4 * number) - ROM_BASE;
            auto s = std::make_unique<RareSong>();
            s->number = (int)number;
            s->name = named ? fmt("%02lld ", number) + TITLES[number] : fmt("tune_%02lld", number);
            s->address = ROM_BASE + header;
            s->bank = "-";
            s->is_music = true;
            u32 n = u32_at(header);
            s->ticks = u32_at(header + 4);
            size_t list = u32_at(header + 8) - ROM_BASE;
            for (u32 i = 0; i < n; i++) s->track_list.push_back(u32_at(list + 4 * i));
            s->tracks = (int)s->track_list.size();
            loop_seconds(*s);
            s->loops = s->has_loop;
            add(std::move(s));
        }
        int n_effects = 0;
        if (tables.size() > 1) {
            size_t effects = tables[1];
            while (n_effects < 1024 && effects + 4 * n_effects != table) {
                u32 v = u32_at(effects + 4 * n_effects);
                if (!(ROM_BASE <= v && (u64)v < ROM_BASE + (u64)rom.size())) break;
                n_effects++;
            }
            for (int k = 0; k < n_effects; k++) {
                auto s = std::make_unique<RareSong>();
                s->effect = true;
                s->number = k;
                s->name = fmt("Effect %03d", k);
                s->is_music = false;
                s->bank = "-";
                s->address = 0;
                s->tracks = 1;
                s->loops = false;
                add(std::move(s));
            }
        }
        log.push_back(title + fmt(": %lld tunes and %d sound effects - Rare's own GBA sound engine, run on an emulated "
                                  "ARM processor (%d Hz, mono)",
                                  count, n_effects, RARE_RATE));
    }

    void loop_seconds(RareSong& s) const {
        std::vector<std::pair<long long, long long>> tempos;
        long long start = -1, end = -1;
        long long size = (long long)rom.size();
        for (u32 track : s.track_list) {
            long long pos = (long long)track - ROM_BASE, tick = 0;
            for (int n = 0; n < 200000; n++) {
                if (!(0 <= pos && pos < size)) break;
                int cmd = rom[pos];
                if (cmd >= 13) break;
                int a = pos + 1 < size ? rom[pos + 1] : 0, b = pos + 2 < size ? rom[pos + 2] : 0, c = pos + 3 < size ? rom[pos + 3] : 0;
                pos += 1 + ARGUMENTS[cmd];
                if (cmd == 0) tempos.push_back({tick, std::max(1, a | b << 8 | c << 16)});
                else if (cmd == 1) tick += a;
                else if (cmd == 2) tick += a | b << 8;
                else if (cmd == 3) tick += a | b << 8 | c << 16;
                else if (cmd == 7 && b == 102) {
                    if (start < 0) start = tick;
                } else if (cmd == 7 && b == 103) {
                    if (end < 0) end = tick;
                    break;
                } else if (cmd == 0xB) break;
            }
        }
        if (start < 0 || end < 0 || end <= start) return;
        std::sort(tempos.begin(), tempos.end());
        auto seconds = [&](long long target) {
            double t = 0.0;
            long long last = 0, tempo = 500000;
            for (auto [tick, micro] : tempos) {
                if (tick > target) break;
                t += (double)(tick - last) * tempo / s.ticks / 1e6;
                last = tick;
                tempo = micro;
            }
            return (t + (double)(target - last) * tempo / s.ticks / 1e6) * TICK_SLOWDOWN;
        };
        s.has_loop = true;
        s.loop_start = seconds(start);
        s.loop_end = seconds(end);
    }

    std::string player_name(const Song&) override { return "Music"; }

    Lines describe(const Song& song) override {
        auto& s = static_cast<const RareSong&>(song);
        if (s.effect)
            return {s.name, "",
                    fmt("Sound effect %d of the engine's table of effects (each an instrument record), asked for as the game "
                        "asks: volume %d, pitch 1.0.",
                        s.number, EFFECT_VOLUME),
                    "", fmt("Rare's own GBA sound engine, run on an emulated ARM processor (%d Hz, 8-bit mono).", RARE_RATE)};
        Lines lines{s.name, "", fmt("Tune %d: header at ", s.number) + hex8(s.address) +
                                    fmt(", %zu tracks, %lld ticks a quarter note", s.track_list.size(), s.ticks)};
        if (s.has_loop) lines.push_back(fmt("Loops from %.2f s to %.2f s", s.loop_start, s.loop_end));
        else lines.push_back("Plays once (no loop marks)");
        lines.push_back("");
        lines.push_back("Rare's own GBA sound engine (start-up at " + hex8(init) +
                        fmt("), run on an emulated ARM processor: the game's sequencer and mixer, %d Hz,  8-bit mono.",
                            RARE_RATE));
        return lines;
    }

    std::unique_ptr<Renderer> render(const Song& song, const Options& options) override;
};

class RareRenderer : public Renderer {
public:
    RareRenderer(RareRom& d, const RareSong& song, const Options& options)
        : data_(d), song_(song), options_(options), psg_(RARE_RATE), machine_(d.rom, psg_, true), resampler_(RARE_RATE, 48000) {
        hq = options.hq;
        rate = hq ? 48000 : RARE_RATE;
        machine_.call(d.init);
        buffers_[0] = machine_.u32_at(d.buffer_pointers[0]);
        buffers_[1] = machine_.u32_at(d.buffer_pointers[1]);
        if (song.effect) machine_.call(d.f_effect, {(u32)song.number, (u32)EFFECT_VOLUME, (u32)EFFECT_PITCH});
        else machine_.call(d.f_play, {(u32)song.number});
    }

    bool next(std::vector<float>& out) override {
        out.clear();
        if (done_ || elapsed_ >= options_.max_seconds) return false;
        std::vector<double> block;
        frame(block);
        size_t n = block.size() / 2;
        double seconds = (double)n / rate;
        if (fading_) {
            double last_t = 0;
            for (size_t i = 0; i < n; i++) {
                double t = elapsed_ - fade_at_ + (double)i / rate;
                double g = std::min(1.0, std::max(0.0, 1.0 - t / fade_));
                block[2 * i] *= g;
                block[2 * i + 1] *= g;
                last_t = t;
            }
            if (n && last_t >= fade_) done_ = true;
        }
        out.resize(block.size());
        double peak = 0;
        for (size_t i = 0; i < block.size(); i++) {
            out[i] = (float)block[i];
            peak = std::max(peak, std::fabs(block[i]));
        }
        if (done_) return true;
        elapsed_ += seconds;
        bool loud = peak >= 1.5 / 128;
        if (song_.effect) {
            heard_ = heard_ || loud;
            if (!fading_ && elapsed_ >= 15.0) {
                fade_ = 1.0;
                fade_at_ = elapsed_;
                fading_ = true;
            }
            quiet_ = loud ? 0.0 : quiet_ + seconds;
            if ((heard_ && quiet_ >= 0.3) || quiet_ >= 3.0) done_ = true;
            return true;
        }
        if (options_.loops && !fading_ && (loop_count_ >= options_.loops || elapsed_ >= 300.0)) {
            fade_at_ = elapsed_;
            fading_ = true;
            fade_ = options_.fade_seconds;
            if (!options_.fade) {
                ramp_out(out, rate);
                done_ = true;
            }
        }
        quiet_ = !loud ? quiet_ + seconds : 0.0;
        if (quiet_ >= 2.0 && elapsed_ > 1.0) done_ = true;
        return true;
    }

private:
    RareRom& data_;
    const RareSong& song_;
    Options options_;
    Psg psg_;
    ArmMachine machine_;
    Resampler resampler_;
    u32 buffers_[2];
    double engine_elapsed_ = 0;
    int loop_count_ = 0;
    bool fading_ = false, done_ = false, heard_ = false;
    double fade_ = 8.0, fade_at_ = 0, elapsed_ = 0, quiet_ = 0;

    void frame(std::vector<double>& result) {
        machine_.call(data_.f_flip);
        u32 playing = machine_.u32_at(data_.buffer_state) == 0 ? buffers_[0] : buffers_[1];
        machine_.call(data_.f_frame);
        Bytes mono = machine_.read(playing, RARE_SPF);
        std::vector<double> out(RARE_SPF * 2);
        for (int i = 0; i < RARE_SPF; i++) out[2 * i] = out[2 * i + 1] = (s8)mono[i] / 128.0;
        engine_elapsed_ += (double)RARE_SPF / RARE_RATE;
        if (song_.has_loop && engine_elapsed_ >= song_.loop_end)
            loop_count_ = 1 + (int)((engine_elapsed_ - song_.loop_end) / (song_.loop_end - song_.loop_start));
        if (hq) resampler_.run(out, result);
        else result = out;
    }
};

std::unique_ptr<Renderer> RareRom::render(const Song& song, const Options& options) {
    return std::make_unique<RareRenderer>(*this, static_cast<const RareSong&>(song), options);
}

}  // namespace

std::unique_ptr<SoundSet> open_sma(const std::string& path) { return std::make_unique<SmaRom>(path); }
std::unique_ptr<SoundSet> open_rare_gba(const std::string& path) { return std::make_unique<RareRom>(path); }

}  // namespace gba
