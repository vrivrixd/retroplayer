// NES music (nes.py): NSF files, the ROMs of nes_profiles.json (Super Mario Bros. 1, 2 and 3) on the
// emulated 6502 (nes_cpu), and any other game whose sound code is found by running it (nesfind.py,
// on nescore.c), all into the APU model (nes_apu).
#include <algorithm>
#include <cmath>
#include <map>
#include <regex>
#include <set>
#include <unordered_map>

#include "../core/soundset.h"
#include "nes_apu.h"
#include "nescore.h"

namespace nes {

namespace {

using Trigger = std::vector<int>;   // [kind, target/place, id, register, a, x, y, banks]

class NesSet;

struct NesSong : Song {
    std::string kind;              // "song", "sfx", "nsf" (profile kinds such as "jingle" too)
    int index = 0;
    std::vector<std::pair<int, int>> writes;          // (address, value)
    std::vector<std::pair<int, int>> slots;           // (slot address, bank or -1)
    std::vector<std::pair<int, std::vector<std::pair<int, int>>>> later;
    double length = 0;
    Trigger trigger;
    int value = 0;
    NesSet* owner = nullptr;       // the set that plays it (a multicart's other game has its own)
};

class NesSet : public SoundSet {
public:
    std::string engine;            // "nsf", "rom", "found"
    std::string region = "ntsc";
    NesSet() {
        kind = "nes";
        mono_game = true;
    }
    std::string player_name(const Song& s) override {
        return static_cast<const NesSong&>(s).kind == "sfx" ? "Effects" : "Music";
    }
    std::unique_ptr<Renderer> render(const Song& song, const Options& options) override;
    std::vector<std::string> parts(const Song&) override { return {"Pulse 1", "Pulse 2", "Triangle", "Noise", "DMC (samples)"}; }
    bool can_tempo(const Song&) override { return true; }
    virtual Lines describe_own(const NesSong& s) = 0;
    Lines describe(const Song& song) override {
        auto& s = static_cast<const NesSong&>(song);
        return s.owner->describe_own(s);
    }
    NesSong* add_song(std::unique_ptr<NesSong> s) {
        if (!s->owner) s->owner = this;
        return static_cast<NesSong*>(add(std::move(s)));
    }
};

// ------------------------------------------------------------------ NSF

std::map<int, std::pair<std::string, double>> m3u(const std::string& path, const std::string& kind) {
    std::map<int, std::pair<std::string, double>> out;
    std::string folder = path_parent(path);
    for (auto& name : list_dir(folder)) {
        if (path_ext(name) != ".m3u") continue;
        std::string text;
        try {
            text = read_text(path_join(folder, name));
        } catch (...) {
            continue;
        }
        size_t at = 0;
        while (at <= text.size()) {
            size_t nl = text.find('\n', at);
            std::string line = text.substr(at, nl == std::string::npos ? std::string::npos : nl - at);
            at = nl == std::string::npos ? text.size() + 1 : nl + 1;
            if (!line.empty() && line.back() == '\r') line.pop_back();
            std::string tag = "::" + kind + ",";
            size_t t = line.find(tag);
            if (t == std::string::npos || starts_with(line, "#")) continue;
            std::string file = line.substr(0, t), rest = line.substr(t + tag.size());
            if (lower(path_name(file)) != lower(path_name(path))) continue;
            std::vector<std::string> fields;
            std::string cur;
            for (size_t i = 0; i < rest.size(); i++) {
                if (rest[i] == ',' && (i == 0 || rest[i - 1] != '\\')) {
                    fields.push_back(cur);
                    cur.clear();
                } else {
                    cur += rest[i];
                }
            }
            fields.push_back(cur);
            for (auto& f : fields) {
                size_t k;
                while ((k = f.find("\\,")) != std::string::npos) f.replace(k, 2, ",");
            }
            std::string first = fields[0];
            bool hex = starts_with(first, "$");
            while (!first.empty() && first[0] == '$') first.erase(0, 1);
            char* end = nullptr;
            long track = strtol(first.c_str(), &end, hex ? 16 : 10);
            if (first.empty() || *end) continue;
            std::string title = fields.size() > 1 ? trim(fields[1]) : "";
            double length = 0;
            if (fields.size() > 2 && !fields[2].empty()) {
                std::vector<std::string> parts;
                std::string p;
                for (char c : fields[2]) {
                    if (c == ':') { parts.push_back(p); p.clear(); } else p += c;
                }
                parts.push_back(p);
                bool ok = true;
                double mult = 1;
                for (size_t i = parts.size(); i-- > 0;) {
                    char* e = nullptr;
                    double v = strtod(parts[i].c_str(), &e);
                    if (parts[i].empty() || *e) ok = false;
                    length += v * mult;
                    mult *= 60;
                }
                if (!ok) length = 0;
            }
            out[(int)track] = {title, length};
        }
    }
    return out;
}

std::string cstr(const Bytes& d, size_t a, size_t b) {
    size_t e = a;
    while (e < b && e < d.size() && d[e]) e++;
    return latin1_to_utf8(d.data() + a, e - a);
}

class NsfFile : public NesSet {
public:
    int count, first, load, init, play, speed_ntsc, speed_pal;
    std::string author, copyright;
    Bytes image;
    std::vector<int> banks;

    explicit NsfFile(const std::string& p) {
        path = p;
        Bytes d = read_file(p);
        if (d.size() < 0x80 || memcmp(d.data(), "NESM\x1a", 5)) throw Error("this is not an NSF file");
        engine = "nsf";
        count = d[6];
        first = d[7];
        load = le16(&d[8]);
        init = le16(&d[10]);
        play = le16(&d[12]);
        title = cstr(d, 0x0E, 0x2E);
        author = cstr(d, 0x2E, 0x4E);
        copyright = cstr(d, 0x4E, 0x6E);
        speed_ntsc = le16(&d[0x6E]);
        speed_pal = le16(&d[0x78]);
        region = (d[0x7A] & 1) && !(d[0x7A] & 2) ? "pal" : "ntsc";
        bool any = false;
        for (int i = 0x70; i < 0x78; i++) any |= d[i] != 0;
        Bytes data(d.begin() + 0x80, d.end());
        if (any) {
            image.assign(load & 0xFFF, 0);
            image.insert(image.end(), data.begin(), data.end());
            for (int i = 0x70; i < 0x78; i++) banks.push_back(d[i]);
        } else {
            image.assign(0x8000, 0);
            size_t n = std::min<size_t>(data.size(), (size_t)std::max(0, 0x10000 - load));
            put(image, load - 0x8000, data.data(), n);
            for (int i = 0; i < 8; i++) banks.push_back(i);
        }
        auto names = m3u(p, "NSF");
        for (int track = 0; track < count; track++) {
            auto s = std::make_unique<NesSong>();
            auto it = names.find(track + 1);
            s->name = it != names.end() && !it->second.first.empty() ? it->second.first : fmt("Track %02d", track + 1);
            s->number = track + 1;
            s->kind = "nsf";
            s->index = track;
            s->length = it != names.end() ? it->second.second : 0;
            add_song(std::move(s));
        }
        std::string warn = d[0x7B] ? " (has extra sound chips, which are not emulated)" : "";
        log.push_back(title + fmt(" - %d tracks, ", count) + upper(region) + warn +
                      (names.empty() ? "" : fmt(", names from %zu playlist entries", names.size())));
    }

