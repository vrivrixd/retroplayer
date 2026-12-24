// Nintendo 64: The Legend of Zelda: Ocarina of Time and Majora's Mask (n64.py) - the cartridge's
// sound files found through its file table and the code's tables, played by a port of the
// games' own sound engine (zeldaret decompilations: seqplayer.c, playback.c, effects.c).
#include <algorithm>
#include <array>
#include <cmath>
#include <deque>
#include <functional>
#include <map>
#include <set>

#include "n64_mix.h"
#include "n64_tables.h"

namespace n64 {

std::unique_ptr<SoundSet> open_sm64(const std::string& path, Bytes rom);   // sm64.cpp
bool is_sm64(const Bytes& rom);
bool has_sm64_sound(const Bytes& rom);
std::unique_ptr<SoundSet> open_libmus(const std::string& path, Bytes rom);   // libmus.cpp
bool has_libmus_sound(const Bytes& rom);

namespace {

const int TICKS_PER_UPDATE = 3;
const double FRAME_RATE = 60 / 1.00278;
const double UPDATES_PER_SECOND = FRAME_RATE * TICKS_PER_UPDATE;
const long long MAX_TEMPO = (long long)(TICKS_PER_UPDATE * (60 * 1000 * 48) / 48 / (1000 * 1.00278 / 60));
const double UNK_2870 = 60.0 * TICKS_PER_UPDATE / RATE / MAX_TEMPO;
const int NUM_NOTES = 24;
const int UPDATES_PER_BLOCK = 12;
const u8 FILE_TABLE_START[20] = {0, 0, 0, 0, 0, 0, 0x10, 0x60, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x10, 0x60};
const int REVERBS[2][3] = {{0x30, 0x3000, 0x7FFF}, {0x20, 0x0800, 0x7FFF}};
const int ADSR_DISABLE = 0, ADSR_HANG = -1, ADSR_GOTO = -2, ADSR_RESTART = -3;
enum { ST_DISABLED, ST_INITIAL, ST_START_LOOP, ST_LOOP, ST_FADE, ST_HANG, ST_DECAY, ST_RELEASE, ST_SUSTAIN };
const int SCRIPT_END = -1;
const int CHANNELS_PER_BANK[7] = {3, 2, 3, 3, 2, 1, 2};
const char* BANK_NAMES[7] = {"Player", "Item", "Environment", "Enemy", "System", "Ocarina", "Voice"};

using Envelope = std::vector<std::pair<int, int>>;
using EnvRef = std::shared_ptr<const Envelope>;
const EnvRef& default_envelope() {
    static EnvRef e = std::make_shared<Envelope>(Envelope{{1, 32000}, {1000, 32000}, {ADSR_HANG, 0}, {ADSR_DISABLE, 0}});
    return e;
}

double decay_of(double x) { return (256.0 * ((1.0 / 256.0) / TICKS_PER_UPDATE)) / x; }
const double* adsr_decay() {
    static double t[256];
    static bool made = false;
    if (!made) {
        t[0] = 0.0;
        for (int i = 1; i < 256; i++) {
            if (i == 255) t[i] = decay_of(0.25);
            else if (i == 254) t[i] = decay_of(0.33);
            else if (i == 253) t[i] = decay_of(0.5);
            else if (i == 252) t[i] = decay_of(0.66);
            else if (i == 251) t[i] = decay_of(0.75);
            else if (i >= 128) t[i] = decay_of(251 - i);
            else if (i >= 16) t[i] = decay_of(4 * (143 - i));
            else t[i] = decay_of(60 * (23 - i));
        }
        made = true;
    }
    return t;
}

// Arguments of the channel commands from 0xA0: -1 none in the table; else a list (0 u8, 1 s16).
struct ArgSpec {
    bool known = false;
    std::vector<int> kinds;
};
void set_common(ArgSpec* t) {
    const std::pair<int, std::vector<int>> common[] = {
        {0xC1, {0}}, {0xC2, {1}}, {0xC3, {}}, {0xC4, {}}, {0xC5, {}}, {0xC6, {0}}, {0xC7, {0, 1}}, {0xC8, {0}},
        {0xC9, {0}}, {0xCA, {0}}, {0xCB, {1}}, {0xCC, {0}}, {0xCD, {0}}, {0xCE, {1}}, {0xCF, {1}},
        {0xD0, {0}}, {0xD1, {0}}, {0xD2, {0}}, {0xD3, {0}}, {0xD4, {0}}, {0xD5, {0}}, {0xD6, {0}}, {0xD7, {0}},
        {0xD8, {0}}, {0xD9, {0}}, {0xDA, {1}}, {0xDB, {0}}, {0xDC, {0}}, {0xDD, {0}}, {0xDE, {1}}, {0xDF, {0}},
        {0xE0, {0}}, {0xE1, {0, 0, 0}}, {0xE2, {0, 0, 0}}, {0xE3, {0}}, {0xE4, {}}, {0xE5, {0}}, {0xE6, {0}},
        {0xE7, {1}}, {0xE8, {0, 0, 0}}, {0xE9, {0}}, {0xEA, {}}, {0xEB, {0, 0}}, {0xEC, {}}, {0xED, {0}},
        {0xEE, {0}}, {0xEF, {1, 0}}, {0xF0, {}}, {0xF1, {0}}};
    for (auto& [cmd, kinds] : common) t[cmd] = {true, kinds};
}
const ArgSpec* chan_args(bool later) {
    static ArgSpec oot[256], mm[256];
    static bool made = false;
    if (!made) {
        const std::pair<int, std::vector<int>> o[] = {{0xB0, {1}}, {0xB1, {}}, {0xB2, {1}}, {0xB3, {0}}, {0xB4, {}}, {0xB5, {}},
                                                      {0xB6, {}}, {0xB7, {1}}, {0xB8, {0}}, {0xB9, {0}}, {0xBA, {0}}, {0xBB, {0, 1}},
                                                      {0xBC, {1}}, {0xBD, {1, 1}}, {0xBE, {}}, {0xBF, {}}, {0xC0, {}}};
        for (auto& [cmd, kinds] : o) oot[cmd] = {true, kinds};
        const std::pair<int, std::vector<int>> m[] = {
            {0xA0, {1}}, {0xA1, {}}, {0xA2, {1}}, {0xA3, {}}, {0xA4, {0}}, {0xA5, {}}, {0xA6, {0, 1}}, {0xA7, {0}},
            {0xA8, {1, 1}}, {0xA9, {}}, {0xAA, {}}, {0xAB, {}}, {0xAC, {}}, {0xAD, {}}, {0xAE, {}}, {0xAF, {}},
            {0xB0, {1}}, {0xB1, {}}, {0xB2, {1}}, {0xB3, {0}}, {0xB4, {}}, {0xB5, {}}, {0xB6, {}}, {0xB7, {1}}, {0xB8, {0}},
            {0xB9, {0}}, {0xBA, {0}}, {0xBB, {0, 1}}, {0xBC, {1}}, {0xBD, {1}}, {0xBE, {0}}, {0xBF, {}}, {0xC0, {}}};
        for (auto& [cmd, kinds] : m) mm[cmd] = {true, kinds};
        set_common(oot);
        set_common(mm);
        made = true;
    }
    return later ? mm : oot;
}
// FLOW_ARGS: -1 none, 0 u8, 1 s16
int flow_kind(int cmd) {
    switch (cmd) {
        case 0xF2: case 0xF3: case 0xF4: case 0xF8: return 0;
        case 0xF5: case 0xF9: case 0xFA: case 0xFB: case 0xFC: return 1;
    }
    return -1;
}

long long sign8(long long v) {
    v &= 0xFF;
    return v & 0x80 ? v - 0x100 : v;
}
long long sign16(long long v) {
    v &= 0xFFFF;
    return v & 0x8000 ? v - 0x10000 : v;
}
long long floordiv(long long a, long long b) {
    long long q = a / b;
    if ((a % b != 0) && ((a < 0) != (b < 0))) q--;
    return q;
}
// Python's % on ints.
long long pymod(long long a, long long b) {
    long long m = a % b;
    if (m != 0 && ((b < 0) != (m < 0))) m += b;
    return m;
}

float be_float(const u8* p) {
    u32 v = be32(p);
    float f;
    memcpy(&f, &v, 4);
    return f;
}

// ------------------------------------------------------------------ sound fonts

struct Instrument {
    int lo, hi, decay_index;
    EnvRef envelope;
    TunedSample low, normal, high;
    const TunedSample* tuned_sample(int semitone) const {
        if (semitone < lo) return &low;
        if (semitone <= hi) return &normal;
        return &high;
    }
};

struct Drum {
    int decay_index, pan;
    TunedSample tuned;
    EnvRef envelope;
};

class ZeldaAudio;

class SoundFont {
public:
    SoundFont(ZeldaAudio& audio, int number);
    int number, num_instruments, num_drums, num_sfx;
    std::vector<std::unique_ptr<Instrument>> instruments;
    std::vector<std::unique_ptr<Drum>> drums;
    std::vector<std::unique_ptr<TunedSample>> sfx;

private:
    ZeldaAudio& audio_;
    const u8* d_;
    size_t n_;
    long long bank_base_[2];
    std::map<size_t, std::unique_ptr<Sample>> samples_;
    std::map<size_t, EnvRef> envelopes_;
    u32 be32_at(size_t at) const { return at + 4 <= n_ ? be32(d_ + at) : 0; }
    std::unique_ptr<Instrument> instrument(size_t at);
    std::unique_ptr<Drum> drum(size_t at);
    TunedSample tuned(size_t at);
    EnvRef envelope(size_t at);
    const Sample* sample(size_t at);
};

class ZeldaAudio {
public:
    struct Row {
        long long address, size;
        int a, b, c;
    };
    const Bytes& rom;
    size_t file_table = 0;
    Bytes font_data, seq_data, sample_data;
    long long seq_offset = -1;
    std::vector<Row> fonts, sequences, banks;
    std::vector<std::vector<int>> seq_fonts;
    int code_file = 0;
    // Games without the Zelda file system (Pokemon Stadium 2): the sound tables lie in the code as
    // it is stored, and the three sound files in the cartridge, found by what they hold.
    bool loose = false;
    long long font_at = -1, sample_at = -1, tables_at = -1;

    explicit ZeldaAudio(const Bytes& r) : rom(r) {
        long long table = find_file_table();
        if (table < 0 && find_loose()) return;
        if (table < 0) throw Error("no Nintendo 64 Zelda file table found");
        file_table = (size_t)table;
        std::vector<std::array<u32, 4>> rows;
        size_t at = file_table;
        while (at + 16 <= rom.size() && rows.size() < 4096) {
            std::array<u32, 4> row = {be32(&rom[at]), be32(&rom[at + 4]), be32(&rom[at + 8]), be32(&rom[at + 12])};
            if (row[0] == 0 && row[1] == 0 && !rows.empty()) break;
            rows.push_back(row);
            at += 16;
        }
        if (rows.size() < 7) throw Error("the file table is too short");
        bool ok;
        font_data = file(rows[3], ok);
        seq_data = file(rows[4], ok);
        sample_data = file(rows[5], ok);
        seq_offset = rows[4][3] == 0 ? (long long)rows[4][2] : -1;
        for (size_t index = 6; index < rows.size(); index++) {
            long long size = (long long)rows[index][1] - rows[index][0];
            if (!(0x40000 <= size && size <= 0x400000)) continue;
            Bytes code = file(rows[index], ok);
            if (!ok) continue;
            long long fat, sat, bat;
            std::vector<Row> f, s, b;
            if (!find_table(code, font_data.size(), fat, f) || !find_table(code, seq_data.size(), sat, s) ||
                !find_table(code, sample_data.size(), bat, b))
                continue;
            size_t mapping = (fat + 16 + 16 * f.size() + 15) & ~(size_t)15;
            size_t count = s.size();
            if (mapping + 2 * count > code.size() || be16(&code[mapping]) != 2 * count) continue;
            seq_fonts.clear();
            for (size_t n = 0; n < count; n++) {
                size_t lst = mapping + be16(&code[mapping + 2 * n]);
                int k = lst < code.size() ? code[lst] : 0;
                std::vector<int> list;
                for (int j = 0; j < k && lst + 1 + j < code.size(); j++) list.push_back(code[lst + 1 + j]);
                seq_fonts.push_back(list);
            }
            fonts = f;
            sequences = s;
            banks = b;
            code_file = (int)index;
            return;
        }
        throw Error("the sound tables were not found in the game's code");
    }

    const Row& real(const std::vector<Row>& table, size_t index) const {
        const Row& row = table.at(index);
        if (row.size == 0 && row.address < (long long)table.size()) return table[row.address];
        return row;
    }
    long long bank_address(size_t index) const {
        if (index >= banks.size()) return -1;
        return real(banks, index).address;
    }
    SoundFont* font(int number) {
        auto it = fonts_.find(number);
        if (it != fonts_.end()) return it->second.get();
        std::unique_ptr<SoundFont> f;
        if (0 <= number && number < (int)fonts.size()) f = std::make_unique<SoundFont>(*this, number);
        return (fonts_[number] = std::move(f)).get();
    }
    std::vector<u8> sequence(size_t index) const {
        const Row& row = real(sequences, index);
        size_t a = std::min<size_t>(row.address, seq_data.size()), b = std::min<size_t>(row.address + row.size, seq_data.size());
        return std::vector<u8>(seq_data.begin() + a, seq_data.begin() + std::max(a, b));
    }

private:
    std::map<int, std::unique_ptr<SoundFont>> fonts_;

    struct Table {
        size_t at;
        std::vector<Row> rows;
    };

