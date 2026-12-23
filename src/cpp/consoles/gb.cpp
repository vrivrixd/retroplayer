// Game Boy and Game Boy Color music (gbsound.py): the Pokemon games' sound engines (Generation 1
// and 2) and Link's Awakening found in a ROM, and GBS files, played by running the game's own
// sound code on the emulated CPU (gb_cpu) into the sound hardware model (gb_apu).
#include <algorithm>
#include <cmath>
#include <map>
#include <optional>
#include <set>
#include <unordered_map>

#include "../core/soundset.h"
#include "gb_apu.h"

namespace gb {

namespace {

// ------------------------------------------------------------------ byte patterns

// A byte pattern from hex text, as gbsound.py's _sig: "??" is any byte, parentheses capture,
// "(?: ... )?" is optional (tried with, then without, as a regex would).
class Sig {
public:
    struct Match {
        long start = -1, end = -1;
        std::vector<std::pair<long, long>> groups;   // 1-based in group()
        explicit operator bool() const { return start >= 0; }
        int byte(const Bytes& d, int g) const { return d[groups[g - 1].first]; }
        int word(const Bytes& d, int g) const {
            long a = groups[g - 1].first;
            return d[a] | d[a + 1] << 8;
        }
    };

    explicit Sig(const std::string& text) {
        std::string spaced;
        for (char c : text) {
            if (c == '(' || c == ')') spaced += std::string(" ") + c + " ";
            else spaced += c;
        }
        std::vector<std::string> tokens;
        size_t at = 0;
        while (at < spaced.size()) {
            while (at < spaced.size() && spaced[at] == ' ') at++;
            size_t end = spaced.find(' ', at);
            if (end == std::string::npos) end = spaced.size();
            if (end > at) tokens.push_back(spaced.substr(at, end - at));
            at = end;
        }
        std::vector<int> open;   // index into ops_ of each open parenthesis
        for (size_t i = 0; i < tokens.size(); i++) {
            const std::string& t = tokens[i];
            if (t == "(") {
                bool capture = !(i + 1 < tokens.size() && tokens[i + 1] == "?:");
                if (!capture) i++;
                ops_.push_back({capture ? OPEN : OPT_OPEN, capture ? groups_++ : 0, 0});
                open.push_back((int)ops_.size() - 1);
            } else if (t == ")") {
                int o = open.back();
                open.pop_back();
                bool optional = i + 1 < tokens.size() && tokens[i + 1] == "?";
                if (optional) i++;
                if (ops_[o].kind == OPEN) ops_.push_back({CLOSE, ops_[o].value, o});
                else ops_.push_back({OPT_CLOSE, 0, o});
                ops_[o].other = (int)ops_.size() - 1;
            } else if (t == "??") {
                ops_.push_back({ANY, 0, 0});
            } else {
                ops_.push_back({BYTE, (int)strtol(t.c_str(), nullptr, 16), 0});
            }
        }
        first_ = ops_.empty() || ops_[0].kind != BYTE ? -1 : ops_[0].value;
    }

    Match search(const Bytes& d, long from = 0, long to = -1) const {
        if (to < 0 || to > (long)d.size()) to = (long)d.size();
        for (long pos = from; pos < to; pos++) {
            if (first_ >= 0) {
                const void* hit = memchr(d.data() + pos, first_, (size_t)(to - pos));
                if (!hit) break;
                pos = (long)((const u8*)hit - d.data());
            }
            Match m;
            m.groups.assign(groups_, {-1, -1});
            long end;
            if (step(d, to, 0, pos, m, end)) {
                m.start = pos;
                m.end = end;
                return m;
            }
        }
        return Match();
    }

    std::vector<Match> find_all(const Bytes& d, long from = 0, long to = -1) const {
        std::vector<Match> out;
        if (to < 0 || to > (long)d.size()) to = (long)d.size();
        long pos = from;
        while (pos <= to) {
            Match m = search(d, pos, to);
            if (!m) break;
            out.push_back(m);
            pos = m.end > m.start ? m.end : m.end + 1;
        }
        return out;
    }

private:
    enum Kind { BYTE, ANY, OPEN, CLOSE, OPT_OPEN, OPT_CLOSE };
    struct Op {
        Kind kind;
        int value;   // the byte, or the group number
        int other;   // the matching parenthesis
    };
    std::vector<Op> ops_;
    int groups_ = 0;
    int first_ = -1;

    bool step(const Bytes& d, long to, size_t i, long pos, Match& m, long& end) const {
        while (i < ops_.size()) {
            const Op& op = ops_[i];
            switch (op.kind) {
                case BYTE:
                    if (pos >= to || d[pos] != op.value) return false;
                    pos++;
                    i++;
                    break;
                case ANY:
                    if (pos >= to) return false;
                    pos++;
                    i++;
                    break;
                case OPEN:
                    m.groups[op.value].first = pos;
                    i++;
                    break;
                case CLOSE:
                    m.groups[op.value].second = pos;
                    i++;
                    break;
                case OPT_OPEN: {
                    auto saved = m.groups;
                    if (step(d, to, i + 1, pos, m, end)) return true;   // with the group
                    m.groups = saved;
                    i = op.other + 1;                                  // without it
                    break;
                }
                case OPT_CLOSE:
                    i++;
                    break;
            }
        }
        end = pos;
        return true;
    }
};

const std::string SWITCH = "F0 ?? F5 3E (??) E0 ?? EA 00 20";
const Sig& gen2_sig(const std::string& name) {
    static const std::map<std::string, Sig> sigs = {
        {"update", Sig("E5 D5 C5 F5 " + SWITCH + " CD (?? ??) F1 E0 ?? EA 00 20 F1 C1 D1 E1 C9 E0 ?? EA 00 20 1A EA")},
        {"init", Sig(SWITCH + " CD (?? ??) F1 E0 ?? EA 00 20 F1 C1 D1 E1 C9 E5 D5 C5 F5 " + SWITCH + " CD ?? ?? F1")},
        {"music", Sig(SWITCH + " 7B A7 28 ?? (?: CD ?? ?? )? CD (?? ??) 18 03 CD")},
        {"cry", Sig("E5 D5 C5 F5 " + SWITCH + " 21 (?? ??) 19 19 19 19 19 19 5E 23 56 23 2A EA")},
        {"sfx", Sig("E5 D5 C5 F5 CD ?? ?? 30 ?? FA ?? ?? BB 38 ?? " + SWITCH + " 7B EA ?? ?? CD (?? ??)")},
    };
    return sigs.at(name);
}
const Sig GEN2_STEREO("FA (?? ??) CB 6F");
const Sig GEN1_SOUND("FA (?? ??) E6 30 CB 3F 4F 06 00 21");
const Sig GEN2_FLAGS("21 (?? ??) CB 46 20 ?? 21 (?? ??) CB 46");
const Sig GEN1_PLAY_MUSIC("47 EA (?? ??) AF EA (?? ??) 79 EA (?? ??) EA (?? ??) 78");
const Sig GEN1_UPDATE("0E 00 06 00 21 (?? ??) 09 7E A7 28 ?? 79 FE 04 30");
const Sig GEN1_GET_CRY("3D 4F 06 00 21 (?? ??) 09 09 09 3E (??) CD");
const Sig GEN1_NEXT_BYTE("16 00 79 87 5F 21 ?? ?? 19 2A 5F 3A 57 1A 13 73 23 72");
const Sig GEN1_PCM_TABLE("7B 5F 16 00 21 (?? ??) 19 19 19 46 23 2A 66 6F");
const Sig GEN1_PCM_PLAY("F0 ?? F5 78 CD ?? ?? 2A 4F 2A 47 2A 57 3E 03 3D 20 FD");
const Sig BANK_VARIABLE("E0 (??) EA 00 20");
const Sig LA_STEP("3E (??) CD (?? ??) CD 06 40 F0 (??) A7 20 ?? FA ?? ?? A7 28");
const Sig LA_MUSIC("3E (??) CD ?? ?? CD 06 40 3E (??) CD ?? ?? CD 06 40 C9");
const Sig LA_TRACK("21 (?? ??) 2A A7 20");
const Sig LA_SFX("CD ?? ?? CD ?? ?? CD ?? ?? AF EA (?? ??) EA (?? ??) EA (?? ??) C9");

// The game's sound option per channel mode: (mask of wOptions bits, value).
std::pair<int, int> channel_option(const std::string& engine, const std::string& mode) {
    if (engine == "gen2") return mode == "mono" ? std::make_pair(0x20, 0x00) : std::make_pair(0x20, 0x20);
    if (mode == "mono") return {0x30, 0x00};
    if (mode == "earphone1") return {0x30, 0x10};
    if (mode == "earphone2") return {0x30, 0x20};
    return {0x30, 0x30};
}

int word(const Bytes& d, size_t at) { return at8(d, at) | at8(d, at + 1) << 8; }

std::string ascii_title(const Bytes& rom) {
    // (a non-ASCII byte is shown as U+FFFD, as Python's "replace" does)
    std::string out;
    for (size_t i = 0x134; i < 0x143 && rom[i]; i++) {
        if (rom[i] < 0x80) out += (char)rom[i];
        else out += "\xEF\xBF\xBD";
    }
    return trim(out);
}

// ------------------------------------------------------------------ songs and sets

class GbSet;

struct GbSong : Song {
    std::string kind;                 // "song", "sfx", "cry", "pcm" or "gbs"
    int rom_bank = -1;                // -1: none
    int header = -1;                  // address in the bank, -1: none
    std::vector<std::pair<int, int>> channels;   // (channel id, address)
    int sound_id = -1;
    int index = -1;
    double length = 0;                // GBS playlists
    std::string effect;               // Link's Awakening: "jingle", "wave", "noise"
    std::vector<int> track_list;      // the channels' addresses
    mutable std::optional<std::vector<std::optional<std::pair<int, int>>>> loops_;
    GbSet* data = nullptr;