    Lines describe_own(const NesSong& s) override {
        return {s.name, "", fmt("Track %d of %d in ", s.index + 1, count) + path_name(path), "", title, author, copyright,
                fmt("Load %04X, init %04X, play %04X; ", load, init, play) + upper(region),
                "Played by running the file's sound code on an emulated NES CPU (6502)."};
    }
};

// ------------------------------------------------------------------ found by running the game

struct Cartridge {
    int mapper;
    Bytes prg, chr;
    explicit Cartridge(const Bytes& data) {
        if (data.size() < 16 || memcmp(data.data(), "NES\x1a", 4)) throw Error("this is not an NES ROM (iNES)");
        size_t offset = 16 + (data[6] & 4 ? 512 : 0);
        size_t length = std::min<size_t>((size_t)data[4] * 0x4000, data.size() > offset ? data.size() - offset : 0);
        bool junk = data[12] || data[13] || data[14] || data[15];
        mapper = (data[6] >> 4) | (junk ? 0 : data[7] & 0xF0);
        prg.assign(data.begin() + offset, data.begin() + offset + (length - length % 0x4000));
        size_t chr_start = offset + (size_t)data[4] * 0x4000;
        size_t chr_end = std::min(data.size(), chr_start + (size_t)data[5] * 0x2000);
        if (chr_start < chr_end) chr.assign(data.begin() + chr_start, data.begin() + chr_end);
    }
    const u8* chr_data() const { return chr.empty() ? (const u8*)"" : chr.data(); }
    NesMachine* console() const {
        NesMachine* m = nes_new(prg.data(), (int)prg.size(), chr_data(), (int)chr.size(), mapper);
        if (m) nes_power_on(m);
        return m;
    }
    NesMachine* player() const { return nes_new_player(prg.data(), (int)prg.size(), chr_data(), (int)chr.size(), mapper); }
};

const int MIN_FRAMES = 600, MAX_FRAMES = 2400, SOUND_WANTED = 300, SWEEP_FRAMES = 48, LONG_FRAMES = 480,
          MUSIC_FRAMES = 120, MIN_MOVES = 12, MAX_ROUTINES = 16, MAX_POKES = 48, MAX_HITS = 8, MAX_WIPED = 16,
          LEVELS = 4, MAX_SONGS = 96, ENOUGH_SONGS = 3, MEM_SIZE = 0x2800, MAX_DEPTH = 48;
const long long BUDGET = 250000000;
const Trigger NONE = {0, 0, 0, 0, 0, 0, 0, -1};

std::vector<int> screen_values() {
    std::vector<int> v;
    for (int i = 0; i < 16; i++) v.push_back(i);
    for (int i : {0x10, 0x18, 0x20, 0x40}) v.push_back(i);
    for (int i = 0x80; i < 0x88; i++) v.push_back(i);
    for (int i : {0x90, 0xC0, 0xFF}) v.push_back(i);
    return v;
}

int buttons(int frame) {   // nothing for four seconds, then Start and A in turn, a second apart
    return frame >= 240 && frame % 60 < 4 ? (frame / 60 % 2 == 0 ? 0x08 : 0x01) : 0;
}

struct Routine {
    int id, target, interrupt, other, order, entries, frames_entered, first_frame, hits, depth, offset, a, x, y, banks;
    int index;
};

std::vector<Routine> routines(NesMachine* m) {
    std::vector<Routine> out;
    int n = nes_routine_count(m);
    for (int i = 0; i < n; i++) {
        int b[15];
        nes_routine(m, i, b);
        out.push_back({b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], i});
    }
    return out;
}

std::vector<int> ints(const std::vector<int>& v) { return v.empty() ? std::vector<int>{0} : v; }

struct Game {
    Bytes state;
    std::vector<std::vector<int>> calls;    // [target, id, a, x, y, banks index]
    std::vector<int> banks;
    int nregs = 0;
    std::vector<std::pair<Trigger, int>> starts;
    std::vector<std::pair<Trigger, std::vector<int>>> ways;
    std::vector<std::string> found;
    std::map<int, int> bank_index;
    std::vector<Trigger> triggers;

