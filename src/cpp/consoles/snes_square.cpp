// SNES: Square's sound driver (AKAO) in the build Chrono Trigger has. The tables are found in the
// ROM; each song is sent through the four ports exactly as the game's routine does.
#include <map>
#include <set>

#include "snes.h"

namespace snes {

namespace {

const char* START_UP = "bf ?? ?? ?? 85 ?? bf ?? ?? ?? 85 ?? a9 ?? 85 ?? a0 00 00 b7 ?? 18 69 02";
const char* DESTINATIONS = "af ?? ?? ?? 8d 42 21 af ?? ?? ?? 8d 43 21";
const int HEADER_SIZE = 0x24;
const int SONG_INSTRUMENTS = 16;
const int PLAY = 0x10;
const int END = 0xE0;
const int EFFECT = 0x18;   // its number on port 1, its pan on port 2
const int CENTRE = 0x80;

struct SquareGame {
    const Bytes* rom;
    std::string kind;
    Bytes image;
    std::vector<Block> blocks;
    int entry, directory, envelope_table, tuning_table, sample_start;
    long song_pointers, sample_pointers, loop_offsets, tunings, envelopes, sample_lists;
    int sample_count;
    long percussion = -1;
    int perc_dest = 0;
    long settings_table = -1;
    int song_dest;
    long code;
    std::vector<std::pair<int, int>> songs;   // (number, tracks)

