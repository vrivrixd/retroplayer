// Nintendo DS games and SDAT sound archives (nds.py): sequences, sound effects and streams of
// NitroSystem's sound library, played by a model of the DS's own sound driver (the FeOS Sound
// System and SSEQ Player, corrected where pret/pokediamond's decompiled ARM7 driver differs).
#include <algorithm>
#include <cmath>
#include <map>
#include <memory>
#include <set>
#include <functional>
#include <unordered_map>

#include "../core/soundset.h"
#include "adpcm.h"
#include "nds_tables.h"

namespace nds {

namespace {

const double ARM7_CLOCK = 33513982;
const double TICK = 64 * 2728 / ARM7_CLOCK;
const int NATIVE_RATE = 32728;
const int TICKS_PER_FRAME = 8;
const int AMPL_K = 723;
const int AMPL_THRESHOLD = -AMPL_K * 128;
enum { CS_NONE, CS_START, CS_ATTACK, CS_DECAY, CS_SUSTAIN, CS_RELEASE };
const int TUF_VOL = 1, TUF_PAN = 2, TUF_TIMER = 4, TUF_MOD = 8, TUF_LEN = 16;
const int CF_VOL = 1, CF_PAN = 2, CF_TMR = 4;
const int PCM_CHANNELS[16] = {4, 5, 6, 7, 2, 0, 3, 1, 8, 9, 10, 11, 14, 12, 15, 13};
const int PSG_CHANNELS[6] = {8, 9, 10, 11, 12, 13};
const int NOISE_CHANNELS[2] = {14, 15};

struct OutOfData {};   // a sequence read past its end (Python's IndexError)

// Python's random.Random(0): MT19937 seeded by init_by_array([0]); randint as _randbelow does.
class PyRandom {
public:
    explicit PyRandom(u32 seed) {
        init_genrand(19650218u);
        u32 key[1] = {seed};
        int i = 1, j = 0;
        for (int k = N; k; k--) {
            mt_[i] = (mt_[i] ^ ((mt_[i - 1] ^ (mt_[i - 1] >> 30)) * 1664525u)) + key[j] + (u32)j;
            i++;
            j++;
            if (i >= N) {
                mt_[0] = mt_[N - 1];
                i = 1;
            }
            if (j >= 1) j = 0;
        }
        for (int k = N - 1; k; k--) {
            mt_[i] = (mt_[i] ^ ((mt_[i - 1] ^ (mt_[i - 1] >> 30)) * 1566083941u)) - (u32)i;
            i++;
            if (i >= N) {
                mt_[0] = mt_[N - 1];
                i = 1;
            }
        }
        mt_[0] = 0x80000000u;
    }
    long long randint(long long a, long long b) {
        unsigned long long n = (unsigned long long)(b - a + 1);
        int k = 0;
        for (unsigned long long v = n; v; v >>= 1) k++;
        unsigned long long r = bits(k);
        while (r >= n) r = bits(k);
        return a + (long long)r;
    }

private:
    static const int N = 624, M = 397;
    u32 mt_[N];
    int mti_ = N + 1;
    void init_genrand(u32 s) {
        mt_[0] = s;
        for (mti_ = 1; mti_ < N; mti_++) mt_[mti_] = 1812433253u * (mt_[mti_ - 1] ^ (mt_[mti_ - 1] >> 30)) + (u32)mti_;
    }
    u32 next() {
        static const u32 mag01[2] = {0, 0x9908b0dfu};
        if (mti_ >= N) {
            int kk;
            for (kk = 0; kk < N - M; kk++) {
                u32 y = (mt_[kk] & 0x80000000u) | (mt_[kk + 1] & 0x7fffffffu);
                mt_[kk] = mt_[kk + M] ^ (y >> 1) ^ mag01[y & 1];
            }
            for (; kk < N - 1; kk++) {
                u32 y = (mt_[kk] & 0x80000000u) | (mt_[kk + 1] & 0x7fffffffu);
                mt_[kk] = mt_[kk + (M - N)] ^ (y >> 1) ^ mag01[y & 1];
            }
            u32 y = (mt_[N - 1] & 0x80000000u) | (mt_[0] & 0x7fffffffu);
            mt_[N - 1] = mt_[M - 1] ^ (y >> 1) ^ mag01[y & 1];
            mti_ = 0;
        }
        u32 y = mt_[mti_++];
        y ^= y >> 11;
        y ^= (y << 7) & 0x9d2c5680u;
        y ^= (y << 15) & 0xefc60000u;
        y ^= y >> 18;
        return y;
    }
    unsigned long long bits(int k) {
        if (k <= 0) return 0;
        if (k <= 32) return next() >> (32 - k);
        unsigned long long lo = next(), hi = next() >> (64 - k);
        return hi << 32 | lo;
    }
};

int cnv_attack(int a) {
    if (a & 0x80) a = 0;
    return a >= 0x6D ? ATTACK[0x7F - a] : 0xFF - a;
}
int cnv_fall(int f) {
    if (f & 0x80) f = 0;
    if (f == 0x7F) return 0xFFFF;
    if (f == 0x7E) return 0x3C00;
    if (f < 0x32) return ((f << 1) + 1) & 0xFFFF;
    return (0x1E00 / (0x7E - f)) & 0xFFFF;
}
int cnv_scale(int v) { return SCALE[v & 0x80 ? 0x7F : v]; }
int cnv_sust(int v) { return SUSTAIN[v & 0x80 ? 0x7F : v & 0x7F]; }
int cnv_sine(int arg) {
    if (arg < 32) return SINE[arg];
    if (arg < 64) return SINE[64 - arg];
    if (arg < 96) return -SINE[arg - 64];
    return -SINE[128 - arg];
}

long long timer_adjust(long long base, long long pitch) {
    int shift = 0;
    pitch = -pitch;
    while (pitch < 0) {
        shift--;
        pitch += 0x300;
    }
    while (pitch >= 0x300) {
        shift++;
        pitch -= 0x300;
    }
    long long tmr = base * (PITCH[pitch] + 0x10000);
    shift -= 16;
    if (shift <= 0) tmr >>= -shift;
    else if (shift < 32) {
        if (tmr & ~((1LL << (32 - shift)) - 1)) return 0xFFFF;
        tmr <<= shift;
    } else {
        return 0xFFFF;
    }
    return std::min(0xFFFFLL, std::max(0x10LL, tmr));
}

int sign8(int v) { return v & 0x80 ? v - 256 : v; }
long long sign16(long long v) {
    v &= 0xFFFF;
    return v & 0x8000 ? v - 0x10000 : v;
}

// A view of bytes inside the mapped file (Python's memoryview slices).
struct View {
    const u8* p = nullptr;
    size_t n = 0;
    View sub(size_t at, size_t len) const {
        if (at > n) return {p + n, 0};
        return {p + at, std::min(len, n - at)};
    }
    u8 at(size_t i) const { return i < n ? p[i] : 0; }
    u32 u32_at(size_t i) const { return i + 4 <= n ? le32(p + i) : 0; }
    u16 u16_at(size_t i) const { return i + 2 <= n ? le16(p + i) : 0; }
};

// --------------------------------------------------------------------- the files

std::vector<s16> decode_ima(const u8* block, size_t size, long long count = -1) {
    if (size < 4) return {};
    int sample = (s16)le16(block), index = std::min(88, le16(block + 2) & 0x7F);
    size_t avail = (size - 4) * 2;
    size_t n = count < 0 ? avail : std::min<size_t>((size_t)count, avail);
    std::vector<s16> out(n);
    if (n) adpcm_decode(block + 4, (u32)n, out.data(), sample, index);
    return out;
}

struct Wave {
    std::vector<float> samples;   // empty for the PSG
    long long loop_start = 0, length = 0, total = 0;
    bool repeat = false;
    int timer = 0;
    int kind = 0;   // 0 pcm, 1 psg, 2 noise
    Wave() = default;
    Wave(std::vector<float> s, long long ls, long long len, bool rep, int t, int k = 0)
        : samples(std::move(s)), loop_start(ls), length(len), total(ls + len), repeat(rep && len > 0), timer(t), kind(k) {}
};

std::unique_ptr<Wave> read_swav(View data, size_t at) {
    int kind = data.at(at), loop = data.at(at + 1);
    int timer = data.u16_at(at + 4);
    long long loop_offset = data.u16_at(at + 6), non_loop = data.u32_at(at + 8);
    size_t size = (size_t)((loop_offset + non_loop) * 4);
    View raw = data.sub(at + 12, size);
    std::vector<float> samples;
    long long start, length;
    if (kind == 0) {
        for (size_t i = 0; i < raw.n; i++) samples.push_back((float)(s8)raw.p[i] / 128.0f);
        start = loop_offset * 4;
        length = non_loop * 4;
    } else if (kind == 1) {
        for (size_t i = 0; i + 1 < raw.n; i += 2) samples.push_back((float)(s16)le16(raw.p + i) / 32768.0f);
        start = loop_offset * 2;
        length = non_loop * 2;
    } else {
        if (raw.n > 4)
            for (s16 v : decode_ima(raw.p, raw.n)) samples.push_back((float)v / 32768.0f);
        start = std::max(0LL, loop_offset - 1) * 8;
        length = non_loop * 8;
    }
    long long total = start + length;
    if ((long long)samples.size() < total + 2) samples.resize((size_t)(total + 2), 0.0f);
    return std::make_unique<Wave>(std::move(samples), start, length, loop != 0, timer);
}

struct Range {
    int low, high, record, swav, swar, note, a, d, s, r, pan;
};
struct Instrument {
    int record = 0;
    std::vector<Range> ranges;
};

Range note_def(View data, size_t at, int low, int high, int record) {
    return {low, high, record, data.u16_at(at), data.u16_at(at + 2), data.at(at + 4), data.at(at + 5),
            data.at(at + 6), data.at(at + 7), data.at(at + 8), data.at(at + 9)};
}

std::vector<Instrument> read_sbnk(View data) {
    u32 count = data.u32_at(0x38);
    std::vector<Instrument> out;
    for (u32 i = 0; i < count; i++) {
        Instrument inst;
        inst.record = data.at(0x3C + 4 * i);
        size_t offset = data.u16_at(0x3D + 4 * i);
        if (inst.record == 16) {
            int low = data.at(offset), high = data.at(offset + 1);
            for (int n = 0; n < high - low + 1; n++) {
                size_t at = offset + 2 + 12 * n;
                inst.ranges.push_back(note_def(data, at + 2, low + n, low + n, data.u16_at(at)));
            }
        } else if (inst.record == 17) {
            for (int n = 0; n < 8; n++) {
                int key = data.at(offset + n);
                if (!key) break;
                size_t at = offset + 8 + 12 * n;
                inst.ranges.push_back(note_def(data, at + 2, n ? data.at(offset + n - 1) + 1 : 0, key, data.u16_at(at)));
            }
        } else if (inst.record) {
            inst.ranges.push_back(note_def(data, offset, 0, 127, inst.record));
        }
        out.push_back(std::move(inst));
    }
    return out;
}

const char* KINDS[8] = {"seq", "seqarc", "bank", "wavearc", "player", "group", "player2", "strm"};
enum { K_SEQ, K_SEQARC, K_BANK, K_WAVEARC, K_PLAYER, K_GROUP, K_PLAYER2, K_STRM };

struct Bank {
    std::vector<Instrument> instruments;
    long long arcs[4];   // file ids, -1: none
};

struct Sdat {
    View raw;
    std::string name;
    std::vector<std::pair<u32, u32>> fat;
    std::vector<long long> info[8];   // -1: none
    std::map<int, std::string> names[8];
    std::map<int, std::vector<std::string>> sub_names;   // "" for none
    std::map<int, std::unique_ptr<Bank>> banks;
    std::map<std::pair<long long, int>, std::unique_ptr<Wave>> waves;

