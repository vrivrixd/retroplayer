// SNES: Rare's sound engine as Donkey Kong Country has it. The songs' tables are found in
// the ROM; the rest is read from the cartridge's own sound routines, by their instructions.
#include "snes.h"

namespace snes {

namespace {

const char* SONG_LOOKUP = "85 4c 0a 18 65 4c aa bf";
const char* SAMPLE_LOOKUP = "0a 18 77 12 aa bf";
const char* ENGINE_UPLOAD = "a2 ?? ?? 86 4c a9 ?? 85 4e a2 ?? ?? 86 4f a9 ?? eb a9 ?? 20 ?? ?? a2 ?? ?? 86 4c a9 ?? 85 4e 20";
const char* LIST_LOOKUP = "0a aa bf ?? ?? ?? 85 12 a9 ?? 00 85 14 20";
const char* SHARED_LIST = "a9 ?? ?? 85 12 a9 ?? 00 85 14 20 ?? ?? c2 20 a5 04 85 16";
const char* PLACES = "a0 00 00 a9 ?? ?? 85 04 a9 ?? ?? 85 06 64 10";
const char* MAP_UPLOAD = "a9 ?? ?? 85 4c a9 ?? 00 85 4e a9 ?? 00 85 4f e2 20 a9 ?? eb a9 ??";
const char* JUMP = "a0 ?? ?? ad 40 21 45 00 d0 f9 8c 42 21";
const int MUSIC = 0xFE;
const int EFFECT_VOICE = 4;   // the game plays its effects on voices 4 to 7, named on port 2

const char* TITLES[] = {
    "DK Island Swing", "Cave Dweller Concert", "Misty Menace", "Aquatic Ambience", "Mine Cart Madness",
    "Northern Hemispheres", "Voices of the Temple", "Fear Factory", "Life in the Mines", "Title Theme",
    "Splash Screen Fanfare", "Ice Cave Chant", "Simian Segue", "Forest Frenzy", "Credits Concerto",
    "Game Over", "Bonus Room Blitz", "Death Music", "Victory", "Treetop Rock", "Funky's Fugue",
    "Bad Boss Boogie", "Candy's Love Song", "Cranky's Theme", "Gang-Plank Galleon", "Failure", "Beat Level",
};
const int TITLE_COUNT = sizeof TITLES / sizeof *TITLES;

struct RareGame {
    const Bytes* rom;
    std::string kind;
    long song_table, sample_table, list_table;
    int list_bank, map_base, entry;
    Bytes base;
    int after_directory, after_data, after_slot;
    std::vector<int> shared;
    int count = 0;

    int w(long at) const { return at16(*rom, at); }
    long off(u32 address) const { return snes_offset(*rom, kind, address); }
    long long_at(long at) const { return off(at8(*rom, at) | at8(*rom, at + 1) << 8 | at8(*rom, at + 2) << 16); }

    // (ROM offset of the data, length, address in the sound chip)
    bool song_place(int number, long& at, int& length, int& address) const {
        long p = long_at(song_table + 3 * number);
        if (p < 0 || p + 4 > (long)rom->size()) return false;
        length = w(p);
        address = w(p + 2);
        if (length < 18 || length > 0x8000 || address < 0x200 || address + length > 0x10000) return false;
        for (int t = 0; t < 8; t++) {
            int q = w(p + 4 + 2 * t);
            if (q && !(address + 18 <= q && q < address + length)) return false;
        }
        at = p + 4;
        return true;
    }
    std::vector<int> sample_list(long at) const {
        std::vector<int> out;
        while (at >= 0 && at + 2 <= (long)rom->size() && out.size() < 128) {
            int s = w(at);
            if (s == 0xFFFF) break;
            out.push_back(s);
            at += 2;
        }
        return out;
    }
    std::vector<int> song_list(int number) const { return sample_list(off(u32(list_bank) << 16 | w(list_table + 2 * number))); }

    void load(Bytes& ram, const std::vector<int>& samples, int& directory, int& data, int& slot) const {
        for (int sample : samples) {
            ram[(map_base + sample) & 0xFFFF] = u8(slot);
            slot++;
            long at = long_at(sample_table + 3 * sample);
            int loop = w(at), length = w(at + 2);
            put(ram, data, *rom, at + 4, length);
            u8 entry[4] = {u8(data), u8(data >> 8), u8(data + loop), u8((data + loop) >> 8)};
            put(ram, directory, entry, 4);
            directory += 4;
            data += length;
        }
    }