    // A table as the sound code keeps them: a count, 14 zero bytes, then 16-byte rows (address, size,
    // medium, cache policy, three numbers); a row of size 0 points at another row.
    bool loose_table(size_t at, Table& t) const {
        int count = (s16)be16(&rom[at]);
        if (count < 1 || count > 1024 || at + 16 + 16 * (size_t)count > rom.size()) return false;
        for (int k = 2; k < 16; k++)
            if (rom[at + k]) return false;
        t.at = at;
        t.rows.clear();
        for (int i = 0; i < count; i++) {
            size_t r = at + 16 + 16 * i;
            long long address = be32(&rom[r]), size = be32(&rom[r + 4]);
            if (rom[r + 8] > 5 || rom[r + 9] > 4) return false;
            if (size == 0) {
                if (address >= count) return false;
            } else if (address % 16 || size > 0x2000000 || address > 0x4000000) {
                return false;
            }
            t.rows.push_back({address, size, be16(&rom[r + 10]), be16(&rom[r + 12]), be16(&rom[r + 14])});
        }
        return t.rows[0].address == 0 && t.rows[0].size > 0;
    }

    static long long span(const std::vector<Row>& rows) {
        long long end = 0;
        for (auto& r : rows) end = std::max(end, r.size ? r.address + r.size : 0);
        return end;
    }

    bool find_loose() {
        // the sequence table: followed by the list of each sequence's sound fonts (offsets from 2 x count)
        std::vector<Table> found;
        for (size_t at = 0; at + 32 <= rom.size() && found.size() < 256; at += 16) {
            if (rom[at] > 4 || rom[at + 2] || rom[at + 3]) continue;
            Table t;
            if (loose_table(at, t)) found.push_back(t);
        }
        for (auto& sq : found) {
            size_t count = sq.rows.size(), mapping = sq.at + 16 + 16 * count;
            if (count < 2 || mapping + 2 * count > rom.size() || be16(&rom[mapping]) != 2 * count) continue;
            const Table *ft = nullptr, *st = nullptr;
            for (auto& t : found) {
                if (&t == &sq || (t.at > sq.at ? t.at - sq.at : sq.at - t.at) > 0x8000) continue;
                bool numbers = false;
                for (auto& r : t.rows) numbers |= r.a || r.b || r.c;
                if (numbers && !ft) ft = &t;
                else if (!numbers && !st) st = &t;
            }
            if (!ft || !st) continue;
            long long fspan = span(ft->rows), sspan = span(sq.rows), bspan = span(st->rows);
            // the sound fonts: each starts with two offsets inside itself (drums, sound effects)
            long long fonts_file = -1;
            for (size_t x = 0; x + fspan <= rom.size(); x += 16) {
                bool ok = true;
                int tested = 0;
                for (auto& r : ft->rows) {
                    if (!r.size) continue;
                    u32 d = be32(&rom[x + r.address]), e = be32(&rom[x + r.address + 4]);
                    if (d >= r.size || e >= r.size || d % 4 || e % 4) {
                        ok = false;
                        break;
                    }
                    if (++tested == 24) break;
                }
                if (ok) {
                    fonts_file = (long long)x;
                    break;
                }
            }
            // the sequences: each starts with one of the commands that open a sequence
            long long seq_file = -1;
            for (size_t x = 0; x + sspan <= rom.size(); x += 16) {
                int good = 0, all = 0;
                for (auto& r : sq.rows) {
                    if (!r.size) continue;
                    all++;
                    int b = rom[x + r.address];
                    if (b == 0xD3 || b == 0xD5 || b == 0xD7 || b == 0xDB || b == 0xDD || b == 0xD6 || b == 0xD0 ||
                        b == 0xCC || b == 0xFE || b == 0xC6 || b == 0xF1 || b == 0xF2)
                        good++;
                    else if (all - good > all / 10 + 1)
                        break;
                }
                if (all && good * 10 >= all * 9) {
                    seq_file = (long long)x;
                    break;
                }
            }
            if (fonts_file < 0 || seq_file < 0) continue;
            // the samples: between the two (Pokemon Stadium 2 keeps them right after the fonts)
            long long samples = -1;
            if (seq_file - bspan >= fonts_file + fspan) samples = seq_file - bspan;
            else if (fonts_file + fspan + bspan <= (long long)rom.size()) samples = (fonts_file + fspan + 15) & ~15LL;
            if (samples < 0) continue;
            font_data.assign(rom.begin() + fonts_file, rom.begin() + fonts_file + fspan);
            seq_data.assign(rom.begin() + seq_file, rom.begin() + seq_file + sspan);
            sample_data.assign(rom.begin() + samples, rom.begin() + std::min<long long>(rom.size(), samples + bspan));
            seq_offset = seq_file;
            font_at = fonts_file;
            sample_at = samples;
            tables_at = (long long)std::min({sq.at, ft->at, st->at});
            fonts = ft->rows;
            sequences = sq.rows;
            banks = st->rows;
            seq_fonts.clear();
            for (size_t n = 0; n < count; n++) {
                size_t lst = mapping + be16(&rom[mapping + 2 * n]);
                int k = lst < rom.size() ? rom[lst] : 0;
                std::vector<int> list;
                for (int j = 0; j < k && lst + 1 + j < rom.size(); j++) list.push_back(rom[lst + 1 + j]);
                seq_fonts.push_back(list);
            }
            loose = true;
            return true;
        }
        return false;
    }

    long long find_file_table() const {
        size_t start = 0;
        for (;;) {
            long long at = find_bytes(rom, FILE_TABLE_START, sizeof FILE_TABLE_START, start);
            if (at < 0) return -1;
            if (at % 4 == 0 && (size_t)at + 0x2C <= rom.size() && be32(&rom[at + 0x20]) == (u32)at && be32(&rom[at + 0x28]) == (u32)at)
                return at;
            start = at + 1;
        }
    }

    Bytes file(const std::array<u32, 4>& row, bool& ok) const {
        long long size = (long long)row[1] - row[0];
        ok = false;
        if (size <= 0 || row[2] >= rom.size()) return {};
        ok = true;
        if (row[3] == 0) {
            size_t end = std::min<size_t>(rom.size(), (size_t)row[2] + size);
            return Bytes(rom.begin() + row[2], rom.begin() + end);
        }
        size_t end = std::min<size_t>(rom.size(), std::max<size_t>(row[2], row[3]));
        Bytes out = yaz0(rom.data() + row[2], end - row[2]);
        if (out.empty() && !(end - row[2] >= 4 && !memcmp(rom.data() + row[2], "Yaz0", 4))) ok = false;
        return out;
    }

    static bool find_table(const Bytes& code, size_t file_size, long long& found_at, std::vector<Row>& found) {
        bool have = false;
        for (long long at = 0; at < (long long)code.size() - 32; at += 16) {
            int count = (s16)be16(&code[at]);
            if (count < 1 || count > 1024 || at + 16 + 16 * count > (long long)code.size()) continue;
            bool zero = true;
            for (int k = 2; k < 16; k++)
                if (code[at + k]) zero = false;
            if (!zero) continue;
            std::vector<Row> rows;
            long long furthest = 0;
            for (int i = 0; i < count; i++) {
                size_t r = at + 16 + 16 * i;
                long long address = be32(&code[r]), size = be32(&code[r + 4]);
                if (code[r + 8] > 4 || code[r + 9] > 4) break;
                if (size == 0) {
                    if (address >= count) break;
                } else if (address % 16 || address + size > (long long)file_size) {
                    break;
                }
                furthest = std::max(furthest, size ? address + size : 0);
                rows.push_back({address, size, be16(&code[r + 10]), be16(&code[r + 12]), be16(&code[r + 14])});
            }
            if ((int)rows.size() == count && furthest >= (long long)file_size - 0x100) {
                if (have) return false;
                have = true;
                found_at = at;
                found = rows;
            }
        }
        return have;
    }
};

SoundFont::SoundFont(ZeldaAudio& audio, int number_) : number(number_), audio_(audio) {
    const ZeldaAudio::Row& row = audio.fonts[number];
    size_t a = std::min<size_t>(row.address, audio.font_data.size());
    size_t b = std::min<size_t>(row.address + row.size, audio.font_data.size());
    d_ = audio.font_data.data() + a;
    n_ = b > a ? b - a : 0;
    int bank1 = row.a >> 8, bank2 = row.a & 0xFF;
    bank_base_[0] = audio.bank_address(bank1);
    bank_base_[1] = bank2 != 0xFF ? audio.bank_address(bank2) : -1;
    num_instruments = row.b >> 8;
    num_drums = row.b & 0xFF;
    num_sfx = row.c;
    for (int i = 0; i < num_instruments; i++)
        instruments.push_back(8 + 4 * i + 4 <= (int)n_ ? instrument(be32_at(8 + 4 * i)) : nullptr);
    size_t drums_at = n_ >= 4 ? be32_at(0) : 0;
    for (int i = 0; i < (drums_at ? num_drums : 0); i++) {
        size_t at = drums_at + 4 * i + 4 <= n_ ? be32_at(drums_at + 4 * i) : 0;
        drums.push_back(at ? drum(at) : nullptr);
    }
    size_t sfx_at = n_ >= 8 ? be32_at(4) : 0;
    for (int i = 0; i < (sfx_at ? num_sfx : 0); i++) {
        size_t at = sfx_at + 8 * i;
        std::unique_ptr<TunedSample> t;
        if (at + 8 <= n_) {
            TunedSample ts = tuned(at);
            if (ts.sample) t = std::make_unique<TunedSample>(ts);
        }
        sfx.push_back(std::move(t));
    }
}

std::unique_ptr<Instrument> SoundFont::instrument(size_t at) {
    if (!at || at + 32 > n_) return nullptr;
    auto inst = std::make_unique<Instrument>();
    inst->lo = d_[at + 1];
    inst->hi = d_[at + 2];
    inst->decay_index = d_[at + 3];
    inst->envelope = envelope(be32_at(at + 4));
    inst->low = tuned(at + 8);
    inst->normal = tuned(at + 16);
    inst->high = tuned(at + 24);
    return inst;
}

std::unique_ptr<Drum> SoundFont::drum(size_t at) {
    if (at + 16 > n_) return nullptr;
    auto d = std::make_unique<Drum>();
    d->decay_index = d_[at];
    d->pan = d_[at + 1];
    d->tuned = tuned(at + 4);
    d->envelope = envelope(be32_at(at + 12));
    return d;
}

TunedSample SoundFont::tuned(size_t at) {
    u32 ptr = be32_at(at);
    double tuning = at + 8 <= n_ ? (double)be_float(d_ + at + 4) : 0.0;
    return {sample(ptr), tuning};
}

EnvRef SoundFont::envelope(size_t at) {
    auto it = envelopes_.find(at);
    if (it != envelopes_.end()) return it->second;
    auto points = std::make_shared<Envelope>();
    size_t i = at;
    while (at && i + 4 <= n_ && points->size() < 64) {
        int delay = (s16)be16(d_ + i), arg = (s16)be16(d_ + i + 2);
        points->push_back({delay, arg});
        i += 4;
        if (delay == ADSR_DISABLE || delay == ADSR_HANG || delay == ADSR_RESTART || delay == ADSR_GOTO) break;
    }
    EnvRef env = points->empty() ? default_envelope() : EnvRef(points);
    envelopes_[at] = env;
    return env;
}

const Sample* SoundFont::sample(size_t at) {
    if (!at || at + 16 > n_) return nullptr;
    auto it = samples_.find(at);
    if (it != samples_.end()) return it->second.get();
    u32 word = be32_at(at);
    int codec = (word >> 28) & 7, medium = (word >> 26) & 3;
    u32 size = word & 0xFFFFFF;
    u32 addr = be32_at(at + 4), loop_at = be32_at(at + 8), book_at = be32_at(at + 12);
    std::unique_ptr<Sample> s;
    long long base = medium < 2 ? bank_base_[medium] : -1;
    if (size && base >= 0 && loop_at + 16 <= n_) {
        const Bytes& sd = audio_.sample_data;
        size_t a = std::min<size_t>(sd.size(), base + addr), b = std::min<size_t>(sd.size(), base + addr + size);
        const u8* raw = sd.data() + a;
        size_t rn = b - a;
        long long start = be32_at(loop_at), end = be32_at(loop_at + 4), count = be32_at(loop_at + 8);
        std::vector<s16> pcm;
        bool have = false;
        if (codec == 0 || codec == 3) {
            if (book_at + 8 <= n_) {
                int order = (int)be32_at(book_at), npred = (int)be32_at(book_at + 4);
                if (order == 2 && 0 < npred && npred <= 16 && book_at + 8 + npred * 32 <= n_) {
                    std::vector<int16_t> book(npred * 16);
                    for (int k = 0; k < npred * 16; k++) book[k] = (int16_t)be16(d_ + book_at + 8 + 2 * k);
                    pcm = vadpcm(raw, rn, codec == 0 ? 9 : 5, book, npred);
                    have = true;
                }
            }
        } else if (codec == 1) {
            for (size_t k = 0; k < rn; k++) pcm.push_back((s16)((int8_t)raw[k] * 256));
            have = true;
        } else if (codec == 2 || codec == 5) {
            for (size_t k = 0; k + 1 < rn; k += 2) pcm.push_back((s16)be16(raw + k));
            have = true;
        }
        if (have && !pcm.empty()) {
            end = end ? std::min(end, (long long)pcm.size()) : (long long)pcm.size();
            s = std::make_unique<Sample>();
            s->pcm.resize(pcm.size());
            for (size_t k = 0; k < pcm.size(); k++) s->pcm[k] = (float)pcm[k] / 32768.0f;
            s->loop_start = start;
            s->loop_end = end;
            s->loop_count = count;
            s->codec = codec;
        }
    }
    return (samples_[at] = std::move(s)).get();
}

// ------------------------------------------------------------------ songs

struct N64Song : Song {
    int index = 0;
    std::string kind;   // song, program, sfx, sample (a sound font's sound effect, played as it is stored)
    int font = -1, font_sound = -1;   // sample
    bool alias = false;
    bool has_sfx = false;
    int sfx_channel = 0, sfx_low = 0, sfx_high = -1;   // -1: None
    std::string sfx_bank;
};

int count_channels(const std::vector<u8>& seq) {
    std::set<int> count;
    size_t pc = 0;
    for (int k = 0; k < 200; k++) {
        if (pc >= seq.size()) break;
        int cmd = seq[pc++];
        if ((0x90 <= cmd && cmd <= 0x9F) || (0xA0 <= cmd && cmd <= 0xAF)) {
            count.insert(cmd & 0xF);
            pc += 2;
        } else if (cmd == 0xD7 || cmd == 0xD6) {
            if (cmd == 0xD7 && pc + 2 <= seq.size()) {
                int bits = be16(&seq[pc]);
                for (int i = 0; i < 16; i++)
                    if (bits >> i & 1) count.insert(i);
            }
            pc += 2;
        } else if (cmd == 0xDD || cmd == 0xDB || cmd == 0xD5 || cmd == 0xD9 || cmd == 0xD3 || cmd == 0xD0 || cmd == 0xDE ||
                   cmd == 0xDF || cmd == 0xDC || cmd == 0xCC || cmd == 0xC9 || cmd == 0xC8 || cmd == 0xCE || cmd == 0xF1 ||
                   cmd == 0xD1 || cmd == 0xD2) {
            pc += 1;
        } else if (cmd == 0xDA) {
            pc += 3;
        } else {
            break;
        }
    }
    return std::max(1, (int)count.size());
}

// ------------------------------------------------------------------ the engine

struct Script {
    long long pc = 0;
    int depth = 0;
    long long stack[4] = {0, 0, 0, 0};
    long long loop_iters[4] = {0, 0, 0, 0};
    long long value = 0;
    long long loops = 0;
};

struct Adsr {
    int state = ST_DISABLED;
    bool decay_flag = false, release_flag = false, hang_flag = false;
    long long delay = 0;
    EnvRef envelope = default_envelope();
    long long index = 0;
    double sustain = 0.0, current = 0.0, target = 0.0, velocity = 0.0, fade_out = 0.0;