    Sdat(View r, const std::string& n) : raw(r), name(n) {
        if (raw.n < 4 || memcmp(raw.p, "SDAT", 4)) throw Error(n + " is not an SDAT sound archive");
        u32 symb = raw.u32_at(0x10), inf = raw.u32_at(0x18), fa = raw.u32_at(0x20);
        for (u32 i = 0, c = raw.u32_at(fa + 8); i < c; i++) fat.push_back({raw.u32_at(fa + 12 + 16 * i), raw.u32_at(fa + 16 + 16 * i)});
        for (int k = 0; k < 8; k++) {
            size_t table = inf + raw.u32_at(inf + 8 + 4 * k);
            for (u32 i = 0, c = raw.u32_at(table); i < c; i++) {
                u32 at = raw.u32_at(table + 4 + 4 * i);
                info[k].push_back(at ? (long long)inf + at : -1);
            }
        }
        if (symb && raw.u32_at(0x14)) {
            for (int k = 0; k < 8; k++) {
                size_t table = raw.u32_at(symb + 8 + 4 * k);
                if (!table) continue;
                table += symb;
                for (u32 i = 0, c = raw.u32_at(table); i < c; i++) {
                    u32 name_at;
                    if (k == K_SEQARC) {
                        name_at = raw.u32_at(table + 4 + 8 * i);
                        size_t subs = raw.u32_at(table + 8 + 8 * i);
                        if (subs) {
                            subs += symb;
                            std::vector<std::string> list;
                            for (u32 j = 0, m = raw.u32_at(subs); j < m; j++) list.push_back(string_at(symb, raw.u32_at(subs + 4 + 4 * j)));
                            sub_names[(int)i] = list;
                        }
                    } else {
                        name_at = raw.u32_at(table + 4 + 4 * i);
                    }
                    if (name_at) names[k][(int)i] = string_at(symb, name_at);
                }
            }
        }
    }

    std::string string_at(size_t symb, u32 at) const {
        if (!at) return "";
        size_t start = symb + at;
        View v = raw.sub(start, 128);
        size_t end = 0;
        while (end < v.n && v.p[end]) end++;
        return latin1_to_utf8(v.p, end);
    }

    View file(size_t id) const {
        if (id >= fat.size()) return {};
        return raw.sub(fat[id].first, fat[id].second);
    }
    long long entry(int kind, size_t index) const { return index < info[kind].size() ? info[kind][index] : -1; }

    u32 player_mask(int player) const {
        long long at = entry(K_PLAYER, player);
        if (at < 0) return 0xFFFF;
        u32 mask = raw.u16_at(at + 2);
        return mask ? mask : 0xFFFF;
    }

    Bank& bank(int index) {
        auto it = banks.find(index);
        if (it != banks.end()) return *it->second;
        long long at = entry(K_BANK, index);
        if (at < 0) throw Error(fmt("bank %d is missing", index));
        auto b = std::make_unique<Bank>();
        int file_id = raw.u16_at(at);
        for (int k = 0; k < 4; k++) {
            int arc = raw.u16_at(at + 4 + 2 * k);
            long long arc_at = arc != 0xFFFF && (size_t)arc < info[K_WAVEARC].size() ? entry(K_WAVEARC, arc) : -1;
            b->arcs[k] = arc_at >= 0 ? (long long)(raw.u32_at(arc_at) & 0xFFFFFF) : -1;
        }
        b->instruments = read_sbnk(file(file_id));
        return *(banks[index] = std::move(b));
    }

    Wave* wave(long long arc_file, int index) {
        auto key = std::make_pair(arc_file, index);
        auto it = waves.find(key);
        if (it != waves.end()) return it->second.get();
        View data = file((size_t)arc_file);
        std::unique_ptr<Wave> w;
        if ((u32)index < data.u32_at(0x38)) {
            u32 at = data.u32_at(0x3C + 4 * index);
            if (at) w = read_swav(data, at);
        }
        return (waves[key] = std::move(w)).get();
    }
};

// --------------------------------------------------------------------- songs

struct Facts {
    int tracks = 1, tempo = 0;
    bool loops = false;
};

Facts scan_sequence(View data, size_t start) {
    auto at8 = [&](size_t i) -> int {
        if (i >= data.n) throw OutOfData();
        return data.p[i];
    };
    Facts f;
    if (at8(start) == 0xFE) {
        int mask = at8(start + 1) | at8(start + 2) << 8, count = 0;
        for (; mask; mask >>= 1) count += mask & 1;
        f.tracks = count;
    }
    size_t at = start, end = std::min(data.n, start + 0x4000);
    auto size_of = [](int cmd) {
        switch (cmd) {
            case 0x80: case 0x81: return -1;
            case 0x93: return 4;
            case 0x94: case 0x95: return 3;
            case 0xA0: return 5;
            case 0xA1: return 2;
            case 0xA2: return 0;
            case 0xE0: case 0xE1: case 0xE3: return 2;
            case 0xFC: case 0xFD: return 0;
            case 0xFE: return 2;
        }
        if (0xC0 <= cmd && cmd <= 0xDF) return 1;
        if (0xB0 <= cmd && cmd <= 0xBD) return 3;
        return 1;
    };
    bool have_tempo = false;
    while (at < end) {
        int cmd = at8(at++);
        if (cmd < 0x80) {
            at++;
            while (at8(at) & 0x80) at++;
            at++;
        } else if (cmd == 0xFF) {
            break;
        } else if (cmd == 0xE1 && !have_tempo) {
            f.tempo = at8(at) | at8(at + 1) << 8;
            have_tempo = true;
            at += 2;
        } else if (cmd == 0x94) {
            if ((size_t)(at8(at) | at8(at + 1) << 8 | at8(at + 2) << 16) < at - 1) f.loops = true;
            at += 3;
        } else if (size_of(cmd) == -1) {
            while (at8(at) & 0x80) at++;
            at++;
        } else {
            at += size_of(cmd);
        }
    }
    return f;
}

bool is_sfx(const std::string& name) {
    static const char* tokens[6] = {"SE", "SFX", "SYS", "PV", "VOICE", "SND"};
    std::string up = upper(name);
    for (size_t pos = 0; pos <= up.size(); pos++) {
        if (pos > 0 && up[pos - 1] != '_') continue;
        for (const char* t : tokens) {
            size_t n = strlen(t);
            if (up.compare(pos, n, t) != 0) continue;
            size_t next = pos + n;
            if (next == up.size() || up[next] == '_' || isdigit((unsigned char)up[next])) return true;
        }
    }
    return false;
}

struct NdsSong : Song {
    Sdat* sdat = nullptr;
    int kind = 0;   // 0 song, 1 sfx, 2 stream
    int source = 0;   // K_SEQ, K_SEQARC or K_STRM
    int index = 0, sub = -1;
    size_t file_id = 0;
    long long offset = 0;
    int bank_number = -1, vol = 0, cpr = 0, ppr = 0, ply = 0;
    Facts facts;