    Bytes memory(int number, bool silent = false) const {
        Bytes ram(base);
        if (number >= 0) {
            int d = after_directory, a = after_data, s = after_slot;
            load(ram, song_list(number), d, a, s);
            long at;
            int length, address;
            song_place(number, at, length, address);
            put(ram, address, *rom, at, length);
            if (silent)
                for (int i = 0; i < 16; i++) ram[(address + i) & 0xFFFF] = 0;
        }
        return ram;
    }
};

std::optional<RareGame> scan(const Bytes& rom) {
    std::string kind = mapping(rom);
    long look = find_pattern(rom, SONG_LOOKUP);
    if (look < 0) return std::nullopt;
    auto long_at = [&](long at) { return snes_offset(rom, kind, rom[at] | rom[at + 1] << 8 | rom[at + 2] << 16); };
    long song_table = long_at(look + 8);
    long look2 = find_pattern(rom, SAMPLE_LOOKUP);
    if (song_table < 0 || look2 < 0) return std::nullopt;
    long sample_table = long_at(look2 + 6);
    long lo = std::max(0L, look - 0x800), hi = std::min<long>((long)rom.size(), look + 0x800);
    auto near = [&](const char* p) { return find_pattern(rom, p, lo, hi); };
    long eng = near(ENGINE_UPLOAD), lst = near(LIST_LOOKUP), shared = near(SHARED_LIST), places = near(PLACES),
         mp = near(MAP_UPLOAD), jump = near(JUMP);
    if (sample_table < 0 || eng < 0 || lst < 0 || shared < 0 || places < 0 || mp < 0 || jump < 0) return std::nullopt;
    auto w = [&](long a) { return rom[a] | rom[a + 1] << 8; };
    int bank = rom[eng + 6];
    long engine_src = snes_offset(rom, kind, u32(bank) << 16 | w(eng + 1));
    int engine_len = w(eng + 10);
    int engine_dest = rom[eng + 18] << 8 | rom[eng + 15];
    long second = snes_offset(rom, kind, u32(rom[eng + 28]) << 16 | w(eng + 23));
    if (engine_src < 0 || second < 0) return std::nullopt;
    RareGame game;
    game.rom = &rom;
    game.kind = kind;
    Bytes base(0x10000);
    put(base, engine_dest, rom, engine_src + 4, engine_len);
    int n = w(second), dest = w(second + 2);
    put(base, dest, rom, second + 4, n);
    int map_dest = rom[mp + 21] << 8 | rom[mp + 18];
    game.song_table = song_table;
    game.sample_table = sample_table;
    game.list_table = long_at(lst + 3);
    game.list_bank = rom[lst + 9];
    game.map_base = map_dest;   // (the +4 the upload routine adds is to its source: the header it skips)
    game.entry = w(jump + 1);
    game.shared = game.sample_list(snes_offset(rom, kind, u32(rom[shared + 6]) << 16 | w(shared + 1)));
    game.after_directory = w(places + 4);
    game.after_data = w(places + 9);
    game.after_slot = 0;
    game.load(base, game.shared, game.after_directory, game.after_data, game.after_slot);
    game.base = base;
    long at;
    int length, address;
    while (game.count < 128 && game.song_place(game.count, at, length, address)) game.count++;
    if (!game.count) return std::nullopt;
    return game;
}

// The number on port 1, the voice (for an effect) on port 2, port 0 turned over; port 3 still
// holds 0x05, so the program writes the byte on port 1 to the address on ports 2 and 3.
void ask(Spc& spc, int value, int voice = 0, int page = 0x05, int turn = 0x81) {
    spc.write_port(3, page);
    spc.write_port(2, voice);
    spc.write_port(1, value);
    spc.write_port(0, turn);
}

// Effects are played by the program's sequencer, which runs only while a song does: start a
// song with no tracks (the first one, its tracks cleared), then ask for the effect.
void start_effect(Spc& spc, const RareGame& game, int value) {
    ask(spc, MUSIC, 0, game.entry >> 8, 0x81);
    spc.render(int(RATE * 0.1));
    ask(spc, value, EFFECT_VOICE, game.entry >> 8, 0x01);
}

std::vector<int> find_effects(const RareGame& game, const Progress& progress) {
    Bytes image = spc_image(game.memory(0, true), game.entry);
    std::string key = "rare-effects-v6-" + sha1_hex(image.data(), image.size());
    std::vector<int> found;
    Json cached = cache_get(key);
    if (cached.is_array()) {
        for (auto& v : cached.items()) found.push_back((int)v.integer());
        return found;
    }
    if (progress) progress("Looking for the sound effects...");
    std::vector<Shape> shapes;
    Json list = Json::array();
    for (int value = 1; value < 0xFC; value++) {
        Spc spc;
        spc.load(image);
        spc.render(int(RATE * 0.05));
        start_effect(spc, game, value);
        std::vector<s16> buf((size_t)int(RATE * 0.6) * 2);
        spc.play(buf.data(), (int)buf.size());
        if (peak(buf) >= 300) {
            Shape s = shape_of(buf);
            bool seen = false;
            for (auto& other : shapes) seen = seen || same_sound(s, other);
            if (!seen) {   // a number with its top bit set plays the same effect
                shapes.push_back(s);
                found.push_back(value);
                list.push(value);
            }
        }
    }
    cache_put(key, list);
    return found;
}

class RareRom : public SnesSet {
public:
    RareGame game;