    void setup() {
        for (auto& [c, a] : channels) track_list.push_back(a);
        tracks = (int)track_list.size();
        is_music = kind == "song" || kind == "gbs";
        is_cry = kind == "cry" || kind == "pcm";
        bank = rom_bank >= 0 ? fmt("%02X", rom_bank) : "-";
        address = header >= 0 && rom_bank >= 0 ? (u64)rom_bank * 0x4000 + (header & 0x3FFF) : 0;
    }
    const std::vector<std::optional<std::pair<int, int>>>& loop_points() const;
};

class GbSet : public SoundSet {
public:
    Bytes rom;
    std::string engine;               // "gen1", "gen2", "ladx", "gbs"
    int options = -1;                 // the game's sound option (wOptions), -1: none
    int bank_variable = -1;
    GbSet() { kind = "gb"; }
    virtual std::optional<std::pair<int, int>> loop_point(int, int) { return std::nullopt; }
    std::string player_name(const Song& s) override {
        const std::string& k = static_cast<const GbSong&>(s).kind;
        if (k == "song" || k == "gbs") return "Music";
        if (k == "sfx") return "Effects";
        if (k == "cry") return "Cries";
        return "Pikachu";
    }
    std::unique_ptr<Renderer> render(const Song& song, const Options& options) override;
    std::vector<std::string> parts(const Song&) override { return {"Pulse 1", "Pulse 2", "Wave", "Noise"}; }
    bool can_tempo(const Song&) override { return true; }
    GbSong* add_song(std::unique_ptr<GbSong> s) {
        s->data = this;
        s->setup();
        return static_cast<GbSong*>(add(std::move(s)));
    }
};

const std::vector<std::optional<std::pair<int, int>>>& GbSong::loop_points() const {
    if (!loops_) {
        loops_.emplace();
        if (kind == "song")
            for (int a : track_list) loops_->push_back(data->loop_point(rom_bank, a));
    }
    return *loops_;
}

std::unique_ptr<GbSong> make_song(const std::string& name, int number, const std::string& kind, int bank, int header,
                                  std::vector<std::pair<int, int>> channels, int sound_id = -1, int index = -1) {
    auto s = std::make_unique<GbSong>();
    s->name = name;
    s->number = number;
    s->kind = kind;
    s->rom_bank = bank;
    s->header = header;
    s->channels = std::move(channels);
    s->sound_id = sound_id;
    s->index = index;
    return s;
}

// ------------------------------------------------------------------ Pokemon

class GbRom : public GbSet {
public:
    std::string game_code;
    Json names;
    int audio_bank = 0;
    std::map<int, int> watches;       // bank (-1: any) -> address of the music byte read
    std::map<std::string, int> functions;
    std::optional<std::pair<int, int>> channel_flags;
    std::map<std::string, int> ram;
    std::map<int, int> updates;       // bank -> UpdateMusic
    std::vector<int> audio_banks;
    bool renumbered = false;
    int loop_command = 0;
    std::map<int, std::vector<int>> starts;

    GbRom(const std::string& p, const Bytes& data) {
        path = p;
        rom = data;
        if (rom.size() < 0x8000 || memcmp(rom.data() + 0x104, "\xCE\xED\x66\x66", 4))
            throw Error("this is not a Game Boy ROM");
        title = ascii_title(rom);
        game_code = rom[0x143] & 0x80 ? "CGB" : "DMG";
        names = Json::parse(resource("gb_names.json"));
        bank_variable = find_bank_variable();
        if (find_gen2()) engine = "gen2";
        else if (find_gen1()) engine = "gen1";
        else throw Error("no Pokemon sound engine was found in this Game Boy ROM");
        loop_command = engine == "gen2" ? 0xFD : 0xFE;
        for (auto& s : songs) {
            auto& g = static_cast<GbSong&>(*s);
            auto& list = starts[g.rom_bank];
            list.insert(list.end(), g.track_list.begin(), g.track_list.end());
        }
        for (auto& [bank, list] : starts) {
            std::sort(list.begin(), list.end());
            list.erase(std::unique(list.begin(), list.end()), list.end());
        }
        int counts[3] = {0, 0, 0};
        for (auto& s : songs) {
            auto& k = static_cast<GbSong&>(*s).kind;
            counts[0] += k == "song";
            counts[1] += k == "sfx";
            counts[2] += k == "cry";
        }
        std::string generation =
            engine == "gen2" ? "Generation 2 (Gold, Silver, Crystal)" : "Generation 1 (Red, Blue, Yellow)";
        log.push_back(fmt("%d songs, %d sound effects and %d cries; Pokemon ", counts[0], counts[1], counts[2]) +
                      generation + " sound engine (the game's own code, emulated)");
        mono_game = channel_modes.empty();
    }

    int find_bank_variable() {
        std::vector<std::pair<int, int>> counts;
        for (auto& m : BANK_VARIABLE.find_all(rom, 0, 0x4000)) {
            int v = m.byte(rom, 1);
            auto it = std::find_if(counts.begin(), counts.end(), [&](auto& c) { return c.first == v; });
            if (it == counts.end()) counts.push_back({v, 1});
            else it->second++;
        }
        if (counts.empty()) return -1;
        auto best = counts.begin();
        for (auto it = counts.begin(); it != counts.end(); ++it)
            if (it->second > best->second) best = it;
        return 0xFF00 | best->first;
    }

    int byte(int bank, int address) const {
        return address >= 0x4000 ? rom[(size_t)bank * 0x4000 + (address & 0x3FFF)] : rom[address];
    }

    std::optional<std::vector<std::pair<int, int>>> header_at(int bank, int address, int lo, int hi) {
        if (address < 0x4000 || address >= 0x8000 || bank < 0 || bank >= (int)(rom.size() / 0x4000)) return std::nullopt;
        size_t base = (size_t)bank * 0x4000 + (address - 0x4000);
        int count = (rom[base] >> 6) + 1;
        std::vector<std::pair<int, int>> channels;
        for (int i = 0; i < count; i++) {
            size_t at = base + 3 * i;
            if (at + 3 > rom.size()) return std::nullopt;
            int value = rom[at];
            if (i && value >> 4) return std::nullopt;
            int pointer = word(rom, at + 1);
            if ((value & 0xF) < lo || (value & 0xF) >= hi || pointer < 0x4000 || pointer >= 0x8000) return std::nullopt;
            channels.push_back({value & 0xF, pointer});
        }
        std::set<int> ids;
        for (auto& c : channels) ids.insert(c.first);
        if (ids.size() != channels.size()) return std::nullopt;
        return channels;
    }