    // (sequence data, start offset)
    std::pair<View, size_t> sequence() const {
        View raw = sdat->file(file_id);
        u32 start = raw.u32_at(0x18);
        View data = raw.sub(start, raw.n);
        return {data, source == K_SEQ ? 0 : (size_t)offset};
    }
};

class NdsSet : public SoundSet {
public:
    std::unique_ptr<MappedFile> file_;
    std::vector<std::unique_ptr<Sdat>> sdats;
    std::string game_code;
    int counts[3] = {0, 0, 0};

    NdsSet(const std::string& p) {
        path = p;
        kind = "nds";
        file_ = std::make_unique<MappedFile>(p);
        View raw{file_->data(), file_->size()};
        if (raw.n >= 4 && !memcmp(raw.p, "SDAT", 4)) {
            title = path_stem(p);
            game_code = "SDAT";
            sdats.push_back(std::make_unique<Sdat>(raw, path_name(p)));
        } else {
            size_t end = 0;
            while (end < 12 && raw.at(end)) end++;
            title = trim(latin1_to_utf8(raw.p, end));
            if (title.empty()) title = path_stem(p);
            game_code = latin1_to_utf8(raw.p + 12, 4);
            for (auto& [name, where] : files(raw)) {
                View v = raw.sub(where.first, where.second);
                if (v.n >= 4 && !memcmp(v.p, "SDAT", 4)) sdats.push_back(std::make_unique<Sdat>(v, name));
            }
        }
        if (sdats.empty()) throw Error("this DS game has no SDAT sound archive (it does not use Nintendo's sound library)");
        for (auto& sp : sdats) {
            Sdat& sdat = *sp;
            std::string prefix = sdats.size() > 1 ? path_stem(sdat.name) + "/" : "";
            for (size_t i = 0; i < sdat.info[K_SEQ].size(); i++) {
                long long at = sdat.info[K_SEQ][i];
                if (at < 0 || sdat.raw.u16_at(at) >= sdat.fat.size()) continue;
                auto it = sdat.names[K_SEQ].find((int)i);
                std::string name = it != sdat.names[K_SEQ].end() && !it->second.empty() ? it->second : fmt("SSEQ_%04zu", i);
                add_song(make(sdat, prefix + name, is_sfx(name) ? 1 : 0, K_SEQ, (int)i));
            }
            add_cries(sdat, prefix);
            for (size_t i = 0; i < sdat.info[K_SEQARC].size(); i++) {
                long long at = sdat.info[K_SEQARC][i];
                if (at < 0 || sdat.raw.u16_at(at) >= sdat.fat.size()) continue;
                View arc = sdat.file(sdat.raw.u16_at(at));
                if (arc.n < 4 || memcmp(arc.p, "SSAR", 4)) continue;
                auto it = sdat.names[K_SEQARC].find((int)i);
                std::string arc_name = it != sdat.names[K_SEQARC].end() && !it->second.empty() ? it->second : fmt("SSAR_%04zu", i);
                auto st = sdat.sub_names.find((int)i);
                for (u32 j = 0, c = arc.u32_at(0x1C); j < c; j++) {
                    if (arc.u32_at(0x20 + 12 * j) == 0xFFFFFFFF) continue;
                    std::string sub = st != sdat.sub_names.end() && j < st->second.size() && !st->second[j].empty() ? st->second[j] : fmt("%03u", j);
                    add_song(make(sdat, prefix + arc_name + "/" + sub, 1, K_SEQARC, (int)i, (int)j));
                }
            }
            for (size_t i = 0; i < sdat.info[K_STRM].size(); i++) {
                long long at = sdat.info[K_STRM][i];
                if (at < 0 || sdat.raw.u16_at(at) >= sdat.fat.size()) continue;
                auto it = sdat.names[K_STRM].find((int)i);
                std::string name = it != sdat.names[K_STRM].end() && !it->second.empty() ? it->second : fmt("STRM_%04zu", i);
                add_song(make(sdat, prefix + name, 2, K_STRM, (int)i));
            }
        }
        int number = 0;
        for (auto& s : songs) s->number = ++number;
        log.push_back(title + " (" + game_code + fmt("): %d sequences, %d streams and %d sound effects in %zu SDAT archive(s) "
                                                     "(NitroSystem sound driver)",
                                                     counts[0], counts[2], counts[1], sdats.size()));
    }

    std::unique_ptr<NdsSong> make(Sdat& sdat, const std::string& name, int kind_, int source, int index, int sub = -1) {
        auto s = std::make_unique<NdsSong>();
        s->sdat = &sdat;
        s->name = name;
        s->kind = kind_;
        s->source = source;
        s->index = index;
        s->sub = sub;
        s->is_music = kind_ != 1;
        View raw = sdat.raw;
        if (source == K_SEQ) {
            long long at = sdat.entry(K_SEQ, index);
            s->file_id = raw.u16_at(at);
            s->bank_number = raw.u16_at(at + 4);
            s->vol = raw.at(at + 6);
            s->cpr = raw.at(at + 7);
            s->ppr = raw.at(at + 8);
            s->ply = raw.at(at + 9);
        } else if (source == K_SEQARC) {
            s->file_id = raw.u16_at(sdat.entry(K_SEQARC, index));
            View arc = sdat.file(s->file_id);
            size_t at = 0x20 + 12 * sub;
            s->offset = arc.u32_at(at);
            s->bank_number = arc.u16_at(at + 4);
            s->vol = arc.at(at + 6);
            s->cpr = arc.at(at + 7);
            s->ppr = arc.at(at + 8);
            s->ply = arc.at(at + 9);
        } else {
            long long at = sdat.entry(K_STRM, index);
            s->file_id = raw.u16_at(at);
            s->vol = raw.at(at + 4);
            s->cpr = raw.at(at + 5);
            s->ply = raw.at(at + 6);
        }
        if (!s->vol) s->vol = 0x7F;
        s->bank = s->bank_number >= 0 ? std::to_string(s->bank_number) : "None";
        s->size = s->file_id < sdat.fat.size() ? sdat.fat[s->file_id].second : 0;
        if (source == K_STRM) {
            View raw2 = sdat.file(s->file_id);
            s->facts = {raw2.at(0x1A), 0, raw2.at(0x19) != 0};
        } else {
            try {
                auto [data, start] = s->sequence();
                s->facts = scan_sequence(data, start);
            } catch (const OutOfData&) {
                s->facts = {1, 0, false};
            }
        }
        s->tracks = s->facts.tracks;
        s->tempo = s->facts.tempo;
        s->loops = s->facts.loops;
        return s;
    }

    void add_song(std::unique_ptr<NdsSong> s) {
        counts[s->kind]++;
        add(std::move(s));
    }

    // Pokemon Black and White: one cry sequence (SEQ_PV001) played with a bank per Pokemon.
    void add_cries(Sdat& sdat, const std::string& prefix) {
        int tmpl = -1;
        for (auto& [i, n] : sdat.names[K_SEQ])
            if (n == "SEQ_PV001") {
                tmpl = i;
                break;
            }
        if (tmpl < 0 || sdat.info[K_SEQ][tmpl] < 0) return;
        struct Cry {
            long long number;
            std::string rest, digits;
            int bank;
        };
        std::vector<Cry> cries;
        for (auto& [bank, name] : sdat.names[K_BANK]) {
            size_t p;
            if (starts_with(name, "BANK_PV")) p = 7;
            else if (starts_with(name, "BANK_PMWB_")) p = 10;
            else continue;
            size_t q = p;
            while (q < name.size() && isdigit((unsigned char)name[q])) q++;
            if (q == p || sdat.entry(K_BANK, bank) < 0) continue;
            std::string digits = name.substr(p, q - p);
            cries.push_back({std::stoll(digits), name.substr(q), digits, bank});
        }
        std::stable_sort(cries.begin(), cries.end(), [](const Cry& a, const Cry& b) {
            return a.number != b.number ? a.number < b.number : a.rest < b.rest;
        });
        for (auto& c : cries) {
            auto s = make(sdat, prefix + "CRY_" + c.digits + c.rest, 1, K_SEQ, tmpl);
            s->bank_number = c.bank;
            s->bank = std::to_string(c.bank);
            s->is_cry = true;
            add_song(std::move(s));
        }
    }

