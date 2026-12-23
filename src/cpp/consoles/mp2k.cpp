// GBA games using Nintendo's MusicPlayer2000 sound driver ("Sappy", the m4a library), as mp2k.py:
// the song table found the way GBA Mus Ripper's sappy_detector does, the songs, voice groups and
// samples it points at, and a model of the driver - the sequencer (MPlayMain and the ply_*
// commands), the DirectSound mixer with its envelopes and reverb (SoundMainRAM), and the four chip
// channels (CgbSound) - plus the Pokemon cries.
#include <algorithm>
#include <cmath>
#include <set>
#include <unordered_map>

#include "../core/soundset.h"
#include "gba_audio.h"

namespace gba {

namespace {

const u32 ROM_BASE = 0x08000000;
const int SAMPLE_RATES[13] = {0, 5734, 7884, 10512, 13379, 15768, 18157, 21024, 26758, 31536, 36314, 40137, 42048};
const int SAMPLES_PER_FRAME[13] = {0, 96, 132, 176, 224, 264, 304, 352, 448, 528, 608, 672, 704};
const int PCM_DMA_BUF_SIZE = 1584;
const int CLOCK_TABLE[49] = {0,  1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 11, 12, 13, 14, 15, 16,
                             17, 18, 19, 20, 21, 22, 23, 24, 28, 30, 32, 36, 40, 42, 44, 48, 52,
                             54, 56, 60, 64, 66, 68, 72, 76, 78, 80, 84, 88, 90, 92, 96};
const int DELTA_TABLE[16] = {0, 1, 4, 9, 16, 25, 36, 49, -64, -49, -36, -25, -16, -9, -4, -1};
const double CGB3_VOLUME[16] = {0.0, 0.0, 0.25, 0.25, 0.25, 0.25, 0.5, 0.5, 0.5, 0.5, 0.75, 0.75, 0.75, 0.75, 1.0, 1.0};

const int TYPE_CGB = 0x07, TYPE_FIX = 0x08, TYPE_REV = 0x10, TYPE_CMP = 0x20, TYPE_SPL = 0x40, TYPE_RHY = 0x80;
const int SF_START = 0x80, SF_STOP = 0x40, SF_LOOP = 0x10, SF_IEC = 0x04, SF_ENV = 0x03;
const int SF_ON = SF_START | SF_STOP | SF_IEC | SF_ENV;
const int ENV_ATTACK = 3, ENV_DECAY = 2, ENV_SUSTAIN = 1, ENV_RELEASE = 0;

const u8 SELECTSONG[30] = {0x00, 0xB5, 0x00, 0x04, 0x07, 0x4A, 0x08, 0x49, 0x40, 0x0B, 0x40, 0x18, 0x83, 0x88, 0x59,
                           0x00, 0xC9, 0x18, 0x89, 0x00, 0x89, 0x18, 0x0A, 0x68, 0x01, 0x68, 0x10, 0x1C, 0x00, 0xF0};
const u8 SELECTSONG_NEW[30] = {0x00, 0xB5, 0x00, 0x04, 0x07, 0x4B, 0x08, 0x49, 0x40, 0x0B, 0x40, 0x18, 0x82, 0x88, 0x51,
                               0x00, 0x89, 0x18, 0x89, 0x00, 0xC9, 0x18, 0x0A, 0x68, 0x01, 0x68, 0x10, 0x1C, 0x00, 0xF0};

bool is_rom_pointer(u32 value, size_t size) { return (value >> 25) == (ROM_BASE >> 25) && (value & 0x1FFFFFF) < size; }
std::string address(u64 value) { return value ? fmt("0x%08llX", (unsigned long long)value) : "-"; }
long long floormod(long long a, long long b) {
    long long r = a % b;
    if (r != 0 && ((r < 0) != (b < 0))) r += b;
    return r;
}
double pymod(double a, double b) {
    double r = std::fmod(a, b);
    if (r != 0 && ((r < 0) != (b < 0))) r += b;
    return r;
}

// ------------------------------------------------------------------ data

struct Mp2kSample {
    u32 address = 0;
    std::string name;
    bool compressed = false, looped = false;
    u32 freq = 0;
    long long size = 0, loop_start = 0;
    std::vector<long long> pcm;            // size + 1 values
    double sample_rate = 0;
    std::vector<long long> reversed_;
    std::vector<double> hq_[2];
    bool has_hq_[2] = {false, false};

    Mp2kSample(const Bytes& rom, u32 addr) {
        size_t offset = addr - ROM_BASE;
        int kind = le16(&rom[offset]), status = le16(&rom[offset + 2]);
        freq = le32(&rom[offset + 4]);
        u32 loop = le32(&rom[offset + 8]);
        size = le32(&rom[offset + 12]);
        address = addr;
        name = fmt("sample_%08x", addr);
        compressed = kind == 1;
        looped = (status & 0xC000) != 0;
        loop_start = looped ? std::min<long long>(loop, size) : 0;
        size_t start = offset + 16;
        if (compressed) {
            long long blocks = (size + 63) / 64;
            long long count = std::min<long long>(blocks * 33, (long long)rom.size() - (long long)start);
            long long whole = count / 33;
            for (long long b = 0; b < whole; b++) {
                const u8* d = &rom[start + b * 33];
                long long base = d[0] > 127 ? d[0] - 256 : d[0];
                pcm.push_back(base);
                long long value = base;
                for (int k = 0; k < 63; k++) {
                    int nibble = k == 0 ? d[1] & 0xF : (k % 2 ? d[2 + (k - 1) / 2] >> 4 : d[2 + (k - 1) / 2] & 0xF);
                    value += DELTA_TABLE[nibble];
                    pcm.push_back(((value + 128) & 0xFF) - 128);
                }
            }
            if ((long long)pcm.size() > size) pcm.resize(size + 1);
        } else {
            long long count = std::min<long long>(size + 1, (long long)rom.size() - (long long)start);
            for (long long i = 0; i < count; i++) pcm.push_back((s8)rom[start + i]);
        }
        if ((long long)pcm.size() < size + 1) pcm.resize(size + 1, 0);
        if (looped && compressed) pcm[size] = pcm[loop_start];
        sample_rate = freq / 1024.0;
    }

    const std::vector<long long>& reversed() {
        if (reversed_.empty()) {
            for (long long i = size - 1; i >= 0; i--) reversed_.push_back(pcm[i]);
            reversed_.push_back(0);
        }
        return reversed_;
    }

    const std::vector<double>& hq_data(bool reverse) {
        if (!has_hq_[reverse]) {
            const std::vector<long long>& src = reverse ? reversed() : pcm;
            size_t n = (size_t)std::min<long long>(std::max<long long>(size, 1), (long long)src.size());
            std::vector<double> body(src.begin(), src.begin() + n);
            std::vector<double> tail(4, 0.0);
            if (looped && !reverse && loop_start < size) {
                size_t span = body.size() - (size_t)loop_start;
                for (size_t i = 0; i < 4; i++) tail[i] = body[(size_t)loop_start + i % span];
            }
            auto& out = hq_[reverse];
            out.push_back(body[0] / 128.0);
            for (double v : body) out.push_back(v / 128.0);
            for (double v : tail) out.push_back(v / 128.0);
            has_hq_[reverse] = true;
        }
        return hq_[reverse];
    }
};

struct Voice {
    u32 address = 0;
    int type = 0, key = 0, length = 0, pan_sweep = 0;
    u32 wav = 0;
    int attack = 0, decay = 0, sustain = 0, release = 0;
    u32 keysplit = 0;
    Voice() = default;
    Voice(const Bytes& rom, u32 addr) {
        const u8* p = &rom[addr - ROM_BASE];
        type = p[0];
        key = p[1];
        length = p[2];
        pan_sweep = p[3];
        wav = le32(p + 4);
        attack = p[8];
        decay = p[9];
        sustain = p[10];
        release = p[11];
        keysplit = le32(p + 8);
        address = addr;
    }
    int cgb() const { return type & (TYPE_SPL | TYPE_RHY) ? 0 : type & TYPE_CGB; }
};

struct ScanInfo {
    int tempo = 0;
    bool loops = false;
    std::set<int> voices;
    int notes = 0;
};

// A track's commands in storage order (calls followed once), without playing them.
ScanInfo scan_track(const Bytes& rom, u32 pointer, long limit = 200000) {
    ScanInfo info;
    std::vector<long long> todo{(long long)pointer};
    std::set<long long> seen;
    long long size = (long long)rom.size();
    while (!todo.empty()) {
        long long ptr = todo.back() - ROM_BASE;
        todo.pop_back();
        if (seen.count(ptr) || !(0 <= ptr && ptr < size)) continue;
        seen.insert(ptr);
        int running = 0;
        long steps = 0;
        while (0 <= ptr && ptr < size && steps < limit) {
            steps++;
            int cmd = rom[ptr];
            if (cmd < 0x80) {
                cmd = running;
                if (cmd < 0xBD) break;
            } else {
                ptr++;
                if (cmd >= 0xBD) running = cmd;
            }
            if (cmd <= 0xB0 && cmd >= 0x80) continue;
            if (cmd >= 0xCF) {
                info.notes++;
                for (int i = 0; i < 3; i++) {
                    if (ptr < size && rom[ptr] < 0x80) ptr++;
                    else break;
                }
            } else if (cmd == 0xB1 || cmd == 0xB6 || cmd == 0xB7 || cmd == 0xB8) {
                break;
            } else if (cmd == 0xB2) {
                if (ptr + 4 <= size) {
                    long long target = (long long)le32(&rom[ptr]) - ROM_BASE;
                    info.loops = info.loops || target <= ptr;
                }
                break;
            } else if (cmd == 0xB3) {
                if (ptr + 4 > size) break;
                todo.push_back(le32(&rom[ptr]));
                ptr += 4;
            } else if (cmd == 0xB5) {
                ptr += 5;
            } else if (cmd == 0xB9) {
                ptr += 3;
            } else if (cmd == 0xBB) {
                if (ptr >= size) break;
                if (!info.tempo) info.tempo = rom[ptr] * 2;
                ptr++;
            } else if (cmd == 0xBD) {
                if (ptr >= size) break;
                info.voices.insert(rom[ptr]);
                ptr++;
            } else if (cmd == 0xCC) {
                ptr += 2;
            } else if (cmd == 0xCD) {
                if (ptr >= size) break;
                int sub = rom[ptr];
                ptr += 1 + (sub == 1 ? 4 : sub == 0x0C ? 2 : sub == 0x0D ? 4 : 1);
            } else if (cmd == 0xCE) {
                if (ptr < size && rom[ptr] < 0x80) ptr++;
            } else if (cmd == 0xB4) {
                continue;
            } else {
                ptr++;
            }
        }
    }
    return info;
}

class Mp2kRom;

struct Mp2kEntry : Song {
    // a song table entry...
    u32 header_address = 0;
    int player = 0, priority = 0, reverb = 0, blocks = 0;
    u32 voicegroup = 0;
    std::vector<u32> track_pointers;
    int bank_index = 0;
    bool scanned = false;
    int scan_tempo = 0;
    bool scan_loops = false;
    // ...or a Pokemon cry
    int index = 0;
    Voice voice;
    Mp2kSample* sample = nullptr;

