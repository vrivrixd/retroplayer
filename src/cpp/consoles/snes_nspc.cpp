// SNES games with Nintendo's sound driver (N-SPC) and its relatives, found in the ROM: the blocks
// the game sends to the sound chip, the driver and its song table. The instruction patterns are VGMTrans's (zlib licence).
#include <algorithm>
#include <array>
#include <map>
#include <set>

#include "snes.h"

namespace snes {

static const int MEMORY = 0x10000;
static const int LOWEST = 0x0100;
static const long SEARCH_BACK = 0x20000;
static const int MAX_SONGS = 256;
static const size_t MIN_SAMPLE_BYTES = 0x400;
static const char* DRIVER_CODE = "8d 00 f7 ?? 3a ?? 2d f7 ?? 3a ?? fd ae";

static int word(const Bytes& d, size_t at) { return at16(d, at); }

std::optional<Transfer> read_transfer(const Bytes& rom, long offset, bool ends_with_address) {
    if (offset < 0) return std::nullopt;
    Transfer t;
    size_t pos = offset, n = rom.size();
    while (pos + 4 <= n) {
        int length = rom[pos] | rom[pos + 1] << 8;
        int address = rom[pos + 2] | rom[pos + 3] << 8;
        pos += 4;
        if (length == 0) {
            if (t.blocks.empty()) return std::nullopt;
            t.offset = offset;
            t.length = pos - offset;
            t.entry = ends_with_address ? address : 0;
            return t;
        }
        if (address < LOWEST || address + length > MEMORY || pos + length > n) return std::nullopt;
        t.blocks.push_back({address, pos, length});
        pos += length;
    }
    return std::nullopt;
}

static bool overlaps(std::vector<Block> blocks) {
    if (blocks.size() < 2) return false;
    std::sort(blocks.begin(), blocks.end(), [](const Block& a, const Block& b) {
        if (a.address != b.address) return a.address < b.address;
        if (a.at != b.at) return a.at < b.at;
        return a.length < b.length;
    });
    for (size_t i = 1; i < blocks.size(); i++)
        if (blocks[i].address < blocks[i - 1].address + blocks[i - 1].length) return true;
    return false;
}

std::vector<Transfer> find_containing(const Bytes& rom, long place) {
    long start = std::max(0L, place - SEARCH_BACK);
    long size = place - start + 1;
    std::vector<int> before(size, 0);
    std::vector<long> start_of(size);
    for (long i = 0; i < size; i++) start_of[i] = start + i;
    std::vector<Transfer> found;
    long n = (long)rom.size();
    for (long header = start; header < place - 3; header++) {
        int length = rom[header] | rom[header + 1] << 8;
        if (length == 0) continue;
        int address = rom[header + 2] | rom[header + 3] << 8;
        long nxt = header + 4 + length;
        if (address < LOWEST || address + length > MEMORY || nxt + 4 > n) continue;
        int blocks = before[header - start] + 1;
        if (nxt <= place) {
            if (blocks > before[nxt - start]) {
                before[nxt - start] = blocks;
                start_of[nxt - start] = start_of[header - start];
            }
            continue;
        }
        auto run = read_transfer(rom, start_of[header - start]);
        if (run && !overlaps(run->blocks)) found.push_back(*run);
    }
    std::stable_sort(found.begin(), found.end(), [](const Transfer& a, const Transfer& b) {
        if (a.blocks.size() != b.blocks.size()) return a.blocks.size() > b.blocks.size();
        return a.offset > b.offset;
    });
    return found;
}

static std::vector<Transfer> blocks_at(const Bytes& rom, int address, int entry) {
    u8 key[2] = {u8(address & 0xFF), u8(address >> 8)};
    std::vector<Transfer> found;
    long at = find_bytes(rom, key, 2, 2);
    while (at >= 0) {
        auto run = read_transfer(rom, at - 2);
        if (run && run->entry == entry) {
            std::set<int> addresses;
            for (auto& b : run->blocks) addresses.insert(b.address);
            if (addresses.size() == run->blocks.size()) found.push_back(*run);
        }
        at = find_bytes(rom, key, 2, at + 1);
    }
    return found;
}

struct Engine {
    std::string dialect;
    int song_list, pointer, instruments, directory, durations, velocities;
};

static std::optional<Engine> find_engine(const Bytes& ram) {
    long step = find_pattern(ram, "8d 00 f7 ?? 3a ?? 2d f7 ?? 3a ?? fd ae");
    if (step < 0) return std::nullopt;
    Engine e;
    e.pointer = ram[step + 3];
    e.dialect = "standard";
    long start = find_pattern(ram, fmt("f5 ?? ?? fd f5 ?? ?? da %02x", e.pointer));
    if (start >= 0) {
        e.song_list = word(ram, start + 5);
    } else {
        long earlier =
            find_pattern(ram, fmt("1c fd f6 ?? ?? c4 %02x f6 ?? ?? c4 %02x", e.pointer, (e.pointer + 1) & 0xFF));
        if (earlier < 0) return std::nullopt;
        e.song_list = word(ram, earlier + 3);
        e.dialect = "earlier";
    }
    long note = find_pattern(ram, "2d 9f 28 07 fd f6 ?? ?? d5 ?? ?? ae 28 0f fd f6 ?? ?? d5 ?? ??");
    if (note < 0) return std::nullopt;
    long six = find_pattern(ram, "8d 06 cf da ?? 60 98 ?? ?? 98 ?? ??");
    if (six >= 0) {
        e.instruments = ram[six + 7] | ram[six + 10] << 8;
    } else {
        long five = find_pattern(ram, "8d 05 8f ?? ?? 8f ?? ?? cf 7a ?? da ??");
        if (five < 0) return std::nullopt;
        e.instruments = ram[five + 3] | ram[five + 6] << 8;
    }
    long d = find_pattern(ram, "e8 ?? 8d 5d 3f ?? ??");
    if (d >= 0) {
        e.directory = ram[d + 1] << 8;
    } else {
        d = find_pattern(ram, "8f 5d f2 8f ?? f3");
        if (d >= 0) {
            e.directory = ram[d + 4] << 8;
        } else {
            d = find_pattern(ram, "?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? 0c 1c 2c 3c 6c 0d 2d 3d 4d 5d 6d 7d");
            if (d < 0) return std::nullopt;
            e.directory = ram[d + 9] << 8;
        }
    }
    e.durations = word(ram, note + 6);
    e.velocities = word(ram, note + 16);
    return e;
}

static bool rises(const Bytes& ram, int address, int count) {
    if (address + count > (int)ram.size() || ram[address] == 0) return false;
    for (int i = 1; i < count; i++)
        if (ram[address + i] < ram[address + i - 1]) return false;
    return ram[address + count - 1] > ram[address];
}

static bool is_song(const Bytes& ram, const Engine& engine, int song) {
    int entry = engine.song_list + 2 * song;
    if (song <= 0 || entry + 2 > (int)ram.size()) return false;
    int lst = word(ram, entry);
    if (lst < 0x0200 || lst + 2 > (int)ram.size()) return false;
    int section = word(ram, lst);
    if (section >> 8 == 0 || section + 16 > (int)ram.size()) return false;
    bool anything = false;
    for (int voice = 0; voice < 8; voice++) {
        int track = word(ram, section + 2 * voice);
        if (track && (track >> 8 == 0 || track == 0xFFFF)) return false;
        anything |= track != 0;
    }
    return anything;
}

static bool find_driver(const Bytes& rom, Transfer& main, Engine& engine) {
    Pattern code(DRIVER_CODE);
    size_t at = 0;
    for (;;) {
        long place = find_pattern(rom.data(), rom.size(), code, at);
        if (place < 0) return false;
        for (auto& run : find_containing(rom, place)) {
            Bytes ram(MEMORY);
            run.apply(ram, rom);
            auto e = find_engine(ram);
            if (e && rises(ram, e->durations, 8) && rises(ram, e->velocities, 16)) {
                main = run;
                engine = *e;
                return true;
            }
        }
        at = place + 1;
    }
}

struct Source {
    int number;
    std::vector<Transfer> loads;
    int bank;
};

struct NspcGame {
    const Bytes* rom;
    Transfer main;
    int entry;
    Engine engine;
    Bytes base;
    std::vector<Source> sources;
    Lines facts;