    // {path: (offset, size)} from the cartridge's file name and allocation tables, in walk order.
    static std::vector<std::pair<std::string, std::pair<u32, u32>>> files(View rom) {
        u32 fnt = rom.u32_at(0x40), fat = rom.u32_at(0x48);
        std::vector<std::pair<std::string, std::pair<u32, u32>>> out;
        std::function<void(int, const std::string&, int)> walk = [&](int dir_id, const std::string& path_, int depth) {
            if (depth > 32) return;
            size_t entry = fnt + (dir_id & 0xFFF) * 8;
            size_t at = fnt + rom.u32_at(entry);
            int fid = rom.u16_at(entry + 4);
            for (;;) {
                if (at >= rom.n) return;
                int t = rom.p[at++];
                if (t == 0) break;
                View nv = rom.sub(at, t & 0x7F);
                std::string name = latin1_to_utf8(nv.p, nv.n);
                at += t & 0x7F;
                if (t & 0x80) {
                    walk(rom.u16_at(at), path_ + name + "/", depth + 1);
                    at += 2;
                } else {
                    u32 start = rom.u32_at(fat + fid * 8), end = rom.u32_at(fat + fid * 8 + 4);
                    if (end > start) {
                        std::string key = path_ + name;
                        bool found = false;
                        for (auto& e : out)
                            if (e.first == key) {
                                e.second = {start, end - start};
                                found = true;
                            }
                        if (!found) out.push_back({key, {start, end - start}});
                    }
                    fid++;
                }
            }
        };
        walk(0xF000, "", 0);
        return out;
    }

    std::string player_name(const Song& song) override {
        int k = static_cast<const NdsSong&>(song).kind;
        return k == 0 ? "Sequence" : k == 1 ? "Effects" : "Stream";
    }

    Lines describe(const Song& song) override {
        auto& s = static_cast<const NdsSong&>(song);
        Sdat& sdat = *s.sdat;
        u32 offset = sdat.fat[s.file_id].first, size = sdat.fat[s.file_id].second;
        Lines lines{s.name, ""};
        if (s.source == K_STRM) {
            View raw = sdat.file(s.file_id);
            int kind_ = raw.at(0x18), loop = raw.at(0x19), channels = raw.at(0x1A);
            int rate = raw.u16_at(0x1C);
            u32 loop_at = raw.u32_at(0x20), samples = raw.u32_at(0x24);
            static const char* kinds[3] = {"8-bit PCM", "16-bit PCM", "IMA ADPCM"};
            double hz = rate;
            lines.push_back(fmt("Stream %d of ", s.index) + sdat.name + fmt(": STRM file %zu, ", s.file_id) + thousands(size) +
                            fmt(" bytes at 0x%X in the archive", offset));
            lines.push_back(std::string(kinds[std::min(kind_, 2)]) + ", " + (channels == 2 ? std::string("stereo") : fmt("%d channel(s)", channels)) +
                            fmt(", %.0f Hz, %.1f seconds", hz, samples / hz) +
                            (loop ? fmt(", loops from %.1f s", loop_at / hz) : std::string(", plays once")));
            lines.push_back(fmt("Volume %d, player %d", s.vol, s.ply));
        } else {
            std::string where = s.source == K_SEQARC ? fmt("Sequence archive %d, sequence %d", s.index, s.sub) : fmt("Sequence %d", s.index);
            lines.push_back(where + " of " + sdat.name + fmt(": file %zu, ", s.file_id) + thousands(size) +
                            fmt(" bytes at 0x%X in the archive", offset));
            lines.push_back(fmt("%d track(s)", s.facts.tracks) + (s.facts.tempo ? fmt(", tempo %d", s.facts.tempo) : "") +
                            (s.facts.loops ? ", loops" : ""));
            auto it = sdat.names[K_BANK].find(s.bank_number);
            std::string bank_name = it != sdat.names[K_BANK].end() && !it->second.empty() ? " (" + it->second + ")" : "";
            lines.push_back(fmt("Instrument bank %d", s.bank_number) + bank_name +
                            fmt(", volume %d, channel priority %d, player %d", s.vol, s.cpr, s.ply));
        }
        lines.push_back("");
        lines.push_back(title + " for Nintendo DS. Played by a model of the DS sound driver (NitroSystem); names from the "
                                "archive's own symbol table.");
        return lines;
    }

    std::unique_ptr<Renderer> render(const Song& song, const Options& options) override;
    std::vector<std::string> parts(const Song& song) override {
        auto& s = static_cast<const NdsSong&>(song);
        return s.kind == 2 ? std::vector<std::string>{} : numbered_parts("Track", s.facts.tracks);
    }
    bool can_tempo(const Song& song) override { return static_cast<const NdsSong&>(song).kind != 2; }
};

// --------------------------------------------------------------------- the driver

struct Segment {
    int offset, count;
    double pos, step, gain_l, gain_r;
};

struct Voice {
    const Wave* wave;
    int duty;
    std::vector<Segment> segments;
};

struct SeqPlayer;
struct Track;

struct Channel {
    int id = 0, state = CS_NONE, track = -1, prio = 0, vol = 0, flags = 0;
    bool manual_sweep = false;
    int pan = 0, ext_ampl = 0, velocity = 0, ext_pan = 0, key = 0, org_key = 0;
    long long ampl = 0;
    int ext_tune = 0;
    int mod_type = 0, mod_speed = 0, mod_depth = 0, mod_range = 0, mod_delay = 0, mod_delay_cnt = 0, mod_counter = 0;
    long long sweep_len = 0, sweep_cnt = 0;
    int sweep_pitch = 0;
    int attack = 0, sustain = 0x7F, decay = 0, release = 0xFFFF;
    long long note_length = -1;
    const Wave* temp_wave = nullptr;
    int temp_timer = 0, temp_duty = 0;
    int cr_vol = 0, cr_div = 0, cr_pan = 64;
    bool enable = false;
    std::shared_ptr<Voice> voice;
    double position = 0.0, step = 0.0, gain_l = 0.0, gain_r = 0.0;

    void kill() {
        state = CS_NONE;
        track = -1;
        prio = 0;
        enable = false;
        cr_vol = cr_div = 0;
        cr_pan = 0;
        gain_l = gain_r = 0.0;
        vol = 0;
        note_length = -1;
        voice.reset();
    }
    void release_note() {
        note_length = -1;
        prio = 1;
        state = CS_RELEASE;
    }
    inline void update_vol(const Track& trk, const SeqPlayer& ply);
    inline void update_tune(const Track& trk);
    inline void update_mod(const Track& trk);
    inline void update_porta(const Track& trk, long long length);
    inline void update_from_track(SeqPlayer& ply);
    void update(int rate);
    void advance(int offset, int count);
};

struct Track {
    int id = 0;
    SeqPlayer* ply = nullptr;
    bool allocated = false;
    bool ended = false, muted = false, note_finish_wait = false, note_wait = false, porta = false, tie = false;
    int prio = 0;
    size_t start = 0, pos = 0;
    struct Frame {
        bool call;
        size_t pos;
        long long count;
    };
    std::vector<Frame> stack;
    bool ov = false;
    int ov_cmd = 0;
    long long ov_value = 0, ov_extra = 0;
    bool compare = true;
    long long wait = 0;
    long long patch = 0;
    int porta_key = 0, porta_time = 0;
    int sweep_pitch = 0;
    int vol = 0, expr = 0, pan = 0, bend_range = 0, pitch_bend = 0, transpose = 0;
    int a = 0, d = 0, s = 0, r = 0;
    int mod_type = 0, mod_speed = 0, mod_depth = 0, mod_range = 0, mod_delay = 0;
    int update_flags = 0;
    int loops = 0;

    void zero() {
        ended = muted = note_finish_wait = note_wait = porta = tie = false;
        prio = 0;
        start = pos = 0;
        stack.clear();
        ov = false;
        ov_cmd = 0;
        ov_value = ov_extra = 0;
        compare = true;
        wait = 0;
        patch = 0;
        porta_key = porta_time = 0;
        sweep_pitch = 0;
        vol = expr = 0;
        pan = 0;
        bend_range = 0;
        pitch_bend = transpose = 0;
        a = d = s = r = 0;
        mod_type = mod_speed = mod_depth = mod_range = 0;
        mod_delay = 0;
        update_flags = 0;
        loops = 0;
    }
    inline void clear_state(size_t start_);
    inline int r8();
    inline int r16();
    inline int r24();
    long long rvl() {
        long long x = 0;
        for (;;) {
            int b = r8();
            x = (x << 7) | (b & 0x7F);
            if (!(b & 0x80)) return x;
        }
    }
    void note_on(int key, int vel, long long length, bool tie_ = false);
    void note_on_tie(int key, int vel, long long length);
    void release_all();
    void run();
    void skip_next();
};

int command_bytes(int cmd) {
    switch (cmd) {
        case 0xFE: case 0xE1: case 0xE3: case 0xE0: return 2;
        case 0x93: return 4;
        case 0x94: case 0x95: return 3;
        case 0xA2: case 0xFC: case 0xFD: case 0xFF: return 0;
    }
    if (0xB0 <= cmd && cmd < 0xBE) return 3;
    return 0xC0 <= cmd && cmd <= 0xDF ? 1 : 0;
}

struct SeqPlayer {
    const NdsSong& song;
    int rate;
    View data;
    std::vector<Instrument>* instruments;
    long long arcs[4];
    Sdat* sdat;
    u32 mask;
    int prio = 0, seq_vol, master_vol = 0, tempo = 120;
    double tempo_count = 0, speed = 1.0;   // speed: the window's tempo (only the sequence runs faster)
    long long variables[32];
    PyRandom rng{0};
    Channel channels[16];
    Track tracks[32];
    std::vector<int> active;
    Wave square{{}, 0, 0, true, 0, 1}, noise{{}, 0, 0, true, 0, 2};

