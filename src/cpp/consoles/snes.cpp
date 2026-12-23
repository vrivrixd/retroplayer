// SNES: SPC files, the ROMs of snes_profiles.json (Super Mario World, Super Mario All-Stars), and
// the drivers found in the ROM (N-SPC, Capcom, Square, Rare), on snes_spc.
#include "snes.h"

#include <cmath>

#include "../../native/snes_spc/Snes_Spc.h"
#include "../../native/snes_spc/Spc_Filter.h"

namespace snes {

// ------------------------------------------------------------------ the chip

Spc::Spc() : spc_(new Snes_Spc), filter_(new SPC_Filter) {
    if (spc_->init()) throw Error("the SPC emulator could not start");
}
Spc::~Spc() {
    delete spc_;
    delete filter_;
}
std::string Spc::load(const Bytes& image) {
    const char* err = spc_->load_spc(image.data(), (long)image.size());
    if (err) return err;
    spc_->clear_echo();
    filter_->clear();
    return "";
}
const char* Spc::play(s16* out, int count) {
    // Errors are only reported (a probe of a sound that makes the driver stumble goes on).
    const char* err = spc_->play(count, out);
    if (!err) filter_->run(out, count);
    return err;
}
void Spc::mute(int voices) { spc_->mute_voices(voices); }
void Spc::silence() {
    spc_->silence_voices();
    spc_->clear_echo();
    filter_->clear();
}
int Spc::pc() { return spc_->smp_regs().pc; }
int Spc::dsp(int address) const { return spc_->dsp_register(address); }
bool Spc::voices_sounding(u32 voices) const {
    for (int v = 0; v < 8; v++)
        if ((voices >> v & 1) && spc_->dsp_register(v * 0x10 + 0x08)) return true;
    return false;
}
void Spc::tempo(double speed) { spc_->set_tempo(std::max(16, (int)std::lround(speed * Snes_Spc::tempo_unit))); }

void Spc::render(int frames) {
    std::vector<s16> buf((size_t)frames * 2);
    play(buf.data(), (int)buf.size());
}
void Spc::write_port(int port, int value) { spc_->write_port(0, port, value); }
int Spc::read_port(int port) { return spc_->read_port(0, port); }
u8* Spc::ram() { return spc_->smp_ram(); }

// ------------------------------------------------------------------ helpers

u16 word16(const u8* ram, int at) {
    at &= 0xFFFF;
    return u16(ram[at] | ram[(at + 1) & 0xFFFF] << 8);
}

Bytes spc_image(const Bytes& source, int entry) {
    Bytes ram(source);
    ram.resize(0x10000);
    Bytes image(0x10200);
    memcpy(image.data(), "SNES-SPC700 Sound File Data v0.30", 33);
    image[0x21] = image[0x22] = image[0x23] = 0x1A;
    image[0x25] = u8(entry);
    image[0x26] = u8(entry >> 8);
    image[0x2A] = 0x02;
    image[0x2B] = 0xEF;
    ram[0xF1] = 0x80;
    memcpy(image.data() + 0x100, ram.data(), 0x10000);
    image[0x10100 + 0x6C] = 0xE0;    // DSP: muted, until the driver sets it up
    return image;
}

Probe probe(const Bytes& image, int port, int value, double seconds, bool want_ram) {
    Spc spc;
    spc.load(image);
    spc.render(int(RATE * 0.1));
    spc.write_port(port, value);
    Probe p;
    p.buf.resize((size_t)int(RATE * seconds) * 2);
    spc.play(p.buf.data(), (int)p.buf.size());
    if (want_ram) p.ram.assign(spc.ram(), spc.ram() + 0x10000);
    return p;
}

int peak(const std::vector<s16>& buf) {
    int top = 0;
    for (s16 v : buf) top = std::max(top, std::abs((int)v));
    return top;
}

Shape shape_of(const std::vector<s16>& buf) {
    Shape s;
    size_t frames = buf.size() / 2, n = frames / 320 * 320;
    for (size_t at = 0; at < n; at += 320) {
        double sum = 0;
        for (size_t i = at; i < at + 320; i++) {
            double l = buf[2 * i], r = buf[2 * i + 1];
            sum += l * l + r * r;
        }
        s.env.push_back(std::sqrt(sum / 320));
    }
    double top = 0;
    for (double v : s.env) top = std::max(top, v);
    if (top)
        for (double& v : s.env) v /= top;
    for (double v : s.env) s.length += v > 0.02;
    return s;
}

bool same_sound(const Shape& a, const Shape& b) {
    if (std::abs(a.length - b.length) > 2) return false;
    auto any = [](const std::vector<double>& e) {
        for (double v : e)
            if (v) return true;
        return false;
    };
    if (!any(a.env) || !any(b.env) || a.env.size() != b.env.size()) return false;
    size_t n = a.env.size();
    double ma = 0, mb = 0;
    for (size_t i = 0; i < n; i++) { ma += a.env[i]; mb += b.env[i]; }
    ma /= n;
    mb /= n;
    double sab = 0, saa = 0, sbb = 0;
    for (size_t i = 0; i < n; i++) {
        double x = a.env[i] - ma, y = b.env[i] - mb;
        sab += x * y;
        saa += x * x;
        sbb += y * y;
    }
    if (saa <= 0 || sbb <= 0) return false;
    return sab / std::sqrt(saa * sbb) >= 0.995;
}

static const double EFFECT_TEST_SECONDS = 0.5;

std::vector<std::pair<int, int>> find_effects(const Bytes& image, const std::vector<int>& ports, const Progress& progress,
                                              const std::vector<int>& skip) {
    Bytes keyed(image);
    for (int p : ports) keyed.push_back(u8(p));
    for (int s : skip) keyed.push_back(u8(s));
    std::string key = "snes-effects-" + sha1_hex(keyed.data(), keyed.size());
    std::vector<std::pair<int, int>> found;
    Json cached = cache_get(key);
    if (cached.is_array()) {
        for (auto& x : cached.items()) found.push_back({(int)x[0].integer(), (int)x[1].integer()});
        return found;
    }
    for (int port : ports) {
        if (progress) progress(fmt("Looking for sound effects on port %d...", port));
        int silent_run = 0;
        std::vector<Shape> shapes;
        for (int value = 1; value < 0x100; value++) {
            bool skipped = false;
            for (int s : skip) skipped |= s == value;
            if (skipped) continue;
            Probe p = probe(image, port, value, EFFECT_TEST_SECONDS);
            if (peak(p.buf) < 300) {
                silent_run++;
                if (silent_run >= 48 && value >= 0x40) break;
                continue;
            }
            silent_run = 0;
            Shape s = shape_of(p.buf);
            bool seen = false;
            for (auto& other : shapes) seen = seen || same_sound(s, other);
            if (seen) continue;
            shapes.push_back(s);
            found.push_back({port, value});
        }
    }
    Json list = Json::array();
    for (auto& [p, v] : found) {
        Json pair = Json::array();
        pair.push(p);
        pair.push(v);
        list.push(pair);
    }
    cache_put(key, list);
    return found;
}

std::string header_title(const Bytes& rom) {
    size_t at = mapping(rom) == "lorom" ? 0x7FC0 : 0xFFC0;
    std::string text;
    for (size_t i = at; i < at + 21 && i < rom.size(); i++) {
        u8 c = rom[i];
        text += c < 0x80 ? char(c) : '?';
    }
    return trim(text);
}

std::string title(const Bytes& rom) {
    std::string t = title_case(header_title(rom));
    return t.empty() ? "SNES game" : t;
}

// ------------------------------------------------------------------ renderer

SnesRenderer::SnesRenderer(SnesSet& data, const Options& options) : data_(data), options_(options) {
    hq = options.hq;
    rate = hq ? 48000 : RATE;
    buffer_.resize(534 * 2);
}

void SnesRenderer::start(const SnesSong& song) {
    song_ = &song;
    limit_ = song.length ? song.length : 300.0;
    fade_ = options_.fade_seconds;   // the window's setting, over the fade an SPC file is tagged with
    if (data_.prelude(*this, song)) return;
    Bytes image = song.spc_path.empty() ? data_.spc_image(song) : read_file(song.spc_path);
    std::string err = spc.load(image);
    if (!err.empty()) throw Error(err);
    if (song.song_id >= 0) {
        spc.render(RATE / 10);   // let the driver start
        if (data_.prime > 0 && song.kind == "song") {
            spc.write_port(song.port, song.song_id);
            spc.render((int)(RATE * data_.prime));
            spc.write_port(song.port, 0);   // the driver starts a song when the value changes
            spc.render(RATE / 30);
            spc.silence();   // nothing of the unheard run is left to be heard
            spc.render(RATE / 100);   // (the emulator keeps a few samples from one run to the next)
        }
        for (int id : song.before) {
            spc.write_port(song.port, id);
            spc.render(RATE * 3);   // long enough for its echo to swell to its full volume
        }
        if (!song.first.empty()) {
            for (auto& [port, value] : song.first) spc.write_port(port, value);
            spc.render(RATE * 3);   // what they play (the hurry-up jingle) is not the song
        }
        if (!song.before.empty() || !song.first.empty()) {
            // (the echo's settings stay: only what is sounding goes)
            spc.silence();
            spc.render(RATE / 100);
        }
        spc.write_port(song.port, song.song_id);
        if (!song.after.empty()) {
            spc.render(RATE / 30);   // a couple of the driver's ticks: the song has begun
            for (auto& [port, value] : song.after) spc.write_port(port, value);
        }
    }
}

static const int LEARN = 120;

static u64 fnv(const u8* p, size_t n) {
    u64 h = 1469598103934665603ULL;
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

void SnesRenderer::note(const std::vector<u8>& state, int n) {
    std::vector<u8> kept;
    kept.reserve(state.size());
    for (size_t i = 0; i < state.size(); i++)
        if (mask_[i]) kept.push_back(state[i]);
    u64 key = fnv(kept.data(), kept.size());
    if (has_last_ && key == last_) return;
    last_ = key;
    has_last_ = true;
    auto it = seen_.find(key);
    if (it == seen_.end()) {
        seen_[key] = n;
    } else if (!period_ && n - it->second >= 60) {
        period_ = n - it->second;
        player_period_ = period_;
        loop_count_ = 1;
        next_loop_ = n + period_;
    }
}

void SnesRenderer::watch_loop(bool audible) {
    int n = ++frames_;
    u8* ram = spc.ram();
    if (data_.pattern_pointer >= 0) {
        int at = data_.pattern_pointer, p = word16(ram, at);
        // (the first half second: the driver is still setting the song up)
        if (n > 30 && last_pattern_ >= 0 && p < last_pattern_ && ram[at + 2] >= 0x80) pattern_loops_++;
        last_pattern_ = p;
        // Songs of one pattern that repeats itself (Super Mario World's Invincible) never move
        // the pointer: for those the RAM watch below finds the loop.
        if (pattern_loops_) {
            loop_count_ = pattern_loops_;
            return;
        }
    }
    std::vector<u8> state(ram, ram + 0x500);
    for (int a = 0xF0; a < 0x100; a++) state[a] = 0;
    for (int a : data_.loop_ignore) state[a] = 0;
    if (mask_.empty()) {
        learning_.push_back(state);
        if ((int)learning_.size() < LEARN) return;
        mask_.assign(0x500, 1);
        for (size_t a = 0; a < 0x500; a++) {
            int changes = 0;
            for (size_t k = 1; k < learning_.size(); k++) changes += learning_[k][a] != learning_[k - 1][a];
            if (changes >= 0.95 * (learning_.size() - 1)) mask_[a] = 0;
        }
        auto states = std::move(learning_);
        learning_.clear();
        for (size_t i = 0; i < states.size(); i++) note(states[i], int(i) + 1);
        return;
    }
    if (audible) note(state, n);
    if (player_period_ && n >= next_loop_) {
        loop_count_++;
        next_loop_ += player_period_;
    }
}

void SnesRenderer::resample(const std::vector<double>& block, std::vector<double>& out) {
    size_t frames = block.size() / 2;
    std::vector<double> data(8 + block.size());
    for (int k = 0; k < 4; k++) { data[2 * k] = history_[k][0]; data[2 * k + 1] = history_[k][1]; }
    std::copy(block.begin(), block.end(), data.begin() + 8);
    size_t total = 4 + frames;
    double step = (double)RATE / rate;
    // numpy.arange(phase, frames, step)
    long count = (long)std::ceil((frames - phase_) / step);
    if (count < 0) count = 0;
    out.assign((size_t)count * 2, 0);
    for (long k = 0; k < count; k++) {
        double pos = phase_ + k * step;
        long i = (long)pos;
        double t = pos - i;
        i += 2;
        for (int c = 0; c < 2; c++) {
            double y0 = data[2 * (i - 1) + c], y1 = data[2 * i + c], y2 = data[2 * (i + 1) + c];
            double y3 = data[2 * std::min<long>(i + 2, (long)total - 1) + c];
            double c1 = 0.5 * (y2 - y0);
            double c2 = y0 - 2.5 * y1 + 2.0 * y2 - 0.5 * y3;
            double c3 = 0.5 * (y3 - y0) + 1.5 * (y1 - y2);
            out[2 * k + c] = ((c3 * t + c2) * t + c1) * t + y1;
        }
    }
    phase_ = count ? phase_ + (count - 1) * step + step - frames : phase_ - frames;
    for (int k = 0; k < 4; k++) {
        history_[k][0] = data[2 * (total - 4 + k)];
        history_[k][1] = data[2 * (total - 4 + k) + 1];
    }
}

bool SnesRenderer::next(std::vector<float>& out) {
    out.clear();
    if (done_ || elapsed_ >= options_.max_seconds) return false;
    if (mute != muted_) spc.mute((int)(muted_ = mute));
    if (tempo != speed_) {
        spc.tempo(speed_ = tempo);
        // the loop watch looks at the chip's memory once a block: the same number of driver
        // ticks a block at any speed keeps what it sees the same
        buffer_.resize((size_t)std::max(16L, std::lround(534 / speed_)) * 2);
    }
    if (const char* err = spc.play(buffer_.data(), (int)buffer_.size())) throw Error(err);
    std::vector<double> block(buffer_.size()), resampled;
    double top = 0;
    for (size_t i = 0; i < buffer_.size(); i++) {
        block[i] = buffer_[i] / 32768.0;
        top = std::max(top, std::fabs(block[i]));
    }
    watch_loop(top >= 0.002);
    if (hq) {
        resample(block, resampled);
        block.swap(resampled);
    }
    size_t frames = block.size() / 2;
    double seconds = (double)frames / rate;
    bool last = false;
    if (fade_at_ >= 0) {
        double t = 0;
        for (size_t i = 0; i < frames; i++) {
            t = elapsed_ - fade_at_ + (double)i / rate;
            double g = std::min(1.0, std::max(0.0, 1.0 - t / fade_));
            block[2 * i] *= g;
            block[2 * i + 1] *= g;
        }
        if (frames && t >= fade_) last = true;
    }
    out.resize(block.size());
    double heard = 0;
    for (size_t i = 0; i < block.size(); i++) {
        out[i] = (float)block[i];
        heard = std::max(heard, std::fabs(block[i]));
    }
    if (last) {
        done_ = true;
        return false;
    }
    elapsed_ += seconds;
    if (options_.loops && fade_at_ < 0 && (loop_count_ >= options_.loops || elapsed_ >= limit_)) {
        fade_at_ = elapsed_;
        if (!options_.fade) {
            ramp_out(out, rate);
            done_ = true;
            return true;
        }
    }
    // a voice turned off still counts as sound: the song is not over while it plays
    bool muted_heard = muted_ && spc.voices_sounding(muted_);
    quiet_ = (frames && heard >= 0.002) || muted_heard ? 0.0 : quiet_ + seconds;
    if (quiet_ >= 2.0 && elapsed_ > 1.0) {
        done_ = true;
        return false;
    }
    return true;
}

std::unique_ptr<Renderer> SnesSet::render(const Song& song, const Options& options) {
    auto r = std::make_unique<SnesRenderer>(*this, options);
    r->start(static_cast<const SnesSong&>(song));
    return r;
}

// ------------------------------------------------------------------ SPC files

namespace {

struct Id666 {
    std::string title, game;
    int seconds = 0, fade = 0;
};

Id666 id666(const Bytes& d) {
    auto text = [&](size_t a, size_t b) {
        size_t e = a;
        while (e < b && e < d.size() && d[e]) e++;
        return trim(latin1_to_utf8(d.data() + a, e - a));
    };
    Id666 t;
    t.title = text(0x2E, 0x4E);
    t.game = text(0x4E, 0x6E);
    auto number = [](const std::string& s, int& out) {
        if (s.empty()) return true;
        for (char c : s)
            if (c < '0' || c > '9') return false;
        out = atoi(s.c_str());
        return true;
    };
    std::string sec = text(0xA9, 0xAC), fade = text(0xAC, 0xB1);
    int a = 0, b = 0;
    if (number(sec, a) && number(fade, b)) {
        t.seconds = a;
        t.fade = b;
    } else if (number(sec, a)) {
        t.seconds = a;
    }
    return t;
}

const char SPC_MAGIC[] = "SNES-SPC700 Sound File Data";

class SpcFolder : public SnesSet {
public:
    SpcFolder(const std::string& path) {
        this->path = path;
        std::string folder = path_parent(path);
        int number = 0;
        std::string game;
        for (auto& name : list_dir(folder)) {
            if (path_ext(name) != ".spc") continue;
            number++;
            std::string full = path_join(folder, name);
            Bytes head = read_file_part(full, 0, 0x100);
            if (head.size() < 27 || memcmp(head.data(), SPC_MAGIC, 27)) continue;
            Id666 t = id666(head);
            if (game.empty()) game = t.game;
            auto s = std::make_unique<SnesSong>();
            s->name = t.title.empty() ? path_stem(name) : t.title;
            s->number = number;
            s->kind = "spc";
            s->spc_path = full;
            s->length = t.seconds;
            s->fade = t.fade;
            s->tracks = 0;
            add(std::move(s));
        }
        title = game.empty() ? path_name(folder) : game;
        log.push_back(fmt("%zu SPC files in %s", songs.size(), path_name(folder).c_str()));
    }
    Lines describe(const Song& song) override {
        auto& s = static_cast<const SnesSong&>(song);
        Id666 t = id666(read_file_part(s.spc_path, 0, 0x100));
        Lines lines{s.name, "", "File: " + path_name(s.spc_path)};
        if (!t.game.empty()) lines.push_back("Game: " + t.game);
        if (t.seconds) lines.push_back(fmt("Length from its tags: %d:%02d", t.seconds / 60, t.seconds % 60));
        lines.push_back("");
        lines.push_back("A snapshot of the SNES sound chip (SPC700 RAM and DSP registers), played by "
                        "blargg's snes_spc emulator.");
        return lines;
    }
};

// ------------------------------------------------------------------ profiles

class ProfileRom : public SnesSet {
public:
    Json profile;

    ProfileRom(const std::string& path, Bytes data, const Progress& progress) {
        this->path = path;
        rom = std::move(data);
        const Json& profiles = resource_json("snes_profiles.json");
        std::string header;
        for (size_t i = 0x7FC0; i < 0x7FD5 && i < rom.size(); i++) header += rom[i] < 0x80 ? char(rom[i]) : '?';
        bool found = false;
        for (auto& key : profiles.keys()) {
            if (starts_with(header, profiles[key]["header"].str())) {
                profile = profiles[key];
                found = true;
                break;
            }
        }
        if (!found)
            throw Error("this SNES game is not one this program knows (Super Mario World, Super Mario "
                        "All-Stars); open its SPC files instead");
        title = profile["title"].str();
        if (profile.has("pattern_pointer")) pattern_pointer = (int)profile["pattern_pointer"].integer();
        if (profile.has("prime")) prime = profile["prime"].num();
        const Json& games = profile["games"];
        bool several = games.size() > 1;
        int number = 0;
        for (size_t g = 0; g < games.size(); g++) {
            const Json& game = games[g];
            const Json& banks = game["banks"];
            for (size_t b = 0; b < banks.size(); b++) {
                const Json& bank = banks[b];
                const Json& names = bank["names"];
                for (int id = 1; id <= bank["songs"].integer(); id++) {
                    const Json& name = names[std::to_string(id)];
                    if (name.is_null()) continue;   // numbers no rip played: jingles or unused
                    number++;
                    auto s = std::make_unique<SnesSong>();
                    s->name = several ? game["name"].str() + ": " + name.str() : name.str();
                    s->number = number;
                    s->bank = bank["name"].str();
                    s->song_id = id;
                    s->game = game["name"].str();
                    s->bank_game = (int)g;
                    s->bank_index = (int)b;
                    add(std::move(s));
                }
            }
            // The game's versions of its songs (Super Mario World: on Yoshi, hurried, in a cave),
            // after its songs so that the numbers of these stay as they were
            for (size_t b = 0; b < banks.size(); b++) {
                const Json& bank = banks[b];
                if (!bank.has("variants")) continue;
                for (int id = 1; id <= bank["songs"].integer(); id++) {
                    const Json& name = bank["names"][std::to_string(id)];
                    if (name.is_null()) continue;
                    for (auto& v : bank["variants"].items()) {
                        bool has = false;
                        for (auto& x : v["songs"].items()) has |= x.integer() == id;
                        if (!has) continue;
                        number++;
                        auto s = std::make_unique<SnesSong>();
                        std::string label = name.str() + " (" + v["name"].str() + ")";
                        s->name = several ? game["name"].str() + ": " + label : label;
                        s->number = number;
                        s->bank = bank["name"].str();
                        s->song_id = id;
                        s->game = game["name"].str();
                        s->bank_game = (int)g;
                        s->bank_index = (int)b;
                        if (v.has("before"))
                            for (auto& x : v["before"].items()) s->before.push_back((int)x.integer());
                        if (v.has("first"))
                            for (auto& x : v["first"].items())
                                s->first.push_back({(int)x[0].integer(), (int)x[1].integer()});
                        if (v.has("after"))
                            for (auto& x : v["after"].items())
                                s->after.push_back({(int)x[0].integer(), (int)x[1].integer()});
                        add(std::move(s));
                    }
                }
            }
        }
        // Sound effects, on the ports the music does not use. Games of one cartridge that share
        // their effects (All-Stars' three NES remakes) have them listed once.
        struct Group {
            std::vector<std::string> names;
            std::vector<std::pair<int, int>> effects;
            std::vector<s16> sample;
            SnesSong* first;
        };
        std::vector<Group> groups;
        for (size_t g = 0; g < games.size(); g++) {
            SnesSong* first = nullptr;
            for (auto& s : songs) {
                auto* ss = static_cast<SnesSong*>(s.get());
                if (ss->game == games[g]["name"].str()) { first = ss; break; }
            }
            if (!first) continue;
            Bytes image = spc_image(*first);
            auto effects = snes::find_effects(image, {0, 1, 3}, progress);
            std::vector<s16> sample;
            if (!effects.empty()) sample = probe(image, effects[0].first, effects[0].second, EFFECT_TEST_SECONDS).buf;
            bool joined = false;
            for (auto& group : groups) {
                if (group.effects == effects && group.sample == sample) {
                    group.names.push_back(games[g]["name"].str());
                    joined = true;
                    break;
                }
            }
            if (!joined) groups.push_back({{games[g]["name"].str()}, effects, sample, first});
        }
        int effects = 0;
        for (auto& group : groups) {
            for (auto& [port, value] : group.effects) {
                number++;
                effects++;
                std::string label = fmt("Effect port %d - %02X", port, value);
                if (several) label = join(group.names, " / ") + ": " + label;
                auto s = std::make_unique<SnesSong>();
                s->name = label;
                s->number = number;
                s->kind = "sfx";
                s->bank = group.first->bank;
                s->bank_game = group.first->bank_game;
                s->bank_index = group.first->bank_index;
                s->song_id = value;
                s->game = group.first->game;
                s->port = port;
                s->is_music = false;
                s->tracks = 1;
                add(std::move(s));
            }
        }
        log.push_back(fmt("%s: %d songs and %d sound effects (the game's own sound driver, emulated)", title.c_str(),
                          number - effects, effects));
    }

    long find(const Json& piece) {
        Bytes needle = from_hex(piece["find"].str());
        long at = (long)piece["offset"].integer();
        if (at < 0 || at + needle.size() > rom.size() || memcmp(rom.data() + at, needle.data(), needle.size())) {
            at = find_bytes(rom, needle.data(), needle.size());
            if (at < 0) throw Error("this ROM's sound data is not where this program expects it");
        }
        return at;
    }

    int chain(Bytes& ram, long at) {
        for (;;) {
            int size = at16(rom, at), dest = at16(rom, at + 2);
            if (size == 0) return dest;
            put(ram, dest, rom, at + 4, size);
            at += 4 + size;
        }
    }

    Bytes spc_image(const SnesSong& song) override {
        Bytes ram(0x10000);
        const Json& game = profile["games"][(size_t)song.bank_game];
        int entry = 0x0500;
        for (auto& part : game["base"].items()) {
            if (part.has("chain")) {
                entry = chain(ram, find(part["chain"]));
            } else {
                const Json& block = part["block"];
                long at = find(block);
                put(ram, (size_t)block["dest"].integer(), rom, at, (size_t)block["size"].integer());
            }
        }
        chain(ram, find(game["banks"][(size_t)song.bank_index]["chain"]));
        return snes::spc_image(ram, entry);
    }

    Lines describe(const Song& song) override {
        auto& s = static_cast<const SnesSong&>(song);
        return {s.name, "",
                fmt("%s, music bank \"%s\", song number %d (sent on port 2, as the game does)", s.game.c_str(),
                    s.bank.c_str(), s.song_id),
                "",
                title + ". The sound driver and this bank are built into the sound chip's RAM from the "
                        "ROM's upload blocks and run on blargg's SPC700 + S-DSP emulator (snes_spc)."};
    }
};

}  // namespace

std::unique_ptr<SoundSet> open_snes(const std::string& path, const Progress& progress) {
    Bytes head = read_file_part(path, 0, 27);
    if (head.size() == 27 && !memcmp(head.data(), SPC_MAGIC, 27)) return std::make_unique<SpcFolder>(path);
    Bytes rom = read_file(path);
    if (rom.size() % 0x8000 == 0x200) rom.erase(rom.begin(), rom.begin() + 0x200);   // copier header
    try {
        return std::make_unique<ProfileRom>(path, rom, progress);
    } catch (const Error&) {
    }
    if (auto s = open_nspc(path, rom, progress)) return s;
    if (auto s = open_capcom(path, rom, progress)) return s;
    if (auto s = open_square(path, rom, progress)) return s;
    if (auto s = open_rare(path, rom, progress)) return s;
    throw Error("this SNES game's sound driver is not one this program can read yet (it reads "
                "Nintendo's N-SPC driver, Capcom's, Square's of Chrono Trigger and Rare's of Donkey Kong Country); "
                "open its SPC files instead");
}

}  // namespace snes