    std::optional<std::pair<int, int>> loop_point(int bank, int start) override {
        if (bank < 0) return std::nullopt;
        auto& list = starts[bank];
        int end = 0x8000;
        for (int s : list)
            if (s > start) {
                end = s;
                break;
            }
        end = std::min({end, start + 0x1000, 0x8000});
        size_t from = (size_t)bank * 0x4000 + (start - 0x4000);
        size_t to = (size_t)bank * 0x4000 + (end - 0x4000);
        if (to > rom.size()) to = rom.size();
        Bytes data(rom.begin() + std::min(from, rom.size()), rom.begin() + std::max(std::min(from, rom.size()), to));
        std::vector<std::pair<Bytes, int>> forms = {{Bytes{(u8)loop_command, 0}, 2}};
        if (engine == "gen2") forms.push_back({Bytes{0xFC}, 1});
        std::vector<std::pair<long, int>> found;
        for (auto& [pattern, offset] : forms) {
            long at = find_bytes(data, pattern.data(), pattern.size());
            while (at >= 0 && at <= (long)data.size() - offset - 2) {
                int target = word(data, at + offset);
                if (start <= target && target < start + at) {
                    found.push_back({at, target});
                    break;
                }
                at = find_bytes(data, pattern.data(), pattern.size(), at + 1);
            }
        }
        if (found.empty()) return std::nullopt;
        auto best = *std::min_element(found.begin(), found.end());
        return std::make_pair(start + (int)best.first, best.second);
    }

    // ---------------------------------------------------------- generation 2

    void enter_bank(Machine& m, int bank) {
        m.select_bank(bank);
        if (bank_variable >= 0) m.mem[bank_variable] = u8(bank);
    }

    std::optional<std::pair<int, int>> first_read(Machine& m, int routine, int bank, int de) {
        std::optional<std::pair<int, int>> read;
        enter_bank(m, bank);
        m.sp = 0xDFF0;
        int watch = watches.count(-1) ? watches[-1] : watches.count(bank) ? watches[bank] : -1;
        bool ok = m.call(routine, -1, de, -1, -1, 500000, watch, [&](Machine& mm) {
            if (!read) read = std::make_pair(mm.rom_bank, mm.d << 8 | mm.e);
        });
        if (!ok) return std::nullopt;
        return read;
    }

    bool find_gen2() {
        Bytes home(rom.begin(), rom.begin() + 0x4000);
        std::map<std::string, Sig::Match> found;
        for (const char* name : {"update", "init", "music", "cry", "sfx"}) {
            auto m = gen2_sig(name).search(home);
            if (!m) {
                if (std::string(name) == "init") continue;
                return false;
            }
            found[name] = m;
        }
        int bank = found["update"].byte(rom, 1);
        audio_bank = bank;
        watches = {{-1, (int)found["update"].end - 2}};
        std::vector<std::pair<int, int>> uses;
        for (auto& m : GEN2_STEREO.find_all(rom, (long)bank * 0x4000, (long)(bank + 1) * 0x4000)) {
            int w = m.word(rom, 1);
            auto it = std::find_if(uses.begin(), uses.end(), [&](auto& u) { return u.first == w; });
            if (it == uses.end()) uses.push_back({w, 1});
            else it->second++;
        }
        if (!uses.empty()) {
            auto best = uses.begin();
            for (auto it = uses.begin(); it != uses.end(); ++it)
                if (it->second > best->second) best = it;
            if (best->second >= 2) {
                options = best->first;
                channel_modes = {"mono", "stereo"};
            }
        }
        auto flags = GEN2_FLAGS.search(home, found["sfx"].end);
        channel_flags.reset();
        if (flags) {
            int fifth = flags.word(rom, 1), sixth = flags.word(rom, 2);
            if (0 < sixth - fifth && sixth - fifth < 0x80 && fifth >= 0xC000)
                channel_flags = std::make_pair(fifth - 4 * (sixth - fifth), sixth - fifth);
        }
        functions = {{"update", found["update"].word(rom, 2)},
                     {"play_music", found["music"].word(rom, 2)},
                     {"play_cry", (int)found["cry"].start},
                     {"play_sfx", (int)found["sfx"].start}};
        functions["init"] = found.count("init") ? found["init"].word(rom, 2) : 0x4000;
        int cry_bank = found["cry"].byte(rom, 1), cry_table = found["cry"].word(rom, 2);
        engine = "gen2";
        int sfx_routine = found["sfx"].word(rom, 2);
        Machine probe(rom);
        enter_bank(probe, bank);
        probe.call(functions["init"]);
        struct Entry {
            std::string kind;
            int number, bank, header;
            std::vector<std::pair<int, int>> channels;
        };
        std::vector<Entry> entries;
        for (int pass = 0; pass < 2; pass++) {
            std::string kind = pass == 0 ? "song" : "sfx";
            int routine = pass == 0 ? functions["play_music"] : sfx_routine;
            int first = pass == 0 ? 1 : 0;
            int lo = pass == 0 ? 0 : 4, hi = pass == 0 ? 4 : 8;
            int bad = 0;
            for (int number = first; number < 512; number++) {
                auto where = first_read(probe, routine, bank, number);
                std::optional<std::vector<std::pair<int, int>>> channels;
                if (where) channels = header_at(where->first, where->second, lo, hi);
                if (!channels) {
                    bad++;
                    if (bad >= 3) break;
                    continue;
                }
                bad = 0;
                entries.push_back({kind, number, where->first, where->second, *channels});
            }
        }
        bool any_song = false;
        for (auto& e : entries) any_song |= e.kind == "song";
        if (!any_song) return false;
        const Json& gen2 = names["gen2"];
        std::vector<NameEntry> list;
        for (auto& e : entries) list.push_back({e.kind, e.number, e.bank, e.header, e.channels});
        name_entries(list, [&](const std::string& kind, int number, int) -> std::optional<std::string> {
            const Json& table = kind == "song" ? gen2["music"] : gen2["sfx"];
            if (number < (int)table.size() && table[number].is_string()) return table[number].str();
            return std::nullopt;
        }, fingerprints("gen2"), {});
        gen2_cries(cry_bank, cry_table);
        int c0 = 0, c1 = 0;
        for (auto& e : entries) (e.kind == "song" ? c0 : c1)++;
        log.push_back(fmt("sound engine in bank %02X: update %02X:%04X, %d songs and %d effects as the game's own "
                          "routines load them, cries %02X:%04X",
                          bank, bank, functions["update"], c0, c1, cry_bank, cry_table));
        return true;
    }

    const Json& fingerprints(const std::string& generation) {
        static Json empty = Json::parse("{\"channels\": {}, \"sizes\": {}}");
        const Json& f = names["fingerprints"];
        if (f.is_object() && f.has(generation)) return f[generation];
        return empty;
    }

    std::string fingerprint(int bank, int channel, int address) {
        std::map<int, int> skips = engine == "gen2" ? std::map<int, int>{{0xFC, 2}, {0xFD, 3}, {0xFE, 2}}
                                                    : std::map<int, int>{{0xFD, 2}, {0xFE, 3}};
        size_t at = (size_t)bank * 0x4000 + (address - 0x4000);
        Bytes data;
        for (size_t i = at; i < at + 32 && i < rom.size(); i++) data.push_back(rom[i]);
        size_t i = 0;
        while (i < data.size()) {
            auto it = skips.find(data[i]);
            int skip = it == skips.end() ? 0 : it->second;
            for (size_t k = i + 1; k < i + 1 + skip && k < data.size(); k++) data[k] = 0;
            i += 1 + skip;
        }
        Bytes all;
        all.push_back((u8)channel);
        all.insert(all.end(), data.begin(), data.end());
        return sha1_hex(all.data(), all.size()).substr(0, 12);
    }

    std::optional<std::string> recognise(int bank, const std::vector<std::pair<int, int>>& channels, const Json& table) {
        std::vector<std::pair<std::string, int>> votes;
        const Json& by_channel = table["channels"];
        for (auto& [channel, address] : channels) {
            std::string fp = fingerprint(bank, channel, address);
            if (!by_channel.has(fp)) continue;
            for (auto& n : by_channel[fp].items()) {
                std::string name = n.str();
                auto it = std::find_if(votes.begin(), votes.end(), [&](auto& v) { return v.first == name; });
                if (it == votes.end()) votes.push_back({name, 1});
                else it->second++;
            }
        }
        if (votes.empty()) return std::nullopt;
        const Json& sizes = table["sizes"];
        auto size_of = [&](const std::string& n, int fallback) {
            return sizes.has(n) ? (int)sizes[n].integer() : fallback;
        };
        auto key = [&](const std::pair<std::string, int>& v) {
            return std::make_pair(v.second, -std::abs(size_of(v.first, 0) - (int)channels.size()));
        };
        auto best = votes.begin();
        for (auto it = votes.begin(); it != votes.end(); ++it)
            if (key(*it) > key(*best)) best = it;
        if (best->second >= std::min(2, size_of(best->first, 1))) return best->first;
        return std::nullopt;
    }