    void init(EnvRef env) {
        state = ST_DISABLED;
        decay_flag = release_flag = hang_flag = false;
        delay = 0;
        envelope = env ? env : default_envelope();
        sustain = 0.0;
        current = 0.0;
    }
    void fade() {
        current += velocity;
        delay -= 1;
        if (delay <= 0) state = ST_LOOP;
    }
    double update() {
        int st = state;
        if (st == ST_DISABLED) return 0.0;
        if (st == ST_INITIAL && hang_flag) {
            state = ST_HANG;
        } else if (st == ST_INITIAL || st == ST_START_LOOP || st == ST_LOOP) {
            if (st != ST_LOOP) {
                index = 0;
                state = ST_LOOP;
            }
            int guard = 0;
            for (;;) {
                guard++;
                const Envelope& env = *envelope;
                long long n = (long long)env.size();
                std::pair<int, int> point = std::make_pair(ADSR_DISABLE, 0);
                if (index < n) {
                    if (index >= 0) point = env[index];
                    else if (index >= -n) point = env[n + index];
                    else throw Error("an envelope points before its start");
                }
                delay = point.first;
                if (delay == ADSR_DISABLE) state = ST_DISABLED;
                else if (delay == ADSR_HANG) state = ST_HANG;
                else if (delay == ADSR_GOTO && guard < 32) {
                    index = point.second;
                    continue;
                } else if (delay == ADSR_RESTART || delay == ADSR_GOTO) {
                    state = ST_INITIAL;
                } else {
                    delay = sign16((long long)(delay * (TICKS_PER_UPDATE / 4.0)));
                    if (delay == 0) delay = 1;
                    double t = point.second / 32767.0;
                    target = t * t;
                    velocity = (target - current) / delay;
                    state = ST_FADE;
                    index++;
                }
                break;
            }
            if (state == ST_FADE) fade();
        } else if (st == ST_FADE) {
            fade();
        } else if (st == ST_DECAY || st == ST_RELEASE) {
            current -= fade_out;
            if (sustain != 0.0 && st == ST_DECAY) {
                if (current < sustain) {
                    current = sustain;
                    delay = 128;
                    state = ST_SUSTAIN;
                }
            } else if (current < 0.00001) {
                current = 0.0;
                state = ST_DISABLED;
            }
        } else if (st == ST_SUSTAIN) {
            delay -= 1;
            if (delay == 0) state = ST_RELEASE;
        }
        if (decay_flag) {
            state = ST_DECAY;
            decay_flag = false;
        }
        if (release_flag) {
            state = ST_RELEASE;
            release_flag = false;
        }
        return std::min(1.0, std::max(0.0, current));
    }
};

struct Channel;
struct Layer;

struct Porta {
    long long mode = 0, cur = 0, speed = 0;
    double extent = 0.0;
};

struct Vib {
    long long time = 0;
    Channel* channel = nullptr;
    long long depth_timer = 0, depth = 0, rate_timer = 0, rate = 0, delay = 0;
};

struct Note : MixNote {
    int index = 0;
    int list = -1;   // -1 none
    Layer* parent = nullptr;
    Layer* prev_parent = nullptr;
    Layer* wanted = nullptr;
    int priority = 0;
    int unk_04 = 0;
    Adsr adsr;
    bool has_attrs = false;
    double a_freq = 0, a_vel = 0;
    long long a_pan = 0, a_reverb = 0, a_gain = 0, a_stereo = 0;
    bool has_porta = false;
    Porta portamento;
    double porta_scale = 1.0, vib_scale = 1.0;
    bool has_vib = false;
    Vib vib;
    int harmonic = 0;
    bool stereo_fx = false;
    long long gain = 0;
};

struct Layer : Script {
    Channel* channel = nullptr;
    bool enabled = false, finished = false;
    Note* note = nullptr;
    EnvRef envelope;
    int decay_index = 0;
    bool muted = false, continuous = false, bit3 = false, ignore_drum_pan = false, bit1 = false, props_init = false;
    long long stereo = 0, porta_mode = 0;
    Porta porta;
    long long gate_time = 0x80, pan = 0x40, transposition = 0, delay = 0, gate_delay = 0, delay2 = 0, last_delay = 0,
              short_delay = 0;
    const Instrument* instrument = nullptr;
    const TunedSample* tuned = nullptr;
    double freq_scale = 1.0, bend = 1.0, vel_sq = 0.0, vel_sq2 = 0.0;
    long long inst_or_wave = 0xFF, semitone = 0, porta_target = 0, porta_time = 0;
    double note_freq = 1.0, note_vel = 0.0;
    long long note_pan = 0x40;
};

struct SeqPlayer;

struct Channel : Script {
    SeqPlayer* player;
    int index;
    Layer* layers[4] = {nullptr, nullptr, nullptr, nullptr};
    bool enabled = false, finished = false, stop_script = false, muted = false, has_instrument = false, stereo_fx = false;
    long long transposition = 0;
    bool large_notes = false;
    long long book_offset = 0, stereo = 0;
    bool change_volume = true, change_pan = true, change_freq = true;
    long long new_pan = 0x40, pan_weight = 0x80, vel_random = 0, gate_random = 0, reverb_index = 0, reverb = 0, gain = 0;
    int note_priority = 3, other_priority = 1;
    long long delay = 0;
    EnvRef envelope = default_envelope();
    int decay_index = 0xF0;
    long long sustain = 0;
    long long vib_rate_target = 0x800, vib_rate_start = 0x800, vib_depth_target = 0, vib_depth_start = 0;
    long long vib_rate_delay = 0, vib_depth_delay = 0, vib_delay = 0;
    double volume = 1.0, volume_scale = 1.0, freq_scale = 1.0, applied_volume = 1.0;
    long long pan = 0x40 * 0x80;
    long long io[8];
    int font = 0;
    long long mute_behavior = 0, alloc_policy = 0;
    long long inst_or_wave = 0;
    const Instrument* instrument = nullptr;
    long long dyn_table = 0, unk_22 = 0, start_sample = 0;

    Channel(SeqPlayer* p, int i);
};

class Engine;

struct SeqPlayer : Script {
    Engine& engine;
    const N64Song& song;
    ZeldaAudio& audio;
    bool later;
    const ArgSpec* args;
    int chan_table_from;
    long long mute_behavior = 0x40 | 0x20, alloc_policy = 0;
    int default_font = 0;
    std::vector<Channel*> channels;
    size_t seq_id = 0;
    std::vector<u8> data;
    std::vector<int> font_list;
    std::set<int> loaded_fonts;
    bool enabled = true, finished = false, stop_script = false;
    long long delay = 0;
    int state = 1;
    long long fade_timer = 0, fade_timer_eu = 0;
    long long tempo_acc = 0, tempo = 120 * 48, tempo_change = 0, transposition = 0;
    long long short_vel_at = -1, short_gate_at = -1;
    double fade_volume = 1.0, fade_velocity = 0.0, fade_volume_scale = 1.0, applied_fade = 1.0, mute_scale = 0.5;
    bool recalc_volume = true;
    long long io[8];

    SeqPlayer(Engine& e, const N64Song& s, ZeldaAudio& a, bool later_);
    void load(size_t seq);
    int u8(Script& st) {
        long long pc = st.pc;
        int v = 0xFF;
        long long n = (long long)data.size();
        if (pc < n) {
            if (pc >= 0) v = data[pc];
            else if (pc >= -n) v = data[n + pc];
            else throw Error("a sequence read before its start");
        }
        st.pc++;
        return v;
    }
    long long rs16(Script& st) {
        int hi = u8(st);
        return sign16((hi << 8) | u8(st));
    }
    long long var(Script& st) {
        long long v = u8(st);
        if (v & 0x80) v = ((v << 8) & 0x7F00) | u8(st);
        return v;
    }
    long long short_value(long long at, const int* def, int index) {
        if (at < 0) return def[index];
        return at + index < (long long)data.size() ? data[at + index] : 0;
    }
    long long flow(Script& st, int cmd, long long arg);
    long long flow_arg(Script& st, int cmd) {
        int k = flow_kind(cmd);
        if (k < 0) return 0;
        return k == 0 ? u8(st) : rs16(st);
    }
    void process();
    bool seq_command(int cmd);
    void channel_enable(int index, long long pc);
    void process_sound();
    int be16_at(long long ptr, int fallback) const { return ptr + 2 <= (long long)data.size() ? be16(&data[ptr]) : fallback; }
};

Channel::Channel(SeqPlayer* p, int i) : player(p), index(i) {
    for (auto& v : io) v = -1;
    font = p->default_font;
    mute_behavior = p->mute_behavior;
    alloc_policy = p->alloc_policy;
}

class Engine {
public:
    Engine(const N64Song& song, ZeldaAudio& audio, bool later) {
        for (int i = 0; i < NUM_NOTES; i++) {
            notes_store.push_back(std::make_unique<Note>());
            notes_store.back()->index = i;
            notes.push_back(notes_store.back().get());
        }
        for (int i = NUM_NOTES - 1; i >= 0; i--) lists[L_DISABLED].push_back(notes[i]);
        for (Note* n : notes) n->list = L_DISABLED;
        player = std::make_unique<SeqPlayer>(*this, song, audio, later);
    }
    enum { L_DISABLED, L_DECAYING, L_RELEASING, L_ACTIVE };
    long long random = 0x12345678;
    std::vector<std::unique_ptr<Note>> notes_store;
    std::vector<Note*> notes;
    std::vector<Note*> lists[4];
    int free_layers = 64;
    std::unique_ptr<SeqPlayer> player;
    std::deque<std::unique_ptr<Layer>> layer_store;
    std::deque<std::unique_ptr<Channel>> channel_store;

    Channel* new_channel(SeqPlayer* p, int i) {
        channel_store.push_back(std::make_unique<Channel>(p, i));
        return channel_store.back().get();
    }

    void list_remove(Note* n) {
        if (n->list >= 0) {
            auto& l = lists[n->list];
            auto it = std::find(l.begin(), l.end(), n);
            if (it != l.end()) l.erase(it);
            n->list = -1;
        }
    }
    void push_back(int name, Note* n) {
        if (n->list < 0) {
            lists[name].insert(lists[name].begin(), n);
            n->list = name;
        }
    }
    void push_front(int name, Note* n) {
        if (n->list < 0) {
            lists[name].push_back(n);
            n->list = name;
        }
    }
    Note* pop_back(int name) {
        auto& l = lists[name];
        if (l.empty()) return nullptr;
        Note* n = l.front();
        l.erase(l.begin());
        n->list = -1;
        return n;
    }

    void player_disable(SeqPlayer& p) {
        for (Channel* c : p.channels) channel_disable(*c);
        p.enabled = false;
        p.finished = true;
    }
    void channel_disable(Channel& c) {
        for (int i = 0; i < 4; i++) layer_free(c, i);
        c.enabled = false;
        c.finished = true;
    }
    void layer_free(Channel& c, int i) {
        Layer* layer = c.layers[i];
        if (layer) {
            free_layers++;
            layer_disable(*layer);
            c.layers[i] = nullptr;
        }
    }
    void layer_disable(Layer& layer) {
        if (layer.channel && layer.channel->player->finished) note_release(&layer);
        else note_decay(&layer);
        layer.enabled = false;
        layer.finished = true;
    }
    int set_layer(Channel& c, int i) {
        if (!c.layers[i]) {
            if (free_layers <= 0) return -1;
            free_layers--;
            layer_store.push_back(std::make_unique<Layer>());
            c.layers[i] = layer_store.back().get();
        } else {
            note_decay(c.layers[i]);
        }
        Layer& layer = *c.layers[i];
        Channel* keep_channel = &c;
        Note* keep_note = layer.note;
        (void)keep_note;
        static_cast<Script&>(layer) = Script();
        layer.channel = keep_channel;
        layer.envelope = c.envelope;
        layer.decay_index = 0;
        layer.enabled = true;
        layer.finished = false;
        layer.muted = layer.continuous = layer.bit3 = layer.ignore_drum_pan = layer.bit1 = layer.props_init = false;
        layer.stereo = 0;
        layer.porta_mode = 0;
        layer.porta = Porta();
        layer.gate_time = 0x80;
        layer.pan = 0x40;
        layer.transposition = 0;
        layer.delay = layer.gate_delay = layer.delay2 = layer.last_delay = layer.short_delay = 0;
        layer.note = nullptr;
        layer.instrument = nullptr;
        layer.tuned = nullptr;
        layer.freq_scale = 1.0;
        layer.bend = 1.0;
        layer.vel_sq = layer.vel_sq2 = 0.0;
        layer.inst_or_wave = 0xFF;
        layer.semitone = 0;
        layer.porta_target = 0;
        layer.porta_time = 0;
        layer.note_freq = 1.0;
        layer.note_vel = 0.0;
        layer.note_pan = 0x40;
        layer.pc = 0;
        return 0;
    }