    std::vector<int> flat_calls() const {
        std::vector<int> f;
        for (auto& c : calls) f.insert(f.end(), c.begin(), c.end());
        return ints(f);
    }
    Json to_json() const {
        Json j = Json::object();
        std::string hex;
        for (u8 b : state) hex += fmt("%02x", b);
        j.set("state", hex);
        Json cs = Json::array();
        for (auto& c : calls) {
            Json a = Json::array();
            for (int v : c) a.push(v);
            cs.push(a);
        }
        j.set("calls", cs);
        Json bs = Json::array();
        for (int v : banks) bs.push(v);
        j.set("banks", bs);
        j.set("nregs", nregs);
        auto trig = [](const Trigger& t) {
            Json a = Json::array();
            for (int v : t) a.push(v);
            return a;
        };
        Json st = Json::array();
        for (auto& [t, v] : starts) {
            Json p = Json::array();
            p.push(trig(t));
            p.push(v);
            st.push(p);
        }
        j.set("starts", st);
        Json f = Json::array();
        for (auto& s : found) f.push(s);
        j.set("found", f);
        Json ws = Json::array();
        for (auto& [t, vs] : ways) {
            Json p = Json::array();
            p.push(trig(t));
            Json vv = Json::array();
            for (int v : vs) vv.push(v);
            p.push(vv);
            ws.push(p);
        }
        j.set("ways", ws);
        return j;
    }
    static Game from_json(const Json& j) {
        Game g;
        g.state = from_hex(j["state"].str());
        for (auto& c : j["calls"].items()) {
            std::vector<int> v;
            for (auto& x : c.items()) v.push_back((int)x.integer());
            g.calls.push_back(v);
        }
        for (auto& x : j["banks"].items()) g.banks.push_back((int)x.integer());
        g.nregs = (int)j["nregs"].integer();
        auto trig = [](const Json& a) {
            Trigger t;
            for (auto& x : a.items()) t.push_back((int)x.integer());
            return t;
        };
        for (auto& p : j["starts"].items()) g.starts.push_back({trig(p[0]), (int)p[1].integer()});
        for (auto& s : j["found"].items()) g.found.push_back(s.str());
        for (auto& p : j["ways"].items()) {
            std::vector<int> vs;
            for (auto& x : p[1].items()) vs.push_back((int)x.integer());
            g.ways.push_back({trig(p[0]), vs});
        }
        return g;
    }
};

struct TryResult {
    bool ok;
    uint64_t sig;
    int sounding, last;
    uint64_t tail;
    int strays;
};

class Prober {
public:
    Prober(const Cartridge& cart, const Game& game)
        : m_(cart.player()), game_(game), calls_(game.flat_calls()), banks_(ints(game.banks)) {}
    ~Prober() { nes_free(m_); }
    long long count() { return nes_count(m_); }
    TryResult try_(const Trigger& trigger, int value, int frames) {
        int out[4] = {};
        uint64_t sig[2] = {};
        nes_try(m_, game_.state.data(), calls_.data(), (int)game_.calls.size(), banks_.data(), game_.nregs,
                ints(trigger).data(), value, frames, out, sig);
        if (out[0]) return {true, sig[0], out[1], out[2], sig[1], out[3]};
        return {false, 0, 0, -1, 0, 0};
    }
    bool hear(const Trigger& trigger, int value, int frames, std::vector<u32>& voices) {
        voices.assign((size_t)frames * 4, 0);
        return nes_hear(m_, game_.state.data(), calls_.data(), (int)game_.calls.size(), banks_.data(), game_.nregs,
                        ints(trigger).data(), value, frames, voices.data());
    }
    bool wipes(int index) {
        return nes_wipes(m_, game_.state.data(), calls_.data(), (int)game_.calls.size(), banks_.data(), game_.nregs,
                         index);
    }

private:
    NesMachine* m_;
    const Game& game_;
    std::vector<int> calls_, banks_;
};

std::string describe_trigger(const Trigger& t) {
    if (t[0] == 1) {
        std::string reg = t[3] == 3 ? "A, X and Y" : std::string(1, "AXY"[t[3]]);
        return fmt("the game calls the routine at 0x%04X with the song's number in ", t[1]) + reg;
    }
    int address = t[1] < 0x800 ? t[1] : 0x6000 + t[1] - 0x800;
    if (t[0] == 3)
        return fmt("the game sets its own bytes for this sound, 0x%04X to 0x%04X (one for each voice), to 1 together",
                   address, address + t[2] - 1);
    if (t[2] == 1) return fmt("the game sets its own byte for this sound, at 0x%04X, to 1", address);
    return fmt("the game writes the song's number to memory at 0x%04X", address);
}

int moves(const std::vector<u32>* voices) {
    if (!voices) return 0;
    const auto& v = *voices;
    int moved = 0;
    for (size_t i = 4; i < v.size(); i++) {
        u32 cur = v[i], prev = v[i - 4];
        if ((((cur >> 1) & 0x7FF) != ((prev >> 1) & 0x7FF)) || ((cur == 0) != (prev == 0))) moved++;
    }
    return moved;
}

void listen(const Cartridge& cart, Game& game, std::vector<Trigger> triggers, const Bytes& inputs, bool playing) {
    Prober pr(cart, game);
    std::set<int> places;
    for (auto& t : triggers)
        if (t[0] == 2) places.insert(t[1]);
    std::vector<Trigger> wiped;
    for (int index = 0; index < MEM_SIZE; index++) {
        if ((int)wiped.size() >= MAX_WIPED) break;
        if (inputs[index] && (index < 0x100 || index >= 0x200) && !places.count(index) && pr.wipes(index))
            wiped.push_back({2, index, 0, 0, 0, 0, 0, -1});
    }
    std::vector<Trigger> kept;
    for (auto& t : triggers)
        if (!playing || t[0] == 1) kept.push_back(t);
    kept.insert(kept.end(), wiped.begin(), wiped.end());
    TryResult baseline = pr.try_(NONE, 0, SWEEP_FRAMES);
    std::vector<std::pair<Trigger, std::vector<int>>> ways;
    std::vector<int> screen = screen_values();
    for (auto& trigger : kept) {
        if (pr.count() > BUDGET) break;   // out of time: the rest is not tried
        std::vector<int> values;
        std::set<uint64_t> signatures;
        auto sweep = [&](const std::vector<int>& numbers) {
            for (int value : numbers) {
                TryResult r = pr.try_(trigger, value, SWEEP_FRAMES);
                if (r.ok && r.sounding >= 4 && r.sig != baseline.sig && !signatures.count(r.sig)) {
                    signatures.insert(r.sig);
                    values.push_back(value);
                }
            }
        };
        sweep(screen);
        if (signatures.size() < 2) continue;
        std::vector<int> rest;
        for (int v = 0; v < 256; v++)
            if (std::find(screen.begin(), screen.end(), v) == screen.end()) rest.push_back(v);
        sweep(rest);
        std::sort(values.begin(), values.end());
        ways.push_back({trigger, values});
    }
    if (ways.empty()) {
        // No number asked for anywhere: a game may keep one byte for each sound instead (Xevious:
        // 20 bytes at 0x0600, a sound starts when its byte is not 0). Each byte the sound code
        // reads is set to 1 alone; a row of them that start different sounds is such a table.
        std::set<uint64_t> flag_sigs;
        std::vector<std::pair<Trigger, std::vector<int>>> flags;
        for (int index = 0; index < MEM_SIZE; index++) {
            if (!inputs[index] || !(index < 0x100 || index >= 0x200) || places.count(index)) continue;
            if (pr.count() > BUDGET) break;
            Trigger t{2, index, 1, 0, 0, 0, 0, -1};
            TryResult r = pr.try_(t, 1, SWEEP_FRAMES);
            if (r.ok && r.sounding >= 4 && r.sig != baseline.sig && !flag_sigs.count(r.sig) && game.state[index] == 0) {
                flag_sigs.insert(r.sig);
                flags.push_back({t, {1}});
            }
        }
        if (flags.size() >= 3) {
            // Bytes the game's own code sets one after the other (sta 0600, sta 0601, sta 0602)
            // are the voices of one sound, asked for together: Xevious's start music.
            std::set<int> flagged;
            for (auto& f : flags) flagged.insert(f.first[1]);
            std::vector<std::pair<int, int>> runs;
            const Bytes& prg = cart.prg;
            for (size_t i = 0; i + 6 <= prg.size(); i++) {
                int n = 0, first = -1;
                while (i + 3 * (n + 1) <= prg.size() && prg[i + 3 * n] == 0x8D) {
                    int a = prg[i + 3 * n + 1] | prg[i + 3 * n + 2] << 8;
                    if ((n == 0 ? false : a != first + n) || !flagged.count(a)) break;
                    if (n == 0) first = a;
                    n++;
                }
                if (n >= 2) runs.push_back({first, n});
            }
            std::vector<std::pair<int, int>> kept_runs;
            for (auto& r : runs) {
                bool inside = false;
                for (auto& o : runs)
                    inside = inside || (o != r && o.first <= r.first && r.first + r.second <= o.first + o.second);
                if (!inside && std::find(kept_runs.begin(), kept_runs.end(), r) == kept_runs.end()) kept_runs.push_back(r);
            }
            for (auto& r : kept_runs) {
                Trigger t{3, r.first, r.second, 0, 0, 0, 0, -1};
                TryResult tr = pr.try_(t, 1, SWEEP_FRAMES);
                if (!tr.ok || tr.sounding < 4) continue;
                flags.erase(std::remove_if(flags.begin(), flags.end(),
                                           [&](auto& f) { return f.first[1] >= r.first && f.first[1] < r.first + r.second; }),
                            flags.end());
                flags.push_back({t, {1}});
            }
            ways = flags;
        }
    }
    size_t most = 0;
    bool any_called = false;
    for (auto& w : ways)
        if (w.first[0] == 1) {
            any_called = true;
            most = std::max(most, w.second.size());
        }
    if (any_called)
        for (auto& w : ways)
            if (w.first[0] == 1 && w.second.size() * 5 >= most * 4) {
                game.ways.push_back(w);
                break;
            }
    for (auto& w : ways)
        if (w.first[0] == 2 || w.first[0] == 3) game.ways.push_back(w);

    TryResult long_base = pr.try_(NONE, 0, LONG_FRAMES);
    std::set<uint64_t> known;
    for (auto& [trigger, values] : game.ways) {
        for (int value : values) {
            if (pr.count() >= 2 * BUDGET || (int)game.starts.size() >= 2 * MAX_SONGS) break;
            TryResult r = pr.try_(trigger, value, LONG_FRAMES);
            // Keep what is still sounding at the end; also, from a silent moment, a jingle
            // that is over after a few seconds (a title tune, a fanfare) is music too.
            bool lasts = r.tail != long_base.tail || !playing;
            if (r.ok && r.last >= MUSIC_FRAMES && lasts && r.strays <= long_base.strays && !known.count(r.sig)) {
                known.insert(r.sig);
                game.starts.push_back({trigger, value});
            }
        }
    }
    std::vector<std::vector<u32>> heard(game.starts.size());
    std::vector<bool> heard_ok(game.starts.size());
    for (size_t i = 0; i < game.starts.size(); i++)
        heard_ok[i] = pr.hear(game.starts[i].first, game.starts[i].second, LONG_FRAMES, heard[i]);
    auto part_of = [&](size_t a, size_t b) {
        if (!heard_ok[a] || !heard_ok[b] || a == b) return false;
        const auto &part = heard[a], &whole = heard[b];
        bool diff_any = false;
        for (size_t k = 0; k < part.size(); k++)
            if (part[k] != whole[k]) {
                diff_any = true;
                if (part[k] != 0) return false;
            }
        return diff_any;
    };
    std::vector<u32> before;
    bool have_before = playing && pr.hear(NONE, 0, LONG_FRAMES, before);
    auto over = [&](size_t i) {
        if (!have_before || !heard_ok[i]) return false;
        size_t h = before.size() / 2;
        int sounding = 0, same = 0;
        for (size_t k = h; k < before.size(); k++) {
            if (before[k] != 0) {
                sounding++;
                if (before[k] == heard[i][k]) same++;
            }
        }
        return same * 5 > sounding * 2;
    };
    std::vector<std::pair<Trigger, int>> keep;
    for (size_t i = 0; i < game.starts.size(); i++) {
        bool part = false;
        for (size_t w = 0; w < heard.size(); w++) part = part || part_of(i, w);
        if (!(part || moves(heard_ok[i] ? &heard[i] : nullptr) < MIN_MOVES || over(i))) keep.push_back(game.starts[i]);
    }
    game.starts = keep;
    std::map<Trigger, int> groups;
    for (auto& [t, v] : game.starts) groups[t]++;
    std::vector<std::pair<Trigger, int>> uncrowded;
    for (auto& s : game.starts)
        if (groups[s.first] <= MAX_SONGS) uncrowded.push_back(s);
    game.starts = uncrowded;
}

std::vector<int> quiet_moments(const std::vector<bool>& heard, int first_play) {
    std::vector<int> moments;
    int last = (int)heard.size() - 1;
    if (first_play >= 0) {
        int longest = 0, longest_at = -1, run = 0;
        for (int frame = first_play + 1; frame < last; frame++) {
            run = heard[frame] ? 0 : run + 1;
            if (run == 0 || !heard[frame + 1]) continue;
            int at = frame - std::min(2, run - 1);
            if (moments.empty()) moments.push_back(at);
            if (run > longest) {
                longest = run;
                longest_at = at;
            }
        }
        if (longest_at >= 0 && std::find(moments.begin(), moments.end(), longest_at) == moments.end())
            moments.push_back(longest_at);
    }
    if (std::find(moments.begin(), moments.end(), last) == moments.end()) moments.push_back(last);
    return moments;
}

Game game_from(NesMachine* m, const std::vector<std::vector<int>>& calls_raw, const Bytes& state) {
    Game game;
    game.state = state;
    game.nregs = nes_nregs();
    std::vector<int> snap(game.nregs);
    for (auto& c : calls_raw) {
        int b = c[5];
        if (b >= 0 && !game.bank_index.count(b)) {
            nes_snapshot(m, b, snap.data());
            int k = (int)game.bank_index.size();
            game.bank_index[b] = k;
            game.banks.insert(game.banks.end(), snap.begin(), snap.end());
        }
        game.calls.push_back({c[0], c[1], c[2], c[3], c[4], b >= 0 ? game.bank_index[b] : -1});
    }
    return game;
}

Trigger trigger_for(Game& game, NesMachine* m, const Routine& r, int reg) {
    int b = -1;
    if (r.banks >= 0) {
        if (!game.bank_index.count(r.banks)) {
            std::vector<int> snap(game.nregs);
            nes_snapshot(m, r.banks, snap.data());
            int k = (int)game.bank_index.size();
            game.bank_index[r.banks] = k;
            game.banks.insert(game.banks.end(), snap.begin(), snap.end());
        }
        b = game.bank_index[r.banks];
    }
    return {1, r.target, r.id, reg, r.a, r.x, r.y, b};
}

std::vector<std::vector<int>> read_calls(NesMachine* m) {
    int buf[32 * 7];
    int n = nes_calls(m, buf);
    std::vector<std::vector<int>> out;
    for (int k = 0; k < n; k++) out.push_back(std::vector<int>(buf + k * 7, buf + k * 7 + 7));
    return out;
}

Bytes save_state(NesMachine* m) {
    Bytes s((size_t)nes_state_size());
    nes_save(m, s.data());
    return s;
}

std::optional<Game> attempt(const Cartridge& cart, const std::vector<bool>& heard, int frames,
                            const std::vector<Routine>& play, const std::vector<int>& impure) {
    std::vector<int> ids;
    for (auto& r : play) ids.push_back(r.id);
    std::vector<int> ids_c = ints(ids), impure_c = ints(impure);
    NesMachine* second = cart.console();
    nes_set_play(second, ids_c.data(), (int)ids.size());
    nes_set_impure(second, impure_c.data(), (int)impure.size());
    int halted = 0;
    for (int frame = 0; frame < frames; frame++) nes_run_frame(second, buttons(frame), &halted);
    Bytes inputs(MEM_SIZE);
    nes_found_inputs(second, inputs.data());
    int first_play = nes_first_play_frame(second);
    nes_free(second);

    std::vector<int> moments = quiet_moments(heard, first_play);
    NesMachine* third = cart.console();
    struct Free { NesMachine* m; ~Free() { nes_free(m); } } free_third{third};
    nes_set_play(third, ids_c.data(), (int)ids.size());
    nes_set_impure(third, impure_c.data(), (int)impure.size());
    nes_set_inputs(third, inputs.data());
    std::vector<std::pair<int, Game>> games;
    for (int frame = 0; frame < frames; frame++) {
        nes_run_frame(third, buttons(frame), &halted);
        if (std::find(moments.begin(), moments.end(), frame) != moments.end()) {
            auto raw = read_calls(third);
            if (!raw.empty()) games.push_back({frame, game_from(third, raw, save_state(third))});
        }
    }
    auto last_calls = read_calls(third);
    auto rs = routines(third);
    std::vector<int> hits(MEM_SIZE), firsts(MEM_SIZE);
    nes_pokes(third, hits.data(), firsts.data());
    Bytes last_state = save_state(third);
    std::vector<Routine> candidates;
    for (auto& r : rs)
        if (r.hits > 0 && std::find(ids.begin(), ids.end(), r.id) == ids.end()) candidates.push_back(r);
    std::stable_sort(candidates.begin(), candidates.end(), [](const Routine& a, const Routine& b) {
        return a.depth != b.depth ? a.depth < b.depth : a.order < b.order;
    });
    if ((int)candidates.size() > MAX_ROUTINES) candidates.resize(MAX_ROUTINES);
    std::vector<int> pokes;
    for (int i = 0; i < MEM_SIZE; i++)
        if (hits[i] > 0 && hits[i] <= MAX_HITS) pokes.push_back(i);
    std::stable_sort(pokes.begin(), pokes.end(), [&](int a, int b) { return hits[a] != hits[b] ? hits[a] < hits[b] : a < b; });
    if ((int)pokes.size() > MAX_POKES) pokes.resize(MAX_POKES);

    auto triggers_for = [&](Game& game) {
        std::vector<Trigger> t;
        for (auto& r : candidates)
            for (int reg = 0; reg < 4; reg++) t.push_back(trigger_for(game, third, r, reg));
        for (int i : pokes) t.push_back({2, i, 0, 0, 0, 0, 0, -1});
        return t;
    };
    std::vector<Game*> silent, sounding;
    for (auto& [frame, game] : games) {
        game.triggers = triggers_for(game);
        bool quiet;
        {
            Prober pr(cart, game);
            quiet = pr.try_(NONE, 0, LONG_FRAMES).sounding == 0;
        }
        (quiet ? silent : sounding).push_back(&game);
    }
    for (Game* g : silent) listen(cart, *g, g->triggers, inputs, false);
    Game* best = nullptr;
    for (Game* g : silent)
        if (g->starts.size() > 1 && (!best || g->starts.size() > best->starts.size())) best = g;
    std::optional<Game> made;
    if (!best && !games.empty()) {
        Bytes cleared = last_state;
        for (int index = 0; index < MEM_SIZE; index++)
            if (inputs[index] && (index < 0x100 || index >= 0x200)) cleared[index] = 0;   // ram then wram
        nes_state_clear_chip(cleared.data());
        made = game_from(third, last_calls, cleared);
        made->triggers = triggers_for(*made);
        bool quiet = false;
        if (!last_calls.empty()) {
            Prober pr(cart, *made);
            TryResult r = pr.try_(NONE, 0, LONG_FRAMES);
            quiet = r.ok && r.sounding == 0;
        }
        if (quiet) {
            listen(cart, *made, made->triggers, inputs, false);
            if (made->starts.size() > 1) best = &*made;
        }
    }
    std::optional<Game> steady_made;
    if (!best && !games.empty() && !last_calls.empty()) {
        // Cleared again, but the bytes that held the same value (not 0) at every moment of the
        // run are kept: they are the sound code's own pointers (Xevious keeps where its tables
        // are in 0xF0-0xF7), and it plays nothing without them.
        Bytes cleared = last_state;
        for (int index = 0; index < MEM_SIZE; index++) {
            if (!inputs[index] || !(index < 0x100 || index >= 0x200)) continue;
            bool steady = last_state[index] != 0;
            for (auto& fg : games) steady = steady && fg.second.state[index] == last_state[index];
            if (!steady) cleared[index] = 0;
        }
        nes_state_clear_chip(cleared.data());
        steady_made = game_from(third, last_calls, cleared);
        steady_made->triggers = triggers_for(*steady_made);
        Prober pr(cart, *steady_made);
        TryResult r = pr.try_(NONE, 0, LONG_FRAMES);
        if (r.ok && r.sounding == 0) {
            listen(cart, *steady_made, steady_made->triggers, inputs, false);
            if (steady_made->starts.size() > 1) best = &*steady_made;
        }
    }
    if (!best) {
        for (Game* g : sounding) listen(cart, *g, g->triggers, inputs, true);
        std::vector<Game*> pool = sounding;
        pool.insert(pool.end(), silent.begin(), silent.end());
        size_t most = 0;
        for (Game* g : pool) most = std::max(most, g->starts.size());
        for (Game* g : pool)
            if (g->starts.size() * 5 >= most * 3) {
                best = g;
                break;
            }
    }
    if (!best) return std::nullopt;
    std::string routines_text;
    if (play.size() == 1) {
        routines_text = fmt("the routine at %04X is", play[0].target);
    } else {
        routines_text = "the routines at ";
        for (size_t i = 0; i < play.size(); i++) routines_text += (i ? " and " : "") + fmt("%04X", play[i].target);
        routines_text += " are";
    }
    best->found.push_back("the sound code was found by running the game: " + routines_text + " called sixty times a second");
    for (auto& [trigger, values] : best->ways) {
        int count = 0;
        for (auto& [t, v] : best->starts) count += t == trigger;
        if (count)
            best->found.push_back(describe_trigger(trigger) +
                                  fmt("; of the %zu different sounds numbers start there, %d are music", values.size(), count));
    }
    return *best;
}

std::optional<Game> find(const Bytes& data) {
    Cartridge cart(data);
    NesMachine* first = cart.console();
    if (!first) return std::nullopt;
    std::vector<bool> heard;
    int halted = 0, sum = 0;
    while ((int)heard.size() < MAX_FRAMES && !((int)heard.size() >= MIN_FRAMES && sum >= SOUND_WANTED) && !halted) {
        bool h = nes_run_frame(first, buttons((int)heard.size()), &halted);
        heard.push_back(h);
        sum += h;
    }
    int frames = (int)heard.size();
    auto rs = routines(first);
    std::set<int> impure_set;
    for (auto& r : rs)
        if (r.other || r.interrupt) impure_set.insert(r.id);
    std::vector<int> impure(impure_set.begin(), impure_set.end());
    std::vector<std::pair<std::vector<int>, int>> paths;
    int buf[MAX_DEPTH];
    int count = 0;
    int npaths = nes_path_count(first);
    for (int i = 0; i < npaths; i++) {
        int n = nes_path(first, i, buf, &count);
        paths.push_back({std::vector<int>(buf, buf + n), count});
    }
    nes_free(first);
    std::optional<Game> found;
    std::set<std::string> tried;
    for (int level = 0; level < LEVELS; level++) {
        if (found && (int)found->starts.size() >= ENOUGH_SONGS) break;
        std::vector<std::pair<int, int>> chosen;   // (routine index, writes), in first-seen order
        for (auto& [path, n] : paths) {
            int outer = -1;
            for (size_t k = 0; k < path.size(); k++)
                if (!rs[path[k]].interrupt && !rs[path[k]].other) { outer = (int)k; break; }
            if (outer >= 0) {
                int idx = rs[path[std::min<size_t>(outer + level, path.size() - 1)]].index;
                auto it = std::find_if(chosen.begin(), chosen.end(), [&](auto& c) { return c.first == idx; });
                if (it == chosen.end()) chosen.push_back({idx, n});
                else it->second += n;
            }
        }
        long long writes = 0;
        for (auto& c : chosen) writes += c.second;
        std::vector<Routine> play;
        for (auto& [i, n] : chosen)
            if ((long long)n * 50 >= writes && rs[i].frames_entered * 5 >= (frames - rs[i].first_frame) * 2)
                play.push_back(rs[i]);
        std::stable_sort(play.begin(), play.end(), [](const Routine& a, const Routine& b) { return a.order < b.order; });
        std::string key;
        for (size_t i = 0; i < play.size(); i++) key += (i ? "," : "") + std::to_string(play[i].id);
        if (play.empty() || tried.count(key)) continue;
        tried.insert(key);
        auto game = attempt(cart, heard, frames, play, impure);
        if (game && (!found || game->starts.size() > found->starts.size())) found = std::move(game);
    }
    if (!found || found->starts.empty()) return std::nullopt;
    return found;
}

class NesFound : public NesSet {
public:
    Game game;
    std::unique_ptr<Cartridge> cart;