    SeqPlayer(const NdsSong& s, int rate_) : song(s), rate(rate_) {
        auto [d, start] = s.sequence();
        data = d;
        sdat = s.sdat;
        Bank& bank = sdat->bank(s.bank_number);
        instruments = &bank.instruments;
        for (int k = 0; k < 4; k++) arcs[k] = bank.arcs[k];
        mask = sdat->player_mask(s.ply);
        seq_vol = cnv_scale(s.vol);
        for (auto& v : variables) v = -1;
        for (int i = 0; i < 16; i++) channels[i].id = i;
        for (int i = 0; i < 32; i++) {
            tracks[i].id = i;
            tracks[i].ply = this;
            tracks[i].zero();
        }
        open_track(start);
    }

    Wave* wave(int slot, int index) {
        long long arc = slot < 4 ? arcs[slot] : -1;
        return arc < 0 ? nullptr : sdat->wave(arc, index);
    }

    Track* open_track(size_t start) {
        for (auto& t : tracks)
            if (!t.allocated) {
                t.clear_state(start);
                active.push_back(t.id);
                return &t;
            }
        return nullptr;
    }

    Channel* alloc(const int* candidates, int count, int priority) {
        Channel* best = nullptr;
        for (int k = 0; k < count; k++) {
            int n = candidates[k];
            if (!((mask >> n) & 1)) continue;
            Channel& c = channels[n];
            if (best && c.prio >= best->prio)
                if (c.prio != best->prio || best->vol <= c.vol) continue;
            best = &c;
        }
        if (!best || priority < best->prio) return nullptr;
        best->note_length = -1;
        best->vol = 0x7FF;
        best->voice.reset();
        return best;
    }

    void tick() {
        for (auto& c : channels) c.update_from_track(*this);
        for (int t : active) tracks[t].update_flags = 0;
        for (auto& c : channels) c.update(rate);
        while (tempo_count > 240) {
            tempo_count -= 240;
            for (size_t i = 0; i < active.size(); i++) {
                Track& t = tracks[active[i]];
                try {
                    t.run();
                } catch (const OutOfData&) {
                    t.ended = true;
                }
            }
        }
        tempo_count += tempo * speed;
    }

    int loop_count() const {
        int best = -1;
        for (int t : active)
            if (!tracks[t].ended) best = best < 0 ? tracks[t].loops : std::min(best, tracks[t].loops);
        return best < 0 ? 0 : best;
    }