    Bytes cry_code(double fps) const {
        double seconds = sample ? sample->size / std::max(1.0, sample->sample_rate) : 1.0;
        long long ticks = (long long)(seconds * fps) + 2;
        Bytes code{0xBE, 127, 0xBF, 64, 0xCF, 60, 127};
        while (ticks > 0) {
            int index = 0;
            for (int i = 0; i < 49; i++)
                if (CLOCK_TABLE[i] <= ticks) index = i;
            code.push_back((u8)(0x80 + index));
            ticks -= CLOCK_TABLE[index];
        }
        code.push_back(0xCE);
        code.push_back(60);
        code.push_back(0xB1);
        return code;
    }
};

template <typename T>
struct OrderedNames {
    std::vector<std::pair<std::string, T*>> items;
    std::unordered_map<std::string, size_t> index;
    bool has(const std::string& k) const { return index.count(k) != 0; }
    void set(const std::string& k, T* v) {
        auto it = index.find(k);
        if (it != index.end()) items[it->second].second = v;
        else {
            index[k] = items.size();
            items.push_back({k, v});
        }
    }
};


// ------------------------------------------------------------------ the ROM

class Mp2kRom : public SoundSet {
public:
    Bytes rom;
    std::vector<u32> words;
    std::string game_code;
    std::vector<int> players;
    u64 engine_address = 0;
    u32 params = 0;
    int reverb = 0, max_channels = 5, master_volume = 15, rate_index = 4, sample_rate = 13379, samples_per_frame = 224,
        dac_bits = 8;
    size_t song_table_offset = 0;
    u64 song_table_address = 0, cry_table_address = 0;
    std::vector<Mp2kEntry*> song_table;
    std::vector<u32> voicegroups;
    int music_player = 0;
    std::string names_source;
    std::vector<Mp2kEntry*> cries;

    Mp2kRom(const std::string& p, long forced_table, const Progress& progress) {
        path = p;
        kind = "mp2k";
        rom = read_file(p);
        if (rom.size() % 4) rom.resize(rom.size() + 4 - rom.size() % 4, 0);
        {
            std::string t;
            for (size_t i = 0xA0; i < 0xAC && i < rom.size(); i++) t += (char)rom[i];
            while (!t.empty() && t.back() == 0) t.pop_back();
            title = t;
            for (size_t i = 0xAC; i < 0xB0 && i < rom.size(); i++) game_code += (char)rom[i];
        }
        words.resize(rom.size() / 4);
        memcpy(words.data(), rom.data(), words.size() * 4);
        if (progress) progress("Looking for the MusicPlayer2000 sound driver...");
        detect(forced_table);
        if (progress) progress("Reading the song table...");
        read_songs();
        const Json* known = names();
        find_cries(known && known->has("cries") ? &(*known)["cries"] : nullptr);
        size_t count = 0;
        for (auto& [n, s] : entries_.items) count += !s->is_cry;
        log.push_back(fmt("%zu songs", count) + (cries.empty() ? "" : fmt(" and %zu cries", cries.size())) +
                      fmt(", %zu voice groups, %d Hz, %d voices", voicegroups.size(), sample_rate, max_channels));
        for (auto& [n, s] : entries_.items) {
            auto it = owned_.find(s);
            if (it != owned_.end()) {
                add(std::unique_ptr<Song>(it->second.release()));
                owned_.erase(it);
            }
        }
    }

    u32 u32_at(size_t offset) const { return offset + 4 <= rom.size() ? le32(&rom[offset]) : 0; }

    // -------------------------------------------------------------- detection

    bool valid_params(long long offset) const {
        if (offset < 0 || offset + 12 > (long long)rom.size()) return false;
        u32 word = u32_at(offset), count = u32_at(offset + 4), table = u32_at(offset + 8);
        int polyphony = (word >> 8) & 0xF, volume = (word >> 12) & 0xF, rate = (word >> 16) & 0xF;
        int dac = 17 - (int)((word >> 20) & 0xF);
        u64 song_table = (u64)(table & 0x3FFFFFF) + 12ull * count;
        return volume != 0 && polyphony <= 12 && 6 <= dac && dac <= 9 && 1 <= rate && rate <= 12 &&
               song_table < rom.size() && count < 256 && (word & 0xFF000000) == 0;
    }

    long long first_song(size_t offset) const {
        for (size_t index = 0; index < 4096; index++) {
            size_t at = offset + 8 * index;
            if (at + 4 > rom.size()) return -1;
            u32 pointer = u32_at(at);
            if (pointer == 0) continue;
            return is_rom_pointer(pointer, rom.size()) ? pointer : -1;
        }
        return -1;
    }

    bool valid_header(u32 addr) const {
        long long offset = (long long)addr - ROM_BASE;
        if (!(0 <= offset && offset <= (long long)rom.size() - 8)) return false;
        int count = rom[offset];
        if (count > 16 || offset + 8 + 4 * count > (long long)rom.size()) return false;
        u32 group = u32_at(offset + 4);
        if (count && !is_rom_pointer(group, rom.size())) return false;
        for (int i = 0; i < count; i++)
            if (!is_rom_pointer(u32_at(offset + 8 + 4 * i), rom.size())) return false;
        return true;
    }

    int rate_by_shape() const {
        for (size_t ref = 0; ref < words.size(); ref++) {
            if (words[ref] != 0x040000BC) continue;
            size_t lo = ref >= 0x40 ? ref - 0x40 : 0, hi = std::min(words.size(), ref + 0x40);
            for (size_t i = lo; i < hi; i++)
                for (int r = 1; r < 13; r++)
                    if (words[i] == (u32)SAMPLE_RATES[r]) return r;
        }
        return 0;
    }

    long long table_by_shape() const {
        size_t n = words.size(), size = rom.size();
        std::vector<char> entry(n, 0);
        for (size_t i = 0; i + 1 < n; i++) {
            u32 w = words[i], next = words[i + 1];
            entry[i] = is_rom_pointer(w, size) && (next & 0xFFFF) < 32 && (next >> 16) < 32;
        }
        long long best_offset = -1, best_length = -1;
        for (int parity = 0; parity < 2; parity++) {
            std::vector<std::pair<long long, long long>> runs;   // (start, end) in the column
            long long column = 0, start = -1;
            for (size_t i = parity; i < n; i += 2, column++) {
                if (entry[i] && start < 0) start = column;
                if (!entry[i] && start >= 0) {
                    runs.push_back({start, column});
                    start = -1;
                }
            }
            if (start >= 0) runs.push_back({start, column});
            std::stable_sort(runs.begin(), runs.end(),
                             [](auto& a, auto& b) { return a.first - a.second < b.first - b.second; });
            if (runs.size() > 12) runs.resize(12);
            for (auto [s, e] : runs) {
                long long length = e - s;
                if (length < 32 || (best_length >= 0 && length <= best_length)) continue;
                long long offset = (parity + 2 * s) * 4;
                int good = 0, total = (int)std::min<long long>(length, 64);
                for (int i = 0; i < total; i++) good += valid_header(words[offset / 4 + 2 * i]);
                if (good >= 0.8 * total) {
                    best_offset = offset;
                    best_length = length;
                }
            }
        }
        return best_offset;
    }

    std::vector<long long> params_by_shape() const {
        std::vector<long long> found;
        for (size_t index = 0; index + 2 < words.size(); index++) {
            if ((words[index] & 0xFF000000) != 0 || words[index + 1] < 1 || words[index + 1] > 16 ||
                (words[index + 2] >> 25) != (ROM_BASE >> 25))
                continue;
            long long at = (long long)index * 4;
            if (!valid_params(at)) continue;
            u32 count = words[index + 1];
            size_t table = words[index + 2] & 0x1FFFFFF;
            if (table + 12 * count > rom.size()) continue;
            bool ram = true;
            for (u32 i = 0; i < count && ram; i++) {
                u32 a = u32_at(table + 12 * i), b = u32_at(table + 12 * i + 4);
                ram = 0x02000000 <= a && a < 0x04000000 && 0x02000000 <= b && b < 0x04000000;
            }
            if (ram) {
                found.push_back(at);
                if (found.size() >= 4) break;
            }
        }
        return found;
    }