    NesFound(const std::string& p, const Bytes& data, const Progress& progress) {
        path = p;
        title = path_stem(p);
        region = data[9] & 1 ? "pal" : "ntsc";
        engine = "found";
        cart = std::make_unique<Cartridge>(data);
        std::string key = "nes-found-v7-" + sha1_hex(data.data(), data.size());
        Json cached;
        bool have = cache_lookup(key, cached);
        std::optional<Game> g;
        if (have) {
            if (!cached.is_null()) g = Game::from_json(cached);
        } else {
            if (progress) progress("Running the game to find its sound code...");
            g = find(data);
            cache_put(key, g ? g->to_json() : Json());
        }
        if (!g)
            throw Error("no sound code that plays music was found in this NES game by running it; open an NSF file "
                        "of it instead");
        game = std::move(*g);
        // Names known for this cartridge (data/nes_names.json), by how a sound is asked for.
        std::string sha = sha1_hex(data.data(), data.size());
        const Json* names = nullptr;
        const Json& table = resource_json("nes_names.json")["games"];
        for (auto& entry : table.items())
            for (auto& h : entry["sha1"].items())
                if (h.str() == sha) names = &entry["songs"];
        auto known = [&](const Trigger& t, int v) -> std::string {
            if (!names) return "";
            const Json& n = (*names)[fmt("%d:%X:%d", t[0], t[1], v)];
            return n.is_string() ? n.str() : "";
        };
        int number = 0;
        std::set<std::pair<Trigger, int>> music;
        for (auto& s : game.starts) music.insert(s);
        for (auto& [t, v] : game.starts) {
            number++;
            auto s = std::make_unique<NesSong>();
            s->name = fmt("Song %02d", number);
            std::string named = known(t, v);
            if (!named.empty()) s->name = fmt("%02d ", number) + named;
            s->number = number;
            s->kind = "song";
            s->index = number;
            s->trigger = t;
            s->value = v;
            add_song(std::move(s));
        }
        int effects = 0;
        std::set<std::pair<Trigger, int>> seen;
        for (auto& [t, values] : game.ways)
            for (int v : values) {
                if (music.count({t, v}) || seen.count({t, v})) continue;
                seen.insert({t, v});
                effects++;
                auto s = std::make_unique<NesSong>();
                s->name = fmt("Effect %03d", effects);
                s->kind = "sfx";
                s->is_music = false;
                s->index = effects;
                s->trigger = t;
                s->value = v;
                add_song(std::move(s));
            }
        log.push_back(fmt("%zu songs and %d sound effects - the game's own sound code, found by running the game; ",
                          game.starts.size(), effects) +
                      upper(region));
    }