    long long_at(long at) const {
        const Bytes& d = *rom;
        return snes_offset(d, kind, d[at] | d[at + 1] << 8 | d[at + 2] << 16);
    }
    bool song_place(int number, long& at, int& length) const {
        const Bytes& d = *rom;
        at = long_at(song_pointers + 3 * number);
        if (at < 0 || at + 2 > (long)d.size()) return false;
        length = d[at] | d[at + 1] << 8;
        at += 2;
        return at + length <= (long)d.size();
    }
    std::vector<int> samples(int number) const {
        const Bytes& d = *rom;
        std::vector<int> out;
        long at = sample_lists + 2 * SONG_INSTRUMENTS * number;
        for (int i = 0; i < SONG_INSTRUMENTS; i++) {
            int s = d[at + 2 * i] | d[at + 2 * i + 1] << 8;
            if (s == 0) break;
            out.push_back(s);
        }
        return out;
    }
    bool sample_place(int sample, long& at, int& length, int& loop) const {
        const Bytes& d = *rom;
        if (sample < 1 || sample > sample_count) return false;
        at = long_at(sample_pointers + 3 * (sample - 1));
        if (at < 0 || at + 2 > (long)d.size()) return false;
        length = d[at] | d[at + 1] << 8;
        loop = d[loop_offsets + 2 * (sample - 1)] | d[loop_offsets + 2 * (sample - 1) + 1] << 8;
        at += 2;
        return at + length <= (long)d.size();
    }
    int table_word(long table, int sample) const {
        long at = table + 2 * (sample - 1);
        return 1 <= sample && sample <= sample_count ? ((*rom)[at] | (*rom)[at + 1] << 8) : 0;
    }
    void settings(int number, int& volume, int& delay) const {
        if (settings_table < 0) {
            volume = 0xFF;
            delay = 5;
            return;
        }
        long at = settings_table + 2 * (number & 0x7F);
        volume = (*rom)[at + 1];
        delay = (*rom)[at] & 0x0F;
    }
};

std::optional<SquareGame> scan(const Bytes& rom) {
    std::string kind = mapping(rom);
    long start = find_pattern(rom, START_UP);
    if (start < 0x100) return std::nullopt;
    int direct = rom[start + 5];
    if (rom[start + 11] != direct + 1 || rom[start + 15] != direct + 2 || rom[start + 20] != direct) return std::nullopt;
    if (direct != 0x12) return std::nullopt;   // the earlier builds (Final Fantasy IV, VI) send songs otherwise
    long lo = start - 0x100, hi = std::min<long>((long)rom.size(), start + 0x1000);

    auto find = [&](const std::string& pattern, long after = -1, long within = 0) -> long {
        long first = after < 0 ? lo : after;
        long last = within ? std::min(hi, first + within) : hi;
        if (first >= last) return -1;
        return find_pattern(rom, pattern, first, last);
    };
    auto long_at = [&](long at) -> long {
        if (at < 0) return -1;
        return snes_offset(rom, kind, rom[at] | rom[at + 1] << 8 | rom[at + 2] << 16);
    };

    long pointers = long_at(start + 1);
    long named = find(DESTINATIONS, start - 0x40, 0x40);
    long destinations = named >= 0 ? long_at(named + 1) : -1;
    if (pointers < 0 || destinations < 0 || destinations <= pointers) return std::nullopt;
    long count = (destinations - pointers) / 2;
    if (count < 6 || count > 16) return std::nullopt;
    SquareGame game;
    game.rom = &rom;
    game.kind = kind;
    game.image.assign(0x10000, 0);
    for (long i = 0; i < count; i++) {
        long source = snes_offset(rom, kind, rom[start + 13] << 16 | rom[pointers + 2 * i] | rom[pointers + 2 * i + 1] << 8);
        if (source < 0 || source + 2 > (long)rom.size()) return std::nullopt;
        int address = rom[destinations + 2 * i] | rom[destinations + 2 * i + 1] << 8;
        int length = rom[source] | rom[source + 1] << 8;
        if (source + 2 + length > (long)rom.size() || address + length > 0x10000) return std::nullopt;
        put(game.image, address, rom, source + 2, length);
        game.blocks.push_back({address, (size_t)source + 2, length});
    }
    auto tail = [&](const std::string& pattern, int offset) -> long {
        long at = find(pattern);
        return at >= 0 ? long_at(at + offset) : -1;
    };
    long count_at = tail("a5 01 cf ?? ?? ?? b0", 3);
    long lists = tail("aa 69 20 00 85 ?? bf ?? ?? ??", 7);
    long loops = tail(fmt("18 7f ?? ?? ?? 92 %02x", direct), 2);
    std::string look_up = fmt("bf ?? ?? ?? 85 %02x bf ?? ?? ?? 85 %02x bf ?? ?? ?? 85 %02x a4 %02x", direct, direct + 1,
                              direct + 2, direct);
    std::set<long> tables;
    long at = find(look_up);
    while (at >= 0) {
        long t = long_at(at + 1);
        if (t >= 0) tables.insert(t);
        at = find(look_up, at + 1);
    }
    if (count_at < 0 || lists < 0 || loops < 0 || tables.size() != 2) return std::nullopt;
    long sample_pointers = *tables.begin(), song_pointers = *tables.rbegin();
    long sample_count = (loops - sample_pointers) / 3;
    long tunings = loops + 2 * sample_count;
    long envelopes = tunings + 2 * sample_count;
    if (sample_count <= 0 || envelopes + 2 * sample_count != song_pointers) return std::nullopt;
    long perc = find(fmt("a9 ?? 85 %02x a9 ?? 85 %02x a9 ?? 85 %02x a9 ?? 8d 43 21 a9 ?? 8d 42 21", direct, direct + 1,
                         direct + 2));
    if (perc >= 0) {
        game.percussion = snes_offset(rom, kind, rom[perc + 1] | rom[perc + 5] << 8 | rom[perc + 9] << 16);
        game.perc_dest = rom[perc + 13] << 8 | rom[perc + 18];
    }
    game.settings_table = tail("bf ?? ?? ?? 85 02 bf ?? ?? ?? 29 0f 85 03", 7);
    long song_header = find("a9 ?? 8d 43 21 a9 ?? 8d 42 21 a9 03 8d 41 21");
    if (song_header < 0) return std::nullopt;
    game.song_dest = rom[song_header + 1] << 8 | rom[song_header + 6];
    game.entry = game.blocks[0].address;
    game.directory = game.blocks[3].address;
    game.envelope_table = game.blocks[4].address;
    game.tuning_table = game.blocks[5].address;
    game.sample_start = game.blocks[2].address + game.blocks[2].length;
    game.song_pointers = song_pointers;
    game.sample_pointers = sample_pointers;
    game.loop_offsets = loops;
    game.tunings = tunings;
    game.envelopes = envelopes;
    game.sample_lists = lists;
    game.sample_count = (int)sample_count;
    game.code = start;
    int total = std::min<int>(rom[count_at], 256);
    for (int number = 0; number < total; number++) {
        long place;
        int length;
        if (!game.song_place(number, place, length) || length < HEADER_SIZE) continue;
        const u8* h = rom.data() + place;
        int origin = h[0] | h[1] << 8, end = h[2] | h[3] << 8;
        int tracks = 0;
        for (int v = 0; v < 8; v++) {
            int a = h[4 + 2 * v] | h[5 + 2 * v] << 8;
            tracks += a != end && ((a - origin + HEADER_SIZE) & 0xFFFF) < length;
        }
        if (tracks) game.songs.push_back({number, tracks});
    }
    if (game.songs.empty()) return std::nullopt;
    return game;
}

// The CPU's side of the ports, against the emulated sound chip.
struct Link {
    Spc& spc;
    int counter = 0;
    static const int LIMIT = 40000;   // samples (32 clocks each) to wait for an answer
    s16 buf[2];