    void init_entry() {
        entry = main.entry;
        bool inside = false;
        for (auto& b : main.blocks) inside |= b.address <= main.entry && main.entry < b.address + b.length;
        if (!inside) {
            // The game starts its driver through a loader of its own (EarthBound): its first
            // instructions, "clrp / mov x,#.. / mov sp,x", are where it starts.
            long at = find_pattern(base, "20 cd ?? bd");
            for (auto& b : main.blocks)
                if (at >= 0 && b.address <= at && at < b.address + b.length) entry = (int)at;
        }
    }

    Bytes memory(const Source& source) const {
        Bytes ram(base);
        for (auto& load : source.loads) load.apply(ram, *rom);
        return ram;
    }
};

static bool find_packs(const Bytes& rom, const Transfer& main, const Engine& engine, long& table,
                       std::vector<Transfer>& packs, std::vector<std::array<int, 3>>& rows) {
    std::string kind = mapping(rom);
    auto target = [&](long entry) -> long {
        if (entry < 0 || entry + 3 > (long)rom.size()) return -1;
        return snes_offset(rom, kind, (rom[entry] << 16) | rom[entry + 1] | (rom[entry + 2] << 8));
    };
    auto pack = [&](long entry) -> std::optional<Transfer> {
        long at = target(entry);
        return at >= 0 ? read_transfer(rom, at) : std::nullopt;
    };
    u8 key[2] = {u8(main.offset & 0xFF), u8((main.offset >> 8) & 0xFF)};
    long at = find_bytes(rom, key, 2, 1);
    while (at >= 0) {
        long entry = at - 1;
        if (target(entry) == (long)main.offset) {
            long first = entry;
            while (pack(first - 3)) first -= 3;
            packs.clear();
            for (long e = first;; e += 3) {
                auto run = pack(e);
                if (!run) break;
                packs.push_back(*run);
            }
            if (packs.size() >= 8) {
                auto holds_instruments = [&](int n) {
                    for (auto& b : packs[n].blocks)
                        if (engine.directory <= b.address && b.address < engine.directory + 0x100) return true;
                    return false;
                };
                auto valid = [&](int n, bool instruments) {
                    return n == 0xFF || (n < (int)packs.size() && holds_instruments(n) == instruments);
                };
                rows.clear();
                long row = first - 3;
                while (row >= 0 && valid(rom[row], true) && valid(rom[row + 1], true) && valid(rom[row + 2], false)) {
                    rows.insert(rows.begin(), {rom[row], rom[row + 1], rom[row + 2]});
                    row -= 3;
                }
                if (!rows.empty()) {
                    table = first;
                    return true;
                }
            }
        }
        at = find_bytes(rom, key, 2, at + 1);
    }
    return false;
}

static std::optional<NspcGame> scan(const Bytes& rom) {
    NspcGame game;
    game.rom = &rom;
    if (!find_driver(rom, game.main, game.engine)) return std::nullopt;
    const Transfer& main = game.main;
    const Engine& engine = game.engine;
    Bytes& base = game.base;
    base.assign(MEMORY, 0);
    main.apply(base, rom);
    game.facts.push_back(fmt("N-SPC driver (%s), sent from ROM 0x%zX, started at 0x%04X",
                             engine.dialect == "earlier" ? "first build, as in Super Mario World" : "standard build",
                             main.offset, main.entry));
    bool starts = false;
    for (auto& b : main.blocks) starts |= b.address <= main.entry && main.entry < b.address + b.length;
    if (starts) {
        for (auto& run : blocks_at(rom, engine.directory, main.entry)) {
            if (!(main.offset <= run.offset && run.offset < main.offset + main.length) &&
                run.data_length() >= MIN_SAMPLE_BYTES) {
                run.apply(base, rom);
                game.facts.push_back(fmt("samples sent from ROM 0x%zX", run.offset));
            }
        }
    }
    auto& sources = game.sources;
    std::vector<Transfer> banks;
    if (starts) {
        for (auto& bank : blocks_at(rom, engine.song_list + 2, main.entry)) {
            size_t before = sources.size();
            Bytes ram(base);
            bank.apply(ram, rom);
            const Block& first = bank.blocks[0];
            int limit = first.address + first.length;
            std::set<int> seen;
            int number = 1;
            while (number < MAX_SONGS && engine.song_list + 2 * number + 2 <= limit) {
                int lst = word(ram, engine.song_list + 2 * number);
                if (first.address < lst && lst < first.address + first.length) limit = std::min(limit, lst);
                if (lst && !seen.count(lst) && is_song(ram, engine, number)) {
                    seen.insert(lst);
                    sources.push_back({number, {bank}, (int)banks.size()});
                }
                number++;
            }
            if (sources.size() > before) banks.push_back(bank);
        }
        if (banks.empty()) {
            int limit = std::min(MEMORY, engine.song_list + 2 * MAX_SONGS);
            std::set<int> seen;
            int number = 1;
            while (engine.song_list + 2 * number + 2 <= limit) {
                int entry = engine.song_list + 2 * number;
                int lst = word(base, entry);
                if (entry < lst && lst < limit) limit = lst;
                if (lst && !seen.count(lst) && is_song(base, engine, number)) {
                    seen.insert(lst);
                    sources.push_back({number, {}, 0});
                }
                number++;
            }
            if (!sources.empty()) game.facts.push_back("every song is sent with the driver");
        }
    }
    if (!banks.empty()) {
        std::string where;
        for (size_t i = 0; i < banks.size(); i++) where += (i ? ", " : "") + fmt("0x%zX", banks[i].offset);
        game.facts.push_back(fmt("%zu song bank(s), at ROM ", banks.size()) + where);
    } else if (sources.empty()) {
        long table;
        std::vector<Transfer> packs;
        std::vector<std::array<int, 3>> rows;
        if (find_packs(rom, main, engine, table, packs, rows)) {
            // EarthBound's way: numbered runs of blocks ("packs") and a row for each song naming
            // two packs of instruments and one with the song (0xFF: none; then whatever the
            // previous song loaded stays).
            std::map<std::pair<int, int>, int> bank_numbers;
            std::pair<int, int> instruments{0xFF, 0xFF};
            game.init_entry();
            for (size_t row = 0; row < rows.size(); row++) {
                auto [first, second, sequence] = rows[row];
                if (first != 0xFF) instruments = {first, second};
                Source source{(int)row + 1, {}, 0};
                for (int p : {instruments.first, instruments.second, sequence})
                    if (p != 0xFF) source.loads.push_back(packs[p]);
                if (!is_song(game.memory(source), engine, (int)row + 1)) continue;
                auto it = bank_numbers.find(instruments);
                if (it == bank_numbers.end()) it = bank_numbers.emplace(instruments, (int)bank_numbers.size()).first;
                source.bank = it->second;
                sources.push_back(source);
            }
            game.facts.push_back(fmt("%zu packs of blocks listed at ROM 0x%lX; each song names up to three to load "
                                     "(%zu sets of instruments)",
                                     packs.size(), table, bank_numbers.size()));
        }
    }
    if (sources.empty()) return std::nullopt;
    game.init_entry();
    return game;
}

// ------------------------------------------------------------------ the set

namespace {

class NspcRom : public SnesSet {
public:
    NspcGame game;
    int music_port = 0;
    Json names;