    struct NameEntry {
        std::string kind;
        int number, bank, header;
        std::vector<std::pair<int, int>> channels;
    };

    void name_entries(const std::vector<NameEntry>& entries,
                      const std::function<std::optional<std::string>(const std::string&, int, int)>& by_number,
                      const Json& table, const std::vector<std::string>& skip) {
        struct Named {
            const NameEntry* e;
            std::optional<std::string> known, fallback;
        };
        std::vector<Named> named;
        int matched = 0, agree = 0;
        for (auto& e : entries) {
            auto known = recognise(e.bank, e.channels, table);
            auto fallback = by_number(e.kind, e.number, e.bank);
            std::string label = known ? *known : fallback ? *fallback : "";
            bool skipped = false;
            for (auto& s : skip) skipped |= starts_with(label, s);
            if (skipped) continue;
            if (known) {
                matched++;
                agree += fallback && *known == *fallback;
            }
            named.push_back({&e, known, fallback});
        }
        bool keeps_numbers = matched == 0 || agree >= 0.6 * matched;
        std::set<std::string> recognised;
        for (auto& n : named)
            if (n.known) recognised.insert(*n.known);
        for (auto& n : named) {
            std::optional<std::string> name = n.known;
            if (!name && keeps_numbers && !(n.fallback && recognised.count(*n.fallback))) name = n.fallback;
            std::string label = n.e->kind == "song" ? "Music" : "SFX";
            std::string text;
            if (!name) {
                text = engine == "gen1" ? fmt("%s %02X-%02X", label.c_str(), n.e->bank, n.e->number)
                                        : fmt("%s %03d", label.c_str(), n.e->number);
            } else {
                text = n.e->kind == "sfx" ? "SFX " + *name : *name;
            }
            int number = n.e->kind == "song" && engine == "gen2" ? n.e->number : -1;
            add_song(make_song(text, number, n.e->kind, n.e->bank, n.e->header, n.e->channels, n.e->number));
        }
        renumbered = !keeps_numbers;
    }

    void gen2_cries(int bank, int table) {
        const Json& mons = names["gen2"]["mons"];
        for (int index = 0; index < 255; index++) {
            size_t at = (size_t)bank * 0x4000 + (table - 0x4000) + 6 * index;
            int cry = word(rom, at), length = word(rom, at + 4);
            if (cry > 0x80 || length == 0 || length > 0x400) break;
            std::string name = index < (int)mons.size() ? mons[index].str() : fmt("%03d", index + 1);
            add_song(make_song(fmt("Cry %03d ", index + 1) + name, -1, "cry", bank, -1, {}, -1, index));
        }
    }

    // ---------------------------------------------------------- generation 1

    bool find_gen1() {
        Bytes home(rom.begin(), rom.begin() + 0x4000);
        auto m = GEN1_PLAY_MUSIC.search(home);
        auto cry = GEN1_GET_CRY.search(home);
        if (!m || !cry) return false;
        ram = {{"new_sound", m.word(rom, 1)}, {"audio_bank", m.word(rom, 3)}, {"saved_bank", m.word(rom, 4)}};
        int play_sound = (int)m.end;
        if (rom[play_sound] == 0x18) {
            int offset = rom[play_sound + 1];
            play_sound = play_sound + 2 + (offset > 127 ? offset - 256 : offset);
        }
        functions = {{"play_music", (int)m.start}, {"play_sound", play_sound}, {"get_cry", (int)cry.start}};
        auto sound = GEN1_SOUND.search(rom, 0x4000);
        if (sound) {
            options = sound.word(rom, 1);
            channel_modes = {"mono", "earphone1", "earphone2", "earphone3"};
        }
        watches.clear();
        for (auto& r : GEN1_NEXT_BYTE.find_all(rom)) {
            int bank = (int)(r.start / 0x4000);
            if (!watches.count(bank)) watches[bank] = 0x4000 * (r.start >= 0x4000) + (int)(r.start % 0x4000) + 13;
        }
        if (watches.count(0)) watches = {{-1, watches[0]}};
        updates.clear();
        for (auto& u : GEN1_UPDATE.find_all(rom, 0x4000)) {
            int bank = (int)(u.start / 0x4000);
            if (!updates.count(bank)) updates[bank] = 0x4000 + (int)(u.start % 0x4000);
            ram["sound_ids"] = u.word(rom, 1);
        }
        std::vector<int> banks;
        for (int b = 0; b < (int)(rom.size() / 0x4000); b++)
            if (!memcmp(rom.data() + (size_t)b * 0x4000, "\xff\xff\xff\x07", 4)) banks.push_back(b);
        if (updates.empty() || banks.empty()) return false;
        audio_banks = banks;
        std::string upper_title = upper(title);
        const Json& set = names["gen1"][upper_title.find("YELLOW") != std::string::npos || starts_with(title, "POKEMON YEL")
                                             ? "yellow"
                                             : "red"];
        const Json& headers = set["headers"];
        engine = "gen1";
        std::vector<NameEntry> entries;
        for (int bank : banks) {
            int at = 0x4003;
            while (at < 0x4600) {
                int sound_id = (at - 0x4000) / 3;
                auto channels = header_at(bank, at, 0, 8);
                if (!channels || sound_id > 0xFF) break;
                bool song = true;
                for (auto& c : *channels) song &= c.first < 4;
                entries.push_back({song ? "song" : "sfx", sound_id, bank, at, *channels});
                at += 3 * (int)channels->size();
            }
        }
        name_entries(entries, [&](const std::string&, int number, int bank) -> std::optional<std::string> {
            std::string key = fmt("%02x", bank);
            if (!headers.has(key)) return std::nullopt;
            const Json& h = headers[key];
            std::string n = std::to_string(number);
            if (!h.has(n) || !h[n].is_string()) return std::nullopt;
            return h[n].str();
        }, fingerprints("gen1"), {"Cry", "Noise Instrument"});
        std::vector<GbSong*> music;
        for (auto& s : songs)
            if (static_cast<GbSong&>(*s).kind == "song") music.push_back(static_cast<GbSong*>(s.get()));
        auto bank_index = [&](int b) { return (int)(std::find(banks.begin(), banks.end(), b) - banks.begin()); };
        std::stable_sort(music.begin(), music.end(), [&](GbSong* x, GbSong* y) {
            return std::make_pair(bank_index(x->rom_bank), x->sound_id) < std::make_pair(bank_index(y->rom_bank), y->sound_id);
        });
        for (size_t i = 0; i < music.size(); i++) music[i]->number = (int)i + 1;
        pikachu();
        int cry_table = cry.word(rom, 1), cry_bank = cry.byte(rom, 2);
        const Json& mons = set["mons"];
        for (int index = 0; index < (int)mons.size(); index++) {
            std::string name = mons[index].is_string() ? mons[index].str() : "";
            if (name.empty() || starts_with(upper(name), "MISSINGNO")) continue;
            add_song(make_song(fmt("Cry %03d ", index + 1) + name, -1, "cry", banks[0], -1, {}, -1, index + 1));
        }
        std::string text = "audio banks ";
        for (size_t i = 0; i < banks.size(); i++) text += (i ? ", " : "") + fmt("%02X", banks[i]);
        text += "; engine updates in ";
        bool firstu = true;
        for (auto& [b, a] : updates) {
            text += (firstu ? "" : ", ") + fmt("%02X:%04X", b, a);
            firstu = false;
        }
        text += fmt("; cry data %02X:%04X", cry_bank, cry_table);
        log.push_back(text);
        return true;
    }

    void pikachu() {
        auto table = GEN1_PCM_TABLE.search(rom, 0x4000);
        auto play = GEN1_PCM_PLAY.search(rom, 0, 0x4000);
        if (!table || !play) return;
        functions["play_pcm"] = (int)play.start;
        int bank = (int)(table.start / 0x4000), address = table.word(rom, 1);
        int nbanks = (int)(rom.size() / 0x4000);
        for (int index = 0; index < 64; index++) {
            size_t at = (size_t)bank * 0x4000 + (address - 0x4000) + 3 * index;
            int clip_bank = at8(rom, at), clip = word(rom, at + 1);
            if (clip < 0x4000 || clip >= 0x8000 || !(0 < clip_bank && clip_bank < nbanks)) break;
            int length = word(rom, (size_t)clip_bank * 0x4000 + clip - 0x4000);
            if (!(0 < length && length < 0x4000)) break;
            add_song(make_song(fmt("Pikachu voice %02d", index + 1), -1, "pcm", clip_bank, clip, {}, -1, index));
        }
    }