    void tick() { spc.play(buf, 2); }
    int read(int port) { return spc.read_port(port); }
    void write(int port, int value) { spc.write_port(port, value & 0xFF); }
    // Wait for the driver to answer on port 0, then give it time to read the other ports.
    bool wait(int value, int limit = 0) {
        for (int i = 0; i < (limit ? limit : LIMIT); i++) {
            if (read(0) == value) {
                tick();
                return true;
            }
            tick();
        }
        return false;
    }
    int send(int value) {
        write(0, value);
        if (!wait(value)) throw Error("the sound driver stopped answering");
        return (value + 1) & 0x7F;
    }
    void block(int dest, int mode, const std::vector<std::vector<int>>& steps) {
        bool taken = false;
        for (int attempt = 0; attempt < 8; attempt++) {
            write(2, dest);
            write(3, dest >> 8);
            write(1, mode);
            counter = send(counter);
            if (read(1) == mode) {
                taken = true;
                break;
            }
            counter = send(counter);
            counter = END;
        }
        if (!taken) throw Error("the sound driver did not take a block");
        for (auto& step : steps) {
            for (size_t i = 0; i < step.size(); i++) write(1 + (int)i, step[i]);
            counter = send(counter);
        }
        counter = END;
    }
};

std::vector<std::vector<int>> three(const Bytes& rom, long at, long n) {
    // rom[at:at + n] in steps of 3 (the slice stops at the end of the ROM; the last step may be short)
    std::vector<std::vector<int>> out;
    long end = std::min<long>(at + n, (long)rom.size());
    for (long i = at; i < end; i += 3) {
        std::vector<int> step;
        for (long k = i; k < std::min(end, i + 3); k++) step.push_back(rom[k]);
        out.push_back(step);
    }
    return out;
}

void send_song(const SquareGame& game, int number, Spc& spc) {
    const Bytes& rom = *game.rom;
    Link link{spc};
    int volume, delay;
    game.settings(number, volume, delay);
    link.write(3, delay);
    link.write(2, volume);
    link.write(1, number);
    link.write(0, PLAY);
    if (!link.wait(PLAY)) throw Error("the sound driver did not take the song command");
    link.counter = (PLAY + 1) & 0x7F;
    if (link.read(1) & 0x80) throw Error("the sound driver refused the song");

    std::vector<int> samples = game.samples(number);
    std::map<int, std::pair<int, int>> places;
    int address = game.sample_start;
    for (int sample : samples) {
        if (places.count(sample)) continue;
        long at;
        int length, loop;
        if (!game.sample_place(sample, at, length, loop)) continue;
        link.block(address, 3, three(rom, at, length - length % 3));
        places[sample] = {address, address + loop};
        address += length;
    }
    std::vector<std::vector<int>> directory, tunings, envelopes;
    for (int slot = 0; slot < SONG_INSTRUMENTS; slot++) {
        int sample = slot < (int)samples.size() ? samples[slot] : 0;
        auto it = places.find(sample);
        int start = it == places.end() ? 0 : it->second.first, loop = it == places.end() ? 0 : it->second.second;
        directory.push_back({start & 0xFF, start >> 8});
        directory.push_back({loop & 0xFF, loop >> 8});
        int t = game.table_word(game.tunings, sample), e = game.table_word(game.envelopes, sample);
        tunings.push_back({t & 0xFF, t >> 8});
        envelopes.push_back({e & 0xFF, e >> 8});
    }
    link.block(game.directory + 4 * 0x20, 2, directory);
    link.block(game.tuning_table + 2 * 0x20, 2, tunings);
    link.block(game.envelope_table + 2 * 0x20, 2, envelopes);
    long at;
    int length;
    game.song_place(number, at, length);
    int steps = length / 3 + 1;   // the routine counts down by 3 while not negative
    link.block(game.song_dest, 3, three(rom, at, 3 * steps));
    if (game.percussion >= 0) {
        long p = game.percussion + 36 * number;
        link.block(game.perc_dest, 3, three(rom, p, 36));
    }
    link.write(1, END);
    link.write(0, END);
    link.wait(END, 4000);
}

void play_effect(Spc& spc, int number) {
    spc.write_port(3, 0);
    spc.write_port(2, CENTRE);
    spc.write_port(1, number);
    spc.write_port(0, EFFECT);
}

std::vector<int> find_effects(const SquareGame& game, const Progress& progress) {
    Bytes image = spc_image(game.image, game.entry);
    std::string key = "square-effects-" + sha1_hex(image.data(), image.size());
    std::vector<int> found;
    Json cached = cache_get(key);
    if (cached.is_array()) {
        for (auto& v : cached.items()) found.push_back((int)v.integer());
        return found;
    }
    if (progress) progress("Looking for the sound effects...");
    Json list = Json::array();
    for (int n = 1; n < 0x100; n++) {
        Spc spc;
        spc.load(image);
        spc.render(int(RATE * 0.1));
        play_effect(spc, n);
        std::vector<s16> buf((size_t)int(RATE * 0.6) * 2);
        spc.play(buf.data(), (int)buf.size());
        if (peak(buf) >= 300) {
            found.push_back(n);
            list.push(n);
        }
    }
    cache_put(key, list);
    return found;
}

class SquareRom : public SnesSet {
public:
    SquareGame game;