    const Instrument* instrument(int font, long long inst_id) {
        SeqPlayer& p = *player;
        SoundFont* f = font != 0xFF && p.loaded_fonts.count(font) ? p.audio.font(font) : nullptr;
        if (!f || inst_id >= f->num_instruments) return nullptr;
        return f->instruments[inst_id].get();
    }
    // (inst_or_wave, instrument); the target's envelope and decay are set.
    template <class T>
    std::pair<long long, const Instrument*> get_instrument(Channel& c, long long inst_id, T& target) {
        const Instrument* inst = instrument(c.font, inst_id);
        if (!inst) return {0, nullptr};
        target.envelope = inst->envelope;
        target.decay_index = inst->decay_index;
        return {inst_id + 2, inst};
    }
    void channel_set_instrument(Channel& c, long long inst_id) {
        if (inst_id >= 0x80) {
            c.inst_or_wave = inst_id;
            c.instrument = nullptr;
        } else if (inst_id == 0x7F) {
            c.inst_or_wave = 0;
            c.instrument = nullptr;
        } else if (inst_id == 0x7E) {
            c.inst_or_wave = 1;
            c.instrument = nullptr;
        } else {
            auto r = get_instrument(c, inst_id, c);
            c.inst_or_wave = r.first;
            c.instrument = r.second;
            if (c.inst_or_wave == 0) {
                c.has_instrument = false;
                return;
            }
        }
        c.has_instrument = true;
    }
    int map_font(long long value) {
        auto& fonts = player->font_list;
        if (player->default_font != 0xFF) {
            long long n = (long long)fonts.size();
            long long index = n - value - 1;
            if (0 <= index && index < n) return fonts[index];
            return -1;
        }
        return (int)value;
    }

    void channel_process(Channel& c) {
        if (!c.stop_script) {
            if (c.delay >= 2) c.delay--;
            else channel_script(c);
        }
        for (int i = 0; i < 4; i++)
            if (c.layers[i]) layer_process(*c.layers[i]);
    }

    void channel_script(Channel& c);
    bool channel_command(Channel& c, int cmd, const std::vector<long long>& a);
    static void priorities(Channel& c, long long value) {
        if (value & 0xF) c.note_priority = (int)(value & 0xF);
        if (value >> 4) c.other_priority = (int)(value >> 4);
    }
    long long next_random() {
        random = (random * 1103515245LL + 12345) & 0xFFFFFFFFLL;
        return random;
    }
    EnvRef read_envelope(long long at) {
        auto& d = player->data;
        auto points = std::make_shared<Envelope>();
        long long i = at;
        while (i + 4 <= (long long)d.size() && points->size() < 64) {
            int delay = (s16)be16(&d[i]), arg = (s16)be16(&d[i + 2]);
            points->push_back({delay, arg});
            i += 4;
            if (delay == ADSR_DISABLE || delay == ADSR_HANG || delay == ADSR_RESTART || delay == ADSR_GOTO) break;
        }
        return points->empty() ? default_envelope() : EnvRef(points);
    }

    void layer_process(Layer& layer);
    long long layer_step2(Layer& layer);
    long long layer_step3(Layer& layer, long long cmd);
    long long layer_step4(Layer& layer, long long cmd);
    void layer_step5(Layer& layer, bool same);
    void channel_sound(Channel& c, bool recalc);
    void note_decay(Layer* layer) { decay_release(layer, ST_DECAY); }
    void note_release(Layer* layer) { decay_release(layer, ST_RELEASE); }
    void decay_release(Layer* layer, int target);
    void note_init_for_layer(Note& note, Layer& layer);
    void synthetic_wave(Note& note, Layer& layer, bool update, long long wave_id = -1);
    void vibrato_init(Note& note);
    void portamento_init(Note& note);
    void vibrato_update(Note& note);
    Note* find_lower(int name, int limit);
    Note* alloc_from_disabled(Layer& layer);
    Note* alloc_from_decaying(Layer& layer);
    void release_and_take(Note& note, Layer& layer);
    Note* alloc_from_active(Layer& layer);
    Note* alloc_note(Layer& layer);
    void note_disable(Note& note);
    void process_notes();
    void sample_state(Note& note, double freq, double vel, long long pan, long long reverb, long long gain);