    Lines describe(const Song& song) override {
        auto& s = static_cast<const GbSong&>(song);
        Lines lines{s.name, ""};
        if (s.kind == "song" || s.kind == "sfx") {
            std::string what = s.kind == "song" ? "Song" : "Sound effect";
            lines.push_back(what + fmt(" %d (0x%02X) of the game; header at %02X:%04X (file offset 0x%06llX), %zu channels",
                                       s.sound_id, s.sound_id, s.rom_bank, s.header, (unsigned long long)s.address,
                                       s.channels.size()));
            auto& loops = s.loop_points();
            for (size_t i = 0; i < s.channels.size(); i++) {
                std::string text = fmt("  channel %d at %02X:%04X", s.channels[i].first + 1, s.rom_bank, s.channels[i].second);
                if (i < loops.size() && loops[i])
                    text += fmt(", loops back to %04X at %04X", loops[i]->second, loops[i]->first);
                lines.push_back(text);
            }
        } else if (s.kind == "pcm") {
            int length = byte(s.rom_bank, s.header) | byte(s.rom_bank, s.header + 1) << 8;
            lines.push_back(fmt("Pikachu voice %d: 1-bit sound recording at %02X:%04X (file offset 0x%06llX), ", s.index + 1,
                                s.rom_bank, s.header, (unsigned long long)s.address) +
                            thousands((long long)length * 8) +
                            " samples, played the way the game plays it: a timed loop switching the wave channel's "
                            "level on and off");
        } else {
            lines.push_back(fmt("Cry of Pokemon number %d ", engine == "gen1" ? s.index : s.index + 1) +
                            (engine == "gen1" ? "(the game's internal order)" : "(Pokedex order)"));
        }
        lines.push_back("");
        lines.push_back("Game: " + title + ". Sound engine: Pokemon " +
                        (engine == "gen2" ? "Generation 2" : "Generation 1") + ".");
        lines.push_back("Played by running the game's own sound code on an emulated Game Boy CPU, into a model of the "
                        "Game Boy's sound hardware.");
        for (size_t i = 0; i + 1 < log.size(); i++) lines.push_back("  " + log[i]);
        return lines;
    }
};

// ------------------------------------------------------------------ Link's Awakening

class LaRom : public GbSet {
public:
    int step, sfx_bank, switch_bank, wave_hram;
    int music_banks[2];
    int music_variable;
    std::map<std::string, int> effect_variables;

    LaRom(const std::string& p, const Bytes& data) {
        path = p;
        rom = data;
        title = ascii_title(rom);
        engine = "ladx";
        auto s = LA_STEP.search(rom, 0, 0x4000);
        if (!s) throw Error("no Link's Awakening sound engine");
        step = (int)s.start;
        sfx_bank = s.byte(rom, 1);
        switch_bank = s.word(rom, 2);
        wave_hram = 0xFF00 | s.byte(rom, 3);
        auto music = LA_MUSIC.search(rom, step, step + 0x40);
        if (!music) throw Error("no Link's Awakening music banks");
        music_banks[0] = music.byte(rom, 1);
        music_banks[1] = music.byte(rom, 2);
        size_t bank = (size_t)music_banks[0] * 0x4000;
        int entry = word(rom, bank + 7);
        auto track = LA_TRACK.search(rom, (long)(bank + (entry & 0x3FFF)), (long)(bank + (entry & 0x3FFF) + 8));
        bank = (size_t)sfx_bank * 0x4000;
        entry = word(rom, bank + 7);
        auto sfx = LA_SFX.search(rom, (long)(bank + (entry & 0x3FFF)), (long)(bank + (entry & 0x3FFF) + 24));
        if (!track || !sfx) throw Error("the Link's Awakening sound variables were not found");
        music_variable = track.word(rom, 1);
        effect_variables = {{"jingle", sfx.word(rom, 1)}, {"wave", sfx.word(rom, 2)}, {"noise", sfx.word(rom, 3)}};
        Json all = Json::parse(resource("gb_names.json"));
        const Json& names = all["ladx"];
        int number = 0;
        const char* kinds[4][2] = {{"music", ""}, {"jingle", "Jingle"}, {"wave", "Wave effect"}, {"noise", "Noise effect"}};
        for (auto& [kind, label] : kinds) {
            const Json& table = names[kind];
            std::vector<std::pair<int, std::string>> sorted;
            for (auto& k : table.keys()) sorted.push_back({(int)strtol(k.c_str(), nullptr, 10), table[k].str()});
            std::stable_sort(sorted.begin(), sorted.end(), [](auto& x, auto& y) { return x.first < y.first; });
            for (auto& [value, name] : sorted) {
                number++;
                bool is_music = std::string(kind) == "music";
                auto song = make_song(is_music ? fmt("%02X ", value) + name : std::string(label) + fmt(" %02X ", value) + name,
                                      number, is_music ? "song" : "sfx", -1, -1, {}, value);
                song->effect = is_music ? "" : kind;
                GbSong* added = add_song(std::move(song));
                added->tracks = 4;
            }
        }
        int count = 0;
        for (auto& s2 : songs) count += static_cast<GbSong&>(*s2).kind == "song";
        log.push_back(fmt("%d songs and %d sound effects; The Legend of Zelda: Link's Awakening sound engine (the game's "
                          "own code, emulated), names from the zladx disassembly",
                          count, (int)songs.size() - count));
        mono_game = true;
    }

    Lines describe(const Song& song) override {
        auto& s = static_cast<const GbSong&>(song);
        Lines lines{s.name, ""};
        if (s.kind == "song")
            lines.push_back(fmt("Music track %d (0x%02X), asked for by writing it to 0x%04X (wMusicTrackToPlay)", s.sound_id,
                                s.sound_id, music_variable));
        else
            lines.push_back(title_case(s.effect) + fmt(" effect %d (0x%02X), asked for through 0x%04X", s.sound_id,
                                                       s.sound_id, effect_variables.at(s.effect)));
        lines.push_back("");
        lines.push_back(title + fmt(": PlayAudioStep at 0x%04X runs every frame: the effects in bank 0x%02X, the music in "
                                    "banks 0x%02X and 0x%02X. The game's own sound code, run on an emulated Game Boy "
                                    "CPU; names from the zladx disassembly.",
                                    step, sfx_bank, music_banks[0], music_banks[1]));
        return lines;
    }
};

// ------------------------------------------------------------------ Nintendo's early sound driver

// Tetris and other early Nintendo Game Boy games keep their sound code at fixed entries: 0x7FF0
// jumps to the routine run every frame, 0x7FF3 to the one that silences everything. A sound is
// asked for by writing its number to one of four bytes the frame routine reads and then clears
// (an effect on the first pulse channel, the music, an effect on the wave channel, the noise).
class NintendoRom : public GbSet {
public:
    int update = 0, init = 0, page = 0;
    int variables[4] = {};   // effect (pulse), music, effect (wave), effect (noise)
    int limits[4] = {0x3F, 0x3F, 0x3F, 0x3F};   // the highest number each one's table has