    Lines describe_own(const NesSong& s) override {
        Lines lines{s.name, "", describe_trigger(s.trigger) + ((s.trigger[2] == 1 && s.trigger[0] == 2) || s.trigger[0] == 3 ? std::string() : fmt(": number %d (0x%02X)", s.value, s.value)), ""};
        for (auto f : game.found) {
            f = lower(f);
            if (!f.empty()) f[0] = (char)toupper(f[0]);
            lines.push_back(f + ".");
        }
        lines.push_back("");
        lines.push_back("Played by running the game's own sound code (from a quiet moment of the game, as it ran) on "
                        "the emulated NES in nescore, into a model of the NES's sound hardware.");
        return lines;
    }
};

// ------------------------------------------------------------------ profiles

const std::map<int, std::string> MAPPERS = {{0, "nrom"}, {1, "mmc1"}, {2, "uxrom"}, {4, "mmc3"}};

std::vector<std::pair<int, int>> addresses(const Json& writes) {
    std::vector<std::pair<int, int>> out;
    for (auto& k : writes.keys()) out.push_back({(int)strtol(k.c_str(), nullptr, 16), (int)writes[k].integer()});
    return out;
}

class NesRom : public NesSet {
public:
    Bytes prg;
    std::string mapper;
    int mapper_number;
    bool multicart = false;
    Json profile;
    int engine_bank, engine_address;
    std::vector<std::pair<int, int>> base_slots;
    std::unique_ptr<NesFound> other;   // a multicart's other game