    void update() {
        random = next_random();
        SeqPlayer& p = *player;
        if (p.enabled) {
            p.process();
            if (p.enabled) p.process_sound();
        }
        process_notes();
    }
    bool finished() const {
        if (player->enabled) return false;
        for (Note* n : notes)
            if (n->enabled && n->priority) return false;
        return true;
    }
};

SeqPlayer::SeqPlayer(Engine& e, const N64Song& s, ZeldaAudio& a, bool later_)
    : engine(e), song(s), audio(a), later(later_), args(chan_args(later_)), chan_table_from(later_ ? 0xA0 : 0xB0) {
    load(s.index);
}

void SeqPlayer::load(size_t seq) {
    seq_id = seq;
    data = audio.sequence(seq);
    font_list = audio.seq_fonts[seq];
    default_font = font_list.empty() ? 0xFF : font_list.back();
    loaded_fonts = std::set<int>(font_list.begin(), font_list.end());
    loaded_fonts.insert(0);
    loaded_fonts.insert(1);
    enabled = true;
    finished = false;
    stop_script = false;
    delay = 0;
    state = 1;
    fade_timer = fade_timer_eu = 0;
    tempo_acc = 0;
    tempo = 120 * 48;
    tempo_change = 0;
    transposition = 0;
    alloc_policy = 0;
    short_vel_at = short_gate_at = -1;
    fade_volume = 1.0;
    fade_velocity = 0.0;
    fade_volume_scale = 1.0;
    applied_fade = 1.0;
    mute_scale = 0.5;
    recalc_volume = true;
    depth = 0;
    for (int i = 0; i < 4; i++) stack[i] = loop_iters[i] = 0;
    pc = 0;
    value = 0;
    for (auto& v : io) v = -1;
    for (Channel* c : channels) engine.channel_disable(*c);
    channels.clear();
    for (int i = 0; i < 16; i++) channels.push_back(engine.new_channel(this, i));
}

long long SeqPlayer::flow(Script& st, int cmd, long long arg) {
    if (cmd == 0xFF) {
        if (st.depth == 0) return SCRIPT_END;
        st.depth--;
        st.pc = st.stack[st.depth];
    } else if (cmd == 0xFD) {
        return var(st);
    } else if (cmd == 0xFE) {
        return 1;
    } else if (cmd == 0xFC) {
        if (st.depth < 4) {
            st.stack[st.depth] = st.pc;
            st.depth++;
        }
        st.pc = arg & 0xFFFF;
    } else if (cmd == 0xF8) {
        if (st.depth < 4) {
            st.loop_iters[st.depth] = arg;
            st.stack[st.depth] = st.pc;
            st.depth++;
        }
    } else if (cmd == 0xF7) {
        if (st.depth) {
            st.loop_iters[st.depth - 1] = (st.loop_iters[st.depth - 1] - 1) & 0xFF;
            if (st.loop_iters[st.depth - 1]) st.pc = st.stack[st.depth - 1];
            else st.depth--;
        }
    } else if (cmd == 0xF6) {
        if (st.depth) st.depth--;
    } else if (cmd == 0xF5 || cmd == 0xF9 || cmd == 0xFA || cmd == 0xFB) {
        if (cmd == 0xFA && st.value != 0) return 0;
        if (cmd == 0xF9 && st.value >= 0) return 0;
        if (cmd == 0xF5 && st.value < 0) return 0;
        long long target = arg & 0xFFFF;
        if (cmd == 0xFB && target < st.pc) st.loops++;
        st.pc = target;
    } else if (cmd == 0xF2 || cmd == 0xF3 || cmd == 0xF4) {
        if (cmd == 0xF3 && st.value != 0) return 0;
        if (cmd == 0xF2 && st.value >= 0) return 0;
        st.pc += sign8(arg);
    }
    return 0;
}

void SeqPlayer::process() {
    if (!enabled) return;
    tempo_acc += tempo + sign16(tempo_change);
    tempo_acc &= 0xFFFF;
    if (tempo_acc < MAX_TEMPO) return;
    tempo_acc = (tempo_acc - MAX_TEMPO) & 0xFFFF;
    if (stop_script) return;
    if (delay > 1) {
        delay--;
    } else {
        recalc_volume = true;
        int guard = 0;
        for (;;) {
            if (++guard > 4000) {
                engine.player_disable(*this);
                return;
            }
            int cmd = u8(*this);
            if (cmd >= 0xF2) {
                long long d = flow(*this, cmd, flow_arg(*this, cmd));
                if (d) {
                    if (d == SCRIPT_END) {
                        engine.player_disable(*this);
                        return;
                    }
                    delay = d;
                    break;
                }
                continue;
            }
            if (cmd >= 0xC0) {
                if (seq_command(cmd)) return;
                continue;
            }
            int low = cmd & 0xF, top = cmd & 0xF0;
            if (top == 0x00) {
                value = !channels[low]->enabled ? 1 : 0;
            } else if (top == 0x50) {
                value = sign8(value - io[low]);
            } else if (top == 0x70) {
                io[low] = value;
            } else if (top == 0x80) {
                value = io[low];
                if (low < 2) io[low] = -1;
            } else if (top == 0x40) {
                engine.channel_disable(*channels[low]);
            } else if (top == 0x90) {
                channel_enable(low, rs16(*this) & 0xFFFF);
            } else if (top == 0xA0) {
                long long off = rs16(*this);
                channel_enable(low, (pc + off) & 0xFFFF);
            } else if (top == 0xB0) {
                int seq = u8(*this);
                long long at = rs16(*this) & 0xFFFF;
                if ((size_t)seq < audio.sequences.size()) {
                    std::vector<uint8_t> src = audio.sequence(seq);
                    // bytearray slice assignment: data[at:at+len(src)] = src
                    size_t a = std::min<size_t>(at, data.size()), b = std::min<size_t>(at + src.size(), data.size());
                    data.erase(data.begin() + a, data.begin() + std::max(a, b));
                    data.insert(data.begin() + a, src.begin(), src.end());
                }
                io[low] = 1;
            } else if (top == 0x60) {
                u8(*this);
                u8(*this);
                io[low] = 0;
            }
        }
    }
    for (Channel* c : channels)
        if (c->enabled) engine.channel_process(*c);
}

bool SeqPlayer::seq_command(int cmd) {
    if (cmd == 0xF1) {
        u8(*this);
    } else if (cmd == 0xF0) {
    } else if (cmd == 0xDF) {
        transposition = sign8(u8(*this));
    } else if (cmd == 0xDE) {
        transposition += sign8(u8(*this));
    } else if (cmd == 0xDD) {
        tempo = u8(*this) * 48;
        if (tempo > MAX_TEMPO) tempo = MAX_TEMPO;
        if (s16(tempo) <= 0) tempo = 1;
    } else if (cmd == 0xDC) {
        tempo_change = (s8(u8(*this)) * 48) & 0xFFFF;
    } else if (cmd == 0xDA) {
        int mode = u8(*this);
        long long t = rs16(*this) & 0xFFFF;
        if (mode == 0 || mode == 1) {
            if (state != 2) {
                fade_timer_eu = t;
                state = mode;
            }
        } else if (mode == 2) {
            fade_timer = t;
            state = 2;
            fade_velocity = -fade_volume / (double)std::max(1LL, t);
        }
    } else if (cmd == 0xDB) {
        int v = u8(*this);
        if (state == 1) {
            state = 0;
            fade_volume = 0.0;
        }
        if (state == 0) {
            fade_timer = fade_timer_eu;
            if (fade_timer_eu) fade_velocity = (v / 127.0 - fade_volume) / (double)fade_timer;
            else fade_volume = v / 127.0;
        }
    } else if (cmd == 0xD9) {
        fade_volume_scale = sign8(u8(*this)) / 127.0;
    } else if (cmd == 0xD7) {
        long long bits = rs16(*this) & 0xFFFF;
        for (int i = 0; i < 16; i++)
            if (bits >> i & 1) {
                Channel* c = channels[i];
                c->font = default_font;
                c->mute_behavior = mute_behavior;
                c->alloc_policy = alloc_policy;
            }
    } else if (cmd == 0xD6) {
        rs16(*this);
    } else if (cmd == 0xD5) {
        mute_scale = sign8(u8(*this)) / 127.0;
    } else if (cmd == 0xD4) {
    } else if (cmd == 0xD3) {
        mute_behavior = u8(*this);
    } else if (cmd == 0xD1 || cmd == 0xD2) {
        long long at = rs16(*this) & 0xFFFF;
        if (cmd == 0xD2) short_vel_at = at;
        else short_gate_at = at;
    } else if (cmd == 0xD0) {
        alloc_policy = u8(*this);
    } else if (cmd == 0xCE) {
        int n = u8(*this);
        long long r = engine.random;
        value = sign8(n == 0 ? (r >> 2) & 0xFF : (r >> 2) % n);
    } else if (cmd == 0xCD) {
        long long at = rs16(*this) & 0xFFFF;
        if (value != -1 && depth != 3 && depth < 4) {
            long long ptr = (at + (value * 2)) & 0xFFFF;
            stack[depth] = pc;
            depth++;
            pc = be16_at(ptr, (int)pc);
        }
    } else if (cmd == 0xCC) {
        value = sign8(u8(*this));
    } else if (cmd == 0xC9) {
        value = sign8(value & u8(*this));
    } else if (cmd == 0xC8) {
        value = sign8(value - u8(*this));
    } else if (cmd == 0xC7) {
        int add = u8(*this);
        long long at = rs16(*this) & 0xFFFF;
        if (at < (long long)data.size()) data[at] = (uint8_t)((value + add) & 0xFF);
    } else if (cmd == 0xC6) {
        stop_script = true;
        return true;
    } else if (cmd == 0xC5) {
        rs16(*this);
    } else if (cmd == 0xEF) {
        rs16(*this);
        u8(*this);
    } else if (cmd == 0xC4) {
        int player = u8(*this), seq = u8(*this);
        if (player == 0xFF || player == 0) {
            if ((size_t)seq < audio.sequences.size() && !audio.seq_fonts[seq].empty()) load(seq);
            return true;
        }
    } else if (later && cmd == 0xC2) {
        long long at = rs16(*this) & 0xFFFF;
        if (value != -1) {
            long long ptr = (at + (value * 2)) & 0xFFFF;
            if (ptr + 2 <= (long long)data.size()) pc = be16(&data[ptr]);
        }
    } else if (later && cmd == 0xC3) {
        long long at = rs16(*this) & 0xFFFF;
        if (value != -1) {
            long long ptr = (at + value * 2) & 0xFFFF;
            long long bits = be16_at(ptr, 0);
            for (Channel* c : channels) {
                c->muted = bits & 1;
                bits >>= 1;
            }
        }
    }
    return false;
}

void SeqPlayer::channel_enable(int index, long long at) {
    Channel& c = *channels[index];
    c.enabled = true;
    c.finished = false;
    c.depth = 0;
    c.pc = at;
    c.delay = 0;
    for (int i = 0; i < 4; i++)
        if (c.layers[i]) engine.layer_free(c, i);
}

void SeqPlayer::process_sound() {
    if (fade_timer) {
        fade_volume = std::min(1.0, std::max(0.0, fade_volume + fade_velocity));
        recalc_volume = true;
        fade_timer--;
        if (fade_timer == 0 && state == 2) {
            engine.player_disable(*this);
            return;
        }
    }
    if (recalc_volume) applied_fade = fade_volume * fade_volume_scale;
    for (Channel* c : channels)
        if (c->enabled) engine.channel_sound(*c, recalc_volume);
    recalc_volume = false;
}

void Engine::channel_script(Channel& c) {
    SeqPlayer& p = *player;
    int guard = 0;
    for (;;) {
        if (++guard > 4000) {
            channel_disable(c);
            return;
        }
        int cmd = p.u8(c);
        if (cmd >= p.chan_table_from) {
            const ArgSpec& spec = p.args[cmd];
            if (cmd >= 0xF2) {
                long long arg = p.flow_arg(c, cmd);
                long long delay = p.flow(c, cmd, arg);
                if (delay) {
                    if (delay == SCRIPT_END) channel_disable(c);
                    else c.delay = delay;
                    return;
                }
                continue;
            }
            std::vector<long long> a;
            if (spec.known)
                for (int k : spec.kinds) a.push_back(k == 0 ? p.u8(c) : p.rs16(c));
            if (channel_command(c, cmd, a)) return;
            continue;
        }
        if (cmd >= 0x70) {
            int low = cmd & 7, top = cmd & 0xF8;
            if (top != 0x70 && low >= 4) low = 0;
            if (top == 0x80) {
                Layer* layer = c.layers[low];
                c.value = layer ? (layer->finished ? 1 : 0) : -1;
            } else if (top == 0x88) {
                long long at = p.rs16(c) & 0xFFFF;
                if (!set_layer(c, low)) c.layers[low]->pc = at;
            } else if (top == 0x90) {
                layer_free(c, low);
            } else if (top == 0x98) {
                if (c.value != -1 && set_layer(c, low) != -1) {
                    long long ptr = (c.dyn_table + 2 * c.value) & 0xFFFF;
                    c.layers[low]->pc = p.be16_at(ptr, 0);
                }
            } else if (top == 0x70) {
                c.io[low] = c.value;
            } else if (top == 0x78) {
                long long off = p.rs16(c);
                if (!set_layer(c, low)) c.layers[low]->pc = (c.pc + off) & 0xFFFF;
            }
            continue;
        }
        int low = cmd & 0xF, top = cmd & 0xF0;
        if (top == 0x00) {
            c.delay = low;
            return;
        }
        if (top == 0x10) {
            c.io[low & 7] = 1;
        } else if (top == 0x60) {
            c.value = c.io[low & 7];
            if ((low & 7) < 2) c.io[low & 7] = -1;
        } else if (top == 0x50) {
            c.value = sign8(c.value - c.io[low & 7]);
        } else if (top == 0x20) {
            long long at = p.rs16(c) & 0xFFFF;
            p.channel_enable(low, at);
        } else if (top == 0x30) {
            int port = p.u8(c);
            if (port < 8) p.channels[low]->io[port] = c.value;
        } else if (top == 0x40) {
            int port = p.u8(c);
            c.value = port < 8 ? p.channels[low]->io[port] : -1;
        }
    }
}

bool Engine::channel_command(Channel& c, int cmd, const std::vector<long long>& a) {
    SeqPlayer& p = *player;
    std::vector<long long> u;
    for (long long x : a) u.push_back(x & 0xFFFF);
    auto A = [&](size_t i) { return i < a.size() ? a[i] : 0; };
    auto U = [&](size_t i) { return i < u.size() ? u[i] : 0; };
    auto& d = p.data;
    long long dn = (long long)d.size();
    if (cmd == 0xEA) {
        c.stop_script = true;
        return true;
    }
    if (cmd == 0xF1 || cmd == 0xF0) return false;
    switch (cmd) {
        case 0xC2: c.dyn_table = U(0); break;
        case 0xC5:
            if (c.value != -1) {
                long long ptr = (c.dyn_table + 2 * c.value) & 0xFFFF;
                c.dyn_table = p.be16_at(ptr, (int)c.dyn_table);
            }
            break;
        case 0xEB: {
            int font = map_font(A(0));
            if (font >= 0 && p.loaded_fonts.count(font)) c.font = font;
            channel_set_instrument(c, A(1) & 0xFF);
            break;
        }
        case 0xC1: channel_set_instrument(c, A(0) & 0xFF); break;
        case 0xC3: c.large_notes = false; break;
        case 0xC4: c.large_notes = true; break;
        case 0xDF:
            c.volume = A(0) / 127.0;
            c.change_volume = true;
            break;
        case 0xE0:
            c.volume_scale = A(0) / 128.0;
            c.change_volume = true;
            break;
        case 0xDE:
            c.freq_scale = U(0) / 32768.0;
            c.change_freq = true;
            break;
        case 0xD3:
            c.freq_scale = BEND_ONE_OCTAVE[(A(0) + 0x80) & 0xFF];
            c.change_freq = true;
            break;
        case 0xEE:
            c.freq_scale = BEND_TWO_SEMITONES[(A(0) + 0x80) & 0xFF];
            c.change_freq = true;
            break;
        case 0xDD:
            c.new_pan = A(0);
            c.change_pan = true;
            break;
        case 0xDC:
            c.pan_weight = A(0);
            c.change_pan = true;
            break;
        case 0xDB: c.transposition = sign8(A(0)); break;
        case 0xDA: c.envelope = read_envelope(U(0)); break;
        case 0xD9: c.decay_index = (int)A(0); break;
        case 0xD8:
            c.vib_depth_target = A(0) * 8;
            c.vib_depth_start = 0;
            c.vib_depth_delay = 0;
            break;
        case 0xD7:
            c.vib_rate_delay = 0;
            c.vib_rate_target = c.vib_rate_start = A(0) * 32;
            break;
        case 0xE2:
            c.vib_depth_start = A(0) * 8;
            c.vib_depth_target = A(1) * 8;
            c.vib_depth_delay = A(2) * 16;
            break;
        case 0xE1:
            c.vib_rate_start = A(0) * 32;
            c.vib_rate_target = A(1) * 32;
            c.vib_rate_delay = A(2) * 16;
            break;
        case 0xE3: c.vib_delay = A(0) * 16; break;
        case 0xD4: c.reverb = A(0); break;
        case 0xC6: {
            int font = map_font(A(0));
            if (font >= 0 && p.loaded_fonts.count(font)) c.font = font;
            break;
        }
        case 0xC7:
            if (U(1) < dn) d[U(1)] = (u8)((c.value + A(0)) & 0xFF);
            break;
        case 0xC8: c.value = sign8(c.value - sign8(A(0))); break;
        case 0xCC: c.value = sign8(A(0)); break;
        case 0xC9: c.value = sign8(c.value & sign8(A(0))); break;
        case 0xCD:
            if (A(0) < 16) channel_disable(*p.channels[A(0)]);
            break;
        case 0xCA:
            c.mute_behavior = A(0);
            c.change_volume = true;
            break;
        case 0xCB: {
            long long at = (U(0) + c.value) & 0xFFFF;
            c.value = at < dn ? sign8(d[at]) : 0;
            break;
        }
        case 0xCE: c.unk_22 = U(0); break;
        case 0xCF:
            if (U(0) + 1 < dn) {
                d[U(0)] = (u8)((c.unk_22 >> 8) & 0xFF);
                d[U(0) + 1] = (u8)(c.unk_22 & 0xFF);
            }
            break;
        case 0xD0:
            c.stereo_fx = A(0) & 0x80;
            c.stereo = A(0) & 0x7F;
            break;
        case 0xD1: c.alloc_policy = A(0); break;
        case 0xD2: c.sustain = A(0); break;
        case 0xE5: c.reverb_index = A(0); break;
        case 0xE4:
            if (c.value != -1 && c.depth < 4) {
                long long ptr = (c.dyn_table + 2 * c.value) & 0xFFFF;
                c.stack[c.depth] = c.pc;
                c.depth++;
                c.pc = p.be16_at(ptr, (int)c.pc);
            }
            break;
        case 0xE6: c.book_offset = A(0); break;
        case 0xE7: {
            long long at = U(0);
            if (at + 8 <= dn) {
                c.mute_behavior = d[at];
                c.alloc_policy = d[at + 1];
                priorities(c, d[at + 2]);
                c.transposition = sign8(d[at + 3]);
                c.new_pan = d[at + 4];
                c.pan_weight = d[at + 5];
                c.reverb = d[at + 6];
                c.reverb_index = d[at + 7];
                c.change_pan = true;
            }
            break;
        }
        case 0xE8:
            c.mute_behavior = A(0);
            c.alloc_policy = A(1);
            priorities(c, A(2));
            c.transposition = sign8(p.u8(c));
            c.new_pan = p.u8(c);
            c.pan_weight = p.u8(c);
            c.reverb = p.u8(c);
            c.reverb_index = p.u8(c);
            c.change_pan = true;
            break;
        case 0xEC:
            c.vib_depth_target = c.vib_depth_start = c.vib_depth_delay = 0;
            c.vib_rate_target = c.vib_rate_start = c.vib_rate_delay = 0;
            c.gain = 0;
            c.sustain = 0;
            c.vel_random = c.gate_random = 0;
            c.book_offset = 0;
            c.freq_scale = 1.0;
            break;
        case 0xE9: priorities(c, A(0)); break;
        case 0xED: c.gain = A(0); break;
        case 0xB2: {
            long long at = (U(0) + c.value * 2) & 0xFFFF;
            c.unk_22 = p.be16_at(at, 0);
            break;
        }
        case 0xB4: c.dyn_table = c.unk_22; break;
        case 0xB5: {
            long long at = (c.dyn_table + c.value * 2) & 0xFFFF;
            c.unk_22 = p.be16_at(at, 0);
            break;
        }
        case 0xB6: {
            long long at = (c.dyn_table + c.value) & 0xFFFF;
            c.value = at < dn ? sign8(d[at]) : 0;
            break;
        }
        case 0xB7: {
            long long r = random;
            c.unk_22 = U(0) == 0 ? (r & 0xFFFF) : r % U(0);
            break;
        }
        case 0xB8: {
            long long r = random;
            c.value = sign8(A(0) == 0 ? (r & 0xFFFF) : pymod(r, A(0)));
            break;
        }
        case 0xB9: c.vel_random = A(0); break;
        case 0xBA: c.gate_random = A(0); break;
        case 0xBC: c.unk_22 = (c.unk_22 + A(0)) & 0xFFFF; break;
        default:
            if ((cmd == 0xBD && !p.later) || cmd == 0xA8) {
                long long r = next_random();
                long long v = U(0) == 0 ? (r & 0xFFFF) : r % U(0);
                v = (v + A(1)) & 0xFFFF;
                c.unk_22 = ((((v / 0x100) + 0x80) & 0xFF) << 8) | (v % 0x100);
            } else if (cmd == 0xBD) {
                c.start_sample = U(0);
            } else if (cmd == 0xA5) {
                c.value = sign8(c.value + c.index);
            } else if (cmd == 0xA6) {
                long long at = (U(1) + c.index) & 0xFFFF;
                if (at < dn) d[at] = (u8)((c.value + A(0)) & 0xFF);
            } else if (cmd == 0xA7) {
                long long arg = A(0);
                long long sign = c.value & 0x80;
                long long v = !(arg & 0x80) ? c.value * (1LL << (arg & 0xF)) : ((c.value & 0xFF) >> (arg & 0xF));
                if (arg & 0x40) v = (v & 0x7F) | sign;
                c.value = sign8(v);
            } else if (cmd == 0xA0 || cmd == 0xA1) {
                c.value = 0;
            }
    }
    return false;
}

void Engine::layer_process(Layer& layer) {
    if (!layer.enabled) return;
    if (layer.delay > 1) {
        layer.delay--;
        if (!layer.muted && layer.delay <= layer.gate_delay) {
            note_decay(&layer);
            layer.muted = true;
        }
        return;
    }
    if (!layer.continuous) note_decay(&layer);
    else if (layer.note && layer.note->wanted == &layer) note_decay(&layer);
    long long pm = layer.porta_mode & 0x7F;
    if (pm == 1 || pm == 2) layer.porta_mode = 0;
    layer.props_init = true;
    long long cmd = layer_step2(layer);
    if (cmd == SCRIPT_END) return;
    cmd = layer_step3(layer, cmd);
    if (cmd != SCRIPT_END) cmd = layer_step4(layer, cmd);
    if (cmd != SCRIPT_END) layer_step5(layer, cmd != 0);
    if (layer.muted && (layer.note || layer.continuous)) note_decay(&layer);
}

long long Engine::layer_step2(Layer& layer) {
    Channel& c = *layer.channel;
    SeqPlayer& p = *c.player;
    int guard = 0;
    for (;;) {
        if (++guard > 4000) {
            layer_disable(layer);
            return SCRIPT_END;
        }
        int cmd = p.u8(layer);
        if (cmd <= 0xC0) return cmd;
        if (cmd >= 0xF2) {
            long long arg = p.flow_arg(layer, cmd);
            if (p.flow(layer, cmd, arg) == 0) continue;
            layer_disable(layer);
            return SCRIPT_END;
        }
        if (cmd == 0xC1) {
            long long v = p.u8(layer);
            layer.vel_sq = (double)(v * v) / (127.0 * 127.0);
        } else if (cmd == 0xCA) {
            layer.pan = p.u8(layer);
        } else if (cmd == 0xC9) {
            layer.gate_time = p.u8(layer);
        } else if (cmd == 0xC2) {
            layer.transposition = sign8(p.u8(layer));
        } else if (cmd == 0xC4 || cmd == 0xC5) {
            layer.continuous = cmd == 0xC4;
            layer.bit1 = false;
            note_decay(&layer);
        } else if (cmd == 0xC3) {
            layer.short_delay = p.var(layer);
        } else if (cmd == 0xC6) {
            int v = p.u8(layer);
            if (v >= 0x7E) {
                if (v == 0x7E) layer.inst_or_wave = 1;
                else if (v == 0x7F) layer.inst_or_wave = 0;
                else {
                    layer.inst_or_wave = v;
                    layer.instrument = nullptr;
                }
                if (v == 0xFF) layer.decay_index = 0;
            } else {
                auto r = get_instrument(c, v, layer);
                layer.inst_or_wave = r.first;
                layer.instrument = r.second;
                if (layer.inst_or_wave == 0) layer.inst_or_wave = 0xFF;
            }
        } else if (cmd == 0xC7) {
            layer.porta_mode = p.u8(layer);
            long long v = (p.u8(layer) + c.transposition + layer.transposition + p.transposition) & 0xFF;
            if (v >= 0x80) v = 0;
            layer.porta_target = v;
            if (layer.porta_mode & 0x80) layer.porta_time = p.u8(layer);
            else layer.porta_time = p.var(layer);
        } else if (cmd == 0xC8) {
            layer.porta_mode = 0;
        } else if (cmd == 0xCB) {
            long long at = p.rs16(layer) & 0xFFFF;
            layer.envelope = read_envelope(at);
            layer.decay_index = p.u8(layer);
        } else if (cmd == 0xCF) {
            layer.decay_index = p.u8(layer);
        } else if (cmd == 0xCC) {
            layer.ignore_drum_pan = true;
        } else if (cmd == 0xCD) {
            layer.stereo = p.u8(layer);
        } else if (cmd == 0xCE) {
            layer.bend = BEND_TWO_SEMITONES[(p.u8(layer) + 0x80) & 0xFF];
        } else if (p.later && cmd == 0xF0) {
            p.rs16(layer);
        } else if (p.later && cmd == 0xF1) {
            p.u8(layer);
        } else if ((cmd & 0xF0) == 0xD0) {
            long long v = p.short_value(p.short_vel_at, SHORT_VELOCITIES, cmd & 0xF);
            layer.vel_sq = (double)(v * v) / (127.0 * 127.0);
        } else if ((cmd & 0xF0) == 0xE0) {
            layer.gate_time = p.short_value(p.short_gate_at, SHORT_GATES, cmd & 0xF);
        }
    }
}

long long Engine::layer_step3(Layer& layer, long long cmd) {
    Channel& c = *layer.channel;
    SeqPlayer& p = *c.player;
    if (cmd == 0xC0) {
        layer.delay = p.var(layer);
        layer.muted = true;
        layer.bit1 = false;
        return SCRIPT_END;
    }
    layer.muted = false;
    long long kind = cmd & 0xC0;
    long long delay;
    if (c.large_notes) {
        long long vel;
        if (kind == 0x00) {
            delay = p.var(layer);
            vel = p.u8(layer);
            layer.gate_time = p.u8(layer);
            layer.last_delay = delay;
        } else if (kind == 0x40) {
            delay = p.var(layer);
            vel = p.u8(layer);
            layer.gate_time = 0;
            layer.last_delay = delay;
        } else {
            delay = layer.last_delay;
            vel = p.u8(layer);
            layer.gate_time = p.u8(layer);
        }
        if (vel > 0x7F) vel = 0x7F;
        layer.vel_sq = (double)(vel * vel) / (127.0 * 127.0);
    } else {
        if (kind == 0x00) {
            delay = p.var(layer);
            layer.last_delay = delay;
        } else if (kind == 0x40) {
            delay = layer.short_delay;
        } else {
            delay = layer.last_delay;
        }
    }
    cmd -= kind;
    if (c.vel_random) {
        long long r = random;
        double delta = layer.vel_sq * (double)(r % c.vel_random) / 100.0;
        if (r & 0x8000) delta = -delta;
        layer.vel_sq2 = std::min(1.0, std::max(0.0, layer.vel_sq + delta));
    } else {
        layer.vel_sq2 = layer.vel_sq;
    }
    layer.delay = sign16(delay);
    layer.gate_delay = sign16((layer.gate_time * delay) >> 8);
    if (c.gate_random && c.vel_random) {
        long long r = random;
        long long delta = floordiv(layer.gate_delay * (r % c.vel_random), 100);
        if (r & 0x4000) delta = -delta;
        layer.gate_delay = std::max(0LL, std::min(layer.delay, layer.gate_delay + delta));
    }
    if (c.muted) {
        layer.muted = true;
        return SCRIPT_END;
    }
    return cmd;
}

long long Engine::layer_step4(Layer& layer, long long cmd) {
    bool same = true;
    Channel& c = *layer.channel;
    SeqPlayer& p = *c.player;
    long long semitone = cmd;
    long long iw = layer.inst_or_wave;
    if (iw == 0xFF) {
        if (!c.has_instrument) return SCRIPT_END;
        iw = c.inst_or_wave;
    }
    Porta* porta = nullptr;
    if (iw == 0) {
        semitone = (semitone + c.transposition + layer.transposition) & 0xFF;
        layer.semitone = semitone;
        SoundFont* font = p.loaded_fonts.count(c.font) ? p.audio.font(c.font) : nullptr;
        const Drum* drum = font && semitone < (long long)font->drums.size() ? font->drums[semitone].get() : nullptr;
        if (!drum || !drum->tuned.sample) {
            layer.muted = true;
            layer.delay2 = layer.delay;
            return SCRIPT_END;
        }
        layer.envelope = drum->envelope;
        layer.decay_index = drum->decay_index;
        if (!layer.ignore_drum_pan) layer.pan = drum->pan;
        layer.tuned = &drum->tuned;
        layer.freq_scale = drum->tuned.tuning;
    } else if (iw == 1) {
        layer.semitone = semitone;
        long long sfx_id = layer.transposition * 64 + semitone;
        SoundFont* font = p.loaded_fonts.count(c.font) ? p.audio.font(c.font) : nullptr;
        const TunedSample* sfx = font && 0 <= sfx_id && sfx_id < (long long)font->sfx.size() ? font->sfx[sfx_id].get() : nullptr;
        if (!sfx) {
            layer.muted = true;
            layer.delay2 = layer.delay + 1;
            return SCRIPT_END;
        }
        layer.tuned = sfx;
        layer.freq_scale = sfx->tuning;
    } else {
        semitone = semitone + p.transposition + c.transposition + layer.transposition;
        long long semitone2 = semitone & 0xFF;
        layer.semitone = semitone2;
        if (semitone2 >= 0x80) {
            layer.muted = true;
            return SCRIPT_END;
        }
        const Instrument* instrument = layer.inst_or_wave == 0xFF ? c.instrument : layer.instrument;
        if (layer.porta_mode) {
            porta = &layer.porta;
            long long top = std::max(semitone2, layer.porta_target);
            double tuning;
            if (instrument) {
                const TunedSample* tuned = instrument->tuned_sample((int)top);
                same = layer.tuned == tuned;
                layer.tuned = tuned;
                tuning = tuned->tuning;
            } else {
                layer.tuned = nullptr;
                tuning = 1.0;
            }
            double f2 = PITCH_FREQUENCIES[semitone2] * tuning;
            double f14 = PITCH_FREQUENCIES[layer.porta_target] * tuning;
            long long mode = layer.porta_mode & 0x7F;
            double freq, freq2;
            if (mode == 1 || mode == 3 || mode == 5) {
                freq2 = f2;
                freq = f14;
            } else if (mode == 2 || mode == 4) {
                freq = f2;
                freq2 = f14;
            } else {
                freq = freq2 = f2;
            }
            porta->extent = freq2 / freq - 1.0;
            long long speed;
            if (layer.porta_mode & 0x80) {
                speed = floordiv(p.tempo * 0x8000, MAX_TEMPO);
                if (layer.delay != 0) speed = floordiv(speed * 0x100, std::max(1LL, layer.delay * layer.porta_time));
            } else {
                speed = floordiv(0x20000, std::max(1LL, layer.porta_time * TICKS_PER_UPDATE));
            }
            porta->speed = std::max(1LL, std::min(0x7FFFLL, speed));
            porta->cur = 0;
            porta->mode = layer.porta_mode;
            layer.freq_scale = freq;
            if (mode == 5) layer.porta_target = semitone2;
        } else {
            if (instrument) {
                const TunedSample* tuned = instrument->tuned_sample((int)semitone2);
                same = tuned == layer.tuned;
                layer.tuned = tuned;
                layer.freq_scale = PITCH_FREQUENCIES[semitone2] * (tuned ? tuned->tuning : 1.0);
            } else {
                layer.tuned = nullptr;
                layer.freq_scale = PITCH_FREQUENCIES[semitone2];
            }
        }
    }
    layer.delay2 = layer.delay;
    layer.freq_scale *= layer.bend;
    if (layer.delay == 0) {
        long long end = layer.tuned && layer.tuned->sample ? layer.tuned->sample->loop_end : 0;
        double t = (double)(end * p.tempo) * UNK_2870 / std::max(1e-9, layer.freq_scale);
        if (t > 0x7FFE) t = 0x7FFE;
        layer.gate_delay = 0;
        layer.delay = (long long)t + 1;
        if (layer.porta_mode && (layer.porta_mode & 0x80) && porta) {
            long long speed = floordiv(p.tempo * 0x8000, MAX_TEMPO);
            speed = floordiv(speed * 0x100, std::max(1LL, layer.delay * layer.porta_time));
            porta->speed = std::max(1LL, std::min(0x7FFFLL, speed));
        }
    }
    return same ? 1 : 0;
}

void Engine::layer_step5(Layer& layer, bool same) {
    if (layer.continuous && layer.bit1) return;
    if (layer.continuous && layer.note && layer.bit3 && same && layer.note->parent == &layer) {
        if (!layer.tuned) synthetic_wave(*layer.note, layer, true);
    } else {
        if (!same) note_decay(&layer);
        layer.note = alloc_note(layer);
        if (layer.note && layer.note->parent == &layer) vibrato_init(*layer.note);
    }
    if (layer.note && layer.note->parent == &layer) portamento_init(*layer.note);
}

void Engine::channel_sound(Channel& c, bool recalc) {
    SeqPlayer& p = *c.player;
    if (c.change_volume || recalc) {
        double v = c.volume * c.volume_scale * p.applied_fade;
        c.applied_volume = v * v;
    }
    if (c.change_pan) c.pan = c.new_pan * c.pan_weight;
    double freq = c.freq_scale;
    for (Layer* layer : c.layers) {
        if (layer && layer->enabled && layer->note) {
            if (layer->props_init) {
                layer->note_freq = layer->freq_scale * freq;
                layer->note_vel = layer->vel_sq2 * c.applied_volume;
                layer->note_pan = (c.pan + layer->pan * (0x80 - c.pan_weight)) >> 7;
                layer->props_init = false;
            } else {
                if (c.change_freq) layer->note_freq = layer->freq_scale * freq;
                if (c.change_volume || recalc) layer->note_vel = layer->vel_sq2 * c.applied_volume;
                if (c.change_pan) layer->note_pan = (c.pan + layer->pan * (0x80 - c.pan_weight)) >> 7;
            }
        }
    }
    c.change_volume = c.change_pan = c.change_freq = false;
}

void Engine::decay_release(Layer* layer, int target) {
    if (!layer) return;
    layer->bit3 = false;
    Note* note = layer->note;
    if (!note) return;
    if (note->wanted == layer) note->wanted = nullptr;
    if (note->parent != layer) {
        if (!note->parent && !note->wanted && note->prev_parent == layer && target != ST_DECAY) {
            note->adsr.fade_out = 1.0 / TICKS_PER_UPDATE;
            note->adsr.release_flag = true;
        }
        return;
    }
    if (note->adsr.state != ST_DECAY) {
        Channel& c = *layer->channel;
        note->has_attrs = true;
        note->a_freq = layer->note_freq;
        note->a_vel = layer->note_vel;
        note->a_pan = layer->note_pan;
        note->a_reverb = c.reverb;
        note->a_gain = c.gain;
        note->a_stereo = layer->stereo ? layer->stereo : c.stereo;
        note->priority = c.other_priority;
        note->prev_parent = note->parent;
        note->parent = nullptr;
        if (target == ST_RELEASE) {
            note->adsr.fade_out = 1.0 / TICKS_PER_UPDATE;
            note->adsr.release_flag = true;
            note->unk_04 = 2;
        } else {
            note->unk_04 = 1;
            note->adsr.decay_flag = true;
            int index = layer->decay_index == 0 ? c.decay_index : layer->decay_index;
            note->adsr.fade_out = adsr_decay()[index & 0xFF];
            note->adsr.sustain = ((double)c.sustain * note->adsr.current) / 256.0;
        }
    }
    if (target == ST_DECAY) {
        list_remove(note);
        push_front(L_DECAYING, note);
    }
}

void Engine::note_init_for_layer(Note& note, Layer& layer) {
    Channel& c = *layer.channel;
    note.prev_parent = nullptr;
    note.parent = &layer;
    note.priority = c.note_priority;
    layer.props_init = true;
    layer.bit3 = true;
    layer.note = &note;
    layer.note_vel = 0.0;
    EnvRef env = layer.decay_index == 0 ? c.envelope : layer.envelope;
    note.adsr.init(env);
    note.adsr.state = ST_INITIAL;
    note.unk_04 = 0;
    note.enabled = true;
    note.needs_init = true;
    note.finished = false;
    long long iw = layer.inst_or_wave;
    if (iw == 0xFF) iw = c.inst_or_wave;
    note.tuned = layer.tuned;
    note.wave = nullptr;
    if (0x80 <= iw && iw < 0xC0) synthetic_wave(note, layer, false, iw);
    note.stereo_fx = c.stereo_fx;
    note.reverb_index = (int)(c.reverb_index & 3);
    note.start_sample = c.start_sample;
}

const Sample* wave_sample(int index, int harmonic) {
    static std::map<std::pair<int, int>, std::unique_ptr<Sample>> cache;
    auto key = std::make_pair(index, harmonic);
    auto it = cache.find(key);
    if (it != cache.end()) return it->second.get();
    auto s = std::make_unique<Sample>();
    const int* w = WAVES(index) + harmonic * 64;
    for (int i = 0; i < 64; i++) s->pcm.push_back((float)w[i] / 32768.0f);
    s->loop_start = 0;
    s->loop_end = 64;
    s->loop_count = 1;
    s->codec = -1;
    return (cache[key] = std::move(s)).get();
}

void Engine::synthetic_wave(Note& note, Layer& layer, bool, long long wave_id) {
    if (wave_id < 0) {
        wave_id = layer.inst_or_wave;
        if (wave_id == 0xFF) wave_id = layer.channel->inst_or_wave;
    }
    if (wave_id < 128) wave_id = 128;
    double freq = layer.freq_scale;
    if (layer.porta_mode && layer.porta.extent > 0.0) freq *= layer.porta.extent + 1.0;
    int h;
    double ratio;
    if (freq < 0.99999) {
        h = 0;
        ratio = 1.0465;
    } else if (freq < 1.99999) {
        h = 1;
        ratio = 1.0465 / 2;
    } else if (freq < 3.99999) {
        h = 2;
        ratio = 1.0465 / 4 + 1.005e-3;
    } else {
        h = 3;
        ratio = 1.0465 / 8 - 2.5e-6;
    }
    layer.freq_scale *= ratio;
    int index = (int)std::min<long long>(wave_id - 128, 9 - 1);
    note.harmonic = h;
    note.wave = wave_sample(index, h);
}

void Engine::vibrato_init(Note& note) {
    Channel& c = *note.parent->channel;
    note.vib_scale = 1.0;
    note.has_vib = true;
    note.vib.time = 0;
    note.vib.channel = &c;
    note.vib.depth_timer = c.vib_depth_delay;
    note.vib.depth = c.vib_depth_delay == 0 ? c.vib_depth_target : c.vib_depth_start;
    note.vib.rate_timer = c.vib_rate_delay;
    note.vib.rate = c.vib_rate_delay == 0 ? c.vib_rate_target : c.vib_rate_start;
    note.vib.delay = c.vib_delay;
}

void Engine::portamento_init(Note& note) {
    note.porta_scale = 1.0;
    Layer& layer = *note.parent;
    note.has_porta = layer.porta_mode != 0;
    if (note.has_porta) {
        note.portamento = layer.porta;
        note.portamento.mode = layer.porta_mode;
    }
}

void Engine::vibrato_update(Note& note) {
    if (note.has_porta && note.portamento.mode) {
        Porta& po = note.portamento;
        po.cur = (po.cur + po.speed) & 0xFFFFFFFFLL;
        long long lo = (po.cur >> 8) & 0xFF;
        if (lo >= 127) {
            lo = 127;
            po.mode = 0;
        }
        note.porta_scale = 1.0 + po.extent * (BEND_ONE_OCTAVE[lo + 128] - 1.0);
    }
    if (!note.has_vib) return;
    Vib& v = note.vib;
    if (v.delay) {
        v.delay--;
        note.vib_scale = 1.0;
        return;
    }
    Channel& c = *v.channel;
    if (v.depth_timer) {
        if (v.depth_timer == 1) v.depth = c.vib_depth_target;
        else v.depth += (long long)((double)(c.vib_depth_target - v.depth) / (double)v.depth_timer);
        v.depth_timer--;
    } else if (c.vib_depth_target != v.depth) {
        v.depth_timer = c.vib_depth_delay;
        if (v.depth_timer == 0) v.depth = c.vib_depth_target;
    }
    if (v.rate_timer) {
        if (v.rate_timer == 1) v.rate = c.vib_rate_target;
        else v.rate += (long long)((double)(c.vib_rate_target - v.rate) / (double)v.rate_timer);
        v.rate_timer--;
    } else if (c.vib_rate_target != v.rate) {
        v.rate_timer = c.vib_rate_delay;
        if (v.rate_timer == 0) v.rate = c.vib_rate_target;
    }
    if (v.depth == 0) {
        note.vib_scale = 1.0;
        return;
    }
    v.time = (v.time + v.rate) & 0xFFFFFFFFLL;
    double change = WAVES(2)[(v.time >> 10) & 0x3F] + 32768.0;
    double depth = v.depth / 4096.0 + 1.0;
    double inv = 1.0 / depth;
    note.vib_scale = 1.0 / ((depth - inv) * change / 65536.0 + inv);
}

Note* Engine::find_lower(int name, int limit) {
    auto& lst = lists[name];
    if (lst.empty()) return nullptr;
    Note* best = nullptr;
    for (auto it = lst.rbegin(); it != lst.rend(); ++it)
        if (!best || best->priority >= (*it)->priority) best = *it;
    if (!best || limit <= best->priority) return nullptr;
    return best;
}

Note* Engine::alloc_from_disabled(Layer& layer) {
    Note* note = pop_back(L_DISABLED);
    if (note) {
        note_init_for_layer(*note, layer);
        push_front(L_ACTIVE, note);
    }
    return note;
}

Note* Engine::alloc_from_decaying(Layer& layer) {
    Note* note = pop_back(L_DECAYING);
    if (note) {
        release_and_take(*note, layer);
        push_back(L_RELEASING, note);
    }
    return note;
}

void Engine::release_and_take(Note& note, Layer& layer) {
    note.wanted = &layer;
    note.priority = layer.channel->note_priority;
    note.adsr.fade_out = 1.0 / TICKS_PER_UPDATE;
    note.adsr.release_flag = true;
}

Note* Engine::alloc_from_active(Layer& layer) {
    int prio = layer.channel->note_priority;
    Note* r = find_lower(L_RELEASING, prio);
    Note* a = find_lower(L_ACTIVE, prio);
    int rp = r ? r->priority : 0x10, ap = a ? a->priority : 0x10;
    if (!r && !a) return nullptr;
    if (ap < rp) {
        list_remove(a);
        note_release(a->parent);
        a->wanted = &layer;
        push_back(L_RELEASING, a);
        a->priority = prio;
        return a;
    }
    r->wanted = &layer;
    r->priority = prio;
    return r;
}

Note* Engine::alloc_note(Layer& layer) {
    long long policy = layer.channel->alloc_policy;
    if (policy & 1) {
        Note* note = layer.note;
        if (note && note->prev_parent == &layer && !note->wanted) {
            release_and_take(*note, layer);
            list_remove(note);
            push_back(L_RELEASING, note);
            return note;
        }
    }
    Note* note = alloc_from_disabled(layer);
    if (!note) note = alloc_from_decaying(layer);
    if (!note) note = alloc_from_active(layer);
    if (!note) layer.bit3 = true;
    return note;
}

void Engine::note_disable(Note& note) {
    note.needs_init = false;
    note.priority = 0;
    note.enabled = false;
    note.unk_04 = 0;
    note.finished = false;
    note.parent = nullptr;
    note.prev_parent = nullptr;
    note.adsr.state = ST_DISABLED;
    note.adsr.current = 0.0;
}

void Engine::process_notes() {
    for (Note* np : notes) {
        Note& note = *np;
        Layer* layer = note.parent;
        if (layer) {
            if (&note != layer->note && note.unk_04 == 0) {
                note.adsr.release_flag = true;
                note.adsr.fade_out = 1.0 / TICKS_PER_UPDATE;
                note.priority = 1;
                note.unk_04 = 2;
            } else if (!layer->enabled && note.unk_04 == 0 && note.priority >= 1) {
                note_release(layer);
                list_remove(&note);
                push_front(L_DECAYING, &note);
                note.priority = 1;
                note.unk_04 = 2;
            }
        } else if (note.unk_04 == 0 && note.priority >= 1) {
            continue;
        }
        if (note.priority == 0) continue;
        if (note.unk_04 >= 1 || note.finished) {
            if (note.adsr.state == ST_DISABLED || note.finished) {
                if (note.wanted) {
                    Layer* wanted = note.wanted;
                    note_disable(note);
                    if (wanted->channel) {
                        note_init_for_layer(note, *wanted);
                        vibrato_init(note);
                        portamento_init(note);
                        list_remove(&note);
                        push_back(L_ACTIVE, &note);
                        note.wanted = nullptr;
                    } else {
                        note_disable(note);
                        list_remove(&note);
                        push_back(L_DISABLED, &note);
                        note.wanted = nullptr;
                        continue;
                    }
                } else {
                    if (note.parent) note.parent->bit1 = true;
                    note_disable(note);
                    list_remove(&note);
                    push_back(L_DISABLED, &note);
                    continue;
                }
            }
        } else if (note.adsr.state == ST_DISABLED) {
            if (note.parent) note.parent->bit1 = true;
            note_disable(note);
            list_remove(&note);
            push_back(L_DISABLED, &note);
            continue;
        }
        double scale = note.adsr.update();
        vibrato_update(note);
        double freq, vel;
        long long pan, reverb, gain;
        if ((note.unk_04 == 1 || note.unk_04 == 2) && note.has_attrs) {
            freq = note.a_freq;
            vel = note.a_vel;
            pan = note.a_pan;
            reverb = note.a_reverb;
            gain = note.a_gain;
        } else if (note.parent) {
            Layer& l = *note.parent;
            Channel& c = *l.channel;
            freq = l.note_freq;
            vel = l.note_vel;
            pan = l.note_pan;
            reverb = c.reverb;
            gain = c.gain;
        } else {
            continue;
        }
        freq *= note.vib_scale * note.porta_scale;
        vel *= scale;
        sample_state(note, freq, vel, pan, reverb, gain);
    }
}

void Engine::sample_state(Note& note, double freq, double vel, long long pan, long long reverb, long long gain) {
    note.freq = std::min(freq, 3.99996);
    pan &= 0x7F;
    const double* table = note.stereo_fx ? STEREO_PAN : DEFAULT_PAN;
    double left = table[pan], right = table[0x7F - pan];
    vel = std::min(1.0, std::max(0.0, vel));
    note.vol_l = ((long long)(vel * left * (0x1000 - 0.001)) << 4) & 0xFFFF;
    note.vol_r = ((long long)(vel * right * (0x1000 - 0.001)) << 4) & 0xFFFF;
    note.gain = gain;
    note.reverb_vol = reverb;
}

// ------------------------------------------------------------------ the set and its renderer

class N64Set;

class N64Renderer : public MixRenderer {
public:
    N64Renderer(N64Set& set, const N64Song& song, const Options& options);

protected:
    void update() override { engine_->update(); }
    void for_each_note(const std::function<void(MixNote&)>& fn) override {
        for (Note* n : engine_->notes) fn(*n);
    }
    long long loop_count() override { return engine_->player->loops; }
    int note_part(MixNote& n) override {
        // a note dying away has left its layer (prev_parent): it still belongs to that channel
        Note& note = static_cast<Note&>(n);
        Layer* layer = note.parent ? note.parent : note.prev_parent;
        return layer && layer->channel ? layer->channel->index : -1;
    }
    bool finished() override { return engine_->finished(); }

private:
    std::unique_ptr<Engine> engine_;
};

class N64Set : public SoundSet {
public:
    Bytes rom;
    std::unique_ptr<ZeldaAudio> audio;
    std::string game_code;
    bool later = false;