    NspcRom(const std::string& path, const Bytes& data, NspcGame g, const Progress& progress) : game(std::move(g)) {
        this->path = path;
        rom = data;
        game.rom = &rom;
        title = snes::title(rom);
        music_port = find_music_port();
        names = resource_json("snes_names.json")[header_title(rom)];
        int number = 0;
        std::set<int> bank_set;
        for (auto& s : game.sources) bank_set.insert(s.bank);
        bool several = bank_set.size() > 1;
        for (size_t i = 0; i < game.sources.size(); i++) {
            const Source& source = game.sources[i];
            number++;
            std::string label = several ? fmt("Bank %d song %02d", source.bank + 1, source.number)
                                        : fmt("Song %02d", source.number);
            const Json& music = names["music"][std::to_string(source.number)];
            if (music.is_string()) label = fmt("%03d ", source.number) + music.str();
            auto s = std::make_unique<SnesSong>();
            s->name = label;
            s->number = number;
            s->bank = std::to_string(source.bank + 1);
            s->song_id = source.number;
            s->game = "Music";
            s->source = (int)i;
            s->port = music_port;
            Bytes ram = game.memory(source);
            int lst = word16(ram.data(), game.engine.song_list + 2 * source.number);
            int section = word16(ram.data(), lst);
            int tracks = 0;
            for (int v = 0; v < 8; v++) tracks += ram[(section + 2 * v + 1) & 0xFFFF] != 0;
            s->tracks = tracks;
            add(std::move(s));
        }
        std::vector<std::pair<int, int>> effects;
        if (names["sfx"].size()) {
            // The game's own list of effects (from its disassembly), asked for on its port.
            std::vector<int> ids;
            for (auto& k : names["sfx"].keys()) ids.push_back(atoi(k.c_str()));
            std::sort(ids.begin(), ids.end());
            for (int id : ids) effects.push_back({(int)names["sfx_port"].integer(), id});
        } else {
            std::vector<int> ports;
            for (int p = 0; p < 4; p++)
                if (p != music_port) ports.push_back(p);
            effects = snes::find_effects(snes::spc_image(game.memory(game.sources[effect_source()]), game.entry),
                                         ports, progress);
        }
        int es = effect_source();
        for (auto& [port, value] : effects) {
            number++;
            std::string label = fmt("Effect port %d - %02X", port, value);
            const Json& named = names["sfx"][std::to_string(value)];
            if (named.is_string()) label = fmt("Effect %03d ", value) + named.str();
            auto s = std::make_unique<SnesSong>();
            s->name = label;
            s->number = number;
            s->kind = "sfx";
            s->song_id = value;
            s->game = "Sound effects";
            s->source = es;
            s->port = port;
            s->is_music = false;
            s->tracks = 1;
            add(std::move(s));
        }
        log.push_back(fmt("%s: %zu songs and %zu sound effects - Nintendo's sound driver (N-SPC), found in the "
                          "ROM, run on the emulated sound chip",
                          title.c_str(), game.sources.size(), effects.size()));
    }