    explicit NesRom(const std::string& p) {
        path = p;
        Bytes d = read_file(p);
        if (d.size() < 16 || memcmp(d.data(), "NES\x1a", 4)) throw Error("this is not an NES ROM (iNES)");
        size_t prg_size = (size_t)d[4] * 0x4000;
        size_t start = 16 + (d[6] & 4 ? 512 : 0);
        size_t end = std::min(d.size(), start + prg_size);
        prg.assign(d.begin() + std::min(start, d.size()), d.begin() + end);
        mapper_number = (d[6] >> 4) | (d[7] & 0xF0);
        mapper = MAPPERS.count(mapper_number) ? MAPPERS.at(mapper_number) : "nrom";
        std::string name = path_name(p);
        static const std::regex pal_re("\\((Europe|E|PAL|Germany|France|Spain|Italy|Australia)\\)");
        bool pal_name = std::regex_search(name, pal_re) && name.find("USA") == std::string::npos;
        region = pal_name || (d[9] & 1) ? "pal" : "ntsc";
        engine = "rom";
        const Json& profiles = resource_json("nes_profiles.json");
        long at = -1;
        for (auto& key : profiles.keys()) {
            Bytes needle = from_hex(profiles[key]["engine"].str());
            at = find_bytes(prg, needle.data(), needle.size());
            if (at >= 0) {
                profile = profiles[key];
                break;
            }
        }
        if (at >= 0 && !MAPPERS.count(mapper_number) && prg.size() > 0x8000) {
            // A cartridge of several games switched 32 KB at a time (Super Mario Bros. + Duck Hunt,
            // wiring 66): the game with this engine is the 32 KB it is in, as on its own cartridge.
            long bank = at / 0x8000;
            prg = Bytes(prg.begin() + bank * 0x8000, prg.begin() + std::min(prg.size(), (size_t)(bank + 1) * 0x8000));
            mapper = "nrom";
            at -= bank * 0x8000;
        }
        if (at < 0)
            throw Error("this NES game's sound engine is not one Retro Player knows (Super Mario Bros. 1, 2 and 3); "
                        "open an NSF file of it instead");
        multicart = mapper_number == 66 && d.size() > 16 + 0x8000;
        title = profile["title"].str();
        int banks = (int)(prg.size() / 0x2000);
        engine_bank = at / 0x2000;
        if (mapper == "nrom") {
            engine_address = prg.size() == 0x8000 ? 0x8000 + at : 0xC000 + at % 0x4000;
        } else {
            std::string slot = "8000";
            for (auto& k : profile["slots"].keys())
                if (profile["slots"][k].str() == "engine") { slot = k; break; }
            engine_address = (int)strtol(slot.c_str(), nullptr, 16) + at % 0x2000;
        }
        for (auto& k : profile["slots"].keys())
            base_slots.push_back({(int)strtol(k.c_str(), nullptr, 16), bank_of(profile["slots"][k].str(), banks)});
        const Json& songs_json = profile["songs"];
        for (size_t i = 0; i < songs_json.size(); i++) {
            const Json& entry = songs_json[i];
            auto s = std::make_unique<NesSong>();
            s->name = entry["name"].str();
            s->kind = entry["kind"].str("song");
            s->number = s->kind == "song" ? (int)i + 1 : -1;
            s->is_music = s->kind == "song" || s->kind == "nsf";
            s->index = (int)i;
            s->writes = addresses(entry["writes"]);
            for (auto& k : entry["banks"].keys())
                s->slots.push_back({(int)strtol(k.c_str(), nullptr, 16), bank_of(entry["banks"][k].str(), banks)});
            for (auto& l : entry["later"].items()) s->later.push_back({(int)l[0].integer(), addresses(l[1])});
            add_song(std::move(s));
        }
        const Json& sfx = profile["sfx"];
        for (size_t i = 0; i < sfx.size(); i++) {
            auto s = std::make_unique<NesSong>();
            s->name = "SFX " + sfx[i]["name"].str();
            s->kind = "sfx";
            s->is_music = false;
            s->index = (int)i;
            s->writes = addresses(sfx[i]["writes"]);
            add_song(std::move(s));
        }
        int count = 0;
        for (auto& s : songs) count += static_cast<NesSong&>(*s).kind == "song";
        log.push_back(title + fmt(": %d songs, %d sound effects; sound engine at PRG bank %d (%04X); ", count,
                                  (int)songs.size() - count, engine_bank, engine_address) +
                      upper(region) + " (the game's own code, emulated)");
    }