    N64Set(const std::string& p, Bytes r) : rom(std::move(r)) {
        path = p;
        kind = "n64";
        title = trim(ascii_replace(rom.data() + 0x20, 0x14));
        game_code = ascii_replace(rom.data() + 0x3B, 4);
        audio = std::make_unique<ZeldaAudio>(rom);
        later = game_code.find("ZS") != std::string::npos || upper(title).find("MAJORA") != std::string::npos;
        // Pokemon Stadium 2 plays the same with either engine's commands; Ocarina of Time's are used
        if (audio->loose) later = false;
        const Json& names = resource_json("n64_names.json");
        const Json& titles_all = audio->loose ? names["none"] : names[later ? "mm" : "oot"];
        bool titled = titles_all.size() == audio->sequences.size();
        int count_song = 0, count_program = 0;
        for (size_t index = 0; index < audio->sequences.size(); index++) {
            if (audio->seq_fonts[index].empty()) continue;
            std::string t = titled ? titles_all[index].str("") : "";
            std::string name = !t.empty() ? fmt("%02zX ", index) + t : fmt("sequence_%02zX", index);
            auto s = std::make_unique<N64Song>();
            s->number = (int)index;
            s->index = (int)index;
            s->name = name;
            s->kind = index < 2 ? "program" : "song";
            if (audio->loose && !audio->seq_fonts[index].empty()) {
                // a sequence on a font with no instruments or drums steers sound effects for the game
                SoundFont* f = audio->font(audio->seq_fonts[index].back());
                if (f && f->num_instruments == 0 && f->num_drums == 0 && f->num_sfx > 0) s->kind = "program";
            }
            s->is_music = s->kind == "song";
            const auto& row = audio->sequences[index];
            const auto& real = audio->real(audio->sequences, index);
            s->size = real.size;
            s->address = audio->seq_offset >= 0 ? audio->seq_offset + real.address : 0;
            s->alias = row.size == 0;
            const auto& fonts = audio->seq_fonts[index];
            s->bank = fonts.empty() ? "-" : std::to_string(fonts.back());
            s->tracks = count_channels(audio->sequence(index));
            s->loops = s->is_music;
            if (s->alias) continue;
            (s->kind == "song" ? count_song : count_program)++;
            put(std::move(s));
        }
        if (audio->loose) mark_programs(count_song, count_program);
        int effects = audio->loose ? add_font_sounds() : add_effects(names[std::string(later ? "mm" : "oot") + "_sfx"]);
        std::string game = later ? "Majora's Mask" : "Ocarina of Time";
        if (audio->loose)
            log.push_back(title + fmt(" - %d sequences (and %d sound-effect programs), %d sound effects, %zu sound fonts - the "
                                      "sound engine of Ocarina of Time and Majora's Mask (decompiled by zeldaret), which this "
                                      "game uses too",
                                      count_song, count_program, effects, audio->fonts.size()));
        else log.push_back("The Legend of Zelda: " + game + fmt(" - %d sequences (and %d sound-effect programs) and %d sound effects, %zu "
                                                           "sound fonts - the game's own sound engine (decompiled by zeldaret)",
                                                           count_song, count_program, effects, audio->fonts.size()));
    }

