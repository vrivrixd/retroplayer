// SNES games with Capcom's driver (Street Fighter II, Mega Man X, Final Fight): the driver and
// its song table found in the ROM by their code patterns.
#include <algorithm>
#include <map>
#include <set>

#include "snes.h"

namespace snes {

static const int MEMORY = 0x10000;
static const int MAX_ENTRIES = 512;
static const int MAX_PACKS = 8;
static const int VOICES = 8;
static const int END_OF_TRACK = 0x17;
static const char* UPLOAD = "0a 65 00 aa bf ?? ?? ?? 29 ff 7f a8 a9 00 80 85 10 e2 20 bf ?? ?? ??";
static const int UPLOAD_LENGTH = 23;
static const char* PLAY = "e2 30 aa a5 ?? d0 ?? bd ?? ?? f0 ?? cf ?? ?? ?? f0 ?? 8f ?? ?? ?? da a0 f9 20 ?? ?? 68 8f ?? ?? ?? a0 fa 4c";
static const char* PLAY_FROM_LIST = "e2 30 a8 b9 ?? ?? a8 b9 ?? ?? f0 ?? 48 20 ?? ?? 68 8f ?? ?? ?? a0 fa 4c";
static const char* INSTRUMENTS = "8d 06 cf da ?? 60 98 ?? ?? 98 ?? ??";

static const std::map<int, const char*> STREET_FIGHTER_TITLES = {
    {0x10, "Capcom Logo"},     {0x12, "Ryu's Stage"},     {0x13, "E. Honda's Stage"}, {0x14, "Blanka's Stage"},
    {0x15, "Ken's Stage"},     {0x16, "Guile's Stage"},   {0x17, "Chun-Li's Stage"},  {0x18, "Zangief's Stage"},
    {0x19, "Dhalsim's Stage"}, {0x1A, "Balrog's Stage"},  {0x1B, "Vega's Stage"},     {0x1C, "Sagat's Stage"},
    {0x1D, "M. Bison's Stage"}, {0x2C, "Bonus Stage"}};

static int word(const Bytes& d, size_t at) { return at16(d, at); }

std::string mapping(const Bytes& rom) {
    std::string best = "lorom";
    int best_score = -1;
    struct K { const char* kind; size_t at; int nibble; };
    for (K k : {K{"lorom", 0x7FC0, 0}, K{"hirom", 0xFFC0, 1}}) {
        if (k.at + 0x40 > rom.size()) continue;
        const u8* f = rom.data() + k.at;
        int score = 0;
        if (((f[0x1C] | f[0x1D] << 8) ^ (f[0x1E] | f[0x1F] << 8)) == 0xFFFF) score += 4;
        int mode = f[0x15];
        score += (mode & 0xE0) == 0x20 ? 2 : 0;
        score += (mode & 0x0F) == k.nibble || (k.nibble == 0 && ((mode & 0x0F) == 2 || (mode & 0x0F) == 3)) ? 2 : 0;
        score += 0x07 <= f[0x17] && f[0x17] <= 0x0D ? 1 : 0;
        score += (f[0x3C] | f[0x3D] << 8) >= 0x8000 ? 2 : 0;
        bool text = true;
        for (int i = 0; i < 21; i++) text &= (0x20 <= f[i] && f[i] <= 0x7E) || (0xA1 <= f[i] && f[i] <= 0xDF);
        score += text ? 1 : 0;
        if (score > best_score) {
            best = k.kind;
            best_score = score;
        }
    }
    return best;
}

long snes_offset(const Bytes& rom, const std::string& kind, u32 address) {
    u32 bank = (address >> 16) & 0xFF, low = address & 0xFFFF;
    long offset;
    if (kind == "lorom") {
        if (low < 0x8000 || (bank & 0x7F) >= 0x7E) return -1;
        offset = long(((bank & 0x7F) << 15) | (low & 0x7FFF));
    } else {
        if ((bank & 0x7F) >= 0x7E || ((bank & 0x40) == 0 && low < 0x8000)) return -1;
        offset = long(((bank & 0x3F) << 16) | low);
    }
    return offset < (long)rom.size() ? offset : -1;
}

namespace {

struct Engine {
    std::string build;
    int header, effect_count, directory, instruments;
};

std::optional<Engine> find_engine(const Bytes& ram) {
    long instruments = find_pattern(ram, INSTRUMENTS);
    if (instruments < 0) return std::nullopt;
    long effects = find_pattern(ram, "1c 5d f5 ?? ?? c4 ?? f5 ?? ?? c4 ?? 04 ?? f0");
    int lst;
    if (effects >= 0) {
        lst = std::min(word(ram, effects + 3), word(ram, effects + 8));
    } else {
        long later = find_pattern(ram, "8f ?? a2 8f ?? a3 1c 90 02 ab a3 fd f7 a2");
        if (later < 0) return std::nullopt;
        lst = ram[later + 1] | ram[later + 4] << 8;
    }
    long chip = find_pattern(ram, "8d ?? f6 ?? ?? c5 f2 00 f6 ?? ?? c5 f3 00 fe f2");
    int count, registers, values;
    if (chip >= 0) {
        count = ram[chip + 1];
        registers = word(ram, chip + 3) + 1;
        values = word(ram, chip + 9) + 1;
    } else {
        long older = find_pattern(ram, "f5 ?? ?? fd f5 ?? ?? 3f ?? ?? 3d c8 ?? d0 f1");
        if (older < 0) return std::nullopt;
        count = ram[older + 12];
        registers = word(ram, older + 1);
        values = word(ram, older + 5);
    }
    int directory = -1;
    for (int i = 0; i < count; i++)
        if (registers + i < (int)ram.size() && values + i < (int)ram.size() && ram[registers + i] == 0x5D)
            directory = ram[values + i] << 8;
    if (directory < 0 || lst < 2) return std::nullopt;
    int table = ram[instruments + 7] | ram[instruments + 10] << 8;
    long music = find_pattern(ram, "8f ?? a1 8f ?? a0 3f ?? ?? 8d 00 dd");
    if (music < 0) return Engine{"old", -1, lst - 2, directory, table};
    int header = (((ram[music + 1] << 8) | ram[music + 4]) + 1) & 0xFFFF;
    bool longer = find_pattern(ram, "8d 0a cf 64 ?? f0") >= 0;
    return Engine{longer ? "megamanx" : "streetfighter", header, lst - 2, directory, table};
}

int track_count(const Bytes& ram, const Engine& engine, int header) {
    int lowest = engine.build == "old" ? engine.effect_count : header;
    int tracks = 0;
    for (int i = 0; i < VOICES; i++) {
        if (header + 2 * i + 1 >= (int)ram.size()) break;
        int start = (ram[header + 2 * i] << 8) | ram[header + 2 * i + 1];
        if (lowest <= start && start < (int)ram.size() && ram[start] != END_OF_TRACK) tracks++;
    }
    return tracks;
}

struct CSong {
    std::vector<Transfer> loads;
    int header, entry;
    std::string title;
    int tracks;
};

struct CapcomGame {
    Bytes base;
    Engine engine;
    Transfer driver;
    std::vector<CSong> songs;
    Lines facts;
    long table = -1;
    Bytes memory(const Bytes& rom, const CSong& song) const {
        Bytes ram(base);
        for (auto& load : song.loads) load.apply(ram, rom);
        return ram;
    }
};

std::map<int, std::vector<int>> find_packs_simple(const Bytes& rom, const std::string& kind,
                                                  const std::vector<int>& song_entries, const std::set<int>& packs) {
    if (packs.empty()) return {};
    long play = find_pattern(rom, PLAY);
    if (play < 0) return {};
    int address = rom[play + 8] | rom[play + 9] << 8;
    bool have = false;
    std::map<int, std::vector<int>> found;
    int top = *std::max_element(song_entries.begin(), song_entries.end());
    for (int bank = 0; bank < 0x80; bank++) {
        long start = snes_offset(rom, kind, (bank << 16) | address);
        if (start < 0 || start + top >= (long)rom.size()) continue;
        std::vector<int> values;
        for (int e : song_entries) values.push_back(rom[start + e]);
        bool all = true, any = false;
        for (int v : values) {
            all &= v == 0 || packs.count(v);
            any |= v != 0;
        }
        if (all && any) {
            if (have) return {};
            have = true;
            found.clear();
            for (size_t i = 0; i < values.size(); i++)
                if (values[i]) found[song_entries[i]] = {values[i]};
        }
    }
    return found;
}

bool find_pack_lists(const Bytes& rom, const std::string& kind, const std::vector<int>& song_entries,
                     const std::set<int>& packs, std::map<int, std::vector<int>>& out) {
    if (packs.empty()) return false;
    long play = find_pattern(rom, PLAY_FROM_LIST);
    if (play < 0) return false;
    int address = rom[play + 8] | rom[play + 9] << 8;
    bool have = false;
    std::map<int, std::vector<int>> found;
    for (int bank = 0; bank < 0x80; bank++) {
        long start = snes_offset(rom, kind, (bank << 16) | address);
        if (start < 0) continue;
        int count = rom[start];
        std::map<int, std::vector<int>> lists;
        bool fits = count > 0 && start + count + 0x100 + MAX_PACKS < (long)rom.size();
        for (int i = 0; i < count && fits; i++) {
            long lst = start + rom[start + i];
            int song = rom[lst];
            std::vector<int> needed;
            long at = lst + 1;
            while (rom[at] != 0xFF && fits) {
                fits = packs.count(rom[at]) && needed.size() < (size_t)MAX_PACKS;
                needed.push_back(rom[at]);
                at++;
            }
            fits = fits && rom[start + i] >= count &&
                   std::find(song_entries.begin(), song_entries.end(), song) != song_entries.end();
            lists[song] = needed;
        }
        bool all_empty = true;
        for (auto& [k, v] : lists) all_empty &= v.empty();
        if (!fits || all_empty) continue;
        if (have) {
            out.clear();
            return true;
        }
        have = true;
        found = lists;
    }
    if (!have) return false;
    out = found;
    return true;
}

std::optional<CapcomGame> from_table(const Bytes& rom, const std::string& kind, u32 address, bool bank_is_added,
                                     const std::string& title) {
    long table = snes_offset(rom, kind, address);
    if (table < 0) return std::nullopt;
    std::vector<std::optional<Transfer>> runs;
    long end = (long)rom.size(), entry = table;
    while (entry + 3 <= end && runs.size() < (size_t)MAX_ENTRIES) {
        int w = rom[entry] | rom[entry + 1] << 8;
        int bank = rom[entry + 2];
        long offset = -1;
        if (w || bank) {
            bank = bank_is_added ? int(((address >> 16) + bank) & 0xFF) : bank;
            offset = snes_offset(rom, kind, (u32(bank) << 16) | 0x8000 | (w & 0x7FFF));
        }
        if (offset >= 0 && offset > table) end = std::min(end, offset);
        runs.push_back(offset >= 0 ? read_transfer(rom, offset) : std::nullopt);
        entry += 3;
    }
    CapcomGame game;
    game.base.assign(MEMORY, 0);
    std::optional<Engine> engine;
    int driver_entry = -1;
    for (size_t i = 0; i < runs.size(); i++) {
        if (!runs[i]) continue;
        game.base.assign(MEMORY, 0);
        runs[i]->apply(game.base, rom);
        engine = find_engine(game.base);
        driver_entry = (int)i;
        if (engine) break;
    }
    if (!engine || engine->build == "old") return std::nullopt;
    game.engine = *engine;
    std::vector<int> song_entries;
    std::set<int> packs;
    for (size_t i = 0; i < runs.size(); i++) {
        if ((int)i == driver_entry || !runs[i]) continue;
        auto& run = *runs[i];
        bool shared = false;
        for (auto& b : run.blocks) shared |= b.address == engine->effect_count || b.address == engine->directory;
        if (run.blocks.size() == 1 && run.blocks[0].address == engine->header) song_entries.push_back((int)i);
        else if (shared) run.apply(game.base, rom);
        else packs.insert((int)i);
    }
    if (song_entries.empty()) return std::nullopt;
    std::map<int, std::vector<int>> packs_of;
    if (!find_pack_lists(rom, kind, song_entries, packs, packs_of)) packs_of = find_packs_simple(rom, kind, song_entries, packs);
    bool named = starts_with(upper(title), "STREET FIGHTER");
    for (int e : song_entries) {
        auto& run = *runs[e];
        std::vector<Transfer> load;
        for (int p : packs_of[e])
            if (p < (int)runs.size() && runs[p]) load.push_back(*runs[p]);
        load.push_back(run);
        Bytes ram(game.base);
        for (auto& part : load) part.apply(ram, rom);
        int tracks = track_count(ram, *engine, engine->header);
        if (tracks == 0) continue;
        std::string t;
        if (named && STREET_FIGHTER_TITLES.count(e)) t = STREET_FIGHTER_TITLES.at(e);
        const Json& known = resource_json("snes_names.json")[header_title(rom)]["music"][std::to_string(e)];
        if (t.empty() && known.is_string()) t = known.str();
        game.songs.push_back({load, engine->header, e, t, tracks});
    }
    if (game.songs.empty()) return std::nullopt;
    game.facts = {fmt("Capcom's sound driver (%s)",
                      engine->build == "megamanx" ? "the Mega Man X build" : "the Street Fighter II build"),
                  fmt("a table of %zu sound data entries at ROM 0x%lX: the driver, what every song shares, a song an "
                      "entry, and packs of samples; each song is sent to 0x%04X",
                      runs.size(), table, engine->header)};
    game.driver = *runs[driver_entry];
    game.table = table;
    return game;
}

std::optional<CapcomGame> from_list(const Bytes& rom) {
    long place = find_pattern(rom, INSTRUMENTS);
    if (place < 0) return std::nullopt;
    for (auto& run : find_containing(rom, place)) {
        Bytes ram(MEMORY);
        run.apply(ram, rom);
        auto engine = find_engine(ram);
        if (!engine || engine->build != "old") continue;
        int count = ram[engine->effect_count];
        int lst = engine->effect_count + 2;
        CapcomGame game;
        for (int i = 0; i < count; i++) {
            if (lst + 2 * i + 1 >= MEMORY) break;
            int address = (ram[lst + 2 * i] << 8) | ram[lst + 2 * i + 1];
            if (!address || address + 17 > MEMORY || ram[address] != 0) continue;
            bool inside = false;
            for (auto& b : run.blocks) inside |= b.address <= address && address < b.address + b.length;
            if (!inside) continue;
            int tracks = track_count(ram, *engine, address + 1);
            if (tracks == 0) continue;
            game.songs.push_back({{}, address + 1, i, "", tracks});
        }
        if (!game.songs.empty()) {
            game.facts = {"Capcom's sound driver (the oldest build, as in Final Fight)",
                          fmt("one run of blocks at ROM 0x%zX: the driver, every song, the sound effects and the samples",
                              run.offset)};
            game.base = ram;
            game.engine = *engine;
            game.driver = run;
            return game;
        }
    }
    return std::nullopt;
}

std::optional<CapcomGame> scan(const Bytes& rom, const std::string& title) {
    std::string kind = mapping(rom);
    long upload = find_pattern(rom, UPLOAD);
    if (upload >= 0 && upload + UPLOAD_LENGTH + 5 <= (long)rom.size()) {
        const u8* after = rom.data() + upload + UPLOAD_LENGTH;
        bool plain = after[0] == 0x85 && after[1] == 0x12;
        bool added = after[0] == 0x18 && after[1] == 0x69 && after[3] == 0x85 && after[4] == 0x12;
        if (plain || added) {
            u32 address = rom[upload + 5] | rom[upload + 6] << 8 | rom[upload + 7] << 16;
            return from_table(rom, kind, address, added, title);
        }
    }
    return from_list(rom);
}

const int MUSIC_PORT = 0;
const int MUSIC_COMMAND = 0xFB;
const double PRELUDE_SECONDS = 8.0;

class CapcomRom : public SnesSet {
public:
    CapcomGame game;