    bool finished() const {
        for (int t : active)
            if (!tracks[t].ended) return false;
        for (auto& c : channels)
            if (c.state != CS_NONE) return false;
        return true;
    }
};

void Channel::update_vol(const Track& trk, const SeqPlayer& ply) {
    int v = ply.master_vol + ply.seq_vol + cnv_sust(trk.vol) + cnv_sust(trk.expr);
    ext_ampl = std::max(-AMPL_K, v);
}
void Channel::update_tune(const Track& trk) { ext_tune = (key - org_key) * 64 + ((trk.pitch_bend * trk.bend_range) >> 1); }
void Channel::update_mod(const Track& trk) {
    mod_type = trk.mod_type;
    mod_speed = trk.mod_speed;
    mod_depth = trk.mod_depth;
    mod_range = trk.mod_range;
    mod_delay = trk.mod_delay;
}
void Channel::update_porta(const Track& trk, long long length) {
    long long pitch = trk.sweep_pitch;
    if (trk.porta) pitch += sign16(((long long)(trk.porta_key - key) * 64) & 0xFFFF);
    sweep_pitch = (int)sign16(pitch & 0xFFFF);
    sweep_cnt = 0;
    if (!trk.porta_time) {
        sweep_len = length & 0xFFFFFFFFLL;
        manual_sweep = true;
    } else {
        sweep_len = ((long long)std::abs(sweep_pitch) * trk.porta_time * trk.porta_time) >> 11;
        manual_sweep = false;
    }
}
void Channel::update_from_track(SeqPlayer& ply) {
    if (track < 0) return;
    Track& trk = ply.tracks[track];
    int tf = trk.update_flags;
    if (!tf) return;
    if (tf & TUF_LEN && state > CS_START) {
        if (state < CS_RELEASE) {
            note_length--;
            if (note_length == 0) release_note();
        }
        if (manual_sweep && sweep_cnt < sweep_len) sweep_cnt++;
    }
    if (state == CS_RELEASE) return;
    if (tf & TUF_VOL) {
        update_vol(trk, ply);
        flags |= CF_VOL;
    }
    if (tf & TUF_PAN) {
        ext_pan = trk.pan;
        flags |= CF_PAN;
    }
    if (tf & TUF_TIMER) {
        update_tune(trk);
        flags |= CF_TMR;
    }
    if (tf & TUF_MOD) {
        int old = mod_type;
        update_mod(trk);
        if (old != mod_type) {
            static const int F[4] = {CF_TMR, CF_VOL, CF_PAN, 0};
            flags |= F[std::min(old, 3)] | F[std::min(mod_type, 3)];
        }
    }
}

void Channel::update(int rate) {
    if (state > CS_START && !enable) {
        kill();
        return;
    }
    int st = state;
    if (st == CS_NONE) return;
    bool not_sustain = st != CS_SUSTAIN, starting = st == CS_START;
    bool sweep = sweep_pitch && sweep_len && sweep_cnt <= sweep_len;
    bool modulation = mod_depth != 0;
    bool vol_update = (flags & CF_VOL) || not_sustain;
    bool pan_update = (flags & CF_PAN) || starting;
    bool tmr_update = (flags & CF_TMR) || starting || sweep;
    long long mod_param = 0;
    if (starting) {
        enable = false;
        voice = temp_wave ? std::make_shared<Voice>(Voice{temp_wave, temp_duty, {}}) : nullptr;
        ampl = AMPL_THRESHOLD;
        state = st = CS_ATTACK;
    }
    if (st == CS_ATTACK) {
        ampl = -((-ampl * attack) >> 8);
        if (!ampl) state = CS_DECAY;
    } else if (st == CS_DECAY) {
        ampl -= decay;
        long long level = (long long)cnv_sust(sustain) << 7;
        if (ampl <= level) {
            ampl = level;
            state = CS_SUSTAIN;
        }
    } else if (st == CS_RELEASE) {
        ampl -= release;
        if (ampl <= AMPL_THRESHOLD) {
            kill();
            return;
        }
    }
    if (modulation && mod_delay_cnt < mod_delay) {
        mod_delay_cnt++;
        modulation = false;
    }
    if (modulation) {
        if (mod_type == 0) tmr_update = true;
        else if (mod_type == 1) vol_update = true;
        else if (mod_type == 2) pan_update = true;
        mod_param = (long long)cnv_sine(mod_counter >> 8) * mod_range * mod_depth;
        mod_param = mod_type == 1 ? (mod_param * 60) >> 14 : (mod_param * 64) >> 14;
        int speed = (mod_speed << 6) & 0xFFFF;
        int counter = (mod_counter + speed) >> 8;
        while (counter >= 0x80) counter -= 0x80;
        mod_counter = (((mod_counter + speed) & 0xFF) | (counter << 8)) & 0xFFFF;
    }
    if (tmr_update) {
        long long adj = ext_tune;
        if (modulation && mod_type == 0) adj += mod_param;
        if (sweep) {
            long long length = sweep_len, cnt = sweep_cnt;
            if (length >= (1LL << 31)) length -= 1LL << 32;
            long long prod = (long long)sweep_pitch * (length - cnt);
            adj += (long long)((double)prod / (double)length);
            if (!manual_sweep) sweep_cnt++;
        }
        long long tmr = temp_timer;
        if (adj) tmr = timer_adjust(tmr, adj);
        if (temp_wave && temp_wave->kind == 1) tmr &= 0xFFFC;
        step = ARM7_CLOCK / (rate * 2.0) / (double)std::max(1LL, tmr);
        flags &= ~CF_TMR;
    }
    if (vol_update || pan_update) {
        if (vol_update) {
            long long total = (ampl >> 7) + ext_ampl + velocity + AMPL_K;
            if (modulation && mod_type == 1) total += mod_param;
            total = std::min<long long>(AMPL_K, std::max<long long>(0, total));
            cr_vol = VOLUME[total];
            cr_div = total < AMPL_K - 240 ? 3 : total < AMPL_K - 120 ? 2 : total < AMPL_K - 60 ? 1 : 0;
            vol = (cr_vol << 4) >> (cr_div == 3 ? 4 : cr_div);
            flags &= ~CF_VOL;
        }
        if (pan_update) {
            long long p = pan + ext_pan + 64;
            if (modulation && mod_type == 2) p += mod_param;
            cr_pan = (int)std::min<long long>(127, std::max<long long>(0, p));
            flags &= ~CF_PAN;
        }
        enable = true;
        double gain = (cr_vol == 127 ? 1.0 : cr_vol / 128.0) / (cr_div == 3 ? 16 : 1 << cr_div);
        int left = 127 - cr_pan;
        gain_l = gain * (left == 127 ? 1.0 : left / 128.0);
        gain_r = gain * (cr_pan == 127 ? 1.0 : cr_pan / 128.0);
    }
}

void Channel::advance(int offset, int count) {
    if (!voice || state == CS_START) return;
    const Wave& w = *voice->wave;
    double pos = position;
    voice->segments.push_back({offset, count, pos, step, gain_l, gain_r});
    pos += step * count;
    if (w.kind == 0 && pos >= w.total) {
        if (w.repeat) {
            if (pos >= w.total) {
                double r = std::fmod(pos - w.loop_start, (double)w.length);
                if (r != 0 && ((r < 0) != (w.length < 0))) r += w.length;
                pos = w.loop_start + r;
            }
        } else {
            kill();
            pos = 0.0;
        }
    }
    position = pos;
}

void Track::clear_state(size_t start_) {
    zero();
    allocated = true;
    note_wait = true;
    prio = ply->prio + 64;
    start = pos = start_;
    porta_key = 60;
    vol = expr = 127;
    bend_range = 2;
    a = d = s = r = 0xFF;
    mod_range = 1;
    mod_speed = 16;
}
int Track::r8() {
    if (pos >= ply->data.n) throw OutOfData();
    return ply->data.p[pos++];
}
int Track::r16() {
    if (pos + 2 > ply->data.n) throw OutOfData();
    int v = ply->data.p[pos] | ply->data.p[pos + 1] << 8;
    pos += 2;
    return v;
}
int Track::r24() {
    if (pos + 3 > ply->data.n) throw OutOfData();
    int v = ply->data.p[pos] | ply->data.p[pos + 1] << 8 | ply->data.p[pos + 2] << 16;
    pos += 3;
    return v;
}

void Track::note_on(int key, int vel, long long length, bool tie_) {
    SeqPlayer& p = *ply;
    auto& instruments = *p.instruments;
    long long count = (long long)instruments.size();
    if (patch >= count) return;
    if (patch < -count) throw OutOfData();
    const Instrument& inst = instruments[(size_t)(patch < 0 ? count + patch : patch)];
    int record = inst.record;
    const Range* note = nullptr;
    if (record == 16) {
        if (inst.ranges.empty() || !(inst.ranges.front().low <= key && key <= inst.ranges.back().high)) return;
        note = &inst.ranges[key - inst.ranges.front().low];
        record = note->record;
    } else if (record == 17) {
        for (auto& rg : inst.ranges)
            if (key <= rg.high) {
                note = &rg;
                break;
            }
        if (!note) return;
        record = note->record;
    }
    if (!record || inst.ranges.empty()) return;
    if (!note) note = &inst.ranges[0];
    int swav = note->swav, swar = note->swar, org = note->note, na = note->a, nd = note->d, ns = note->s, nr = note->r,
        npan = note->pan;
    long long sweep_length = length;
    if (tie_) length = -1;
    if (nr == 0xFF) {
        length = -1;
        nr = 0;
    }
    Channel* chn;
    if (record == 2 || record == 3) {
        chn = record == 3 ? p.alloc(NOISE_CHANNELS, 2, prio) : p.alloc(PSG_CHANNELS, 6, prio);
        if (!chn) return;
        chn->temp_wave = record == 3 ? &p.noise : &p.square;
        chn->temp_duty = swav & 7;
        chn->temp_timer = 8006;
        chn->position = -1.0;
    } else {
        Wave* w = p.wave(swar, swav);
        if (!w) return;
        chn = p.alloc(PCM_CHANNELS, 16, prio);
        if (!chn) return;
        chn->temp_wave = w;
        chn->temp_timer = w->timer;
        chn->position = -3.0;
    }
    chn->state = CS_START;
    chn->track = id;
    chn->flags = 0;
    chn->prio = prio;
    chn->key = key;
    chn->org_key = org;
    chn->velocity = cnv_sust(vel);
    chn->pan = npan - 64;
    chn->mod_delay_cnt = 0;
    chn->mod_counter = 0;
    chn->note_length = length;
    chn->step = 0.0;
    chn->attack = cnv_attack(a == 0xFF ? na : a);
    chn->decay = cnv_fall(d == 0xFF ? nd : d);
    chn->sustain = s == 0xFF ? ns : s;
    chn->release = cnv_fall(r == 0xFF ? nr : r);
    chn->update_vol(*this, p);
    chn->ext_pan = pan;
    chn->update_tune(*this);
    chn->update_mod(*this);
    chn->update_porta(*this, sweep_length);
    porta_key = key;
}

void Track::note_on_tie(int key, int vel, long long length) {
    SeqPlayer& p = *ply;
    Channel* chn = nullptr;
    for (auto& c : p.channels)
        if (c.state > CS_NONE && c.track == id && c.state != CS_RELEASE) {
            chn = &c;
            break;
        }
    if (!chn) {
        note_on(key, vel, length, true);
        return;
    }
    chn->key = key;
    chn->velocity = cnv_sust(vel);
    if (a != 0xFF) chn->attack = cnv_attack(a);
    if (d != 0xFF) chn->decay = cnv_fall(d);
    if (s != 0xFF) chn->sustain = s;
    if (r != 0xFF) chn->release = cnv_fall(r);
    chn->update_vol(*this, p);
    chn->update_tune(*this);
    chn->update_porta(*this, length);
    porta_key = key;
    chn->flags |= CF_TMR | CF_VOL;
}

void Track::release_all() {
    for (auto& c : ply->channels)
        if (c.state > CS_NONE && c.track == id && c.state != CS_RELEASE) c.release_note();
}

void Track::run() {
    update_flags |= TUF_LEN;
    if (ended) return;
    SeqPlayer& p = *ply;
    if (note_finish_wait) {
        for (auto& c : p.channels)
            if (c.state > CS_NONE && c.track == id) return;
        note_finish_wait = false;
    }
    if (wait) {
        wait--;
        if (wait) return;
    }
    int guard = 0;
    auto val8 = [&](bool extra = false) -> long long { return ov ? (extra ? ov_extra : ov_value) : r8(); };
    auto val16 = [&]() -> long long { return ov ? ov_value : r16(); };
    auto valvl = [&]() -> long long { return ov ? ov_value : rvl(); };
    while (!wait && !note_finish_wait) {
        if (++guard > 10000) {
            ended = true;
            return;
        }
        int cmd;
        if (ov) cmd = ov_cmd;
        else {
            if (pos >= p.data.n) {
                ended = true;
                return;
            }
            cmd = r8();
        }
        if (cmd < 0x80) {
            int key = std::min(127, std::max(0, cmd + transpose));
            long long vel = val8(true);
            long long length = valvl();
            if (!muted) {
                if (tie) note_on_tie(key, (int)vel, length > 0 ? length : -1);
                else note_on(key, (int)vel, length > 0 ? length : -1);
            }
            porta_key = key;
            if (note_wait) {
                wait = length;
                if (length == 0) note_finish_wait = true;
            }
        } else if (cmd == 0x93) {
            r8();
            size_t start_ = r24();
            p.open_track(start_);
        } else if (cmd == 0x80) {
            wait = valvl();
        } else if (cmd == 0x81) {
            patch = valvl();
        } else if (cmd == 0x94) {
            size_t here = pos - 1;
            size_t target = r24();
            if (target <= here) loops++;
            pos = target;
        } else if (cmd == 0x95) {
            size_t target = r24();
            if (stack.size() < 3) {
                stack.push_back({true, pos, 0});
                pos = target;
            }
        } else if (cmd == 0xFD) {
            if (!stack.empty() && stack.back().call) {
                pos = stack.back().pos;
                stack.pop_back();
            }
        } else if (cmd == 0xC0) {
            pan = (int)val8() - 64;
            update_flags |= TUF_PAN;
        } else if (cmd == 0xC1) {
            vol = (int)val8();
            update_flags |= TUF_VOL;
        } else if (cmd == 0xC2) {
            p.master_vol = cnv_sust((int)val8());
            for (int t : p.active) p.tracks[t].update_flags |= TUF_VOL;
        } else if (cmd == 0xC6) {
            prio = p.prio + r8();
        } else if (cmd == 0xC7) {
            note_wait = r8() != 0;
        } else if (cmd == 0xC8) {
            tie = r8() != 0;
            release_all();
        } else if (cmd == 0xD7) {
            long long mode = val8();
            muted = mode != 0;
            if (mode == 2) release_all();
            else if (mode == 3)
                for (auto& c : p.channels)
                    if (c.state > CS_NONE && c.track == id) c.kill();
        } else if (cmd == 0xD5) {
            expr = (int)val8();
            update_flags |= TUF_VOL;
        } else if (cmd == 0xE1) {
            p.tempo = r16();
        } else if (cmd == 0xFF) {
            ended = true;
            return;
        } else if (cmd == 0xD4) {
            long long count = val8();
            if (stack.size() < 3) stack.push_back({false, pos, count});
        } else if (cmd == 0xFC) {
            if (!stack.empty() && !stack.back().call) {
                Frame& f = stack.back();
                if (!f.count) {
                    loops++;
                    pos = f.pos;
                } else if (f.count - 1) {
                    f.count--;
                    pos = f.pos;
                } else {
                    stack.pop_back();
                }
            }
        } else if (cmd == 0xC3) {
            transpose = sign8((int)(val8() & 0xFF));
        } else if (cmd == 0xC4) {
            pitch_bend = sign8((int)(val8() & 0xFF));
            update_flags |= TUF_TIMER;
        } else if (cmd == 0xC5) {
            bend_range = r8();
            update_flags |= TUF_TIMER;
        } else if (cmd == 0xD0) {
            a = (int)(val8() & 0xFF);
        } else if (cmd == 0xD1) {
            d = (int)(val8() & 0xFF);
        } else if (cmd == 0xD2) {
            s = (int)(val8() & 0xFF);
        } else if (cmd == 0xD3) {
            r = (int)(val8() & 0xFF);
        } else if (cmd == 0xC9) {
            porta_key = (r8() + transpose) & 0xFF;
            porta = true;
        } else if (cmd == 0xCE) {
            porta = r8() != 0;
        } else if (cmd == 0xCF) {
            porta_time = (int)(val8() & 0xFF);
        } else if (cmd == 0xE3) {
            sweep_pitch = (int)sign16(val16());
        } else if (cmd == 0xCA) {
            mod_depth = (int)(val8() & 0xFF);
            update_flags |= TUF_MOD;
        } else if (cmd == 0xCB) {
            mod_speed = (int)(val8() & 0xFF);
            update_flags |= TUF_MOD;
        } else if (cmd == 0xCC) {
            mod_type = r8();
            update_flags |= TUF_MOD;
        } else if (cmd == 0xCD) {
            mod_range = r8();
            update_flags |= TUF_MOD;
        } else if (cmd == 0xE0) {
            mod_delay = (int)(val16() & 0xFFFF);
            update_flags |= TUF_MOD;
        } else if (cmd == 0xA0) {
            ov = true;
            ov_cmd = r8();
            if ((0xB0 <= ov_cmd && ov_cmd <= 0xBD) || ov_cmd < 0x80) ov_extra = r8();
            long long lo = sign16(r16()), hi = sign16(r16());
            ov_value = p.rng.randint(std::min(lo, hi), std::max(lo, hi));
        } else if (cmd == 0xA1) {
            ov = true;
            ov_cmd = r8();
            if ((0xB0 <= ov_cmd && ov_cmd <= 0xBD) || ov_cmd < 0x80) ov_extra = r8();
            ov_value = p.variables[r8() & 31];
        } else if (0xB0 <= cmd && cmd <= 0xB6) {
            int var = (int)(val8(true) & 31);
            long long value = sign16(val16());
            long long cur = p.variables[var], nw;
            if (cmd == 0xB0) nw = value;
            else if (cmd == 0xB1) nw = cur + value;
            else if (cmd == 0xB2) nw = cur - value;
            else if (cmd == 0xB3) nw = cur * value;
            else if (cmd == 0xB4) nw = value ? (long long)((double)cur / (double)value) : cur;
            else if (cmd == 0xB5) nw = value < 0 ? (-value >= 63 ? (cur < 0 ? -1 : 0) : cur >> -value) : (value < 48 ? cur * (1LL << value) : 0);
            else nw = value < 0 ? -p.rng.randint(0, -value) : p.rng.randint(0, value);
            p.variables[var] = sign16(nw);
        } else if (0xB8 <= cmd && cmd <= 0xBD) {
            int var = (int)(val8(true) & 31);
            long long value = sign16(val16());
            long long cur = p.variables[var];
            switch (cmd - 0xB8) {
                case 0: compare = cur == value; break;
                case 1: compare = cur >= value; break;
                case 2: compare = cur > value; break;
                case 3: compare = cur <= value; break;
                case 4: compare = cur < value; break;
                default: compare = cur != value;
            }
        } else if (cmd == 0xA2) {
            if (!compare) skip_next();
        } else if (cmd == 0xFE) {
            pos += 2;
        } else {
            pos += command_bytes(cmd);
        }
        if (cmd != 0xA0 && cmd != 0xA1) ov = false;
    }
}

void Track::skip_next() {
    int cmd = r8();
    if (cmd < 0x80) {
        pos += 1;
        rvl();
        return;
    }
    if (cmd == 0x80 || cmd == 0x81) {
        rvl();
        return;
    }
    if (cmd == 0xA0 || cmd == 0xA1) {
        int sub = r8();
        int extra = (0xB0 <= sub && sub <= 0xBD) || sub < 0x80 ? 1 : 0;
        pos += (cmd == 0xA0 ? 4 : 1) + extra;
        return;
    }
    pos += command_bytes(cmd);
}

// A STRM stream, decoded block by block as it plays.
struct StreamPlayer {
    View raw;
    int kind, looping, channel_count;
    u32 loop_at, samples, block_count, block_len, block_samples, last_len, last_samples;
    size_t data_at;
    double hz, step, position = 0.0;
    int loops = 0;
    bool done = false;
    std::vector<std::pair<double, double>> gains;
    std::map<long long, std::vector<std::vector<float>>> cache;
    std::vector<long long> cache_order;