    static std::string ascii_replace(const u8* p, size_t n) {
        std::string s;
        for (size_t i = 0; i < n; i++) s += p[i] < 0x80 ? std::string(1, (char)p[i]) : std::string("\xEF\xBF\xBD");
        return s;
    }

    // dict assignment: a name already there keeps its place and takes the new song.
    void put(std::unique_ptr<N64Song> s) {
        auto it = by_name.find(s->name);
        if (it != by_name.end()) {
            for (auto& slot : songs)
                if (slot.get() == it->second) {
                    Song* raw = s.get();
                    slot = std::move(s);
                    it->second = raw;
                    return;
                }
        }
        add(std::move(s));
    }

    // Pokemon Stadium 2's sound-effect programs read a number the game writes, then play: left alone
    // they make no sound. A sequence silent through its first 3 seconds is one of them.
    void mark_programs(int& count_song, int& count_program) {
        for (auto& up : songs) {
            auto& s = static_cast<N64Song&>(*up);
            if (s.kind != "song") continue;
            Options o;
            o.max_seconds = 3;
            o.loops = 1;
            N64Renderer r(*this, s, o);
            std::vector<float> out;
            bool heard = false;
            for (int blocks = 0; blocks < 1000 && !heard; blocks++) {
                bool more = r.next(out);
                for (float v : out)
                    if (std::fabs(v) > 1e-4f) {
                        heard = true;
                        break;
                    }
                if (!more) break;
            }
            if (heard) continue;
            s.kind = "program";
            s.is_music = false;
            s.loops = false;
            count_song--;
            count_program++;
        }
    }