    SquareRom(const std::string& path, const Bytes& data, SquareGame g, const Progress& progress) : game(std::move(g)) {
        this->path = path;
        rom = data;
        game.rom = &rom;
        title = snes::title(rom);
        // The driver's counters that run whatever the music does: left out of the loop watch.
        loop_ignore = {0x26, 0x28, 0x2A, 0x2C, 0x2E, 0x30, 0x32, 0x34, 0x48, 0x49, 0xBD, 0xD8};
        for (size_t index = 0; index < game.songs.size(); index++) {
            auto [number, tracks] = game.songs[index];
            auto s = std::make_unique<SnesSong>();
            s->name = fmt("Song %02X", number);
            const Json& known = resource_json("snes_names.json")[header_title(rom)]["music"][std::to_string(number)];
            if (known.is_string()) s->name = fmt("%02X ", number) + known.str();
            s->number = (int)index + 1;
            s->bank = fmt("%02X", number);
            s->game = "Music";
            s->number_in_game = number;
            s->tracks = tracks;
            add(std::move(s));
        }
        auto effects = find_effects(game, progress);
        for (size_t k = 0; k < effects.size(); k++) {
            auto s = std::make_unique<SnesSong>();
            s->name = fmt("Effect %02X", effects[k]);
            s->number = int(game.songs.size() + k + 1);
            s->kind = "sfx";
            s->game = "Sound effects";
            s->number_in_game = effects[k];
            s->is_music = false;
            s->tracks = 1;
            add(std::move(s));
        }
        log.push_back(fmt("%s: %zu songs and %zu sound effects - Square's sound driver (Chrono Trigger's build), found "
                          "in the ROM; each song is sent to the emulated sound chip as the game sends it",
                          title.c_str(), game.songs.size(), effects.size()));
    }

    Bytes spc_image(const SnesSong&) override { return snes::spc_image(game.image, game.entry); }

    bool prelude(SnesRenderer& r, const SnesSong& song) override {
        r.spc.load(spc_image(song));
        r.render(RATE / 10);   // the driver sets itself up
        if (song.kind == "sfx") play_effect(r.spc, song.number_in_game);
        else send_song(game, song.number_in_game, r.spc);
        return true;
    }

    Lines describe(const Song& song) override {
        auto& s = static_cast<const SnesSong&>(song);
        int number = s.number_in_game;
        if (s.kind == "sfx")
            return {s.name, "",
                    fmt("Sound effect 0x%02X: the driver's command 0x%02X with the number on port 1 and the pan "
                        "(0x%02X, the middle) on port 2, as the game asks for its effects. The effects' samples are "
                        "sent with the driver as the game starts.",
                        number, EFFECT, CENTRE)};
        long at;
        int length, volume, delay;
        game.song_place(number, at, length);
        game.settings(number, volume, delay);
        auto samples = game.samples(number);
        std::string list;
        for (size_t i = 0; i < samples.size(); i++) list += (i ? ", " : "") + std::to_string(samples[i]);
        if (list.empty()) list = "none";
        int top = 0x20 + std::max(0, (int)samples.size() - 1);
        return {s.name, "",
                fmt("Song 0x%02X of the game: %s bytes at ROM 0x%lX, sent to 0x%04X in the sound chip's memory; %d tracks",
                    number, thousands(length).c_str(), at, game.song_dest, s.tracks),
                fmt("Its samples: %s (of %d), sent from 0x%04X on, as its instruments 0x20 to 0x%02X", list.c_str(),
                    game.sample_count, game.sample_start, top),
                fmt("Volume %d of 255, echo delay %d (%d ms)", volume, delay, delay * 16), "",
                fmt("The game's sound routines are at ROM 0x%lX; the driver and the data every song has are sent as the "
                    "game starts (%zu blocks), and each song is sent when asked for, through the ports, as the game's "
                    "routine does. Played on blargg's "
                    "SPC700 + S-DSP emulator (snes_spc).",
                    game.code & ~0xFFFL, game.blocks.size())};
    }
};

}  // namespace

std::unique_ptr<SoundSet> open_square(const std::string& path, const Bytes& rom, const Progress& progress) {
    auto game = scan(rom);
    if (!game) return nullptr;
    return std::make_unique<SquareRom>(path, rom, std::move(*game), progress);
}

}  // namespace snes