    void detect(long forced_table) {
        size_t size = rom.size();
        long long table = -1, selectsong = -1;
        size_t search = 0;
        while (forced_table < 0) {
            long a = find_bytes(rom, SELECTSONG, 30, search), b = find_bytes(rom, SELECTSONG_NEW, 30, search);
            if (a < 0 && b < 0) break;
            long candidate = a < 0 ? b : b < 0 ? a : std::min(a, b);
            u32 addr = u32_at(candidate + 40);
            if (is_rom_pointer(addr, size) && first_song(addr & 0x1FFFFFF) >= 0) {
                selectsong = candidate;
                table = addr & 0x1FFFFFF;
                break;
            }
            search = candidate + 1;
        }
        if (forced_table >= 0) {
            table = forced_table >= (long)ROM_BASE ? forced_table - ROM_BASE : forced_table;
            log.push_back(fmt("song table given: 0x%08llx", (unsigned long long)(ROM_BASE + table)));
        } else if (selectsong >= 0) {
            log.push_back(fmt("SelectSong at 0x%08llx", (unsigned long long)(ROM_BASE + selectsong)));
        } else {
            table = table_by_shape();
            if (table < 0) throw Error("no MusicPlayer2000 (Sappy) sound driver or song table found in this ROM");
            log.push_back("SelectSong not found; song table recognised by its shape");
        }
        bool have_word = false;
        u32 word = 0;
        std::vector<long long> places;
        if (selectsong >= 0) {
            long long main = selectsong;
            for (long long at = selectsong; at > std::max<long long>(selectsong - 0x20, 0); at--)
                if (rom[at] == 0x00 && at + 1 < (long long)size && rom[at + 1] == 0xB5) main = at;
            places = {main - 16, main - 32};
        }
        for (long long at : params_by_shape()) places.push_back(at);
        for (long long at : places) {
            if (!valid_params(at)) continue;
            word = u32_at(at);
            u32 count = u32_at(at + 4), player_table = u32_at(at + 8);
            for (u32 i = 0; i < count; i++) {
                size_t entry = (player_table & 0x1FFFFFF) + 12 * i;
                players.push_back(entry + 9 <= size ? rom[entry + 8] : 0);
            }
            engine_address = ROM_BASE + at;
            have_word = true;
            break;
        }
        if (!have_word) {
            int index = rate_by_shape();
            word = 0x0090FC00 | ((index ? index : 4) << 16);
            int rate = SAMPLE_RATES[index ? index : 4];
            log.push_back(fmt("engine parameters not found; %d Hz (", rate) +
                          (index ? "read from the sound code" : "assumed") + ") and 12 voices");
        }
        params = word;
        reverb = word & 0x80 ? word & 0x7F : 0;
        max_channels = (word >> 8) & 0xF ? (word >> 8) & 0xF : 5;
        master_volume = (word >> 12) & 0xF ? (word >> 12) & 0xF : 15;
        rate_index = (word >> 16) & 0xF ? (word >> 16) & 0xF : 4;
        if (rate_index > 12) rate_index = 4;
        sample_rate = SAMPLE_RATES[rate_index];
        samples_per_frame = SAMPLES_PER_FRAME[rate_index];
        dac_bits = 17 - (int)((word >> 20) & 0xF);
        song_table_offset = (size_t)table;
        song_table_address = ROM_BASE + table;
    }

    // -------------------------------------------------------------- songs

    OrderedNames<Mp2kEntry> entries_;
    std::unordered_map<Mp2kEntry*, std::unique_ptr<Mp2kEntry>> owned_;

    Mp2kEntry* new_entry() {
        auto e = std::make_unique<Mp2kEntry>();
        Mp2kEntry* raw = e.get();
        owned_[raw] = std::move(e);
        return raw;
    }

    const Json* names() const {
        const Json& table = resource_json("mp2k_names.json");
        if (!table.is_object()) return nullptr;
        if (table.has(game_code) && table[game_code].size()) return &table[game_code];
        for (auto& code : table.keys())
            if (code.substr(0, 3) == game_code.substr(0, 3) && table[code].size()) return &table[code];
        return nullptr;
    }

    void read_songs() {
        size_t size = rom.size();
        size_t table = song_table_offset;
        while (table + 4 <= size && u32_at(table) == 0) table += 4;
        song_table_offset = table;
        song_table_address = ROM_BASE + table;
        log.push_back(fmt("song table at 0x%08llx", (unsigned long long)song_table_address));
        std::vector<std::pair<u32, int>> entries;
        size_t at = table;
        while (at + 8 <= size) {
            u32 pointer = u32_at(at);
            int player = le16(&rom[at + 4]);
            if (pointer == 0 && player < 32 && at + 16 <= size) {
                u32 following = u32_at(at + 8);
                if (is_rom_pointer(following, size) && valid_header(following)) {
                    entries.push_back({0, player});
                    at += 8;
                    continue;
                }
            }
            if (pointer == 0 || !is_rom_pointer(pointer, size)) break;
            entries.push_back({pointer, player});
            at += 8;
        }
        u32 end = ROM_BASE + (u32)at;
        int empty = 0, invalid = 0;
        std::set<u32> groups;
        OrderedNames<Mp2kEntry> songs;
        for (size_t number = 0; number < entries.size(); number++) {
            auto [pointer, player] = entries[number];
            Mp2kEntry* song = nullptr;
            if (pointer == 0) empty++;
            else if (pointer == end || !valid_header(pointer)) invalid++;
            else {
                size_t offset = pointer - ROM_BASE;
                int count = rom[offset];
                if (count == 0) empty++;
                else {
                    song = new_entry();
                    song->number = (int)number;
                    song->name = fmt("song_%04zu", number);
                    song->address = pointer;
                    song->header_address = pointer;
                    song->player = player;
                    song->blocks = rom[offset + 1];
                    song->priority = rom[offset + 2];
                    song->reverb = rom[offset + 3];
                    song->voicegroup = u32_at(offset + 4);
                    for (int i = 0; i < count; i++) song->track_pointers.push_back(u32_at(offset + 8 + 4 * i));
                }
            }
            song_table.push_back(song);
            if (song) {
                songs.set(song->name, song);
                groups.insert(song->voicegroup);
            }
        }
        if (songs.items.empty()) throw Error("found a MusicPlayer2000 song table, but no playable song in it");
        if (const Json* known = names()) {
            names_source = (*known)["source"].str("");
            OrderedNames<Mp2kEntry> renamed;
            for (auto& [n, song] : songs.items) {
                std::string key = std::to_string(song->number);
                std::string name = (*known)["songs"].has(key) ? (*known)["songs"][key].str("") : "";
                if (!name.empty() && !renamed.has(name)) song->name = name;
                renamed.set(song->name, song);
            }
            songs = renamed;
        }
        voicegroups.assign(groups.begin(), groups.end());
        std::unordered_map<u32, int> index;
        for (size_t i = 0; i < voicegroups.size(); i++) index[voicegroups[i]] = (int)i;
        music_player = 0;
        for (size_t i = 0; i < players.size(); i++)
            if (players[i] > players[music_player]) music_player = (int)i;
        for (auto& [n, song] : songs.items) {
            song->bank_index = index[song->voicegroup];
            song->bank = std::to_string(song->bank_index);
            song->is_music = song->player == music_player || song->track_pointers.size() >= 4;
            song->tracks = (int)song->track_pointers.size();
            scan(*song);
            song->tempo = song->scan_tempo;
            song->loops = song->scan_loops;
            long long start = *std::min_element(song->track_pointers.begin(), song->track_pointers.end());
            long long stop = (long long)song->header_address + 8 + 4 * (long long)song->track_pointers.size();
            song->size = 0 < stop - start && stop - start < 0x100000 ? stop - start : 8 + 4 * (long long)song->track_pointers.size();
        }
        entries_ = songs;
        log.push_back(fmt("%zu table entries (%d empty, %d invalid), %zu music players", entries.size(), empty, invalid,
                          players.size()));
    }

    void scan(Mp2kEntry& song) {
        if (song.scanned) return;
        ScanInfo info = scan_track(rom, song.track_pointers[0]);
        song.scan_tempo = info.tempo;
        song.scan_loops = info.loops;
        song.scanned = true;
    }

    std::set<int> voices_used(const Mp2kEntry& song) const {
        std::set<int> voices;
        for (u32 p : song.track_pointers)
            for (int v : scan_track(rom, p).voices) voices.insert(v);
        return voices;
    }

    // -------------------------------------------------------------- cries

    std::vector<std::pair<size_t, long long>> voice_runs(const std::vector<char>& mask_in, long long minimum = 50) const {
        size_t n = words.size(), size = rom.size();
        std::vector<char> entry = mask_in;
        for (size_t i = 0; i + 1 < n; i++) entry[i] = entry[i] && is_rom_pointer(words[i + 1], size);
        if (n) entry[n - 1] = 0;
        std::vector<std::pair<size_t, long long>> runs;
        for (size_t phase = 0; phase < 3; phase++) {
            std::vector<long long> column;
            for (size_t i = phase, k = 0; i < n; i += 3, k++)
                if (entry[i]) column.push_back((long long)k);
            if (column.empty()) continue;
            long long start = column[0], prev = column[0];
            for (size_t c = 1; c <= column.size(); c++) {
                bool last = c == column.size();
                if (!last) {
                    long long index = column[c];
                    long long gap = index - prev;
                    size_t lo = phase + 3 * (prev + 1), hi = phase + 3 * index;
                    bool blank = true;
                    for (size_t i = lo; i < hi && i < n && blank; i++) blank = words[i] == 0;
                    if (gap <= 4 || (gap <= 40 && blank)) {
                        prev = index;
                        continue;
                    }
                }
                if (prev - start + 1 >= minimum) runs.push_back({(phase + 3 * start) * 4, prev - start + 1});
                if (!last) start = prev = column[c];
            }
        }
        return runs;
    }

    double playable_cries(size_t offset, long long count) {
        int good = 0;
        long long total = std::min<long long>(count, 32);
        for (long long i = 0; i < total; i++) {
            const Voice* v = voice(ROM_BASE + (u32)offset + 12 * (u32)i);
            if (v && !(v->type & (TYPE_RHY | TYPE_SPL | TYPE_CGB)) && sample(v->wav)) good++;
        }
        return (double)good / std::max<long long>(1, total);
    }