    NintendoRom(const std::string& p, const Bytes& data, const Progress& progress) {
        path = p;
        rom = data;
        title = ascii_title(rom);
        engine = "nint";
        if (rom.size() < 0x8000 || rom[0x7FF0] != 0xC3 || rom[0x7FF3] != 0xC3)
            throw Error("no Nintendo sound entries at 0x7FF0");
        update = word(rom, 0x7FF1);
        init = word(rom, 0x7FF4);
        if (update < 0x150 || update >= 0x8000 || init < 0x150 || init >= 0x8000) throw Error("no Nintendo sound entries");
        // xor a; ld [w1],a; ld [w2],a; ld [w3],a; ld [w4],a: where the frame routine clears the requests
        bool found = false;
        for (int at = update; at < update + 0x100 && at + 13 <= 0x8000 && !found; at++) {
            if (rom[at] != 0xAF) continue;
            bool ok = true;
            int got[4];
            for (int k = 0; k < 4; k++) {
                if (rom[at + 1 + 3 * k] != 0xEA) { ok = false; break; }
                got[k] = word(rom, at + 2 + 3 * k);
                if (got[k] < 0xC000 || got[k] >= 0xE000) ok = false;
            }
            if (!ok) continue;
            std::sort(got, got + 4);
            for (int k = 0; k < 4; k++) variables[k] = got[k];
            found = true;
        }
        if (!found) throw Error("the sound requests of this Game Boy game were not found");
        page = variables[0] & 0xFF00;
        find_limits();
        const char* labels[4] = {"Effect", "Music", "Wave effect", "Noise effect"};
        const char* kinds[4] = {"sfx", "song", "sfx", "sfx"};
        auto values = find_sounds(progress);
        int number = 0;
        for (int order : {1, 0, 2, 3}) {
            for (int v : values[order]) {
                number++;
                std::string name = order == 1 ? fmt("Music %02X", v) : fmt("%s %02X", labels[order], v);
                // Tetris: named after the Zophar GBS set's playlist, each song matched to its track by sound
                static const std::map<int, const char*> TETRIS = {
                    {0x01, "High Score"}, {0x02, "Stage Clear"}, {0x03, "Title"}, {0x04, "Game Over"},
                    {0x05, "A-Type Music (Korobeiniki)"}, {0x06, "B-Type Music"}, {0x07, "C-Type Music"},
                    {0x08, "2 Player Mode - Danger!"}, {0x09, "2 Player Mode - Round Over"},
                    {0x0A, "B-Type Ending - Level 9 High 0"}, {0x0B, "B-Type Ending - Level 9 High 1"},
                    {0x0C, "B-Type Ending - Level 9 High 2"}, {0x0D, "B-Type Ending - Level 9 High 3"},
                    {0x0E, "Unknown Jingle 2"}, {0x0F, "B-Type Ending - Level 9 High 4 and 5"},
                    {0x10, "B-Type Ending - High 5, part 2 (100,000 points)"}, {0x11, "2 Player Mode - Game Over"}};
                if (order == 1 && title == "TETRIS" && TETRIS.count(v)) name += std::string(" ") + TETRIS.at(v);
                auto s = make_song(name, number, kinds[order], -1, -1, {}, v, order);
                GbSong* added = add_song(std::move(s));
                added->tracks = 4;
            }
        }
        log.push_back(fmt("%d songs and %d sound effects; Nintendo's early Game Boy sound driver (the game's own code, "
                          "emulated: 0x%04X every frame)",
                          (int)values[1].size(), number - (int)values[1].size(), update));
        mono_game = false;
    }

    // The code that takes a request loads its table (ld hl,table) and calls the routine that
    // jumps through it; the tables lie one after another, so each ends where the next begins
    // (the last one where the frame routine starts). Numbers past a table's end would read code
    // as sounds.
    void find_limits() {
        std::vector<int> bases[4];
        std::set<int> bounds = {update, init};
        for (int k = 0; k < 4; k++) {
            u8 lo = u8(variables[k] & 0xFF), hi = u8(variables[k] >> 8);
            for (int at = 0x150; at + 3 <= 0x8000; at++) {
                if ((rom[at] != 0x11 && rom[at] != 0x21 && rom[at] != 0xFA) || rom[at + 1] != lo || rom[at + 2] != hi) continue;
                for (int t = at + 3; t < at + 24 && t + 6 <= 0x8000; t++) {
                    if (rom[t] != 0x21) continue;
                    int base = word(rom, t + 1);
                    bool called = false;
                    for (int c = t + 3; c < t + 7; c++) called |= rom[c] == 0xCD;
                    if (!called || base < 0x150 || base >= 0x8000) continue;
                    bases[k].push_back(base);
                    bounds.insert(base);
                    break;
                }
            }
        }
        for (int k = 0; k < 4; k++) {
            if (bases[k].empty()) continue;
            int base = *std::min_element(bases[k].begin(), bases[k].end());
            auto next = bounds.upper_bound(base);
            if (next == bounds.end()) continue;
            int entries = (*next - base) / 2;
            if (entries >= 1 && entries < 0x40) limits[k] = entries;
        }
    }

    // Every value of each request that makes the driver play something different (cached).
    std::vector<std::vector<int>> find_sounds(const Progress& progress) {
        std::string key = "gb-nintendo-sounds-2-" + sha1_hex(rom.data(), rom.size());
        std::vector<std::vector<int>> out(4);
        Json cached = cache_get(key);
        if (cached.is_array() && cached.size() == 4) {
            for (int k = 0; k < 4; k++)
                for (auto& v : cached[(size_t)k].items()) out[k].push_back((int)v.integer());
            return out;
        }
        if (progress) progress("Looking for this game's music and sound effects...");
        for (int k = 0; k < 4; k++) {
            std::set<u64> seen;
            for (int value = 1; value <= limits[k]; value++) {
                u64 shape = 0;
                if (!probe(k, value, shape) || !shape || seen.count(shape)) continue;
                seen.insert(shape);
                out[k].push_back(value);
            }
        }
        Json list = Json::array();
        for (auto& values : out) {
            Json one = Json::array();
            for (int v : values) one.push(v);
            list.push(one);
        }
        cache_put(key, list);
        return out;
    }

    // Runs the request for 3 seconds: false if the code went astray; `shape` hashes the notes it
    // started (0: none).
    bool probe(int which, int value, u64& shape) {
        Machine m(rom, "");
        m.sp = 0xCFFF;
        m.write(0xFF26, 0x80, 0);
        if (!m.call(init, -1, -1, -1, -1, 200000)) return false;
        m.mem[variables[which]] = u8(value);
        u64 h = 1469598103934665603ULL;
        int notes = 0;
        for (int frame = 0; frame < 180; frame++) {
            m.sp = 0xCFFF;
            if (!m.call(update, -1, -1, -1, -1, 200000)) return false;
            for (auto& e : m.events) {
                bool trigger = (e.address == 0xFF14 || e.address == 0xFF19 || e.address == 0xFF1E || e.address == 0xFF23) &&
                               (e.value & 0x80);
                if (!trigger && e.address != 0xFF13 && e.address != 0xFF18 && e.address != 0xFF1D) continue;
                if (trigger) notes++;
                for (u64 x : {(u64)frame, (u64)e.address, (u64)e.value}) {
                    h ^= x;
                    h *= 1099511628211ULL;
                }
            }
            m.events.clear();
        }
        shape = notes ? h : 0;
        return true;
    }

    Lines describe(const Song& song) override {
        auto& s = static_cast<const GbSong&>(song);
        const char* what[4] = {"An effect on the first pulse channel", "Music", "An effect on the wave channel",
                               "An effect on the noise channel"};
        return {s.name, "",
                fmt("%s, number %d (0x%02X), asked for by writing it to 0x%04X", what[s.index], s.sound_id, s.sound_id,
                    variables[s.index]),
                "",
                title + fmt(": the sound code at 0x%04X runs every frame (reached through 0x7FF0; 0x7FF3 silences "
                            "everything). The game's own code, run on an emulated Game Boy CPU; the sounds were found by "
                            "trying every number.",
                            update)};
    }
};

// ------------------------------------------------------------------ GBS

std::string latin1_cstr(const Bytes& d, size_t a, size_t b) {
    size_t e = a;
    while (e < b && e < d.size() && d[e]) e++;
    return latin1_to_utf8(d.data() + a, e - a);
}

class GbsFile : public GbSet {
public:
    int count, first, load, init, play, stack, tma, tac;
    std::string author, copyright;
    double rate;