    RareRom(const std::string& path, const Bytes& data, RareGame g, const Progress& progress) : game(std::move(g)) {
        this->path = path;
        rom = data;
        game.rom = &rom;
        title = snes::title(rom);
        std::string head;
        for (size_t i = 0xFFC0; i < 0xFFD5 && i < rom.size(); i++) head += rom[i] < 0x80 ? char(rom[i]) : '?';
        bool named = starts_with(head, "DONKEY KONG COUNTRY") && game.count == TITLE_COUNT;
        for (int number = 0; number < game.count; number++) {
            auto s = std::make_unique<SnesSong>();
            s->name = named ? fmt("%02d %s", number, TITLES[number]) : fmt("Song %02d", number);
            s->number = number + 1;
            s->bank = fmt("%02d", number);
            s->song_id = MUSIC;
            s->game = "Music";
            s->number_in_game = number;
            long at;
            int length, address;
            game.song_place(number, at, length, address);
            int tracks = 0;
            for (int t = 0; t < 8; t++) tracks += game.w(at + 2 * t) != 0;
            s->tracks = std::max(1, tracks);
            add(std::move(s));
        }
        auto effects = find_effects(game, progress);
        for (size_t k = 0; k < effects.size(); k++) {
            auto s = std::make_unique<SnesSong>();
            s->name = fmt("Effect %02X", effects[k]);
            s->number = int(game.count + k + 1);
            s->kind = "sfx";
            s->song_id = effects[k];
            s->game = "Sound effects";
            s->is_music = false;
            s->tracks = 1;
            add(std::move(s));
        }
        log.push_back(fmt("%s: %d songs and %zu sound effects - Rare's sound engine, the songs found in the ROM, "
                          "sent to the emulated sound chip as the game sends them",
                          title.c_str(), game.count, effects.size()));
    }

    Bytes spc_image(const SnesSong& song) override {
        if (song.kind == "sfx") return snes::spc_image(game.memory(0, true), game.entry);
        return snes::spc_image(game.memory(song.number_in_game), game.entry);
    }

    bool prelude(SnesRenderer& r, const SnesSong& song) override {
        r.spc.load(spc_image(song));
        r.render(RATE / 20);
        if (song.kind == "sfx") start_effect(r.spc, game, song.song_id);
        else ask(r.spc, song.song_id, 0, game.entry >> 8);
        return true;
    }

    Lines describe(const Song& song) override {
        auto& s = static_cast<const SnesSong&>(song);
        if (s.kind == "sfx")
            return {s.name, "",
                    fmt("Sound effect 0x%02X: the number on port 1 and voice %d on port 2 (port 0 turned over), as the "
                        "game asks; its samples are the %zu every song shares.",
                        s.song_id, EFFECT_VOICE, game.shared.size())};
        int number = s.number_in_game;
        long at;
        int length, address;
        game.song_place(number, at, length, address);
        auto samples = game.song_list(number);
        std::string list;
        for (size_t i = 0; i < samples.size(); i++) list += (i ? ", " : "") + std::to_string(samples[i]);
        if (list.empty()) list = "none";
        return {s.name, "",
                fmt("Song %d of the game's table: %s bytes at ROM 0x%lX, kept at 0x%04X in the sound chip; %d tracks",
                    number, thousands(length).c_str(), at, address, s.tracks),
                fmt("Its own samples: %s (after the %zu shared ones)", list.c_str(), game.shared.size()), "",
                "Rare's sound engine (Donkey Kong Country): the program, the samples and the song are put into the "
                "sound chip's memory as the game's routines send them, the program started, and the music asked "
                "for with 0xFE on port 1. Titles from Yoshifanatic's "
                "disassembly; played on blargg's SPC700 + S-DSP emulator (snes_spc)."};
    }
};

}  // namespace

std::unique_ptr<SoundSet> open_rare(const std::string& path, const Bytes& rom, const Progress& progress) {
    auto game = scan(rom);
    if (!game) return nullptr;
    return std::make_unique<RareRom>(path, rom, std::move(*game), progress);
}

}  // namespace snes