    StreamPlayer(const NdsSong& song, int rate) {
        raw = song.sdat->file(song.file_id);
        if (raw.n < 4 || memcmp(raw.p, "STRM", 4)) throw Error(song.name + " is not a STRM stream");
        kind = raw.at(0x18);
        looping = raw.at(0x19);
        channel_count = raw.at(0x1A);
        int sample_rate = raw.u16_at(0x1C);
        loop_at = raw.u32_at(0x20);
        samples = raw.u32_at(0x24);
        u32 d = raw.u32_at(0x28);
        block_count = raw.u32_at(0x2C);
        block_len = raw.u32_at(0x30);
        block_samples = raw.u32_at(0x34);
        last_len = raw.u32_at(0x38);
        last_samples = raw.u32_at(0x3C);
        data_at = d ? d : 0x68 + 8;
        double half = ARM7_CLOCK / 2;
        hz = half / std::max(1.0, std::nearbyint(half / std::max(1, sample_rate)));
        step = hz / rate;
        int total = cnv_scale(song.vol) + AMPL_K;
        total = std::min(AMPL_K, std::max(0, total));
        int div = total < AMPL_K - 240 ? 3 : total < AMPL_K - 120 ? 2 : total < AMPL_K - 60 ? 1 : 0;
        double gain = (VOLUME[total] == 127 ? 1.0 : VOLUME[total] / 128.0) / (div == 3 ? 16 : 1 << div);
        if (channel_count >= 2) {
            gains = {{gain, 0.0}, {0.0, gain}};
            for (int c = 2; c < channel_count; c++) gains.push_back({gain * 0.5, gain * 0.5});
        } else {
            gains = {{gain * 63 / 128, gain * 0.5}};
        }
    }

    const std::vector<std::vector<float>>& block(long long b) {
        auto it = cache.find(b);
        if (it != cache.end()) return it->second;
        if (cache.size() > 4) {
            cache.erase(cache_order.front());
            cache_order.erase(cache_order.begin());
        }
        bool last = b == (long long)block_count - 1;
        u32 length = last ? last_len : block_len, count = last ? last_samples : block_samples;
        u32 stride_last = (last_len + 3) & ~3u;
        std::vector<std::vector<float>> out;
        for (int c = 0; c < channel_count; c++) {
            size_t at = data_at + (size_t)b * block_len * channel_count + (size_t)c * (last ? stride_last : block_len);
            View chunk = raw.sub(at, length);
            std::vector<float> pcm;
            if (kind == 2) {
                for (s16 v : decode_ima(chunk.p, chunk.n, count)) pcm.push_back((float)v / 32768.0f);
            } else if (kind == 1) {
                for (size_t i = 0; i + 1 < std::min<size_t>(chunk.n, (size_t)count * 2); i += 2) pcm.push_back((float)(s16)le16(chunk.p + i) / 32768.0f);
            } else {
                for (size_t i = 0; i < std::min<size_t>(chunk.n, count); i++) pcm.push_back((float)(s8)chunk.p[i] / 128.0f);
            }
            if (pcm.size() < count) pcm.resize(count, 0.0f);
            out.push_back(std::move(pcm));
        }
        cache_order.push_back(b);
        return cache[b] = std::move(out);
    }