    explicit GbsFile(const std::string& p) {
        path = p;
        Bytes data = read_file(p);
        if (data.size() < 0x70 || memcmp(data.data(), "GBS", 3)) throw Error("this is not a GBS file");
        count = data[4];
        first = data[5];
        load = le16(&data[6]);
        init = le16(&data[8]);
        play = le16(&data[10]);
        stack = le16(&data[12]);
        tma = data[14];
        tac = data[15];
        title = latin1_cstr(data, 0x10, 0x30);
        author = latin1_cstr(data, 0x30, 0x50);
        copyright = latin1_cstr(data, 0x50, 0x70);
        Bytes image(load, 0);
        image.insert(image.end(), data.begin() + 0x70, data.end());
        for (int n = 0; n < 0x40; n += 8)
            if (load > n + 3) {
                image[n] = 0xC3;
                image[n + 1] = (load + n) & 0xFF;
                image[n + 2] = u8((load + n) >> 8);
            }
        rom = image;
        engine = "gbs";
        auto list = playlist();
        for (int track = 0; track < count; track++) {
            auto it = list.find(track);
            auto s = make_song(it != list.end() ? it->second.first : fmt("Track %03d", track + 1), track + 1, "gbs", -1, -1,
                               {}, -1, track);
            s->length = it != list.end() ? it->second.second : 0;
            add_song(std::move(s));
        }
        if (tac & 4) {
            static const int clocks[4] = {4096, 262144, 65536, 16384};
            double clock = clocks[tac & 3] * (tac & 0x80 ? 2 : 1);
            rate = clock / (256 - tma);
        } else {
            rate = (double)CPU_HZ / FRAME_CYCLES;
        }
        log.push_back(title + fmt(" - %d tracks (%.2f Hz play rate)", count, rate) +
                      (list.empty() ? "" : fmt(", names from %zu playlist entries", list.size())));
    }

    std::map<int, std::pair<std::string, double>> playlist() {
        std::map<int, std::pair<std::string, double>> out;
        std::string folder = path_parent(path);
        for (auto& file : list_dir(folder)) {
            if (path_ext(file) != ".m3u") continue;
            std::string text;
            try {
                text = read_text(path_join(folder, file));
            } catch (...) {
                continue;
            }
            size_t at = 0;
            while (at < text.size()) {
                size_t nl = text.find_first_of("\r\n", at);
                std::string line = text.substr(at, nl == std::string::npos ? std::string::npos : nl - at);
                at = nl == std::string::npos ? text.size() : nl + 1;
                size_t tag = line.find("::GBS,");
                if (tag == std::string::npos || starts_with(line, "#")) continue;
                std::string name = line.substr(0, tag), rest = line.substr(tag + 6);
                if (lower(path_name(name)) != lower(path_name(path))) continue;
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
                std::string number = trim(fields[0]);
                char* end = nullptr;
                long track = strtol(number.c_str(), &end, 10);
                if (number.empty() || *end) continue;
                std::string title_text;
                if (fields.size() > 1 && !fields[1].empty()) {
                    size_t dash = fields[1].find(" - ");
                    title_text = trim(fields[1].substr(0, dash));
                }
                double length = 0;
                if (fields.size() > 2 && !fields[2].empty()) {
                    std::vector<std::string> parts;
                    std::string part;
                    for (char c : fields[2] + ":") {
                        if (c == ':') {
                            if (!part.empty()) parts.push_back(part);
                            part.clear();
                        } else {
                            part += c;
                        }
                    }
                    bool ok = true;
                    double mult = 1;
                    for (size_t i = parts.size(); i-- > 0;) {
                        std::string t = trim(parts[i]);
                        char* e = nullptr;
                        double v = strtod(t.c_str(), &e);
                        if (t.empty() || *e) ok = false;
                        length += v * mult;
                        mult *= 60;
                    }
                    if (!ok) length = 0;
                }
                out[(int)track] = {title_text.empty() ? fmt("Track %03d", (int)track + 1) : title_text, length};
            }
        }
        return out;
    }

    Lines describe(const Song& song) override {
        auto& s = static_cast<const GbSong&>(song);
        Lines lines{s.name, "", fmt("Track %d of %d in ", s.index + 1, count) + path_name(path)};
        if (s.length) lines.push_back(fmt("Length from the playlist: %d:%02d", (int)s.length / 60, (int)s.length % 60));
        lines.insert(lines.end(), {"", title, author, copyright,
                                   fmt("Load %04X, init %04X, play %04X, stack %04X; play rate %.2f Hz", load, init, play,
                                       stack, rate),
                                   "Played by running the file's sound code on an emulated Game Boy CPU."});
        return lines;
    }
};

// ------------------------------------------------------------------ renderer

// For engines whose loop command is not known: the engine's variables coming back to an earlier
// state means the song repeats. Bytes that change on almost every one of the first frames are
// free-running counters and are left out.
struct LoopWatch {
    static const int LEARN = 120;
    int frames = 0;
    std::vector<std::vector<u8>> learning;
    std::vector<bool> mask;
    bool learned = false;
    std::unordered_map<u64, int> seen;
    u64 last = 0;
    bool has_last = false;
    int period = 0;
};

class GbRenderer : public Renderer {
public:
    GbRenderer(GbSet& data, const GbSong& song, const Options& options)
        : data_(data), song_(song), options_(options), apu_(48000, options.hq),
          machine_(data.rom, data.engine == "gbs" ? "gbs" : "") {
        hq = options.hq;
        rate = 48000;
        auto& modes = data.channel_modes;
        native_channels = std::find(modes.begin(), modes.end(), options.channels) != modes.end();
        Machine& m = machine_;
        if (native_channels) {
            auto [mask, value] = channel_option(data.engine == "gen2" ? "gen2" : "gen1", options.channels);
            m.mem[data.options] = u8((m.mem[data.options] & ~mask) | value);
        }
        frame_cycles_ = data.engine != "gbs" ? FRAME_CYCLES : CPU_HZ / static_cast<GbsFile&>(data).rate;
        m.cycles = 0;
        m.write(0xFF26, 0x80, 0);
        m.write(0xFF25, 0xF3, 0);
        m.write(0xFF24, 0x77, 0);
        if (data.engine == "gen2") {
            auto& r = static_cast<GbRom&>(data);
            call(r.functions["init"], r.audio_bank);
        } else if (data.engine == "gen1") {
            auto& r = static_cast<GbRom&>(data);
            enter(r.audio_banks[0]);
            m.write(r.ram["audio_bank"], r.audio_banks[0]);
            m.write(r.ram["saved_bank"], r.audio_banks[0]);
            call(r.functions["play_sound"], -1, -1, 0xFF);
        } else if (data.engine == "ladx") {
            m.sp = 0xDFF0;
            call(0x4000, static_cast<LaRom&>(data).sfx_bank);
        } else if (data.engine == "nint") {
            m.sp = 0xCFFF;
            call(static_cast<NintendoRom&>(data).init);
        }
        if (data.engine == "ladx" || (data.engine == "nint" && song.kind == "song")) loop_ = std::make_unique<LoopWatch>();
        play();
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
        bool audible = frames && heard >= 0.002;
        // a channel turned off still counts as sound: the song is not over while it plays
        for (int i = 0; i < 4 && !audible; i++) {
            auto& c = apu_.ch[i];
            if ((apu_.mute >> i & 1) && c.on && c.dac && (c.volume || i == 2)) audible = true;
        }
        quiet_ = sounding(audible) ? 0.0 : quiet_ + seconds;
        const std::string& k = song_.kind;
        double hold = k == "sfx" || k == "cry" || k == "pcm" ? 0.5 : 2.0;
        if (quiet_ >= hold && elapsed_ > 0.3) {
            done_ = true;
            return false;
        }
        return true;
    }

private:
    GbSet& data_;
    const GbSong& song_;
    Options options_;
    Apu apu_;
    Machine machine_;
    double frame_cycles_;
    double time_ = 0;
    std::vector<Event> pending_;
    long long busy_until_ = 0;
    std::unique_ptr<LoopWatch> loop_;
    int loop_count_ = 0, next_loop_ = 0;
    bool has_target_ = false;
    std::pair<int, int> target_;
    bool done_ = false;
    double elapsed_ = 0, quiet_ = 0, fade_at_ = -1;

    void enter(int bank) {
        machine_.select_bank(bank);
        if (data_.bank_variable >= 0) machine_.mem[data_.bank_variable] = u8(bank);
    }

    void call(int address, int bank = -1, int watch = -1, int a = -1, int de = -1, int hl = -1, int bc = -1,
              long long limit = 2000000) {
        if (bank >= 0) enter(bank);
        bool ok = machine_.call(address, a, de, hl, bc, limit, watch, [this](Machine& m) { on_read(m); });
        if (!ok)
            throw Error(fmt("the game's sound code did not return from %04X (stopped at %04X)", address, machine_.pc));
    }

    void on_read(Machine& m) {
        if (has_target_ && target_ == std::make_pair(m.rom_bank, m.d << 8 | m.e)) loop_count_++;
    }