    void find_cries(const Json* known_names) {
        size_t n = words.size();
        std::vector<char> mask(n);
        bool found = false;
        size_t offset = 0;
        long long count = 0;
        for (size_t i = 0; i < n; i++) mask[i] = (words[i] & 0xFFFF00FF) == 0x20;
        long long best_refs = -1, best_count = -1;
        for (auto [off, cnt] : voice_runs(mask)) {
            if (playable_cries(off, cnt) < 0.5) continue;
            long long refs = 0;
            u32 a = ROM_BASE + (u32)off, b = a - 12;
            for (u32 w : words) refs += w == a || w == b;
            if (!found || refs > best_refs || (refs == best_refs && cnt > best_count)) {
                found = true;
                best_refs = refs;
                best_count = cnt;
                offset = off;
                count = cnt;
            }
        }
        if (!found) {
            for (size_t i = 0; i < n; i++) mask[i] = (words[i] & 0xFFFF00FF) == 0x30;
            for (auto [off, cnt] : voice_runs(mask, 300)) {
                long long start = (long long)off - 12 * cnt;
                if (start >= 0 && playable_cries(start, cnt) >= 0.5) {
                    found = true;
                    offset = start;
                    count = cnt;
                    break;
                }
            }
        }
        if (!found) {
            for (size_t i = 0; i < n; i++) mask[i] = words[i] == 0x3C00 && (i + 2 >= n || words[i + 2] == 0x00FF00FF);
            auto runs = voice_runs(mask, 300);
            std::stable_sort(runs.begin(), runs.end(), [](auto& a, auto& b) { return a.second > b.second; });
            for (auto [off, cnt] : runs)
                if (playable_cries(off, cnt) >= 0.5) {
                    found = true;
                    offset = off;
                    count = cnt;
                    break;
                }
        }
        if (!found) return;
        cry_table_address = ROM_BASE + offset;
        bool known = known_names && known_names->is_array() && (long long)known_names->size() == count;
        int width = std::max(3, (int)std::to_string(count).size());
        for (long long i = 0; i < count; i++) {
            const Voice* v = voice(ROM_BASE + (u32)offset + 12 * (u32)i);
            if (!v || v->type & (TYPE_RHY | TYPE_SPL | TYPE_CGB) || !sample(v->wav)) continue;
            std::string name = fmt("cry_%0*lld", width, i + 1) + (known ? "_" + (*known_names)[(size_t)i].str("") : "");
            Mp2kEntry* cry = new_entry();
            cry->is_cry = true;
            cry->index = (int)i;
            cry->voice = *v;
            cry->sample = sample(v->wav);
            cry->name = name;
            cry->number = -1;
            cry->address = v->address;
            cry->player = -1;
            cry->track_pointers = {0};
            cry->tracks = 1;
            cry->bank = "-";
            cry->is_music = false;
            cry->loops = false;
            cry->size = cry->sample->size;
            cries.push_back(cry);
            entries_.set(name, cry);
        }
        log.push_back(fmt("%zu cries in the table at 0x%08llx", cries.size(), (unsigned long long)cry_table_address));
    }

    // -------------------------------------------------------------- voices and samples

    std::unordered_map<u32, std::unique_ptr<Voice>> voices_;
    std::unordered_map<u32, std::unique_ptr<Mp2kSample>> samples_;

    const Voice* voice(u32 addr) {
        auto it = voices_.find(addr);
        if (it != voices_.end()) return it->second.get();
        std::unique_ptr<Voice> v;
        if (is_rom_pointer(addr, rom.size()) && (size_t)(addr - ROM_BASE) + 12 <= rom.size())
            v = std::make_unique<Voice>(rom, addr);
        return (voices_[addr] = std::move(v)).get();
    }

    Mp2kSample* sample(u32 addr) {
        auto it = samples_.find(addr);
        if (it != samples_.end()) return it->second.get();
        std::unique_ptr<Mp2kSample> s;
        size_t offset = addr - ROM_BASE;
        if (is_rom_pointer(addr, rom.size()) && offset + 16 <= rom.size()) {
            int kind = le16(&rom[offset]);
            u32 freq = le32(&rom[offset + 4]), size = le32(&rom[offset + 12]);
            if ((kind == 0 || kind == 1) && 0 < size && size < 0x400000 && 0 < freq && freq < 0x10000000 &&
                offset + 16 + (kind == 0 ? size : size / 2) <= rom.size() + 64)
                s = std::make_unique<Mp2kSample>(rom, addr);
        }
        return (samples_[addr] = std::move(s)).get();
    }

    std::string describe_voice(u32 group, int program) {
        const Voice* v = voice(group + 12 * program);
        if (!v) return "outside the ROM";
        std::string at = "at " + address(v->address);
        if (v->type & TYPE_RHY) return "drum kit " + at + ", sounds at " + address(v->wav);
        if (v->type & TYPE_SPL)
            return "key split " + at + ", sounds at " + address(v->wav) + ", key table at " + address(v->keysplit);
        int cgb = v->type & TYPE_CGB;
        if (cgb) {
            static const char* duty[4] = {"12.5", "25", "50", "75"};
            static const char* names[5] = {"sample", "pulse 1", "pulse 2", "wave", "noise"};
            std::string extra = cgb <= 2 ? std::string(", duty ") + duty[v->wav & 3] + "%"
                                : cgb == 3 ? ", wave data at " + address(v->wav)
                                : cgb == 4 ? (v->wav & 1 ? ", short noise" : ", noise")
                                           : "";
            return std::string("chip sound, ") + (cgb <= 4 ? names[cgb] : "?") + " channel " + at + extra;
        }
        Mp2kSample* s = sample(v->wav);
        if (!s) return "sample " + at + " -> invalid sample pointer " + address(v->wav);
        Lines flags;
        if (v->type & TYPE_FIX) flags.push_back("fixed pitch");
        if (v->type & TYPE_REV) flags.push_back("reversed");
        if (v->type & TYPE_CMP) flags.push_back("cry");
        if (s->compressed) flags.push_back("compressed");
        return "sample " + at + " -> " + address(s->address) + fmt(" (%.0f Hz at middle C, ", s->sample_rate) +
               thousands(s->size) + " samples" + (s->looped ? ", looped" : "") + (flags.empty() ? "" : ", " + join(flags, ", ")) +
               ")";
    }

    // -------------------------------------------------------------- the window's side

    std::string player_name(const Song& song) override {
        auto& s = static_cast<const Mp2kEntry&>(song);
        if (s.is_cry) return "Cries";
        return fmt("Player %d", s.player) + (s.player == music_player ? " (music)" : "");
    }

    Lines describe(const Song& song) override {
        auto& s = static_cast<const Mp2kEntry&>(song);
        if (s.is_cry) {
            Lines lines{s.name, ""};
            lines.push_back(fmt("Cry %d of the cry table at ", s.index + 1) + address(cry_table_address) +
                            " (the game plays it as one note, not from the song table)");
            if (!names_source.empty() && std::count(s.name.begin(), s.name.end(), '_') >= 2)
                lines.push_back("Name from the " + names_source + " decompilation, by position in the table");
            lines.push_back("");
            lines.push_back("Voice " + describe_voice((u32)s.address, 0));
            return lines;
        }
        Lines lines{s.name + fmt("   (song number %d)", s.number)};
        if (!names_source.empty() && !starts_with(s.name, "song_"))
            lines.push_back("Name from the " + names_source +
                            " decompilation, by song number (a ROM hack may have put another song at this number)");
        lines.push_back("");
        lines.push_back("Song header: " + address(s.address) + fmt(" (file offset 0x%06llX), ", (unsigned long long)(s.address - ROM_BASE)) +
                        fmt("%zu tracks, priority %d", s.track_pointers.size(), s.priority) +
                        (s.reverb & 0x80 ? fmt(", reverb %d", s.reverb & 0x7F) : ""));
        lines.push_back("Song table entry: " + address(song_table_address + 8 * s.number) + " (table at " +
                        address(song_table_address) + ")");
        lines.push_back((s.scan_tempo ? fmt("First tempo %d BPM", s.scan_tempo) : std::string("No tempo set")) +
                        (s.scan_loops ? ", loops" : ", plays once") + ", plays on " + player_name(s));
        for (size_t i = 0; i < s.track_pointers.size(); i++)
            lines.push_back(fmt("  track %2zu at ", i + 1) + address(s.track_pointers[i]));
        std::string engine = engine_address ? "engine parameters at " + address(engine_address) + ": " : "";
        lines.push_back("");
        lines.push_back("Sound driver: MusicPlayer2000; " + engine + fmt("%d Hz, %d sample voices, master volume %d", sample_rate, max_channels, master_volume) +
                        (reverb ? fmt(", reverb %d", reverb) : ""));
        lines.push_back("");
        lines.push_back(fmt("Voice group %d at ", s.bank_index) + address(s.voicegroup));
        for (int program : voices_used(s)) lines.push_back(fmt("  voice %3d: ", program) + describe_voice(s.voicegroup, program));
        return lines;
    }