    // Each sound effect a sound font holds (the game plays them through its sound-effect
    // programs: a cry, a voice, a noise), as the sample it is, at the font's tuning.
    int add_font_sounds() {
        int k = 0;
        for (size_t f = 0; f < audio->fonts.size(); f++) {
            if (audio->fonts[f].size == 0 || audio->fonts[f].c == 0) continue;
            SoundFont* font = audio->font((int)f);
            if (!font) continue;
            for (size_t i = 0; i < font->sfx.size(); i++) {
                if (!font->sfx[i] || !font->sfx[i]->sample) continue;
                auto s = std::make_unique<N64Song>();
                s->name = fmt("font_%02zu_sound_%03zu", f, i);
                s->kind = "sample";
                s->is_music = false;
                s->number = 0x20000 + k;
                s->index = 0;
                s->tracks = 1;
                s->font = (int)f;
                s->font_sound = (int)i;
                s->bank = std::to_string(f);
                s->size = (long long)font->sfx[i]->sample->pcm.size() * 9 / 16;
                put(std::move(s));
                k++;
            }
        }
        return k;
    }

    int add_effects(const Json& table) {
        const N64Song* program = nullptr;
        for (auto& s : songs)
            if (static_cast<N64Song&>(*s).index == 0) {
                program = static_cast<N64Song*>(s.get());
                break;
            }
        if (!program || !table.size()) return 0;
        int sizes[7] = {0};
        for (auto& e : table.items()) sizes[e[0].integer()]++;
        size_t k = 0;
        for (auto& e : table.items()) {
            int bank = (int)e[0].integer(), index = (int)e[1].integer();
            auto s = std::make_unique<N64Song>(*program);
            s->name = std::string(BANK_NAMES[bank]) + fmt(" %03X ", index) + e[2].str("");
            s->kind = "sfx";
            s->is_music = false;
            s->number = 0x10000 + (int)k;
            s->tracks = 1;
            bool large = sizes[bank] > 0xFF;
            int high;
            if (later) high = large ? ((((index & 0x300) >> 7) + ((index & 0xFF) >> 7)) & 0xFF) : 0;
            else high = large ? (index >> 8) & 1 : -1;
            int channel = 0;
            for (int b = 0; b < bank; b++) channel += CHANNELS_PER_BANK[b];
            s->has_sfx = true;
            s->sfx_channel = channel;
            s->sfx_low = index & 0xFF;
            s->sfx_high = high;
            s->sfx_bank = BANK_NAMES[bank];
            put(std::move(s));
            k++;
        }
        return (int)table.size();
    }

    std::string player_name(const Song& song) override {
        const std::string& kind = static_cast<const N64Song&>(song).kind;
        return kind == "song" ? "Music" : kind == "sample" ? "Sound font" : "Sound program";
    }

    Lines describe(const Song& song) override {
        auto& s = static_cast<const N64Song&>(song);
        if (s.kind == "sample") {
            SoundFont* f = audio->font(s.font);
            const TunedSample* t = f && s.font_sound < (int)f->sfx.size() ? f->sfx[s.font_sound].get() : nullptr;
            Lines l{s.name, "", fmt("Sound effect %d of sound font %d", s.font_sound, s.font)};
            if (t && t->sample)
                l.push_back(fmt("%.2f seconds at %d Hz (the font's tuning: %.4f)%s", t->sample->pcm.size() / (RATE * t->tuning),
                                (int)std::lround(RATE * t->tuning), t->tuning, t->sample->loop_count ? ", looping" : ""));
            l.push_back("");
            l.push_back("The game plays it through one of its sound-effect programs; here it is the sample itself, at its "
                        "tuning, once.");
            return l;
        }
        if (s.kind == "sfx") {
            int number = s.sfx_low | ((s.sfx_high < 0 ? 0 : s.sfx_high) << 8);
            return {s.name, "",
                    fmt("Sound effect %#05x of the ", number) + s.sfx_bank +
                        fmt(" bank, played by sequence 0 on its channel %d: the game asks for it by writing 1 to that channel's port "
                            "0, the effect's number to port 4",
                            s.sfx_channel) +
                        (s.sfx_high >= 0 ? " and its high bits to port 5" : "") + " and the volume to port 2.",
                    "", "Names from the zeldaret decompilation's sound effect tables."};
        }
        const auto& row = audio->real(audio->sequences, s.index);
        const auto& fonts = audio->seq_fonts[s.index];
        std::string list;
        for (size_t i = 0; i < fonts.size(); i++) list += (i ? ", " : "") + std::to_string(fonts[i]);
        Lines lines{s.name, "",
                    fmt("Sequence 0x%02X: ", s.index) + thousands(row.size) + fmt(" bytes at 0x%llX in the sequence file", row.address) +
                        (s.address ? fmt(" (ROM 0x%llX)", (unsigned long long)s.address) : ""),
                    "Sound fonts it loads: " + list + (fonts.empty() ? "" : fmt("; it plays with font %d", fonts.back()))};
        if (!fonts.empty()) {
            SoundFont* f = audio->font(fonts.back());
            if (f)
                lines.push_back(fmt("Font %d: %d instruments, %d drums, %d sound effects", fonts.back(), f->num_instruments, f->num_drums,
                                    f->num_sfx));
        }
        if (s.kind != "song")
            lines.push_back("This sequence is a program the game steers (sound effects or background noises); left alone it plays little "
                            "or nothing.");
        lines.push_back("");
        if (audio->loose) {
            lines.push_back(fmt("Sound tables at ROM 0x%llX; sound fonts at 0x%llX, samples at 0x%llX, sequences at 0x%llX. Played by a port of "
                                "Ocarina of Time's sound engine (zeldaret decompilations), the same library this game uses.",
                                audio->tables_at, audio->font_at, audio->sample_at, audio->seq_offset));
            return lines;
        }
        lines.push_back(fmt("The cartridge's file table is at 0x%zX; files 3, 4 and 5 are the sound fonts, sequences and samples, and their "
                            "tables are in file %d (the game's code, packed). Played by a port of the game's own sound engine (zeldaret "
                            "decompilations). Titles from the decompilations' sequence lists.",
                            audio->file_table, audio->code_file));
        return lines;
    }

    std::vector<std::string> parts(const Song& s) override { return s.is_music ? numbered_parts("Channel", 16) : std::vector<std::string>{}; }
    bool can_tempo(const Song& s) override { return s.is_music; }
    std::unique_ptr<Renderer> render(const Song& song, const Options& options) override;
};

N64Renderer::N64Renderer(N64Set& set, const N64Song& song, const Options& options)
    : MixRenderer(options, UPDATES_PER_SECOND, UPDATES_PER_BLOCK) {
    engine_ = std::make_unique<Engine>(song, *set.audio, set.later);
    effect = song.has_sfx;
    if (effect) {
        for (int i = 0; i < 30; i++) engine_->update();
        Channel& c = *engine_->player->channels[song.sfx_channel];
        c.io[2] = 127;
        c.io[4] = song.sfx_low;
        if (song.sfx_high >= 0) c.io[5] = song.sfx_high;
        c.io[0] = 1;
    }
    double scale = (double)rate / RATE;
    for (auto& r : REVERBS) reverbs.emplace_back((size_t)(r[0] * 64 * scale), r[1] / 32768.0, r[2] / 32768.0);
}

}  // namespace

bool is_n64(const std::string& path, const Bytes& head) {
    if (head.size() >= 4) {
        const u8* h = head.data();
        if ((h[0] == 0x80 && h[1] == 0x37 && h[2] == 0x12 && h[3] == 0x40) || (h[0] == 0x37 && h[1] == 0x80 && h[2] == 0x40 && h[3] == 0x12) ||
            (h[0] == 0x40 && h[1] == 0x12 && h[2] == 0x37 && h[3] == 0x80))
            return true;
    }
    std::string ext = path_ext(path);
    return ext == ".z64" || ext == ".n64" || ext == ".v64";
}

// A sound font's sound effect, once, at its tuning.
class FontSoundRenderer : public Renderer {
public:
    FontSoundRenderer(const TunedSample& t, const Options& o) : t_(t), options_(o) {
        rate = (int)std::lround(RATE * t.tuning);
        rate = std::max(4000, std::min(192000, rate));
    }
    bool next(std::vector<float>& out) override {
        out.clear();
        const auto& pcm = t_.sample->pcm;
        size_t end = std::min(pos_ + 2048, pcm.size());
        float gain = (mute & 1) ? 0.0f : 1.0f;
        for (; pos_ < end; pos_++) {
            out.push_back(pcm[pos_] * gain);
            out.push_back(pcm[pos_] * gain);
        }
        return pos_ < pcm.size() && pos_ < (size_t)(options_.max_seconds * rate);
    }

private:
    TunedSample t_;
    Options options_;
    size_t pos_ = 0;
};

std::unique_ptr<Renderer> N64Set::render(const Song& song, const Options& options) {
    auto& s = static_cast<const N64Song&>(song);
    if (s.kind == "sample") {
        SoundFont* f = audio->font(s.font);
        if (!f || s.font_sound >= (int)f->sfx.size() || !f->sfx[s.font_sound]) throw Error("the sound is not in its font");
        return std::make_unique<FontSoundRenderer>(*f->sfx[s.font_sound], options);
    }
    return std::make_unique<N64Renderer>(*this, s, options);
}

std::unique_ptr<SoundSet> open_n64(const std::string& path) {
    Bytes rom = byte_order(read_file(path));
    if (is_sm64(rom)) return open_sm64(path, std::move(rom));
    try {
        return std::make_unique<N64Set>(path, rom);
    } catch (const Error&) {
        // not a Zelda: a game with Super Mario 64's sound engine?
        if (has_sm64_sound(rom)) return open_sm64(path, std::move(rom));
        // Software Creations' libmus player (Harvest Moon 64)
        if (has_libmus_sound(rom)) return open_libmus(path, std::move(rom));
        throw Error("this Nintendo 64 game's sound is not in a form the program knows (it plays the two Zelda games, games with "
                    "their sound engine such as Pokemon Stadium 2, games with Super Mario 64's, such as Mario Kart 64, and "
                    "games with Software Creations' libmus player, such as Harvest Moon 64)");
    }
}

}  // namespace n64