    Bytes spc_image(const SnesSong& song) override {
        return snes::spc_image(game.memory(game.sources[song.source]), game.entry);
    }

    int find_music_port() {
        const Source& source = game.sources[0];
        Bytes ram = game.memory(source);
        int lst = word16(ram.data(), game.engine.song_list + 2 * source.number);
        Bytes image = snes::spc_image(ram, game.entry);
        for (int port : {0, 2, 1, 3}) {
            Probe p = probe(image, port, source.number, 0.5, true);
            int pointer = word16(p.ram.data(), game.engine.pointer);
            if (lst <= pointer && pointer <= lst + 0x40) return port;
        }
        return 0;
    }

    int effect_source() {
        std::map<int, int> counts;
        std::vector<int> order;
        for (auto& s : game.sources) {
            if (!counts.count(s.bank)) order.push_back(s.bank);
            counts[s.bank]++;
        }
        int bank = order[0];
        for (int b : order)
            if (counts[b] > counts[bank]) bank = b;
        for (size_t i = 0; i < game.sources.size(); i++)
            if (game.sources[i].bank == bank) return (int)i;
        return 0;
    }

    Lines describe(const Song& song) override {
        auto& s = static_cast<const SnesSong&>(song);
        const Source& source = game.sources[s.source];
        Lines lines{s.name, ""};
        if (s.kind == "sfx") {
            lines.push_back(fmt("Sound effect %d (0x%02X), asked for on port %d, as the game asks for it", s.song_id,
                                s.song_id, s.port));
        } else {
            Bytes ram = game.memory(source);
            int lst = word16(ram.data(), game.engine.song_list + 2 * source.number);
            lines.push_back(fmt("Song %d of the driver's song list (at 0x%04X in sound RAM); its sections at 0x%04X; "
                                "sent on port %d",
                                source.number, game.engine.song_list, lst, s.port));
            if (!source.loads.empty())
                lines.push_back(fmt("Song bank %d, sent from ROM 0x%zX", source.bank + 1, source.loads[0].offset));
        }
        lines.push_back("");
        for (auto& f : game.facts) lines.push_back(f);
        if (names["source"].is_string()) lines.push_back("Names from " + names["source"].str() + ".");
        lines.push_back("");
        lines.push_back(title + ": the sound driver and data are put into the sound chip's RAM as the game sends "
                                "them, found in the ROM by their code patterns, and run on "
                                "blargg's SPC700 + S-DSP emulator (snes_spc).");
        return lines;
    }
};

}  // namespace

std::unique_ptr<SoundSet> open_nspc(const std::string& path, const Bytes& rom, const Progress& progress) {
    auto game = scan(rom);
    if (!game) return nullptr;
    return std::make_unique<NspcRom>(path, rom, std::move(*game), progress);
}

}  // namespace snes