    std::unique_ptr<Renderer> render(const Song& song, const Options& options) override;
    std::vector<std::string> parts(const Song& s) override { return s.is_cry ? std::vector<std::string>{} : numbered_parts("Track", s.tracks); }
    bool can_tempo(const Song& s) override { return !s.is_cry; }
};

// ------------------------------------------------------------------ sequencer

struct Track;
struct Player;

struct Chan {
    int cgb = 0, status = 0;
    Track* track = nullptr;
    Player* player = nullptr;
    int gate = 0, midi_key = 0, key = 0, velocity = 0, priority = 0, rhythm_pan = 0, type = 0;
    Mp2kSample* sample = nullptr;
    u32 wav = 0;
    int attack = 0, decay = 0, sustain = 0, release = 0;
    int echo_volume = 0, echo_length = 0;
    int env = 0, vol_l = 0, vol_r = 0;
    double freq = 0.0;
    long long pos = 0;
    double fpos = 0.0;
    const std::vector<long long>* data = nullptr;
    long long end = 0, loop_start = 0;
    bool looped = false, has_gain = false;
    double gain[2] = {0, 0};
    int length = 0, sweep = 0, env_counter = 0, env_goal = 0, sustain_goal = 0, pan_bits = 0xFF, cgb_freq = 0, modify = 0;
    bool on() const { return (status & SF_ON) != 0; }
};

struct Track {
    int index = 0;
    long long ptr = 0;
    bool exist = true;
    int wait = 0, running = 0, key = 60, velocity = 0, gate = 0, vol = 0, vol_x = 64, pan = 0, pan_x = 0, bend = 0,
        bend_range = 2, tune = 0, key_shift = 0, key_shift_x = 0, pit_x = 0, mod = 0, mod_t = 0, mod_m = 0,
        lfo_speed = 22, lfo_speed_c = 0, lfo_delay = 0, lfo_delay_c = 0, priority = 0, echo_volume = 0,
        echo_length = 0;
    std::vector<long long> stack;
    int rep_n = 0, xwait = 0;
    bool has_tone = false;
    Voice tone;
    bool volchg = true, pitchg = true;
    int vol_l = 0, vol_r = 0, key_m = 0, pit_m = 0;
    std::vector<Chan*> channels;
    bool muted = false;
    const Bytes* code = nullptr;

    void forget(Chan* c) {
        auto it = std::find(channels.begin(), channels.end(), c);
        if (it != channels.end()) channels.erase(it);
    }
};

struct Player {
    const Mp2kEntry* song = nullptr;
    std::vector<Track> tracks;
    int tempo_d = 150, tempo_u = 0x100, tempo_i = 150, tempo_c = 0, priority = 0;
    bool ended = false;
    int loop_count = 0;
    long long clock = 0;
    int fade_interval = 0, fade_counter = 0, fade_volume = 0;
    u32 group = 0;
    Bytes code;
};

int cgb_frequency(int cgb, int key, int fine) {
    if (cgb == 4) {
        key = key <= 20 ? 0 : std::min(key - 21, 59);
        return PSG_NOISE_FREQ_TABLE[key];
    }
    if (key <= 35) {
        key = 36;
        fine = 0;
    } else if (key > 166) {
        key = 166;
        fine = 255;
    }
    double hz = 440.0 * std::pow(2.0, (key + fine / 256.0 - 69) / 12.0);
    return std::max(0, std::min(2047, (int)std::nearbyint(2048 - 131072.0 / hz)));
}

class Engine2k {
public:
    Mp2kRom& data;
    const Bytes& rom;
    std::vector<std::unique_ptr<Player>> players;
    std::vector<Chan> channels;
    Chan cgb[4];
    u8 memacc[16] = {};
    int reverb, master_volume;

    Engine2k(Mp2kRom& d, int voices = 0) : data(d), rom(d.rom) {
        channels.resize(voices ? voices : d.max_channels);
        for (int i = 0; i < 4; i++) cgb[i].cgb = i + 1;
        reverb = d.reverb;
        master_volume = d.master_volume;
    }

    const Bytes& code_of(const Track& t) const { return t.code ? *t.code : rom; }
    int byte(Track& t) {
        const Bytes& c = code_of(t);
        int v = 0 <= t.ptr && t.ptr < (long long)c.size() ? c[t.ptr] : 0xB1;
        t.ptr++;
        return v;
    }
    int peek(const Track& t) const {
        const Bytes& c = code_of(t);
        return 0 <= t.ptr && t.ptr < (long long)c.size() ? c[t.ptr] : 0xB1;
    }
    u32 word(Track& t) {
        const Bytes& c = code_of(t);
        if (!(0 <= t.ptr && t.ptr <= (long long)c.size() - 4)) {
            t.ptr = -1;
            return 0;
        }
        u32 v = le32(&c[t.ptr]);
        t.ptr += 4;
        return v;
    }

    Player& play(const Mp2kEntry& song, double fps) {
        auto p = std::make_unique<Player>();
        p->song = &song;
        for (size_t i = 0; i < song.track_pointers.size(); i++) {
            Track t;
            t.index = (int)i;
            t.ptr = (long long)song.track_pointers[i] - ROM_BASE;
            p->tracks.push_back(t);
        }
        p->priority = song.priority;
        p->group = song.voicegroup;
        if (song.is_cry) {
            p->code = song.cry_code(fps);
            Track& t = p->tracks[0];
            t.code = &p->code;
            t.ptr = 0;
            t.has_tone = true;
            t.tone = song.voice;
        }
        if (song.reverb & 0x80) reverb = song.reverb & 0x7F;
        players.push_back(std::move(p));
        return *players.back();
    }

    void stop(Player& p) {
        for (auto& t : p.tracks) track_stop(t);
        p.ended = true;
    }

    void fade_out(Player& p, long long frames) {
        p.fade_interval = std::max(1, (int)std::nearbyint(frames / 64.0));
        p.fade_counter = p.fade_interval;
        p.fade_volume = 64;
    }

    bool is_idle() const {
        for (auto& p : players)
            if (!p->ended) return false;
        for (auto& c : channels)
            if (c.on()) return false;
        for (auto& c : cgb)
            if (c.on()) return false;
        return true;
    }

    void frame() {
        for (auto& p : players)
            if (!p->ended) player_main(*p);
    }

    void player_main(Player& p) {
        if (p.fade_interval) {
            p.fade_counter--;
            if (p.fade_counter <= 0) {
                p.fade_counter = p.fade_interval;
                p.fade_volume--;
                if (p.fade_volume <= 0) {
                    p.fade_interval = 0;
                    stop(p);
                    return;
                }
                for (auto& t : p.tracks) {
                    t.vol_x = p.fade_volume;
                    t.volchg = true;
                }
            }
        }
        p.tempo_c += p.tempo_i;
        while (p.tempo_c >= 150) {
            bool alive = false;
            for (auto& t : p.tracks) {
                if (!t.exist) continue;
                alive = true;
                std::vector<Chan*> list = t.channels;
                for (Chan* c : list) {
                    if (!c->on()) {
                        t.forget(c);
                        c->track = nullptr;
                    } else if (c->gate) {
                        c->gate--;
                        if (c->gate == 0) c->status |= SF_STOP;
                    }
                }
                int guard = 0;
                while (t.exist && t.wait == 0) {
                    if (++guard > 10000) {
                        track_stop(t);
                        break;
                    }
                    int cmd = peek(t);
                    if (cmd < 0x80) cmd = t.running;
                    else {
                        t.ptr++;
                        if (cmd >= 0xBD) t.running = cmd;
                    }
                    if (cmd >= 0xCF) note(p, t, cmd - 0xCF);
                    else if (cmd > 0xB0) command(p, t, cmd);
                    else if (cmd >= 0x80) t.wait = CLOCK_TABLE[cmd - 0x80];
                    else track_stop(t);
                }
                if (!t.exist) continue;
                t.wait--;
                if (t.lfo_speed && t.mod) {
                    if (t.lfo_delay_c) t.lfo_delay_c--;
                    else {
                        t.lfo_speed_c = (t.lfo_speed_c + t.lfo_speed) & 0xFF;
                        int c = t.lfo_speed_c;
                        int wave = ((c - 0x40) & 0x80) ? (c >= 128 ? c - 256 : c) : 128 - c;
                        int value = (t.mod * wave) >> 6;
                        if (value != t.mod_m) {
                            t.mod_m = value;
                            if (t.mod_t == 0) t.pitchg = true;
                            else t.volchg = true;
                        }
                    }
                }
            }
            p.clock++;
            if (!alive) {
                p.ended = true;
                break;
            }
            p.tempo_c -= 150;
        }
        for (auto& t : p.tracks) {
            if (!(t.volchg || t.pitchg)) continue;
            vol_pit_set(t);
            std::vector<Chan*> list = t.channels;
            for (Chan* c : list) {
                if (!c->on()) {
                    t.forget(c);
                    c->track = nullptr;
                    continue;
                }
                if (t.volchg) {
                    chn_vol_set(*c, t);
                    c->modify |= 2;
                }
                if (t.pitchg) set_pitch(*c, t);
            }
            t.volchg = t.pitchg = false;
        }
    }

    static void vol_pit_set(Track& t) {
        if (t.volchg) {
            int x = (t.vol * t.vol_x) >> 5;
            if (t.mod_t == 1) x = (x * (t.mod_m + 128)) >> 7;
            int y = 2 * t.pan + t.pan_x;
            if (t.mod_t == 2) y += t.mod_m;
            y = std::max(-128, std::min(127, y));
            t.vol_r = ((y + 128) * x) >> 8;
            t.vol_l = ((127 - y) * x) >> 8;
        }
        if (t.pitchg) {
            int x = (t.tune + t.bend * t.bend_range) * 4 + t.key_shift * 256 + t.key_shift_x * 256 + t.pit_x;
            if (t.mod_t == 0) x += 16 * t.mod_m;
            t.key_m = x >> 8;
            t.pit_m = x & 0xFF;
        }
    }

    static void chn_vol_set(Chan& c, const Track& t) {
        int velocity = t.muted ? 0 : c.velocity;
        int pan = c.rhythm_pan;
        c.vol_r = std::min(255, (t.vol_r * velocity * (128 + pan)) >> 14);
        c.vol_l = std::min(255, (t.vol_l * velocity * (127 - pan)) >> 14);
    }

    static void set_pitch(Chan& c, const Track& t) {
        int key = std::max(0, c.key + t.key_m);
        if (c.cgb) {
            c.cgb_freq = cgb_frequency(c.cgb, key, t.pit_m);
            c.modify |= 1;
        } else if (c.sample) {
            c.freq = c.sample->freq / 1024.0 * std::pow(2.0, (key + t.pit_m / 256.0 - 60) / 12.0);
        }
    }

    static void track_stop(Track& t) {
        for (Chan* c : t.channels) {
            if (c->on()) c->status |= SF_STOP;
            c->track = nullptr;
        }
        t.channels.clear();
        t.exist = false;
    }