    CapcomRom(const std::string& path, const Bytes& data, CapcomGame g, const Progress& progress) : game(std::move(g)) {
        this->path = path;
        rom = data;
        title = snes::title(rom);
        int number = 0;
        for (size_t index = 0; index < game.songs.size(); index++) {
            const CSong& source = game.songs[index];
            number++;
            std::string label = source.title.empty() ? fmt("Song %02zu", index + 1) : source.title;
            auto s = std::make_unique<SnesSong>();
            s->name = source.title.empty() ? label : fmt("%02zu ", index + 1) + label;
            s->number = number;
            s->bank = fmt("%02X", source.entry);
            s->song_id = MUSIC_COMMAND;
            s->game = "Music";
            s->source = (int)index;
            s->port = MUSIC_PORT;
            s->tracks = source.tracks;
            add(std::move(s));
        }
        Bytes image = snes::spc_image(game.memory(rom, game.songs[0]), game.driver.entry);
        auto effects = snes::find_effects(image, {0, 1, 2, 3}, progress, {MUSIC_COMMAND});
        for (auto& [port, value] : effects) {
            number++;
            auto s = std::make_unique<SnesSong>();
            s->name = fmt("Effect port %d - %02X", port, value);
            s->number = number;
            s->kind = "sfx";
            s->song_id = value;
            s->game = "Sound effects";
            s->source = 0;
            s->port = port;
            s->is_music = false;
            s->tracks = 1;
            add(std::move(s));
        }
        log.push_back(fmt("%s: %zu songs and %zu sound effects - Capcom's sound driver, found in the ROM, "
                          "run on the emulated sound chip",
                          title.c_str(), game.songs.size(), effects.size()));
    }