    void play() {
        Machine& m = machine_;
        m.cycles = std::max(m.cycles, (long long)time_);
        const GbSong& s = song_;
        if (data_.engine == "gbs") {
            auto& g = static_cast<GbsFile&>(data_);
            m.sp = g.stack;
            m.mem[0xFF06] = u8(g.tma);
            m.mem[0xFF07] = u8(g.tac);
            call(g.init, -1, -1, s.index);
        } else if (data_.engine == "ladx") {
            auto& la = static_cast<LaRom&>(data_);
            int variable = s.kind == "song" ? la.music_variable : la.effect_variables.at(s.effect);
            m.mem[variable] = u8(s.sound_id);
        } else if (data_.engine == "nint") {
            m.mem[static_cast<NintendoRom&>(data_).variables[s.index]] = u8(s.sound_id);
        } else if (data_.engine == "gen2") {
            auto& r = static_cast<GbRom&>(data_);
            if (s.kind == "song") call(r.functions["play_music"], r.audio_bank, -1, -1, s.sound_id);
            else if (s.kind == "sfx") call(r.functions["play_sfx"], -1, -1, -1, s.sound_id);
            else call(r.functions["play_cry"], -1, -1, -1, s.index);
        } else {
            auto& r = static_cast<GbRom&>(data_);
            int bank = s.rom_bank;
            if (s.kind == "song") {
                call(r.functions["play_music"], -1, -1, s.sound_id, -1, -1, bank);
            } else if (s.kind == "sfx") {
                m.write(r.ram["audio_bank"], bank);
                m.write(r.ram["saved_bank"], bank);
                call(r.functions["play_sound"], -1, -1, s.sound_id);
            } else if (s.kind == "cry") {
                m.write(r.ram["audio_bank"], bank);
                m.write(r.ram["saved_bank"], bank);
                call(r.functions["get_cry"], -1, -1, s.index);
                call(r.functions["play_sound"], -1, -1, m.a);
            } else {
                play_pcm(r);
            }
        }
        // The loop that is counted: the one jumping back furthest.
        std::pair<int, int> best{-1, -1};
        for (auto& p : s.loop_points())
            if (p) best = std::max(best, std::make_pair(p->first - p->second, p->first));
        if (best.first >= 0 || best.second >= 0) {
            has_target_ = true;
            target_ = {s.rom_bank, best.second};
        }
    }

    // What PlayPikachuSoundClip does around PlayPikachuPCM: a wave of all-high samples at the
    // highest pitch, whose level the PCM loop then switches between 100 % and off.
    void play_pcm(GbRom& r) {
        Machine& m = machine_;
        m.write(0xFF26, 0x80);
        m.write(0xFF24, 0x77);
        m.write(0xFF1A, 0x00);
        for (int a = 0xFF30; a < 0xFF40; a++) m.write(a, 0xFF);
        m.write(0xFF1A, 0x80);
        m.write(0xFF25, m.mem[0xFF25] | 0x44);
        m.write(0xFF1B, 0xFF);
        m.write(0xFF1C, 0x20);
        m.write(0xFF1D, 0xFF);
        m.write(0xFF1E, 0x87);
        call(r.functions["play_pcm"], -1, -1, -1, -1, song_.header, song_.rom_bank << 8, (long long)CPU_HZ * 30);
        m.write(0xFF1A, 0x00);
        m.write(0xFF25, m.mem[0xFF25] & 0xBB);
        busy_until_ = m.cycles;
    }

    void update() {
        Machine& m = machine_;
        if (data_.engine == "gbs") {
            call(static_cast<GbsFile&>(data_).play);
        } else if (data_.engine == "ladx") {
            m.sp = 0xDFF0;
            call(static_cast<LaRom&>(data_).step);
            see(m.mem + 0xD300);
        } else if (data_.engine == "nint") {
            auto& n = static_cast<NintendoRom&>(data_);
            m.sp = 0xCFFF;
            call(n.update);
            if (loop_) see(m.mem + n.page);
        } else if (data_.engine == "gen2") {
            auto& r = static_cast<GbRom&>(data_);
            call(r.functions["update"], r.audio_bank, r.watches[-1]);
        } else {
            auto& r = static_cast<GbRom&>(data_);
            int bank = m.mem[r.ram["audio_bank"]];
            if (!r.updates.count(bank)) bank = r.updates.begin()->first;
            int watch = r.watches.count(-1) ? r.watches[-1] : r.watches.count(bank) ? r.watches[bank] : -1;
            call(r.updates[bank], bank, watch);
        }
    }

    void frame(std::vector<double>& out) {
        Machine& m = machine_;
        if (busy_until_ <= time_) {
            m.cycles = std::max(m.cycles, (long long)time_);
            update();
        }
        apu_.mute = mute;
        time_ += frame_cycles_ / std::max(0.05, (double)tempo);   // the sound code runs more or less often
        long long until = (long long)time_;
        std::vector<Event> events = pending_;
        events.insert(events.end(), m.events.begin(), m.events.end());
        m.events.clear();
        pending_.clear();
        std::vector<Event> now;
        for (auto& e : events) (e.cycle >= until ? pending_ : now).push_back(e);
        apu_.run(now, until, out);
    }

    bool engine_active() {
        const u8* mem = machine_.mem;
        if (data_.engine == "gen1") {
            int ids = static_cast<GbRom&>(data_).ram["sound_ids"];
            for (int i = 0; i < 8; i++)
                if (mem[ids + i]) return true;
            return false;
        }
        if (data_.engine == "gen2") {
            auto& flags = static_cast<GbRom&>(data_).channel_flags;
            if (!flags) return false;
            for (int i = 0; i < 8; i++)
                if (mem[flags->first + flags->second * i] & 1) return true;
        }
        return false;
    }

    bool sounding(bool audible) {
        if (!pending_.empty() || busy_until_ > time_) return true;
        if ((song_.kind == "sfx" || song_.kind == "cry") && engine_active()) return true;
        if (!audible) return false;
        for (int i = 0; i < 4; i++) {
            auto& c = apu_.ch[i];
            if (c.on && c.dac && (c.volume || i == 2)) return true;
        }
        return false;
    }

    // ---- Link's Awakening's loop watch
    void see(const u8* state) {
        LoopWatch& w = *loop_;
        w.frames++;
        if (!w.learned) {
            w.learning.emplace_back(state, state + 0x100);
            if ((int)w.learning.size() >= LoopWatch::LEARN) {
                w.mask.assign(0x100, true);
                size_t steps = w.learning.size() - 1;
                for (int i = 0; i < 0x100; i++) {
                    int changes = 0;
                    for (size_t k = 1; k < w.learning.size(); k++) changes += w.learning[k][i] != w.learning[k - 1][i];
                    w.mask[i] = !((double)changes / (double)steps >= 0.95);
                }
                w.learned = true;
                for (size_t i = 0; i < w.learning.size(); i++) note(w.learning[i].data(), (int)i + 1);
                w.learning.clear();
            }
            return;
        }
        note(state, w.frames);
        if (w.period && w.frames >= next_loop_) {
            loop_count_++;
            next_loop_ += w.period;
        }
    }

    void note(const u8* state, int n) {
        LoopWatch& w = *loop_;
        u64 h = 1469598103934665603ULL;
        for (int i = 0; i < 0x100; i++)
            if (w.mask[i]) {
                h ^= state[i];
                h *= 1099511628211ULL;
            }
        if (w.has_last && h == w.last) return;
        w.last = h;
        w.has_last = true;
        auto it = w.seen.find(h);
        if (it == w.seen.end()) {
            w.seen[h] = n;
        } else if (!w.period && n - it->second >= 60) {
            w.period = n - it->second;
            loop_count_ = 1;
            next_loop_ = n + w.period;
        }
    }
};

std::unique_ptr<Renderer> GbSet::render(const Song& song, const Options& options) {
    return std::make_unique<GbRenderer>(*this, static_cast<const GbSong&>(song), options);
}

}  // namespace

std::unique_ptr<SoundSet> open_gb(const std::string& path, const Progress& progress) {
    Bytes head = read_file_part(path, 0, 4);
    if (head.size() >= 3 && !memcmp(head.data(), "GBS", 3)) return std::make_unique<GbsFile>(path);
    Bytes rom = read_file(path);
    try {
        return std::make_unique<GbRom>(path, rom);
    } catch (const Error& pokemon) {
        try {
            return std::make_unique<LaRom>(path, rom);
        } catch (const Error&) {
            try {
                return std::make_unique<NintendoRom>(path, rom, progress);
            } catch (const Error&) {
                throw pokemon;
            }
        }
    }
}

}  // namespace gb