    static void clear_modm(Track& t) {
        t.lfo_speed_c = 0;
        t.mod_m = 0;
        if (t.mod_t == 0) t.pitchg = true;
        else t.volchg = true;
    }

    void command(Player& p, Track& t, int cmd) {
        switch (cmd) {
            case 0xB2: {
                long long start = t.ptr - 1;
                long long target = (long long)word(t) - ROM_BASE;
                Track* first = nullptr;
                for (auto& o : p.tracks)
                    if (o.exist) {
                        first = &o;
                        break;
                    }
                if (target <= start && first == &t) p.loop_count++;
                t.ptr = target;
                break;
            }
            case 0xB3: {
                long long target = (long long)word(t) - ROM_BASE;
                if (t.stack.size() < 3) {
                    t.stack.push_back(t.ptr);
                    t.ptr = target;
                } else {
                    track_stop(t);
                }
                break;
            }
            case 0xB4:
                if (!t.stack.empty()) {
                    t.ptr = t.stack.back();
                    t.stack.pop_back();
                }
                break;
            case 0xB5: {
                int count = byte(t);
                if (count == 0) t.ptr = (long long)word(t) - ROM_BASE;
                else {
                    t.rep_n++;
                    if (t.rep_n < count) t.ptr = (long long)word(t) - ROM_BASE;
                    else {
                        t.rep_n = 0;
                        t.ptr += 4;
                    }
                }
                break;
            }
            case 0xB9: do_memacc(t); break;
            case 0xBA: t.priority = byte(t); break;
            case 0xBB:
                p.tempo_d = byte(t) * 2;
                p.tempo_i = (p.tempo_d * p.tempo_u) >> 8;
                break;
            case 0xBC: {
                int v = byte(t);
                t.key_shift = v >= 128 ? v - 256 : v;
                t.pitchg = true;
                break;
            }
            case 0xBD: {
                const Voice* v = data.voice(p.group + 12 * byte(t));
                t.has_tone = v != nullptr;
                if (v) t.tone = *v;
                break;
            }
            case 0xBE:
                t.vol = byte(t);
                t.volchg = true;
                break;
            case 0xBF:
                t.pan = byte(t) - 64;
                t.volchg = true;
                break;
            case 0xC0:
                t.bend = byte(t) - 64;
                t.pitchg = true;
                break;
            case 0xC1:
                t.bend_range = byte(t);
                t.pitchg = true;
                break;
            case 0xC2:
                t.lfo_speed = byte(t);
                if (t.lfo_speed == 0) clear_modm(t);
                break;
            case 0xC3: t.lfo_delay = byte(t); break;
            case 0xC4:
                t.mod = byte(t);
                if (t.mod == 0) clear_modm(t);
                break;
            case 0xC5: {
                int v = byte(t);
                if (v != t.mod_t) {
                    t.mod_t = v;
                    t.volchg = t.pitchg = true;
                }
                break;
            }
            case 0xC8:
                t.tune = byte(t) - 64;
                t.pitchg = true;
                break;
            case 0xCC: t.ptr += 2; break;
            case 0xCD: xcmd(t); break;
            case 0xCE:
                if (peek(t) < 0x80) t.key = byte(t);
                for (Chan* c : t.channels)
                    if (c->status & (SF_START | SF_ENV) && !(c->status & SF_STOP) && c->midi_key == t.key) {
                        c->status |= SF_STOP;
                        break;
                    }
                break;
            default: track_stop(t);
        }
    }

    void xcmd(Track& t) {
        int sub = byte(t);
        Voice* tone = t.has_tone ? &t.tone : nullptr;
        if (sub == 0x01) {
            u32 v = word(t);
            if (tone) tone->wav = v;
        } else if (0x02 <= sub && sub <= 0x0B && sub != 0x03) {
            int v = byte(t);
            if (sub == 0x08) t.echo_volume = v;
            else if (sub == 0x09) t.echo_length = v;
            else if (tone) {
                switch (sub) {
                    case 0x02: tone->type = v; break;
                    case 0x04: tone->attack = v; break;
                    case 0x05: tone->decay = v; break;
                    case 0x06: tone->sustain = v; break;
                    case 0x07: tone->release = v; break;
                    case 0x0A: tone->length = v; break;
                    case 0x0B: tone->pan_sweep = v; break;
                }
            }
        } else if (sub == 0x0C) {
            int lo = byte(t);
            int count = lo | (byte(t) << 8);
            if (t.xwait < count) {
                t.xwait++;
                t.ptr -= 4;
                t.wait = 1;
            } else {
                t.xwait = 0;
            }
        } else if (sub == 0x0D) {
            t.ptr += 4;
        } else {
            track_stop(t);
        }
    }

    void do_memacc(Track& t) {
        int op = byte(t);
        int addr = byte(t) & 15;
        int value = byte(t);
        u8* mem = memacc;
        if (op == 0) mem[addr] = (u8)value;
        else if (op == 1) mem[addr] = (u8)(mem[addr] + value);
        else if (op == 2) mem[addr] = (u8)(mem[addr] - value);
        else if (op == 3) mem[addr] = mem[value & 15];
        else if (op == 4) mem[addr] = (u8)(mem[addr] + mem[value & 15]);
        else if (op == 5) mem[addr] = (u8)(mem[addr] - mem[value & 15]);
        else if (6 <= op && op <= 17) {
            int a = mem[addr];
            int b = op < 12 ? value : mem[value & 15];
            int test = (op - 6) % 6;
            bool taken = test == 0 ? a == b : test == 1 ? a != b : test == 2 ? a > b : test == 3 ? a >= b : test == 4 ? a <= b : a < b;
            long long target = (long long)word(t) - ROM_BASE;
            if (taken) t.ptr = target;
        }
    }

    void note(Player& p, Track& t, int index) {
        t.gate = CLOCK_TABLE[index];
        if (peek(t) < 0x80) {
            t.key = byte(t);
            if (peek(t) < 0x80) {
                t.velocity = byte(t);
                if (peek(t) < 0x80) t.gate += byte(t);
            }
        }
        int key = t.key;
        int rhythm_pan = 0;
        if (!t.has_tone) return;
        const Voice* tone = &t.tone;
        if (tone->type & (TYPE_RHY | TYPE_SPL)) {
            int idx = key;
            if (tone->type & TYPE_SPL) {
                long long at = (long long)tone->keysplit - ROM_BASE + key;
                if (!(0 <= at && at < (long long)rom.size())) return;
                idx = rom[at];
            }
            const Voice* sub = data.voice(tone->wav + 12 * idx);
            if (!sub || sub->type & (TYPE_RHY | TYPE_SPL)) return;
            if (tone->type & TYPE_RHY) {
                if (sub->pan_sweep & 0x80) {
                    int r = (sub->pan_sweep - 0xC0) & 0xFF;
                    rhythm_pan = (r >= 128 ? r - 256 : r) * 2;
                }
                key = sub->key;
            }
            tone = sub;
        }
        int priority = std::min(255, p.priority + t.priority);
        int kind = tone->type & TYPE_CGB;
        Mp2kSample* smp = nullptr;
        if (kind > 4) return;
        Chan* c;
        if (kind) {
            c = &cgb[kind - 1];
            if (c->on() && !(c->status & SF_STOP) && c->track)
                if (c->priority > priority || (c->priority == priority && c->track->index < t.index)) return;
        } else {
            smp = data.sample(tone->wav);
            if (!smp) return;
            c = pick_channel(priority, t);
            if (!c) return;
        }
        if (c->track) c->track->forget(c);
        t.channels.insert(t.channels.begin(), c);
        c->track = &t;
        c->player = &p;
        c->status = SF_START;
        c->gate = t.gate;
        c->midi_key = t.key;
        c->velocity = t.velocity;
        c->priority = priority;
        c->key = key;
        c->rhythm_pan = rhythm_pan;
        c->type = tone->type;
        c->wav = tone->wav;
        c->sample = smp;
        c->attack = tone->attack;
        c->decay = tone->decay;
        c->sustain = tone->sustain;
        c->release = tone->release;
        c->echo_volume = t.echo_volume;
        c->echo_length = t.echo_length;
        if (kind) {
            c->length = tone->length;
            c->sweep = (tone->pan_sweep & 0x80 || !(tone->pan_sweep & 0x70)) ? 8 : tone->pan_sweep;
        }
        vol_pit_set(t);
        chn_vol_set(*c, t);
        set_pitch(*c, t);
        t.lfo_delay_c = t.lfo_delay;
        if (t.lfo_delay) clear_modm(t);
    }

    Chan* pick_channel(int priority, const Track& t) {
        Chan* best = nullptr;
        int best_priority = priority, best_track = t.index;
        bool releasing = false;
        for (auto& c : channels) {
            if (!c.on()) return &c;
            int index = c.track ? c.track->index : -1;
            bool weaker = c.priority < best_priority || (c.priority == best_priority && index >= best_track);
            if (c.status & SF_STOP) {
                if (!releasing || weaker) {
                    releasing = true;
                    best = &c;
                    best_priority = c.priority;
                    best_track = index;
                }
            } else if (!releasing && weaker) {
                best = &c;
                best_priority = c.priority;
                best_track = index;
            }
        }
        return best;
    }
};

// ------------------------------------------------------------------ mixer

class Mp2kRenderer : public Renderer {
public:
    Mp2kRenderer(Mp2kRom& d, const Mp2kEntry& song, const Options& options)
        : data_(d), engine_(d), use_reverb_(options.reverb), options_(options) {
        hq = options.hq;
        base_rate_ = d.sample_rate;
        spf_ = d.samples_per_frame;
        fps_ = (double)base_rate_ / spf_;
        rate = hq ? 48000 : base_rate_;
        scale_ = (double)rate / base_rate_;
        psg_ = std::make_unique<Psg>(rate);
        psg_->soundcnt_l_ = 0x0077;
        period_ = std::max(2, PCM_DMA_BUF_SIZE / spf_);
        if (hq) {
            delay_[0] = (long long)std::nearbyint(period_ * spf_ * scale_);
            delay_[1] = (long long)std::nearbyint((period_ - 1) * spf_ * scale_);
            hist_size_ = delay_[0] + (long long)(spf_ * scale_) + 8;
            hist_[0].assign(hist_size_, 0.0);
            hist_[1].assign(hist_size_, 0.0);
        } else {
            slots_.assign((size_t)2 * period_ * spf_, 0);
        }
        player_ = &engine_.play(song, fps_);
    }