    float sample_at(int c, long long index) {
        long long b = index / block_samples, within = index - b * block_samples;
        const auto& data = block(b);
        const auto& ch = data[c];
        if (ch.empty()) return 0.0f;
        return ch[(size_t)std::min<long long>(within, (long long)ch.size() - 1)];
    }

    void render(int count, bool hq, std::vector<double>& out) {
        out.assign((size_t)count * 2, 0.0);
        if (done || !block_samples || !samples) {
            if (!done && (!block_samples || !samples)) done = true;
            return;
        }
        bool wrap = looping && samples > loop_at;
        double span = (double)samples - loop_at;
        for (int k = 0; k < count; k++) {
            double pos = position + step * k;
            bool valid = true;
            if (wrap) {
                if (pos >= samples) {
                    double laps = std::floor((pos - loop_at) / span);
                    pos -= laps * span;
                }
            } else {
                valid = pos < samples;
            }
            long long idx = std::min<long long>((long long)pos, (long long)samples - 1);
            for (int c = 0; c < channel_count; c++) {
                double v;
                if (hq) {
                    double frac = pos - (double)idx;
                    long long nxt = idx + 1;
                    if (looping && nxt >= samples) nxt = loop_at;
                    nxt = std::min<long long>(nxt, (long long)samples - 1);
                    float a = sample_at(c, idx), b = sample_at(c, nxt);
                    v = (double)a + (double)(b - a) * frac;
                } else {
                    v = sample_at(c, idx);
                }
                if (!valid) v = 0.0;
                out[2 * k] += v * gains[c].first;
                out[2 * k + 1] += v * gains[c].second;
            }
        }
        double end = position + step * count;
        if (wrap) {
            while (end >= samples) {
                end -= span;
                loops++;
            }
        } else if (end >= samples) {
            done = true;
        }
        position = end;
    }
};

const float* duty_table() {
    static float t[8][8];
    static bool made = false;
    if (!made) {
        float hi = (float)(0x7FFF / 32768.0), lo = -hi;
        for (int d = 0; d < 8; d++)
            for (int i = 0; i < 8; i++) t[d][i] = d == 7 ? lo : (i >= 7 - d ? hi : lo);
        made = true;
    }
    return &t[0][0];
}

const std::vector<float>& noise_table() {
    static std::vector<float> out;
    if (out.empty()) {
        int x = 0x7FFF;
        out.resize(32767);
        float hi = (float)(0x7FFF / 32768.0);
        for (int i = 0; i < 32767; i++) {
            if (x & 1) {
                x = (x >> 1) ^ 0x6000;
                out[i] = -hi;
            } else {
                x >>= 1;
                out[i] = hi;
            }
        }
    }
    return out;
}

class NdsRenderer : public Renderer {
public:
    NdsRenderer(const NdsSong& song, const Options& options) : options_(options) {
        hq = options.hq;
        rate = hq ? 48000 : NATIVE_RATE;
        if (song.source == K_STRM) stream_ = std::make_unique<StreamPlayer>(song, rate);
        else seq_ = std::make_unique<SeqPlayer>(song, rate);
    }

    bool next(std::vector<float>& out) override {
        out.clear();
        if (done_ || elapsed_ >= options_.max_seconds) return false;
        std::vector<double> block;
        frame(block);
        size_t n = block.size() / 2;
        double seconds = (double)n / rate;
        int loop_count = stream_ ? stream_->loops : seq_->loop_count();
        if (fading_) {
            double last_t = 0;
            for (size_t i = 0; i < n; i++) {
                double t = elapsed_ - fade_at_ + (double)i / rate;
                double g = std::min(1.0, std::max(0.0, 1.0 - t / options_.fade_seconds));
                block[2 * i] *= g;
                block[2 * i + 1] *= g;
                last_t = t;
            }
            if (last_t >= options_.fade_seconds) done_ = true;
        }
        out.resize(block.size());
        double peak = 0;
        for (size_t i = 0; i < block.size(); i++) {
            out[i] = (float)block[i];
            peak = std::max(peak, std::fabs(block[i]));
        }
        if (done_) return true;
        elapsed_ += seconds;
        if (stream_ ? stream_->done : seq_->finished()) {
            done_ = true;
            return true;
        }
        if (options_.loops && !fading_ && (loop_count >= options_.loops || elapsed_ >= 300.0)) {
            fading_ = true;
            fade_at_ = elapsed_;
            if (!options_.fade) {
                ramp_out(out, rate);
                done_ = true;
            }
        }
        // a track turned off still counts as sound: the song is not over while it plays
        quiet_ = peak >= 0.0005 || muted_heard_ ? 0.0 : quiet_ + seconds;
        muted_heard_ = false;
        if (quiet_ >= 10.0 && elapsed_ > 1.0) done_ = true;
        return true;
    }

private:
    Options options_;
    std::unique_ptr<SeqPlayer> seq_;
    std::unique_ptr<StreamPlayer> stream_;
    double phase_ = 0.0;
    long long ticks_ = 0, done_samples_ = 0;
    bool fading_ = false, done_ = false, muted_heard_ = false;
    double fade_at_ = 0, elapsed_ = 0, quiet_ = 0;

    void frame(std::vector<double>& out) {
        double per_tick = rate * TICK;
        if (stream_) {
            int count = (int)(phase_ + per_tick * TICKS_PER_FRAME);
            phase_ += per_tick * TICKS_PER_FRAME - count;
            stream_->render(count, hq, out);
            return;
        }
        SeqPlayer& engine = *seq_;
        engine.speed = tempo;
        u32 muted = mute;
        int offset = 0;
        std::vector<std::shared_ptr<Voice>> voices;
        std::set<Voice*> seen;
        for (int k = 0; k < TICKS_PER_FRAME; k++) {
            ticks_++;
            int count = (int)((long long)(ticks_ * per_tick) + 1 - done_samples_);
            done_samples_ += count;
            for (auto& c : engine.channels)
                if (c.state > CS_NONE) {
                    std::shared_ptr<Voice> v = c.voice;
                    if (muted && c.track >= 0 && c.track < 32 && (muted >> c.track & 1)) {
                        double l = c.gain_l, r = c.gain_r;
                        if (l || r) muted_heard_ = true;
                        c.gain_l = c.gain_r = 0;
                        c.advance(offset, count);
                        c.gain_l = l, c.gain_r = r;
                    } else {
                        c.advance(offset, count);
                    }
                    if (v && !v->segments.empty() && seen.insert(v.get()).second) voices.push_back(v);
                }
            offset += count;
            engine.tick();
        }
        out.assign((size_t)offset * 2, 0.0);
        for (auto& v : voices) {
            mix(*v, out);
            v->segments.clear();
        }
        for (auto& c : engine.channels)
            if (c.voice) c.voice->segments.clear();
    }

    void mix(const Voice& voice, std::vector<double>& out) {
        const auto& seg = voice.segments;
        if (seg.empty()) return;
        const Wave& w = *voice.wave;
        size_t k = (size_t)seg[0].offset;
        const float* duty = duty_table() + 8 * voice.duty;
        for (const Segment& s : seg) {
            for (int j = 0; j < s.count; j++, k++) {
                double pos = s.pos + s.step * (double)j;
                bool valid = pos >= 0;
                pos = std::max(pos, 0.0);
                double sample;
                if (w.kind == 0) {
                    if (w.repeat) {
                        if (pos >= w.total) {
                            double r = std::fmod(pos - w.loop_start, (double)w.length);
                            if (r != 0 && r < 0) r += w.length;
                            pos = w.loop_start + r;
                        }
                    } else {
                        valid = valid && pos < w.total;
                    }
                    long long idx = std::min<long long>((long long)pos, (long long)w.samples.size() - 1);
                    if (hq) {
                        long long nxt = idx + 1;
                        if (w.repeat && nxt >= w.total) nxt = w.loop_start;
                        nxt = std::min<long long>(nxt, (long long)w.samples.size() - 1);
                        float a = w.samples[idx];
                        sample = (double)a + (double)(w.samples[nxt] - a) * (pos - (double)idx);
                    } else {
                        sample = w.samples[idx];
                    }
                } else if (w.kind == 1) {
                    sample = duty[(long long)pos & 7];
                } else {
                    sample = noise_table()[(size_t)((long long)pos % 32767)];
                }
                if (!valid) sample = 0.0;
                if (2 * k + 1 < out.size()) {
                    out[2 * k] += sample * s.gain_l;
                    out[2 * k + 1] += sample * s.gain_r;
                }
            }
        }
    }
};

std::unique_ptr<Renderer> NdsSet::render(const Song& song, const Options& options) {
    return std::make_unique<NdsRenderer>(static_cast<const NdsSong&>(song), options);
}

}  // namespace

bool is_nds(const std::string& path, const Bytes& head) {
    if (head.size() >= 4 && !memcmp(head.data(), "SDAT", 4)) return true;
    std::string ext = path_ext(path);
    return ext == ".nds" || ext == ".srl" || (head.size() >= 0x160 && head[0x15C] == 0x56 && head[0x15D] == 0xCF);
}

std::unique_ptr<SoundSet> open_nds(const std::string& path) { return std::make_unique<NdsSet>(path); }

}  // namespace nds