    int bank_of(const std::string& rule, int banks) {
        if (rule == "engine") return engine_bank;
        if (rule == "engine+1") return engine_bank + 1;
        if (rule == "last") return banks - 1;
        for (int b = 0; b < banks; b++)
            if (sha1_hex(prg.data() + b * 0x2000, 256).substr(0, 16) == rule) return b;
        return -1;
    }

    Lines describe_own(const NesSong& s) override {
        Lines lines{s.name, ""};
        std::string what = s.kind == "song" ? "Song" : "Sound effect";
        std::string w;
        for (size_t i = 0; i < s.writes.size(); i++) w += (i ? ", " : "") + fmt("%02X to %04X", s.writes[i].second, s.writes[i].first);
        lines.push_back(what + " of " + title + ": started by writing " + w);
        for (auto& [frame, writes] : s.later) {
            std::string lw;
            for (size_t i = 0; i < writes.size(); i++) lw += (i ? ", " : "") + fmt("%02X to %04X", writes[i].second, writes[i].first);
            lines.push_back(fmt("then, %d frames later, ", frame) + lw);
        }
        if (!s.slots.empty()) {
            std::string sl;
            for (size_t i = 0; i < s.slots.size(); i++)
                sl += (i ? ", " : "") + (s.slots[i].second < 0 ? std::string("None") : std::to_string(s.slots[i].second)) +
                      fmt(" at %04X", s.slots[i].first);
            lines.push_back("With PRG bank " + sl);
        }
        if (region == "pal") {
            lines.push_back("");
            lines.push_back("European (PAL) cartridge: Nintendo re-timed its music for the 50 Hz consoles (its note length "
                            "tables differ from the American ones), so songs play at another speed than in the American "
                            "game and its rips - as they do on a European console.");
        }
        lines.push_back("");
        lines.push_back(fmt("Sound engine: the routine at %04X (PRG bank %d), called once per frame; ", engine_address,
                            engine_bank) +
                        upper(region) + " timing.");
        lines.push_back("Played by running the game's own sound code on an emulated NES CPU (6502), into a model of the "
                        "NES's sound hardware.");
        return lines;
    }
};

// ------------------------------------------------------------------ renderer

class NesRenderer : public Renderer {
public:
    NesRenderer(NesSet& set, const NesSong& song, const Options& options) : data_(set), song_(song), options_(options) {
        hq = options.hq;
        rate = 48000;
        double clock = set.region == "pal" ? CLOCK_PAL : CLOCK_NTSC;
        if (set.engine == "nsf") {
            auto& nsf = static_cast<NsfFile&>(set);
            cpu_ = std::make_unique<Cpu>(nsf.image, "nsf", nsf.banks);
            int speed = set.region == "pal" ? nsf.speed_pal : nsf.speed_ntsc;
            frame_cycles_ = clock * (speed ? speed : (set.region == "pal" ? 20000 : 16639)) / 1e6;
        } else if (set.engine == "found") {
            auto& found = static_cast<NesFound&>(set);
            cm_ = found.cart->player();
            frame_cycles_ = clock / (set.region == "pal" ? 50.007 : 60.0988);
        } else {
            auto& rom = static_cast<NesRom&>(set);
            cpu_ = std::make_unique<Cpu>(rom.prg, rom.mapper);
            frame_cycles_ = clock / (set.region == "pal" ? 50.007 : 60.0988);
        }
        if (cm_) {
            NesMachine* cm = cm_;
            apu_ = std::make_unique<Apu>(rate, hq, set.region, [cm](int a) { return nes_peek(cm, a & 0xFFFF); });
        } else {
            Cpu* c = cpu_.get();
            apu_ = std::make_unique<Apu>(rate, hq, set.region, [c](int a) { return (int)c->mem[a & 0xFFFF]; });
        }
        start();
    }
    ~NesRenderer() override {
        if (cm_) nes_free(cm_);
    }

    bool next(std::vector<float>& out) override {
        out.clear();
        if (done_ || elapsed_ >= options_.max_seconds) return false;
        std::vector<double> block;
        frame(block);
        size_t frames = block.size() / 2;
        double seconds = (double)frames / rate;
        bool last = false;
        if (fade_at_ >= 0) {
            double t = 0;
            for (size_t i = 0; i < frames; i++) {
                t = elapsed_ - fade_at_ + (double)i / rate;
                double g = std::min(1.0, std::max(0.0, 1.0 - t / options_.fade_seconds));
                block[2 * i] *= g;
                block[2 * i + 1] *= g;
            }
            if (frames && t >= options_.fade_seconds) last = true;
        }
        double heard = 0;
        out.resize(block.size());
        for (size_t i = 0; i < block.size(); i++) {
            out[i] = (float)block[i];
            heard = std::max(heard, std::fabs(block[i]));
        }
        if (last) {
            done_ = true;
            return false;
        }
        elapsed_ += seconds;
        double limit = song_.length ? song_.length : 300.0;
        if (options_.loops && fade_at_ < 0 && (loop_count_ >= options_.loops || elapsed_ >= limit)) {
            fade_at_ = elapsed_;
            if (!options_.fade) {
                ramp_out(out, rate);
                done_ = true;
                return true;
            }
        }
        bool sounding = frames && heard >= 0.002;
        // a channel turned off still counts as sound: the song is not over while it plays
        bool muted_heard = apu_->mute && apu_->muted_playing();
        quiet_ = (sounding && !apu_->is_silent()) || muted_heard ? 0.0 : quiet_ + seconds;
        double hold = song_.kind == "sfx" ? 0.6 : 2.0;
        if (quiet_ >= hold && elapsed_ > 0.5) {
            done_ = true;
            return false;
        }
        return true;
    }

private:
    NesSet& data_;
    const NesSong& song_;
    Options options_;
    std::unique_ptr<Cpu> cpu_;
    NesMachine* cm_ = nullptr;
    std::unique_ptr<Apu> apu_;
    double frame_cycles_;
    double time_ = 0;
    int frames_ = 0, period_ = 0, loop_count_ = 0, next_loop_ = 0;
    std::unordered_map<u64, int> seen_;
    u64 last_ = 0;
    bool has_last_ = false, done_ = false;
    double elapsed_ = 0, quiet_ = 0, fade_at_ = -1;
    // found
    std::vector<int> calls_, banks_;
    std::vector<Event> start_events_;

    void call(int address, int a = -1, int x = -1) {
        if (!cpu_->call(address, a, x))
            throw Error(fmt("the sound code did not return from %04X (stopped at %04X)", address, cpu_->pc));
    }