    Bytes spc_image(const SnesSong& song) override {
        return snes::spc_image(game.memory(rom, game.songs[song.source]), game.driver.entry);
    }

    // The game plays its first song (the jingle it starts with) before any other, and the echo
    // that jingle sets is never undone: play it unheard first, then send the song as the game
    // does and start it.
    bool prelude(SnesRenderer& r, const SnesSong& song) override {
        if (song.kind != "song" || song.source == 0 || game.table < 0) return false;
        Bytes image = snes::spc_image(game.memory(rom, game.songs[0]), game.driver.entry);
        r.spc.load(image);
        r.render(RATE / 10);
        r.spc.write_port(MUSIC_PORT, MUSIC_COMMAND);
        r.render(int(RATE * PRELUDE_SECONDS));
        r.spc.write_port(MUSIC_PORT, 0);
        r.render(RATE / 20);
        u8* ram = r.spc.ram();
        for (auto& load : game.songs[song.source].loads)
            for (auto& b : load.blocks)
                for (int i = 0; i < b.length; i++) ram[(b.address + i) & 0xFFFF] = rom[b.at + i];
        r.spc.write_port(MUSIC_PORT, MUSIC_COMMAND);
        return true;
    }

    Lines describe(const Song& song) override {
        auto& s = static_cast<const SnesSong&>(song);
        Lines lines{s.name, ""};
        if (s.kind == "sfx") {
            lines.push_back(fmt("Sound effect 0x%02X, asked for on port %d", s.song_id, s.port));
        } else {
            const CSong& source = game.songs[s.source];
            lines.push_back(fmt("Entry 0x%02X of the game's sound table, sent to 0x%04X with %zu pack(s) of samples; "
                                "started with 0x%02X on port %d; %d tracks",
                                source.entry, source.header, source.loads.size() - 1, MUSIC_COMMAND, MUSIC_PORT,
                                source.tracks));
        }
        lines.push_back("");
        for (auto& f : game.facts) lines.push_back(f);
        lines.push_back("");
        lines.push_back(title + ": the sound driver and data are put into the sound chip's RAM as the game sends "
                                "them, found in the ROM by their code patterns, and run on "
                                "blargg's SPC700 + S-DSP emulator (snes_spc).");
        return lines;
    }
};

}  // namespace

std::unique_ptr<SoundSet> open_capcom(const std::string& path, const Bytes& rom, const Progress& progress) {
    auto game = scan(rom, upper(title(rom)));
    if (!game) return nullptr;
    return std::make_unique<CapcomRom>(path, rom, std::move(*game), progress);
}

}  // namespace snes