    bool next(std::vector<float>& out) override {
        out.clear();
        if (done_ || elapsed_ >= options_.max_seconds) return false;
        std::vector<double> block;
        frame(block);
        size_t frames = block.size() / 2;
        double seconds = (double)frames / rate;
        elapsed_ += seconds;
        out.resize(block.size());
        double peak = 0;
        for (size_t i = 0; i < block.size(); i++) {
            out[i] = (float)block[i];
            peak = std::max(peak, std::fabs(block[i]));
        }
        if (options_.loops && !fading_ && player_->loop_count >= options_.loops) {
            fading_ = true;
            if (!options_.fade) {
                ramp_out(out, rate);
                done_ = true;
            } else {
                engine_.fade_out(*player_, (long long)(options_.fade_seconds * fps_));
            }
        }
        if (player_->ended) {
            quiet_ = peak < 1.5 / 128 ? quiet_ + seconds : 0.0;
            if (engine_.is_idle()) tail_ -= seconds;
            if (quiet_ >= 0.5 || tail_ <= 0) done_ = true;
        }
        return true;
    }

private:
    Mp2kRom& data_;
    Engine2k engine_;
    bool use_reverb_;
    Options options_;
    int base_rate_, spf_, period_;
    double fps_, scale_;
    std::unique_ptr<Psg> psg_;
    long long delay_[2] = {0, 0}, hist_size_ = 0, hist_pos_ = 0;
    std::vector<double> hist_[2];
    std::vector<long long> slots_;   // [side][slot][sample]
    int slot_ = 0;
    double owed_ = 0;
    long long wave_loaded_ = -1;
    Player* player_;
    bool fading_ = false, done_ = false;
    double elapsed_ = 0, quiet_ = 0, tail_ = 4.0;

    long long& slot_at(int side, int slot, int i) { return slots_[((size_t)side * period_ + slot) * spf_ + i]; }

    void frame(std::vector<double>& out) {
        u32 m = mute;
        for (auto& t : player_->tracks) {
            bool silent = t.index < 32 && (m >> t.index & 1);
            if (t.muted != silent) {
                t.muted = silent;
                t.volchg = true;
            }
        }
        int u = std::max(1, std::min(0xFFFF, (int)std::lround(256.0 * tempo)));
        if (u != player_->tempo_u) {
            player_->tempo_u = u;
            player_->tempo_i = (player_->tempo_d * u) >> 8;
        }
        engine_.frame();
        cgb_update();
        int n;
        if (hq) {
            owed_ += rate / fps_;
            n = (int)owed_;
            owed_ -= n;
            mix_hq(n, out);
        } else {
            n = spf_;
            mix_gba(out);
        }
        psg_->render(n, out);
        if (!hq)
            for (auto& v : out) v = std::min(1.0, std::max(-1.0, v));
    }

    // SoundMainRAM's per-frame envelope step; false once the channel has stopped.
    bool envelope(Chan& c) {
        int status = c.status, env;
        if (status & SF_START) {
            if (status & SF_STOP) {
                c.status = 0;
                return false;
            }
            Mp2kSample* s = c.sample;
            status = ENV_ATTACK | (s->looped && !(c.type & TYPE_REV) ? SF_LOOP : 0);
            c.env = 0;
            if (c.type & TYPE_REV) {
                c.data = &s->reversed();
                c.looped = false;
            } else {
                c.data = &s->pcm;
                c.looped = s->looped;
            }
            c.end = s->size;
            c.loop_start = s->loop_start;
            c.pos = 0;
            c.fpos = 0.0;
            c.has_gain = false;
            env = c.attack;
            if (env >= 0xFF) {
                env = 0xFF;
                status = (status & ~SF_ENV) | ENV_DECAY;
            }
        } else {
            env = c.env;
            if (status & SF_IEC) {
                c.echo_length--;
                if (c.echo_length <= 0) {
                    c.status = 0;
                    return false;
                }
            } else if (status & SF_STOP) {
                env = (env * c.release) >> 8;
                if (env <= c.echo_volume) {
                    if (c.echo_volume == 0) {
                        c.status = 0;
                        return false;
                    }
                    status |= SF_IEC;
                    env = c.echo_volume;
                }
            } else if ((status & SF_ENV) == ENV_DECAY) {
                env = (env * c.decay) >> 8;
                if (env <= c.sustain) {
                    env = c.sustain;
                    if (env == 0) {
                        if (c.echo_volume == 0) {
                            c.status = 0;
                            return false;
                        }
                        status |= SF_IEC;
                        env = c.echo_volume;
                    } else {
                        status = (status & ~SF_ENV) | ENV_SUSTAIN;
                    }
                }
            } else if ((status & SF_ENV) == ENV_ATTACK) {
                env += c.attack;
                if (env >= 0xFF) {
                    env = 0xFF;
                    status = (status & ~SF_ENV) | ENV_DECAY;
                }
            }
        }
        c.env = env;
        c.status = status;
        return true;
    }

    void volumes(const Chan& c, long long& vr, long long& vl) const {
        long long master = ((long long)(engine_.master_volume + 1) * c.env) >> 4;
        vr = (c.vol_r * master) >> 8;
        vl = (c.vol_l * master) >> 8;
    }

    void mix_gba(std::vector<double>& out) {
        int n = spf_;
        int current = slot_, following = (slot_ + 1) % period_;
        int reverb = use_reverb_ ? engine_.reverb : 0;
        std::vector<long long> acc_r(n, 0), acc_l(n, 0), s;
        if (reverb) {
            for (int i = 0; i < n; i++) {
                long long total = slot_at(0, current, i) + slot_at(1, current, i) + slot_at(0, following, i) + slot_at(1, following, i);
                long long base = (total * reverb) >> 9;
                base += (base & 0x80) != 0;
                acc_r[i] = acc_l[i] = base;
            }
        }
        for (auto& c : engine_.channels) {
            if (!c.on() || !envelope(c)) continue;
            long long vr, vl;
            volumes(c, vr, vl);
            if (!read_gba(c, n, s)) continue;
            for (size_t i = 0; i < s.size(); i++) {
                acc_r[i] += (s[i] * vr) >> 8;
                acc_l[i] += (s[i] * vl) >> 8;
            }
        }
        out.assign((size_t)n * 2, 0.0);
        for (int i = 0; i < n; i++) {
            acc_r[i] = std::max(-128LL, std::min(127LL, acc_r[i]));
            acc_l[i] = std::max(-128LL, std::min(127LL, acc_l[i]));
            slot_at(0, current, i) = acc_r[i];
            slot_at(1, current, i) = acc_l[i];
            out[2 * i] = acc_l[i] / 128.0;
            out[2 * i + 1] = acc_r[i] / 128.0;
        }
        slot_ = following;
    }

    bool read_gba(Chan& c, int n, std::vector<long long>& s) {
        const std::vector<long long>& d = *c.data;
        long long end = c.end;
        s.clear();
        if (end <= 0) {
            c.status = 0;
            return false;
        }
        long long step;
        if (c.type & TYPE_FIX) step = 1 << 14;
        else {
            step = (long long)(c.freq / base_rate_ * 16384.0);
            if (step <= 0) {
                s.assign(n, 0);
                return true;
            }
        }
        std::vector<long long> p(n);
        for (int k = 0; k < n; k++) p[k] = c.pos + step * k;
        long long limit = end << 14;
        int count = n;
        if (c.looped) {
            long long start = c.loop_start << 14, span = limit - start;
            if (span <= 0) {
                c.status = 0;
                return false;
            }
            for (int k = 0; k < n; k++)
                if (p[k] >= limit) p[k] = start + floormod(p[k] - limit, span);
            long long nxt = c.pos + step * n;
            c.pos = nxt >= limit ? start + floormod(nxt - limit, span) : nxt;
        } else {
            if (c.pos + step * n >= limit) {
                count = 0;
                while (count < n && p[count] < limit) count++;
                c.status = 0;
            }
            c.pos += step * n;
        }
        if (!count) return false;
        s.resize(count);
        long long last = (long long)d.size() - 1;
        for (int k = 0; k < count; k++) {
            long long idx = p[k] >> 14;
            long long v = d[idx];
            if (!(c.type & TYPE_FIX)) v = v + (((d[std::min(idx + 1, last)] - v) * (p[k] & 0x3FFF)) >> 14);
            s[k] = v;
        }
        return true;
    }