    void start() {
        if (cm_) {
            auto& found = static_cast<NesFound&>(data_);
            const Game& g = found.game;
            calls_ = g.flat_calls();
            banks_ = ints(g.banks);
            if (!nes_begin(cm_, g.state.data(), ints(song_.trigger).data(), song_.value, banks_.data(), g.nregs))
                throw Error("the game's routine for starting sounds did not come back");
            // The game switched the voices on long before the moment it is started from: the
            // sound chip model starts with them on, as the console was then.
            start_events_ = {{(long long)time_, 0x4015, 0x0F}, {(long long)time_, 0x4017, 0x40}};
            return;
        }
        Cpu& m = *cpu_;
        m.cycles = (long long)time_;
        for (int a = 0x4000; a < 0x4014; a++) m.write(a, 0, m.cycles);
        m.write(0x4015, 0x0F, m.cycles);
        m.write(0x4017, 0x40, m.cycles);
        if (data_.engine == "nsf") {
            m.sp = 0xFD;
            call(static_cast<NsfFile&>(data_).init, song_.index, data_.region == "pal" ? 1 : 0);
        } else {
            auto& rom = static_cast<NesRom&>(data_);
            std::vector<std::pair<int, int>> slots = rom.base_slots;
            for (auto& s : song_.slots) {
                auto it = std::find_if(slots.begin(), slots.end(), [&](auto& x) { return x.first == s.first; });
                if (it != slots.end()) it->second = s.second;
                else slots.push_back(s);
            }
            if (!slots.empty()) {
                for (auto& [slot, bank] : slots)
                    if (bank >= 0) m.slots[(slot - 0x8000) / 0x2000] = bank;
                m.map();
            }
            const Json& clear = rom.profile["clear"];
            if (clear.size() == 2) {
                int lo = (int)strtol(clear[0].str().c_str(), nullptr, 16), hi = (int)strtol(clear[1].str().c_str(), nullptr, 16);
                for (int a = lo; a <= hi; a++) m.mem[a] = 0;
            }
            for (auto& k : rom.profile["ram"].keys())
                m.mem[strtol(k.c_str(), nullptr, 16)] = (u8)rom.profile["ram"][k].integer();
            for (auto& [a, v] : song_.writes) m.mem[a] = (u8)v;
        }
    }

    void frame(std::vector<double>& out) {
        if (cm_) {
            auto& g = static_cast<NesFound&>(data_).game;
            if (!nes_play_frame(cm_, calls_.data(), (int)g.calls.size(), banks_.data(), g.nregs))
                throw Error("the game's sound code did not come back");
            std::vector<int> w(4096 * 3);
            int n = nes_take_writes(cm_, w.data(), 4096);
            nes_chip_frame(cm_, w.data(), n, nullptr);
            long long start = (long long)time_;
            double step = frame_cycles_ / std::max(0.05, (double)tempo);   // the sound code runs more or less often
            apu_->mute = mute;
            long long span = std::max<long long>(1, (long long)step - 1);
            std::vector<Event> events = start_events_;
            start_events_.clear();
            for (int i = 0; i < n; i++) events.push_back({start + std::min<long long>(w[i * 3], span), w[i * 3 + 1], w[i * 3 + 2]});
            time_ += step;
            u8 ram[0x800];
            nes_ram(cm_, ram);
            watch_loop(events, ram);
            apu_->run(events, (long long)time_, out);
            return;
        }
        Cpu& m = *cpu_;
        for (auto& [frame, writes] : song_.later)
            if (frame == frames_)
                for (auto& [a, v] : writes) m.mem[a] = (u8)v;
        m.cycles = std::max(m.cycles, (long long)time_);
        m.sp = 0xFD;
        call(data_.engine == "nsf" ? static_cast<NsfFile&>(data_).play : static_cast<NesRom&>(data_).engine_address);
        apu_->mute = mute;
        time_ += frame_cycles_ / std::max(0.05, (double)tempo);
        std::vector<Event> events;
        events.swap(m.events);
        watch_loop(events, m.mem);
        apu_->run(events, (long long)time_, out);
    }

    // The sound code is all that runs, so its RAM is the whole state of the song: when the 2 KB of
    // RAM is exactly as it was some frames ago, the song repeats from there.
    void watch_loop(const std::vector<Event>& events, const u8* ram) {
        int n = ++frames_;
        if (apu_->is_silent() || events.empty()) return;
        u64 h = 1469598103934665603ULL;
        for (int i = 0; i < 0x800; i++) {
            h ^= ram[i];
            h *= 1099511628211ULL;
        }
        if (has_last_ && h == last_) return;
        last_ = h;
        has_last_ = true;
        auto it = seen_.find(h);
        if (it == seen_.end()) {
            seen_[h] = n;
        } else if (!period_ && n - it->second >= 30) {
            period_ = n - it->second;
            loop_count_ = 1;
            next_loop_ = n + period_;
        }
        if (period_ && n >= next_loop_) {
            loop_count_++;
            next_loop_ += period_;
        }
    }
};

std::unique_ptr<Renderer> NesSet::render(const Song& song, const Options& options) {
    auto& s = static_cast<const NesSong&>(song);
    return std::make_unique<NesRenderer>(*s.owner, s, options);
}

}  // namespace

std::unique_ptr<SoundSet> open_nes(const std::string& path, const Progress& progress) {
    Bytes head = read_file_part(path, 0, 5);
    if (head.size() == 5 && !memcmp(head.data(), "NESM\x1a", 5)) return std::make_unique<NsfFile>(path);
    std::unique_ptr<NesRom> rom;
    try {
        rom = std::make_unique<NesRom>(path);
    } catch (const Error& known) {
        Bytes data = read_file(path);
        try {
            return std::make_unique<NesFound>(path, data, progress);
        } catch (const Error&) {
            throw known;
        }
    }
    if (rom->multicart) {
        // A cartridge of several games (Super Mario Bros. + Duck Hunt): the game its menu starts is
        // found by running the cartridge, and listed with the one the profile knows.
        std::unique_ptr<NesFound> other;
        try {
            other = std::make_unique<NesFound>(path, read_file(path), progress);
        } catch (const Error&) {
            return rom;
        }
        std::string stem = path_stem(path);
        size_t paren = stem.find('(');
        if (paren != std::string::npos) stem = stem.substr(0, paren);
        stem = trim(stem);
        std::vector<std::string> parts;
        size_t at = 0;
        for (;;) {
            size_t plus = stem.find(" + ", at);
            parts.push_back(trim(stem.substr(at, plus == std::string::npos ? std::string::npos : plus - at)));
            if (plus == std::string::npos) break;
            at = plus + 3;
        }
        std::string name = "Other game";
        for (auto& p : parts)
            if (lower(p) != lower(rom->title)) { name = p; break; }
        int number = 0;
        for (auto& s : rom->songs) number = std::max(number, s->number);
        for (auto& s : other->songs) {
            auto moved = std::unique_ptr<NesSong>(static_cast<NesSong*>(s.release()));
            moved->name = name + ": " + moved->name;
            if (moved->number >= 0) moved->number = ++number;
            rom->add_song(std::move(moved));
        }
        other->songs.clear();
        other->by_name.clear();
        rom->log.push_back(name + ": " + other->log.back());
        rom->other = std::move(other);
    }
    return rom;
}

}  // namespace nes