    void mix_hq(int n, std::vector<double>& out) {
        std::vector<double> acc_r(n, 0.0), acc_l(n, 0.0), ramp(n), s;
        int reverb = use_reverb_ ? engine_.reverb : 0;
        long long size = hist_size_;
        std::vector<long long> idx(n);
        for (int i = 0; i < n; i++) idx[i] = (i + hist_pos_) % size;
        if (reverb) {
            for (int i = 0; i < n; i++) {
                long long a = floormod(idx[i] - delay_[0], size), b = floormod(idx[i] - delay_[1], size);
                double base = (hist_[0][a] + hist_[1][a] + hist_[0][b] + hist_[1][b]) * (reverb / 512.0);
                acc_r[i] += base;
                acc_l[i] += base;
            }
        }
        for (int i = 0; i < n; i++) ramp[i] = (double)(i + 1) / n;
        for (auto& c : engine_.channels) {
            if (!c.on() || !envelope(c)) continue;
            long long vr, vl;
            volumes(c, vr, vl);
            if (!read_hq(c, n, s)) continue;
            double target[2] = {vr / 256.0, vl / 256.0};
            double previous[2] = {c.has_gain ? c.gain[0] : target[0], c.has_gain ? c.gain[1] : target[1]};
            c.gain[0] = target[0];
            c.gain[1] = target[1];
            c.has_gain = true;
            double* accs[2] = {acc_r.data(), acc_l.data()};
            for (int side = 0; side < 2; side++) {
                double g0 = previous[side], g1 = target[side];
                double* acc = accs[side];
                if (g0 == g1)
                    for (size_t k = 0; k < s.size(); k++) acc[k] += s[k] * g1;
                else
                    for (size_t k = 0; k < s.size(); k++) acc[k] += s[k] * (g0 + (g1 - g0) * ramp[k]);
            }
        }
        out.assign((size_t)n * 2, 0.0);
        for (int i = 0; i < n; i++) {
            hist_[0][idx[i]] = std::max(-1.0, std::min(127 / 128.0, acc_r[i]));
            hist_[1][idx[i]] = std::max(-1.0, std::min(127 / 128.0, acc_l[i]));
            out[2 * i] = acc_l[i];
            out[2 * i + 1] = acc_r[i];
        }
        hist_pos_ = (hist_pos_ + n) % size;
    }

    bool read_hq(Chan& c, int n, std::vector<double>& s) {
        s.clear();
        bool reverse = c.type & TYPE_REV;
        const std::vector<double>& wave = c.sample->hq_data(reverse);
        double end = (double)c.end;
        if (c.end <= 0) {
            c.status = 0;
            return false;
        }
        double step = c.type & TYPE_FIX ? (double)base_rate_ / rate : c.freq / rate;
        std::vector<double> p(n);
        for (int k = 0; k < n; k++) p[k] = c.fpos + step * k;
        double nxt = c.fpos + step * n;
        int count = n;
        if (c.looped) {
            double start = (double)c.loop_start, span = end - start;
            if (span <= 0) {
                c.status = 0;
                return false;
            }
            for (int k = 0; k < n; k++)
                if (p[k] >= end) p[k] = start + pymod(p[k] - end, span);
            if (nxt >= end) nxt = start + pymod(nxt - end, span);
        } else if (nxt >= end) {
            count = 0;
            while (count < n && p[count] < end) count++;
            c.status = 0;
        }
        c.fpos = nxt;
        if (!count) return false;
        s.resize(count);
        bool plain = (c.type & TYPE_FIX) && scale_ == 1;
        for (int k = 0; k < count; k++) {
            long long i = (long long)p[k];
            double t = p[k] - (double)i;
            i += 1;
            if (plain) {
                s[k] = wave[i];
                continue;
            }
            double y0 = wave[i - 1], y1 = wave[i], y2 = wave[i + 1], y3 = wave[i + 2];
            double c1 = 0.5 * (y2 - y0);
            double c2 = y0 - 2.5 * y1 + 2.0 * y2 - 0.5 * y3;
            double c3 = 0.5 * (y3 - y0) + 1.5 * (y1 - y2);
            s[k] = ((c3 * t + c2) * t + c1) * t + y1;
        }
        return true;
    }

    // ---------------------------------------------------------- chip sound (CgbSound)

    void cgb_update() {
        for (auto& c : engine_.cgb) {
            auto& hw = psg_->ch_[c.cgb - 1];
            if (!(c.status & SF_ON)) {
                hw.on = false;
                continue;
            }
            bool step = true, off = false;
            enum { NONE, DECAY, SUSTAIN, ECHO } action = NONE;
            int status = c.status;
            if (status & SF_START) {
                if (status & SF_STOP) off = true;
                else {
                    c.status = ENV_ATTACK;
                    c.modify = 3;
                    cgb_mod_vol(c);
                    cgb_start(c, hw);
                    c.env_counter = c.attack;
                    if (c.attack) c.env = 0;
                    else action = DECAY;
                }
            } else if (status & SF_IEC) {
                c.echo_length--;
                if (c.echo_length <= 0) off = true;
                step = false;
            } else if (status & SF_STOP && status & SF_ENV) {
                c.status &= ~SF_ENV;
                c.env_counter = c.release;
                if (c.release) c.modify |= 2;
                else action = ECHO;
            } else if (c.env_counter <= 0) {
                cgb_mod_vol(c);
                int state = status & SF_ENV;
                if (state == ENV_RELEASE) {
                    c.env--;
                    if (c.env <= 0) action = ECHO;
                    else c.env_counter = c.release;
                } else if (state == ENV_SUSTAIN) {
                    c.env = c.sustain_goal;
                    c.env_counter = 7;
                } else if (state == ENV_DECAY) {
                    c.env--;
                    if (c.env <= c.sustain_goal) action = SUSTAIN;
                    else c.env_counter = c.decay;
                } else {
                    c.env++;
                    if (c.env >= c.env_goal) action = DECAY;
                    else c.env_counter = c.attack;
                }
                c.modify |= 2;
            }
            while (action != NONE && !off) {
                if (action == DECAY) {
                    c.status = (c.status & ~SF_ENV) | ENV_DECAY;
                    c.env_counter = c.decay;
                    if (c.decay) {
                        c.modify |= 2;
                        c.env = c.env_goal;
                        action = NONE;
                    } else {
                        action = SUSTAIN;
                    }
                } else if (action == SUSTAIN) {
                    if (c.sustain == 0) {
                        c.status &= ~SF_ENV;
                        action = ECHO;
                    } else {
                        c.status = (c.status & ~SF_ENV) | ENV_SUSTAIN;
                        c.modify |= 2;
                        c.env = c.sustain_goal;
                        c.env_counter = 7;
                        action = NONE;
                    }
                } else {
                    c.env = (c.env_goal * c.echo_volume + 0xFF) >> 8;
                    if (c.env) {
                        c.status |= SF_IEC;
                        c.modify |= 2;
                        step = false;
                    } else {
                        off = true;
                    }
                    action = NONE;
                }
            }
            if (off) {
                c.status = 0;
                hw.on = false;
                continue;
            }
            if (step) c.env_counter--;
            cgb_apply(c, hw);
        }
    }

    static void cgb_mod_vol(Chan& c) {
        int right = c.vol_r, left = c.vol_l;
        if (right >= left) c.pan_bits = right / 2 >= left ? 0x0F : 0xFF;
        else c.pan_bits = left / 2 >= right ? 0xF0 : 0xFF;
        c.env_goal = std::min(15, (left + right) >> 4);
        c.sustain_goal = (c.env_goal * c.sustain + 15) >> 4;
    }

    void cgb_start(Chan& c, Psg::Channel& hw) {
        Psg& psg = *psg_;
        int ident = c.cgb;
        hw.dac = true;
        hw.volume = 0;
        if (ident == 1 || ident == 2) {
            hw.duty = c.wav & 3;
            if (ident == 1) psg.sweep_reg_ = c.sweep & 0x7F;
        } else if (ident == 3) {
            if (wave_loaded_ != (long long)c.wav) {
                long long offset = (long long)c.wav - ROM_BASE;
                const Bytes& rom = data_.rom;
                bool inside = 0 <= offset && offset < (long long)rom.size() - 16;
                for (int i = 0; i < 16; i++) {
                    int byte = inside ? rom[offset + i] : 0;
                    psg.wave_banks_[psg.wave_bank_][2 * i] = byte >> 4;
                    psg.wave_banks_[psg.wave_bank_][2 * i + 1] = byte & 0xF;
                }
                wave_loaded_ = c.wav;
            }
            psg.wave_enabled_ = true;
        } else {
            psg.noise_reg_ = (psg.noise_reg_ & 0xF7) | (c.wav & 1 ? 0x08 : 0);
        }
        if (c.length) {
            hw.length = ident == 3 ? 256 - c.length : 64 - (c.length & 0x3F);
            hw.length_enabled = true;
        } else {
            hw.length_enabled = false;
        }
        cgb_pitch(c, hw);
        hw.on = true;
        if (ident >= 3) hw.phase = 0.0;
        if (ident == 1) {
            psg.sweep_shadow_ = hw.freq;
            int period = (psg.sweep_reg_ >> 4) & 7;
            psg.sweep_timer_ = period ? period : 8;
            psg.sweep_enabled_ = period != 0 || (psg.sweep_reg_ & 7) != 0;
        }
    }

    void cgb_pitch(const Chan& c, Psg::Channel& hw) {
        if (c.cgb == 4) psg_->noise_reg_ = (psg_->noise_reg_ & 0x08) | (c.cgb_freq & 0xF7);
        else hw.freq = c.cgb_freq & 0x7FF;
    }

    void cgb_apply(Chan& c, Psg::Channel& hw) {
        if (!(c.status & SF_ON)) return;
        if (c.modify & 1) cgb_pitch(c, hw);
        if (c.modify & 2) {
            int mask = 0x11 << (c.cgb - 1);
            int nr51 = (psg_->soundcnt_l_ >> 8) & ~mask;
            nr51 |= c.pan_bits & mask;
            psg_->soundcnt_l_ = (psg_->soundcnt_l_ & 0xFF) | (nr51 << 8);
            if (c.cgb == 3) {
                psg_->wave_volume_ = CGB3_VOLUME[std::max(0, std::min(15, c.env))];
                hw.volume = 15;
            } else {
                hw.volume = std::max(0, std::min(15, c.env));
            }
        }
        if (!hw.on) c.status = 0;
        c.modify = 0;
    }
};

std::unique_ptr<Renderer> Mp2kRom::render(const Song& song, const Options& options) {
    return std::make_unique<Mp2kRenderer>(*this, static_cast<const Mp2kEntry&>(song), options);
}

}  // namespace

std::unique_ptr<SoundSet> open_mp2k(const std::string& path, const Progress& progress, long song_table) {
    return std::make_unique<Mp2kRom>(path, song_table, progress);
}

}  // namespace gba
