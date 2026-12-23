// Nintendo GameCube: JAudio, the sound system of Nintendo's first GameCube games (The Legend of
// Zelda: The Wind Waker; Super Mario Sunshine, Luigi's Mansion and others use the same build).
// gamecube.py in C++.
//
// The disc: a GameCube image (.iso, .gcm; NKit images too, whose file table is rewritten to the
// packed places) is read through its own file table. The sound is in its audio folder:
// - the init file (JaiInit.aaf): every instrument bank (IBNK) and wave system (WSYS), and which
//   wave system each bank uses;
// - the sequences (an RARC archive of .bms files);
// - the wave archives (.aw, AFC ADPCM) the wave systems name;
// - the streams (.afc: stereo AFC ADPCM, the title and cutscene music).
//
// How a sequence plays: a port of the game's own sound engine as the zeldaret/tww decompilation has
// it (JSystem/JAudio): the sequence parser and its tracks (a tree of up to 16 children each, with
// registers, ports, interrupts, timed parameters and vibrato), the instruments (key and velocity
// regions, effects) and drum sets, the channels with their oscillators (envelopes, vibrato,
// tremolo) and the pan and volume rules, at the engine's own timing: 7 updates in every 560-sample
// DSP frame at 32028.5 Hz, the tracks advancing by tempo x timebase. The DSP's 4-tap resampler
// (its coefficient table) reads the samples. Each note goes out on the six mixer lines of its track
// (left, right, and the effect sends scaled by the pan and the effect amount); the echo lines the init
// file sets up (delay, 8-tap filter, feedback) are run as Dolphin's HLE of the DSP code runs them.
// Not modelled: the notes' own filters (IIR/FIR), which Wind Waker's songs do not turn on.
#include <algorithm>
#include <cmath>
#include <map>
#include <mutex>

#include "../core/soundset.h"
#include "adpcm.h"
#include "gc_tables.h"

namespace gc {

namespace {

const double DAC_RATE = 32028.5;
const int RATE = 32000;
const int SUBFRAME = 80;                                // samples between engine updates (560 / 7)
const double UPDATES_PER_SECOND = DAC_RATE / SUBFRAME;
const int UPDATES_PER_BLOCK = 28;
const double CHANNEL_LEVEL = 0.5 * 16383.5;             // Driver::setMixerLevel(inputGainDown 0.5, ...)
const double DSP_LEVEL = 1.2;                           // ... outputGainUp
const size_t DSP_VOICES = 64;
const long long NO_LENGTH = 0xFFFFFFFFLL;

double sin_t(double x) {
    static double table[257];
    static bool made = false;
    if (!made) {
        for (int i = 0; i <= 256; i++) table[i] = std::sin((3.14159265358979323846 / 2) * i / 256.0);
        made = true;
    }
    int i = (int)(x * 256.0);
    return table[std::min(256, std::max(0, i))];
}

double floormod(double a, double b) {
    double m = std::fmod(a, b);
    if (m != 0 && ((b < 0) != (m < 0))) m += b;
    return m;
}

double clamp01(double x) { return x < 0.0 ? 0.0 : x > 1.0 ? 1.0 : x; }
int s16v(long long v) {
    v &= 0xFFFF;
    return int(v & 0x8000 ? v - 0x10000 : v);
}
int extend8(long long v) {
    v &= 0xFF;
    return int(v & 0x80 ? v - 0x100 : v);
}

// Big-endian reads of a piece of data, 0 past its end.
struct View {
    const u8* p = nullptr;
    size_t n = 0;
    u8 b8(size_t o) const { return o < n ? p[o] : 0; }
    u16 b16(size_t o) const { return o + 2 <= n ? be16(p + o) : 0; }
    u32 b32(size_t o) const { return o + 4 <= n ? be32(p + o) : 0; }
    double f32(size_t o) const {
        u32 v = b32(o);
        float f;
        memcpy(&f, &v, 4);
        return f;
    }
    std::string text(size_t o, size_t most) const {
        size_t e = o;
        while (e < n && e < o + most && p[e]) e++;
        return o < n ? latin1_to_utf8(p + o, e - o) : "";
    }
};

std::vector<s16> afc(const u8* data, size_t size, int frame_size, int stride = 0, int channel = 0) {
    if (!stride) stride = frame_size;
    long long frames = ((long long)size - channel * frame_size) / stride;
    std::vector<s16> out((size_t)std::max(0LL, frames) * 16, 0);
    if (frames > 0) afc_decode(data + channel * frame_size, (uint32_t)frames, frame_size, stride, out.data());
    return out;
}

// ------------------------------------------------------------------------- the disc

// A GameCube disc image, read through its file table (FST).
struct Disc {
    std::unique_ptr<MappedFile> file;
    std::string game_code, title;
    std::vector<std::string> order;                          // the file table's order
    std::map<std::string, std::pair<u32, u32>> files;        // path -> (offset, size)

    explicit Disc(const std::string& image) : file(std::make_unique<MappedFile>(image)) {
        View d{file->data(), file->size()};
        if (d.n < 0x440) throw Error("This GameCube disc image is too short.");
        game_code = d.text(0, 6);
        title = d.text(0x20, 0x40);
        u32 fst = d.b32(0x424), size = d.b32(0x428);
        if ((u64)fst + size > d.n) throw Error("This GameCube disc image has no file table where its header says.");
        View t{d.p + fst, size};
        u32 n = t.b32(8);
        size_t strs = 12 * (size_t)n;
        std::vector<std::string> path{""};
        std::vector<u32> ends{n};
        for (u32 i = 1; i < n; i++) {
            u32 fl = t.b32(12 * i), a = t.b32(12 * i + 4), b = t.b32(12 * i + 8);
            while (ends.size() > 1 && i >= ends.back()) {
                ends.pop_back();
                path.pop_back();
            }
            std::string name = t.text(strs + (fl & 0xFFFFFF), 0x400);
            if (fl >> 24) {
                path.push_back(path.back() + name + "/");
                ends.push_back(b);
            } else {
                std::string full = path.back() + name;
                if (!files.count(full)) order.push_back(full);
                files[full] = {a, b};
            }
        }
    }

    std::string find(const std::string& suffix) const {
        std::string s = lower(suffix);
        for (auto& p : order)
            if (ends_with(lower(p), s)) return p;
        return "";
    }

    // The file's bytes from `start` (`size` of them; -1: to its end), as far as the disc goes.
    View view(const std::string& path, u64 start = 0, long long size = -1) const {
        auto it = files.find(path);
        if (it == files.end()) return {};
        u64 a = it->second.first + start;
        u64 n = size < 0 ? (it->second.second > start ? it->second.second - start : 0) : (u64)size;
        if (a >= file->size()) return {};
        n = std::min<u64>(n, file->size() - a);
        return {file->data() + a, (size_t)n};
    }
    Bytes read(const std::string& path, u64 start = 0, long long size = -1) const {
        View v = view(path, start, size);
        return Bytes(v.p, v.p + v.n);
    }
};

// ------------------------------------------------------------------------- the sound data

using Table = std::shared_ptr<const std::vector<int>>;

Table table_of(const int* a, size_t n) { return std::make_shared<const std::vector<int>>(a, a + n); }
const Table& REL() {
    static Table t = table_of(REL_TABLE, 6);
    return t;
}
const Table& VIB() {
    static Table t = table_of(VIB_TABLE, 18);
    return t;
}
const Table& TRE() {
    static Table t = table_of(TRE_TABLE, 18);
    return t;
}
const Table& FORCE_STOP() {
    static const int a[6] = {0, 15, 0, 15, 0, 0};
    static Table t = table_of(a, 6);
    return t;
}

// Osc_: what an oscillator moves (0 volume, 1 pitch, 2 pan, 3 fx, 4 dolby), its rate, its tables
// (attack, release) and its width and vertex.
struct OscDef {
    int target = 0;
    double rate = 1.0;
    Table table, rel_table;
    double width = 1.0, vertex = 0.0;
};
using Osc = std::shared_ptr<OscDef>;

Osc envelope_def() { return std::make_shared<OscDef>(OscDef{0, 1.0, nullptr, REL(), 1.0, 0.0}); }
Osc adsr_def() { return std::make_shared<OscDef>(OscDef{0, 1.0, nullptr, nullptr, 1.0, 0.0}); }
Osc vibrato_def() { return std::make_shared<OscDef>(OscDef{1, 0.5, VIB(), VIB(), 0.0, 1.0}); }
Osc tremolo_def() { return std::make_shared<OscDef>(OscDef{0, 0.5, TRE(), TRE(), 0.0, 1.0}); }
Osc copy(const Osc& o) { return std::make_shared<OscDef>(*o); }

// An oscillator table: triples of s16 up to and including one whose mode is above 10.
Table osc_table(const View& b, size_t at) {
    std::vector<int> out;
    while (at + 6 <= b.n && out.size() < 3 * 256) {
        int mode = s16v(b.b16(at)), time = s16v(b.b16(at + 2)), value = s16v(b.b16(at + 4));
        out.push_back(mode);
        out.push_back(time);
        out.push_back(value);
        at += 6;
        if (mode > 10) break;
    }
    return std::make_shared<const std::vector<int>>(std::move(out));
}

// TInstRand (kept at its base, so that a song renders the same every time) and TInstSense.
struct Effect {
    bool sense = false;
    int target = 0, trigger = 0, centre = 0;
    double base = 0, width = 0, low = 0, high = 0;
    double get_y(int key, int vel) const {
        if (!sense) return base;
        int r6 = trigger == 1 ? vel : trigger == 2 ? key : 0;
        if (centre == 0x7F || centre == 0) return low + r6 * (high - low) / 127.0;
        if (r6 < centre) return low + (1.0 - low) * ((double)r6 / centre);
        return (high - 1.0) * ((double)(r6 - centre) / (0x7F - centre)) + 1.0;
    }
};

struct InstParam {
    int wave = 0;
    std::vector<Osc> oscs;
    double volume = 1.0, pitch = 1.0, eff_vol = 1.0, eff_pitch = 1.0;
    double pan = 0.5, fx = 0.0, dolby = 0.0;
    double pan_eff = 0.5, fx_eff = 0.0, dolby_eff = 0.0;
    int drum = 0, release = 0;
};

void apply_effects(const std::vector<Effect>& effects, int key, int vel, InstParam& p) {
    for (auto& e : effects) {
        double y = e.get_y(key, vel);
        switch (e.target) {
        case 0: p.eff_vol *= y; break;
        case 1: p.eff_pitch *= y; break;
        case 2: p.pan_eff += y - 0.5; break;
        case 3: p.fx_eff += y; break;
        case 4: p.dolby_eff += y; break;
        }
    }
}

struct Region {
    int base_vel, wave;
    double vol, pitch;
};

struct Instrument {
    virtual ~Instrument() = default;
    virtual bool get_param(int key, int vel, InstParam& p) const = 0;
};

struct Inst : Instrument {
    double volume = 1, pitch = 1;
    std::vector<Osc> oscs;
    std::vector<Effect> effects;
    std::vector<std::pair<int, std::vector<Region>>> keymaps;
    bool get_param(int key, int vel, InstParam& p) const override {
        p = InstParam();
        p.oscs = oscs;
        p.volume *= volume;
        p.pitch *= pitch;
        apply_effects(effects, key, vel, p);
        for (auto& km : keymaps) {
            if (key <= km.first) {
                for (auto& r : km.second)
                    if (vel <= r.base_vel) {
                        p.volume *= r.vol;
                        p.pitch *= r.pitch;
                        p.wave = r.wave;
                        return true;
                    }
                return false;
            }
        }
        return false;
    }
};

struct Perc {
    double volume, pitch, pan;
    int release;
    std::vector<Effect> effects;
    std::vector<Region> regions;
};

struct DrumSet : Instrument {
    std::map<int, Perc> percs;
    bool get_param(int key, int vel, InstParam& p) const override {
        auto it = percs.find(key);
        if (it == percs.end()) return false;
        const Perc& perc = it->second;
        p = InstParam();
        p.drum = 1;
        p.volume *= perc.volume;
        p.pitch *= perc.pitch;
        p.pan = perc.pan;
        p.release = perc.release;
        p.oscs = {std::make_shared<OscDef>(OscDef{0, 1.0, nullptr, nullptr, 1.0, 0.0})};
        apply_effects(perc.effects, key, vel, p);
        for (auto& r : perc.regions)
            if (vel <= r.base_vel) {
                p.volume *= r.vol;
                p.pitch *= r.pitch;
                p.wave = r.wave;
                return true;
            }
        return false;
    }
};

// An IBNK: 128 instruments and up to 12 drum sets (instruments 0xE4 + n).
struct Bank {
    u32 virtual_no = 0;
    u32 ws = 0;
    std::map<int, std::unique_ptr<Instrument>> insts;

    Bank(const View& b, u32 ws_) : ws(ws_) {
        virtual_no = b.b32(8);
        std::map<size_t, Osc> oscs;
        auto ptr = [&](size_t at) -> long long {
            u32 v = b.b32(at);
            return v && v < b.n ? (long long)v : -1;
        };
        auto osc = [&](size_t at) {
            auto it = oscs.find(at);
            if (it != oscs.end()) return it->second;
            long long t = ptr(at + 8), r = ptr(at + 12);
            auto o = std::make_shared<OscDef>(OscDef{b.b8(at), b.f32(at + 4), t >= 0 ? osc_table(b, t) : nullptr,
                                                     r >= 0 ? osc_table(b, r) : nullptr, b.f32(at + 16), b.f32(at + 20)});
            oscs[at] = o;
            return o;
        };
        auto vmap = [&](size_t at) { return Region{b.b8(at), int(b.b32(at + 4) & 0xFFFF), b.f32(at + 8), b.f32(at + 12)}; };
        auto rand = [&](size_t at) {
            Effect e;
            e.target = b.b8(at);
            e.base = b.f32(at + 4);
            e.width = b.f32(at + 8);
            return e;
        };
        for (int i = 0; i < 0x80; i++) {
            long long at = ptr(0x24 + 4 * i);
            if (at < 0) continue;
            auto inst = std::make_unique<Inst>();
            for (long long o : {ptr(at + 0x10), ptr(at + 0x14)})
                if (o > 0) inst->oscs.push_back(osc(o));
            for (long long o : {ptr(at + 0x18), ptr(at + 0x1C)})
                if (o > 0) inst->effects.push_back(rand(o));
            for (long long o : {ptr(at + 0x20), ptr(at + 0x24)})
                if (o > 0) {
                    Effect e;
                    e.sense = true;
                    e.target = b.b8(o);
                    e.trigger = b.b8(o + 1);
                    e.centre = b.b8(o + 2);
                    e.low = b.f32(o + 4);
                    e.high = b.f32(o + 8);
                    inst->effects.push_back(e);
                }
            u32 maps = std::min<u32>(b.b32(at + 0x28), 0x80);
            for (u32 k = 0; k < maps; k++) {
                long long km = ptr(at + 0x2C + 4 * k);
                if (km < 0) continue;
                std::vector<Region> regions;
                u32 count = std::min<u32>(b.b32(km + 4), 0x80);
                for (u32 j = 0; j < count; j++) {
                    long long v = ptr(km + 8 + 4 * j);
                    if (v > 0) regions.push_back(vmap(v));
                }
                inst->keymaps.push_back({b.b8(km), std::move(regions)});
            }
            inst->volume = b.f32(at + 8);
            inst->pitch = b.f32(at + 12);
            insts[i] = std::move(inst);
        }
        for (int i = 0; i < 12; i++) {
            long long at = ptr(0x3B4 + 4 * i);
            if (at < 0) continue;
            bool per2 = at + 4 <= (long long)b.n && !memcmp(b.p + at, "PER2", 4);
            auto set = std::make_unique<DrumSet>();
            for (int k = 0; k < 0x80; k++) {
                long long pm = ptr(at + 0x88 + 4 * k);
                if (pm < 0) continue;
                Perc perc;
                for (long long o : {ptr(pm + 8), ptr(pm + 12)})
                    if (o > 0) perc.effects.push_back(rand(o));
                u32 count = std::min<u32>(b.b32(pm + 0x10), 0x80);
                for (u32 j = 0; j < count; j++) {
                    long long v = ptr(pm + 0x14 + 4 * j);
                    if (v > 0) perc.regions.push_back(vmap(v));
                }
                perc.pan = per2 ? (s8)b.b8(at + 0x288 + k) / 127.0 : 0.5;
                perc.release = per2 ? b.b16(at + 0x308 + 2 * k) : 0;
                perc.volume = b.f32(pm);
                perc.pitch = b.f32(pm + 4);
                set->percs[k] = std::move(perc);
            }
            insts[0xE4 + i] = std::move(set);
        }
    }
};

struct Wave {
    std::vector<float> pcm;
    double rate = 0;
    int root = 0;
    bool loop = false;
    long long loop_start = 0, loop_end = 0;
};

struct JAudio;

// A WSYS: its wave archives (.aw files) and every wave in them, by the number instruments use.
struct WaveSystem {
    struct Info {
        std::string name;
        int fmt, root;
        double rate;
        u32 offset, size, loop, loop_start, loop_end, count;
    };
    JAudio* jaudio;
    u32 id;
    std::map<int, Info> waves;
    std::map<int, std::unique_ptr<Wave>> decoded;
    std::mutex lock;

    WaveSystem(const View& b, JAudio* j) : jaudio(j) {
        id = b.b32(8);
        u32 winf = b.b32(0x10), wbct = b.b32(0x14);
        u32 count = std::min<u32>(b.b32(winf + 4), 0x1000), scenes = b.b32(wbct + 8);
        for (u32 a = 0; a < count; a++) {
            u32 rec = b.b32(winf + 8 + 4 * a);
            std::string name = b.text(rec, 0x74);
            std::vector<int> numbers;
            if (a < scenes) {
                u32 scene = b.b32(wbct + 12 + 4 * a);
                u32 cdf = b.b32(scene + 12);
                u32 n = std::min<u32>(b.b32(cdf + 4), 0x10000);
                for (u32 i = 0; i < n; i++) numbers.push_back(b.b16(b.b32(cdf + 8 + 4 * i) + 2));
            }
            for (size_t i = 0; i < numbers.size(); i++) {
                u32 e = b.b32(rec + 0x74 + 4 * i);
                waves[numbers[i]] = Info{name,           b.b8(e + 1),      b.b8(e + 2),      b.f32(e + 4),
                                         b.b32(e + 8),   b.b32(e + 0x0C),  b.b32(e + 0x10), b.b32(e + 0x14),
                                         b.b32(e + 0x18), b.b32(e + 0x1C)};
            }
        }
    }

    const Wave* wave(int number);
};

// The audio folder of a GameCube disc.
struct JAudio {
    std::shared_ptr<Disc> disc;
    std::string root;
    std::vector<std::unique_ptr<WaveSystem>> systems;
    std::vector<std::unique_ptr<Bank>> banks;
    std::map<u32, int> virtual_banks;
    std::map<std::string, std::string> archives;
    std::mutex archives_lock;
    std::vector<std::pair<std::string, Bytes>> sequences;
    std::vector<std::string> streams;
    // The effect (echo) lines the DSP runs, from the init file's effect scene 0 (JAIFx::init).
    struct FxLine {
        int mode = 0, frames = 0;
        u16 dest[2] = {0, 0};
        double vol[2] = {0, 0};
        double coef[8] = {};
    };
    FxLine fx[4];
    // The sound effects (JAISoundTable categories 0-15, JAISeMgr): how many in each category, their
    // volume and pitch, and the first track slot of each category in the effect program.
    struct SeInfo {
        double volume = 1.0, pitch = 1.0;
    };
    std::vector<std::vector<SeInfo>> se;
    std::vector<int> se_slot;
    std::string se_program;  // the effect program: the sequence the game starts as 0x80000800
    int se_program_file = -1;

    explicit JAudio(std::shared_ptr<Disc> d) : disc(std::move(d)) {
        std::string init = disc->find("jaiinit.aaf");
        if (init.empty()) throw Error("This GameCube disc has no JAudio init file (JaiInit.aaf).");
        root = init.substr(0, init.rfind('/') + 1);
        Bytes aaf_bytes = disc->read(init);
        View aaf{aaf_bytes.data(), aaf_bytes.size()};
        struct Entry {
            u32 offset, size, extra;
        };
        std::vector<Entry> bank_list, system_list;
        Entry fx_entry{0, 0, 0}, table_entry{0, 0, 0}, scene_entry{0, 0, 0};
        size_t at = 0;
        while (at + 4 <= aaf.n) {
            u32 kind = aaf.b32(at);
            at += 4;
            if (kind == 0) break;
            if (kind == 2 || kind == 3) {
                auto& lst = kind == 2 ? bank_list : system_list;
                while (at + 4 <= aaf.n && aaf.b32(at)) {
                    lst.push_back({aaf.b32(at), aaf.b32(at + 4), aaf.b32(at + 8)});
                    at += 12;
                }
                at += 4;
            } else {
                if (kind == 7 && at + 12 <= aaf.n) fx_entry = {aaf.b32(at), aaf.b32(at + 4), 0};
                if (kind == 6 && at + 12 <= aaf.n) scene_entry = {aaf.b32(at), aaf.b32(at + 4), 0};
                if (kind == 1 && at + 12 <= aaf.n) table_entry = {aaf.b32(at), aaf.b32(at + 4), 0};
                at += 12;
            }
        }
        auto slice = [&](u32 o, u32 s) {
            if (o > aaf.n) return View{};
            return View{aaf.p + o, std::min<size_t>(s, aaf.n - o)};
        };
        for (auto& e : system_list) systems.push_back(std::make_unique<WaveSystem>(slice(e.offset, e.size), this));
        for (auto& e : bank_list) banks.push_back(std::make_unique<Bank>(slice(e.offset, e.size), e.extra));
        for (size_t i = 0; i < banks.size(); i++)
            if (banks[i]->virtual_no != 0xFFFF && !virtual_banks.count(banks[i]->virtual_no))
                virtual_banks[banks[i]->virtual_no] = (int)i;
        if (fx_entry.size >= 0x18) read_fx(slice(fx_entry.offset, fx_entry.size));
        if (table_entry.size >= 0x50 && scene_entry.size >= 8)
            read_effects(slice(table_entry.offset, table_entry.size), slice(scene_entry.offset, scene_entry.size));
        read_sequences();
        std::string stream_folder = lower(root) + "stream/";
        for (auto& p : disc->order)
            if (starts_with(lower(p), stream_folder) && ends_with(lower(p), ".afc")) streams.push_back(p);
        std::sort(streams.begin(), streams.end());
    }

    void read_effects(View t, View scenes) {
        // the effect scene 0: two bytes a category, the first its number of track slots
        u32 count = scenes.b32(0);
        if (count == 0) return;
        u32 scene = scenes.b32(4);
        int fmt_se = t.b8(0);
        // sequence 0 of the table (category 16): its file in the sequence archive
        if (t.b16(6 + 4 * 16) > 0) {
            size_t e = 0x50 + 16 * (size_t)t.b16(8 + 4 * 16);
            if (e + 16 <= t.n) se_program_file = (t.b8(1) & 1) ? t.b16(e + 6) : 0;
        }
        int slot = 0;
        for (int c = 0; c < 16; c++) {
            u32 n = t.b16(6 + 4 * c), start = t.b16(8 + 4 * c);
            int slots = scene + 2 * c < scenes.n ? scenes.b8(scene + 2 * c) : 0;
            if (n == 0 || slots == 0) break;
            std::vector<SeInfo> list(std::min<u32>(n, 0x400));
            for (u32 i = 0; i < list.size(); i++) {
                size_t e = 0x50 + 16 * (size_t)(start + i);
                if (e + 16 > t.n) break;
                if (fmt_se & 2) list[i].pitch = t.f32(e + 8);
                if (fmt_se & 4) list[i].volume = t.b8(e + 12) / 127.0;
            }
            se.push_back(std::move(list));
            se_slot.push_back(slot);
            slot += slots;
        }
    }

    void read_fx(View b) {
        static const u16 SEND_TABLE[12] = {0x0D00, 0x0D60, 0x0DC0, 0x0E20, 0x0E80, 0x0EE0,
                                           0x0CA0, 0x0F40, 0x0FA0, 0x0B00, 0x09A0, 0x0000};
        if (b.b32(0) == 0) return;
        u32 scene = b.b32(0x14);
        for (int i = 0; i < 4; i++) {
            u32 c = scene + 0x20 * i;
            if (b.b32(4 + 4 * i) == 0 || c + 0x20 > b.n) continue;  // no buffer: the line is off
            FxLine& f = fx[i];
            f.mode = b.b8(c);
            f.dest[0] = SEND_TABLE[std::min<u32>(b.b16(c + 2), 11)];
            f.vol[0] = (s16)b.b16(c + 4) / 32768.0;
            f.dest[1] = SEND_TABLE[std::min<u32>(b.b16(c + 6), 11)];
            f.vol[1] = (s16)b.b16(c + 8) / 32768.0;
            f.frames = (int)std::min<u32>(b.b32(c + 12), 4096);
            for (int k = 0; k < 8; k++) f.coef[k] = (s16)b.b16(c + 16 + 2 * k) / 32768.0;
            if (f.frames <= 0) f.mode = 0;
        }
    }

    Bytes wave_archive(const std::string& name, u32 offset, u32 size) {
        std::string path;
        {
            std::lock_guard<std::mutex> g(archives_lock);
            auto it = archives.find(name);
            if (it == archives.end()) {
                path = disc->find("/" + lower(name));
                if (path.empty()) path = disc->find(lower(name));
                archives[name] = path;
            } else {
                path = it->second;
            }
        }
        if (path.empty()) return {};
        return disc->read(path, offset, size);
    }

    void read_sequences() {
        std::string arc;
        std::string r0 = lower(root);
        for (auto& p : disc->order) {
            std::string l = lower(p);
            if (starts_with(l, r0) && ends_with(l, ".arc") && l.find("seq") != std::string::npos) {
                arc = p;
                break;
            }
        }
        if (arc.empty()) return;
        Bytes rb = disc->read(arc);
        View r{rb.data(), rb.size()};
        if (r.n < 0x40 || memcmp(r.p, "RARC", 4)) return;
        u32 data = r.b32(0x0C) + 0x20;
        u32 nentries = r.b32(0x28), entry_off = r.b32(0x2C) + 0x20, str_off = r.b32(0x34) + 0x20;
        for (u32 e = 0; e < nentries; e++) {
            size_t at = entry_off + 20 * (size_t)e;
            u16 idx = r.b16(at), typ = r.b16(at + 4), noff = r.b16(at + 6);
            u32 doff = r.b32(at + 8), dsize = r.b32(at + 12);
            if (typ & 0x0100 && idx != 0xFFFF) {
                std::string name = r.text(str_off + noff, 0x200);
                if (idx == se_program_file) se_program = name;
                size_t a = std::min<size_t>(data + (size_t)doff, r.n), b = std::min<size_t>(a + dsize, r.n);
                sequences.push_back({name, Bytes(r.p + a, r.p + b)});
            }
        }
    }
};

const Wave* WaveSystem::wave(int number) {
    std::lock_guard<std::mutex> g(lock);
    auto have = decoded.find(number);
    if (have != decoded.end()) return have->second.get();
    std::unique_ptr<Wave> wave;
    auto it = waves.find(number);
    if (it != waves.end()) {
        const Info& info = it->second;
        Bytes raw = jaudio->wave_archive(info.name, info.offset, info.size);
        if (!raw.empty()) {
            std::vector<s16> pcm;
            if (info.fmt == 0 || info.fmt == 1) {
                pcm = afc(raw.data(), raw.size(), info.fmt == 0 ? 9 : 5);
            } else if (info.fmt == 2) {
                for (u8 c : raw) pcm.push_back(s16((s8)c * 256));
            } else {
                for (size_t i = 0; i + 1 < raw.size(); i += 2) pcm.push_back((s16)be16(&raw[i]));
            }
            if (info.count && info.count < pcm.size()) pcm.resize(info.count);
            wave = std::make_unique<Wave>();
            long long n = (long long)pcm.size();
            long long end = info.loop ? std::min<long long>(info.loop_end, n) : n;
            wave->pcm.resize(pcm.size());
            for (size_t i = 0; i < pcm.size(); i++) wave->pcm[i] = (float)pcm[i] / 32768.0f;
            wave->rate = info.rate;
            wave->root = info.root;
            wave->loop = info.loop != 0;
            wave->loop_start = std::min<long long>(info.loop_start, end);
            wave->loop_end = end;
        }
    }
    const Wave* out = wave.get();
    decoded[number] = std::move(wave);
    return out;
}

// ------------------------------------------------------------------------- the engine

struct Engine;
struct Track;

// TOscillator.
struct Oscillator {
    Osc osc;
    int state = 1, mode = 0, index = 0;
    double rate = 0.0, phase = 0.0, target = 0.0, change = 0.0;
    int direct = 0;
    double initial = 0.0;

    void init_start() {
        state = 2;
        direct = 0;
        if (!osc || !osc->table || osc->table->empty()) {
            phase = 0.0;
            return;
        }
        index = 0;
        rate = 0.0;
        target = 0.0;
        rate -= osc->rate;
    }

    double offset() {
        if (!osc) {
            phase = 1.0;
            return 1.0;
        }
        if (state == 0) return 1.0;
        if (state == 3) return osc->vertex + phase * osc->width;
        if (state == 1) state = 2;
        const std::vector<int>* table;
        if (state == 4) table = osc->rel_table.get();
        else if (state == 5) table = FORCE_STOP().get();
        else table = osc->table.get();
        if (!table && state != 6) {
            phase = 1.0;
            return 1.0;
        }
        rate -= state == 5 ? 1.0 : osc->rate;
        return calc(table);
    }

    bool force_stop() {
        if (state == 5) return false;
        index = 0;
        rate = 0.0;
        target = phase;
        state = 5;
        return true;
    }

    bool release() {
        if (state == 5) return false;
        if (osc->table != osc->rel_table) {
            index = 0;
            rate = 0.0;
            target = phase;
        }
        if (!osc->rel_table && direct == 0) direct = 0x10;
        if (direct) {
            state = 6;
            mode = (direct >> 14) & 3;
            double r = (direct & 0x3FFF) * ((DAC_RATE / 80.0) / 600.0);
            rate = std::max(1.0, r);
            initial = rate;
            target = 0.0;
            change = mode == 0 ? (target - phase) / rate : target - phase;
        } else {
            state = 4;
        }
        return true;
    }

    double calc(const std::vector<int>* table) {
        while (rate <= 0.0) {
            size_t idx = (size_t)index * 3;
            phase = target;
            if (state == 6) {
                state = 0;
                break;
            }
            if (!table || idx + 2 >= table->size()) {
                state = 0;
                break;
            }
            int m = (*table)[idx], time = (*table)[idx + 1], value = (*table)[idx + 2];
            if (m == 13) {
                index = value;
                continue;
            }
            if (m == 15) {
                state = 0;
                break;
            }
            if (m == 14) {
                state = 3;
                return osc->vertex + phase * osc->width;
            }
            mode = m;
            if (time == 0) {
                target = value / 32768.0;
                index++;
                continue;
            }
            rate = time * ((DAC_RATE / 80.0) / 600.0);
            initial = rate;
            target = value / 32768.0;
            change = mode == 0 ? (target - phase) / rate : target - phase;
            index++;
        }
        if (osc->width == 0.0) return osc->vertex;
        double now;
        if (initial == 0.0) {
            now = phase = target;
        } else {
            double ch = change;
            if (mode == 0 || ch == 0.0) {
                now = phase = target - change * rate;
            } else if (mode == 1 || mode == 2 || mode == 3) {
                const double* tab = mode == 3 ? REL_SAMPLE_CELL : mode == 1 ? REL_SQUARE : REL_SQ_ROOT;
                double fidx = ch < 0.0 ? 16.0 * (1.0 - rate / initial) : 16.0 * (rate / initial);
                int i = (int)fidx;
                double prop = fidx - i;
                if (i >= 16) {
                    i = 15;
                    prop = 1.0;
                }
                i = std::max(0, i);
                double v = std::fabs(ch * (prop * (tab[i + 1] - tab[i]) + tab[i]));
                now = change < 0.0 ? target + v : target - (change - v);
                phase = now;
            } else {
                now = phase = target - ch * rate;
            }
        }
        return now * osc->width + osc->vertex;
    }
};

const int CALC_SW[27][3] = {{0, 0, 0}, {0, 0, 1}, {0, 0, 1}, {0, 1, 0}, {0, 1, 1}, {0, 1, 2}, {0, 1, 0},
                            {0, 2, 1}, {0, 2, 2}, {1, 0, 0}, {1, 0, 1}, {1, 0, 2}, {1, 1, 0}, {1, 1, 1},
                            {1, 1, 2}, {1, 2, 0}, {1, 2, 1}, {1, 2, 2}, {1, 0, 0}, {2, 0, 1}, {2, 0, 2},
                            {2, 1, 0}, {2, 1, 1}, {2, 1, 2}, {2, 2, 0}, {2, 2, 1}, {2, 2, 2}};

// The DSP's sine table (the last 128 words of DSPRES_FILTER), for its own pan of auto-mixed notes.
const int DSP_SINE[128] = {0x0000, 0x0192, 0x0324, 0x04B6, 0x0647, 0x07D9, 0x096A, 0x0AFB, 0x0C8B, 0x0E1B, 0x0FAB, 0x1139, 0x12C7, 0x1455, 0x15E1, 0x176D, 0x18F8, 0x1A82, 0x1C0B, 0x1D93, 0x1F19, 0x209F, 0x2223, 0x23A6, 0x2527, 0x26A7, 0x2826, 0x29A3, 0x2B1F, 0x2C98, 0x2E10, 0x2F87, 0x30FB, 0x326E, 0x33DE, 0x354D, 0x36B9, 0x3824, 0x398C, 0x3AF2, 0x3C56, 0x3DB7, 0x3F17, 0x4073, 0x41CD, 0x4325, 0x447A, 0x45CC, 0x471C, 0x4869, 0x49B3, 0x4AFB, 0x4C3F, 0x4D81, 0x4EBF, 0x4FFB, 0x5133, 0x5268, 0x539A, 0x54C9, 0x55F5, 0x571D, 0x5842, 0x5964, 0x5A82, 0x5B9C, 0x5CB3, 0x5DC7, 0x5ED7, 0x5FE3, 0x60EB, 0x61F0, 0x62F1, 0x63EE, 0x64E8, 0x65DD, 0x66CF, 0x67BC, 0x68A6, 0x698B, 0x6A6D, 0x6B4A, 0x6C23, 0x6CF8, 0x6DC9, 0x6E96, 0x6F5E, 0x7022, 0x70E2, 0x719D, 0x7254, 0x7307, 0x73B5, 0x745F, 0x7504, 0x75A5, 0x7641, 0x76D8, 0x776B, 0x77FA, 0x7884, 0x7909, 0x7989, 0x7A05, 0x7A7C, 0x7AEE, 0x7B5C, 0x7BC5, 0x7C29, 0x7C88, 0x7CE3, 0x7D39, 0x7D89, 0x7DD5, 0x7E1D, 0x7E5F, 0x7E9C, 0x7ED5, 0x7F09, 0x7F37, 0x7F61, 0x7F86, 0x7FA6, 0x7FC1, 0x7FD8, 0x7FE9, 0x7FF5, 0x7FFD};

double calc_effect(const double* params, const double* power, int kind) {
    double v = 0.0;
    for (int part = 0; part < 3; part++) {
        int how = CALC_SW[kind][part];
        if (how == 1) v += params[part];
        else if (how == 2) v += params[part] * power[part];
    }
    return v;
}

double calc_pan(const double* params, const double* power, int kind) {
    double v = 0.0;
    for (int part = 0; part < 3; part++) {
        int how = CALC_SW[kind][part];
        if (how == 1) v += params[part] - 0.5;
        else if (how == 2) v += (params[part] - 0.5) * power[part];
    }
    return v + 0.5;
}

// TChannel: one note, with its oscillators, and the DSP voice that plays it.
struct Channel : std::enable_shared_from_this<Channel> {
    Engine* engine;
    std::shared_ptr<Track> mgr;
    Oscillator oscs[4];
    const Wave* wave = nullptr;
    int vel = 0, key = 0;
    double base = 1.0, inst_vol = 1.0, pitch = 1.0, volume = 1.0;
    double matrix[4][3] = {{1.0, 1.0, 1.0}, {0.5, 0.5, 0.5}, {0.0, 0.0, 0.0}, {0.0, 0.0, 0.0}};
    double mod_pitch = 1.0, mod_vol = 1.0;
    long long duration = -1, count = -1;
    double sweep_target = 0.0;
    long long sweep_time = 0;
    int calc[3] = {13, 13, 13};
    bool alive = true, done = false, playing = false, released = false;
    double dsp_pitch = 4096.0, vol_l = 0.0, vol_r = 0.0, cur_l = 0.0, cur_r = 0.0;
    int line_bus[6] = {0, 0, 0, 0, 0, 0}, line_cfg[6] = {0, 0, 0, 0, 0, 0};
    double line_vol[6] = {0, 0, 0, 0, 0, 0}, line_cur[6] = {0, 0, 0, 0, 0, 0};
    bool has_cur = false;
    double pos = 0.0;
    long long age = 0;

    Channel(Engine* e, std::shared_ptr<Track> m) : engine(e), mgr(std::move(m)) {}

    void set_osc_init(int i, const Osc& osc) {
        oscs[i].osc = osc;
        oscs[i].init_start();
    }
    double bank_osc_to_ofs(int i) { return oscs[i].osc ? oscs[i].offset() : 1.0; }
    void effect_osc(int i, double effect) {
        switch (oscs[i].osc->target) {
        case 1: mod_pitch *= effect; break;
        case 0: mod_vol *= effect; break;
        case 2: matrix[1][1] = clamp01(matrix[1][1] + effect - 0.5); break;
        case 3: matrix[2][1] = clamp01(matrix[2][1] + effect); break;
        case 4: matrix[3][1] = clamp01(matrix[3][1] + effect); break;
        }
    }
    void overwrite_osc(int i, const Osc& osc) {
        set_osc_init(i, osc);
        effect_osc(i, bank_osc_to_ofs(i));
    }
    void set_pan_power(double a, double b, double c) {
        double px = a + b + c;
        if (px == 0.0) px = 1.0;
        matrix[0][0] = a / px;
        matrix[0][1] = b / px;
        matrix[0][2] = c / px;
    }
    void set_key_sweep_target(int k, long long target) {
        int r = wave ? k + 0x3C - wave->root : k;
        r = std::min(0x7F, std::max(0, r));
        double val = C5BASE_PITCHTABLE[r] * base;
        if (target == 0) {
            pitch = val;
            sweep_time = 0;
            return;
        }
        sweep_target = val;
        sweep_time = target;
    }
    void play(long long d);
    void update_effector();
    void update();
    void release_note() {
        for (auto& o : oscs)
            if (o.osc) o.release();
        released = true;
        duration = count = -1;
    }
    void stop(int release = 0) {
        if (done) return;
        if (release) oscs[0].direct = release;
        release_note();
    }
    void finish();
};

using ChannelRef = std::shared_ptr<Channel>;

const int ARGS[64][2] = {
    {0, 0x0000}, {2, 0x0008}, {2, 0x0008}, {1, 0x0002}, {0, 0x0000}, {0, 0x0000}, {1, 0x0000}, {1, 0x0002},
    {0, 0x0000}, {1, 0x0001}, {0, 0x0000}, {2, 0x0000}, {2, 0x000C}, {1, 0x0000}, {1, 0x0000}, {1, 0x0003},
    {0, 0x0000}, {2, 0x000C}, {2, 0x000C}, {0, 0x0000}, {1, 0x0000}, {1, 0x0000}, {1, 0x0000}, {2, 0x0008},
    {5, 0x0155}, {1, 0x0000}, {1, 0x0000}, {1, 0x0000}, {1, 0x0001}, {2, 0x0004}, {1, 0x0000}, {2, 0x0008},
    {1, 0x0000}, {0, 0x0000}, {0, 0x0000}, {0, 0x0000}, {2, 0x0004}, {1, 0x0000}, {1, 0x0001}, {1, 0x0001},
    {0, 0x0000}, {0, 0x0000}, {1, 0x0002}, {5, 0x0000}, {4, 0x0055}, {1, 0x0002}, {1, 0x0002}, {3, 0x0000},
    {1, 0x0000}, {1, 0x0000}, {3, 0x0028}, {1, 0x0000}, {1, 0x0000}, {0, 0x0000}, {0, 0x0000}, {0, 0x0000},
    {0, 0x0000}, {0, 0x0000}, {1, 0x0001}, {0, 0x0000}, {0, 0x0000}, {1, 0x0001}, {1, 0x0001}, {0, 0x0000}};

double pitch_to_cent(double p, double sense) {
    double v = p * 4.0 * sense;
    long long whole = (long long)v;
    double frac = v - (double)whole;
    if (v < 0.0 && frac != 0.0) {
        frac += 1.0;
        whole -= 1;
    }
    if (frac >= 1.0) {
        frac -= 1.0;
        whole += 1;
    }
    long long idx = std::min(127LL, std::max(0LL, whole + 0x3C));
    return KEY_TABLE[std::min(63, (int)(frac * 64.0))] * C5BASE_PITCHTABLE[idx];
}

double pan_calc(double a, double b, double weight, int kind) {
    if (kind == 0) return a;
    if (kind == 1) return b;
    if (kind == 2) return a * (1.0 - weight) + b * weight;
    return 0.0;
}

// TTrack, with its TSeqCtrl, registers, ports, interrupts, notes and channel updater.
struct Track : std::enable_shared_from_this<Track> {
    Engine* engine;
    std::shared_ptr<const Bytes> data;
    Track* parent = nullptr;
    std::shared_ptr<Track> children[16];
    int part = -1;          // which of the root's children it is under (-1: the root itself)

    // TSeqCtrl
    long long pc = 0, wait = 0;
    long long loop_starts[8] = {0}, loop_timers[8] = {0};
    int depth = 0;
    long long saved_wait = 0, prev_pc = 0;
    bool has_prev = false;
    // TTrackPort, TIntrMgr, TNoteMgr
    int port_import[16] = {0}, port_export[16] = {0};
    long long port_value[16] = {0};
    int intr_enabled = 1, intr_request = 0, intr_mask = 0;
    long long intr_count = 0, intr_timer = 0, intr_interval = 0;
    long long intr_vectors[8];
    ChannelRef notes[8];
    long long base_time = 0;
    int connect = 0, last_note = 0, tie = 0;
    // TRegisterParam
    long long regs[0x40] = {0};
    long long address[4] = {0};
    double timed[18][4];
    int osc_route[2] = {0x0F, 0x0F};
    Osc osc_defs[2];
    std::vector<int> ads;
    int release = 0;
    long long tempo = 0x78, timebase = 0x30;
    double ticks = 0.0, accum = 0.0;
    int transpose = 0, mode = 0, pause_status = 10, volume_mode = 0, activity = 0, paused = 0, mute = 0;
    int time_relate = 1, child_tempo = 0;
    long long route = 0;
    u32 update_flags = 0;
    double vib_pitch = 1.0 / 18.0, vib_depth = 0.0, vib_counter = 0.0;
    int calc_types[3] = {0, 0, 0}, parent_calc[3] = {0, 0, 0}, calc_types_ch[3] = {0x0D, 0x0D, 0x0D};
    // The six mixer lines a note goes out on (TChannelMgr field_0x4e): the bus, and what scales it.
    int bus[6] = {0x150, 0x210, 0x352, 0x412, 0, 0};
    double u_vol = 1.0, u_pitch = 1.0, u_pan = 0.5, u_fx = 0.0, u_dolby = 0.0;
    long long back_jumps = 0, last_jump = 0;

    Track(Engine* e, std::shared_ptr<const Bytes> d) : engine(e), data(std::move(d)) {
        for (auto& v : intr_vectors) v = -1;
        regs[6] = 0xF0;
        regs[7] = 12;
        regs[13] = 0x40;
        regs[8] = 0;
        regs[9] = 1;
        regs[10] = 1;
        regs[11] = 0x7FFF;
        regs[12] = 0x4000;
        for (auto& p : timed) p[0] = 1.0, p[1] = 1.0, p[2] = 0.0, p[3] = 0.0;
        for (int i : {1, 3, 16, 17, 2, 4, 13, 14, 15, 5}) {
            double v = (i == 3 || i == 16) ? 0.5 : 0.0;
            timed[i][0] = timed[i][1] = v;
        }
        osc_defs[0] = envelope_def();
        osc_defs[1] = envelope_def();
        ads.assign(ADS_TABLE, ADS_TABLE + 12);
        update_tempo();
    }

    // --- seq data
    int byte() {
        const Bytes& d = *data;
        int v = pc >= 0 && pc < (long long)d.size() ? d[pc] : 0xFF;
        pc++;
        return v;
    }
    int read16() {
        int a = byte();
        return a << 8 | byte();
    }
    int read24() {
        int a = byte();
        int b = byte();
        return a << 16 | b << 8 | byte();
    }
    long long get(long long at, int n) const {
        long long v = 0;
        const Bytes& d = *data;
        for (int i = 0; i < n; i++) v = v << 8 | (at + i >= 0 && at + i < (long long)d.size() ? d[at + i] : 0);
        return v;
    }

    // --- tree
    void inherit() {
        Track* p = parent;
        tempo = p->tempo;
        child_tempo = 0;
        ticks = p->ticks;
        timebase = p->timebase;
        time_relate = p->time_relate;
        paused = p->paused;
        pause_status = p->pause_status;
        volume_mode = p->volume_mode;
        mute = p->mute;
        if (mode & 2) return;
        regs[6] = p->regs[6];
        regs[7] = p->regs[7];
        regs[13] = p->regs[13];
        for (int i = 8; i < 13; i++) regs[i] = p->regs[i];
        for (int i = 0; i < 3; i++) {
            calc_types[i] = p->calc_types[i];
            parent_calc[i] = p->parent_calc[i];
            calc_types_ch[i] = p->calc_types_ch[i];
        }
    }
    std::shared_ptr<Track> open_child(int no, int m) {
        if (children[no]) children[no]->close();
        auto t = std::make_shared<Track>(engine, data);
        t->parent = this;
        t->mode = m;
        t->part = parent ? part : no;
        t->route = ((route & 0xF0000000LL) + 0x10000000LL) | (((route << 4) | no) & 0x0FFFFFFFLL);
        children[no] = t;
        t->inherit();
        return t;
    }
    void start(long long at) {
        pc = at;
        activity = 1;
        update_track(0xFFFFFFFF);
    }
    void close() {
        if (activity == 0) return;
        for (int i = 0; i < 8; i++) note_off(i, parent ? 0 : 10);
        for (auto& n : notes) n.reset();
        activity = 0;
        for (auto& c : children)
            if (c) {
                auto keep = c;
                keep->close();
                c.reset();
            }
    }
    int transposition() const { return (parent ? parent->transposition() : 0) + transpose; }

    // --- timing
    void update_tempo() {
        if (!parent) {
            ticks = (double)(timebase * tempo) / DAC_RATE * (4.0 / 3.0) * SUBFRAME / 80.0;
        } else {
            ticks = parent->ticks;
            timebase = parent->timebase;
        }
        for (auto& c : children)
            if (c && c->activity) c->update_tempo();
    }
    long long seq_to_dsp_time(long long t, long long gate) const {
        double f = (double)(t * gate) / 100.0;
        if (time_relate) {
            if (ticks == 0.0) return 0;
            f /= ticks;
        } else {
            if (timebase == 0) return 0;
            f = 120.0 * f / (double)timebase;
        }
        return (long long)f;
    }
    void set_tempo(long long t) {
        tempo = t;
        if (!parent) update_tempo();
        else child_tempo = 1;
    }
    void set_timebase(long long tb) {
        timebase = tb;
        if (!parent) update_tempo();
    }

    int main_proc();

    void update_timed() {
        for (int i = 0; i < 18; i++) {
            double* p = timed[i];
            if (p[3] > 0.0) {
                p[0] += p[2];
                p[3] -= 1.0;
                if (i <= 5 || i >= 11) update_flags |= 1u << i;
                else update_osc_param(i, p[0]);
            }
        }
        update_flags |= 2;
    }
    void update_osc_param(int i, double v) {
        OscDef& o = *osc_defs[i < 9 ? 0 : 1];
        int k = (i - 6) % 3;
        if (k == 0) o.width = v;
        else if (k == 1) o.rate = v;
        else o.vertex = v;
    }
    double vibrate() const {
        if (vib_depth == 0.0) return 1.0;
        double v = vib_counter;
        bool neg = false;
        if (v < 2.0) {
            if (!(v < 1.0)) v = 2.0 - v;
        } else {
            neg = true;
            v = v < 3.0 ? v - 2.0 : 4.0 - v;
        }
        double s = sin_t(v);
        return pitch_to_cent((neg ? -s : s) * vib_depth, 12.0);
    }
    void update_seq(u32 flags, bool kids) {
        u32 now = flags | update_flags;
        vib_counter += vib_pitch;
        if (vib_counter >= 4.0) vib_counter -= 4.0;
        update_flags = 0;
        if (now) update_track(now);
        for (auto& c : children)
            if (c && c->activity) {
                if (kids) c->update_seq(now, kids);
                else c->update_flags |= now;
            }
    }
    void update_track(u32 flags) {
        if (mode == 4) return;
        if (flags & 0x40 && !parent) update_tempo();
        bool independent = !parent || (mode & 1);
        Track* p = parent;
        double weight = regs[12] / (double)0x7FFF;
        if (flags & 1) {
            double vol = timed[0][0];
            if (volume_mode == 0) vol *= vol;
            if (mute) vol = 0.0;
            u_vol = independent ? vol : p->u_vol * vol;
        }
        if (flags & 2) {
            double pitch = pitch_to_cent(timed[1][0], (double)regs[7]) * vibrate();
            u_pitch = independent ? pitch : p->u_pitch * pitch;
        }
        if (flags & 8) {
            double pan = timed[3][0];
            u_pan = independent ? pan : pan_calc(pan, p->u_pan, weight, parent_calc[0]);
        }
        if (flags & 4) {
            double fx = timed[2][0];
            u_fx = independent ? fx : pan_calc(fx, p->u_fx, weight, parent_calc[1]);
        }
        if (flags & 0x10) {
            double dolby = timed[4][0];
            u_dolby = independent ? dolby : pan_calc(dolby, p->u_dolby, weight, parent_calc[2]);
        }
    }
    void set_param(int target, double value, long long time) {
        if (target < 0 || target >= 18) return;
        double* p = timed[target];
        p[1] = value;
        if (time <= 0) {
            p[0] = p[1];
            p[2] = 0.0;
            p[3] = 1.0;
        } else {
            p[2] = (p[1] - p[0]) / (double)time;
            p[3] = (double)time;
        }
    }

    // --- notes
    Track* note_mgr_track() { return mode == 4 && parent ? parent : this; }
    int note_on(int slot, int key, int vel, long long time, long long skip);
    bool note_off(int slot, int rel) {
        ChannelRef ch = notes[slot];
        if (!ch) return false;
        ch->stop(rel);
        notes[slot].reset();
        return true;
    }
    int gate_on(int slot, int key, int vel, long long time) {
        ChannelRef ch = notes[slot];
        if (!ch || ch->done) return -1;
        if (ch->duration != -1) return 0;
        ch->duration = ch->count = time;
        int r = ch->wave ? key + 0x3C - ch->wave->root : key;
        r = std::min(0x7F, std::max(0, r));
        ch->vel = vel;
        ch->key = key;
        ch->pitch = ch->base * C5BASE_PITCHTABLE[r];
        double v = vel / 127.0;
        ch->volume = ch->inst_vol * (v * v);
        return 0;
    }
    bool check_note_stop(int slot) const { return !notes[slot] || notes[slot]->done; }

    // --- registers and ports
    long long reg32(int r) const {
        if (0x28 <= r && r <= 0x2B) return address[r - 0x28];
        if (r == 0x23) return (reg16(4) << 16) | reg16(5);
        return reg16(r);
    }
    long long reg16(int r) const {
        if (r == 0x20) return regs[6] >> 8;
        if (r == 0x21) return regs[6] & 0xFF;
        if (r == 0x22) return ((reg16(0) << 8) | reg16(1)) & 0xFFFF;
        if (r == 0x2C) {
            long long v = 0;
            for (int i = 15; i >= 0; i--) v = (v << 1) | (children[i] && children[i]->activity ? 1 : 0);
            return v;
        }
        if (r == 0x2D) {
            long long v = 0;
            for (int i = 7; i >= 0; i--) v = (v << 1) | (check_note_stop(i) ? 1 : 0);
            return v;
        }
        if (r == 0x30) return depth ? loop_timers[(depth - 1) & 7] : 0;
        return r >= 0 && r < 0x40 ? regs[r] & 0xFFFF : 0;
    }
    long long exchange(int target) const {
        if (target < 0x40) return reg32(target);
        return port_value[(target - 0x40) & 0xF];
    }
    void set_flag(long long v) { regs[3] = v & 0xFFFF; }
    void write_reg_direct(int target, long long value) {
        long long r4;
        if (target == 0 || target == 1 || target == 2) {
            value &= 0xFF;
            r4 = extend8(value);
        } else if (target == 0x20 || target == 0x21) {
            return;
        } else if (target == 0x22) {
            write_reg_direct(0, (value >> 8) & 0xFF);
            target = 1;
            r4 = value;
            value &= 0xFF;
        } else {
            r4 = value;
        }
        if (target < 0x40) regs[target] = value & 0xFFFF;
        set_flag(r4);
    }
    void write_reg_param(int param);
    long long load_tbl(long long base, long long index, int kind) const {
        switch (kind) {
        case 4: return get(base + index, 1);
        case 5: return get(base + index * 2, 2);
        case 6: return get(base + index * 3, 3);
        case 7: return get(base + index * 4, 4);
        case 8: return get(base + index, 4);
        }
        return 0;
    }
    void write_port_app(int port, long long value) {
        port_import[port] = 1;
        port_value[port] = value & 0xFFFF;
        if (port == 0 || port == 1) intr_req(port == 0 ? 3 : 4);
    }

    // --- interrupts
    void intr_req(int n) {
        if (intr_mask & (1 << n)) intr_request |= 1 << n;
    }
    void timer_process() {
        if (intr_timer == 0) return;
        intr_timer--;
        if (intr_timer) return;
        intr_req(6);
        if (intr_count) {
            intr_count--;
            if (intr_count) intr_timer = intr_interval;
        } else {
            intr_timer = intr_interval;
        }
    }
    bool try_interrupt() {
        if (has_prev || !intr_enabled) return false;
        int pending = intr_mask & intr_request;
        int i = 0;
        while (pending) {
            if (pending & 1) {
                intr_request &= ~(1 << i);
                prev_pc = pc;
                has_prev = true;
                pc = intr_vectors[i];
                saved_wait = wait;
                wait = 0;
                return true;
            }
            pending >>= 1;
            i++;
        }
        return false;
    }

    // --- the parser (TSeqParser)
    int parse() {
        for (int k = 0; k < 100000; k++) {
            int flag = byte();
            int r;
            if (!(flag & 0x80)) {
                r = cmd_note_on(flag);
            } else if ((flag & 0xF0) == 0x80 && !(flag & 7)) {
                int n = flag == 0x80 ? 1 : 2;
                long long v = 0;
                for (int i = 0; i < n; i++) v = (v << 8) | byte();
                wait = v;
                r = v ? 1 : 0;
            } else if ((flag & 0xF0) == 0x80 || flag == 0xF9) {
                r = cmd_note_off(flag);
            } else {
                int hi = flag & 0xF0;
                if (hi == 0x90) r = cmd_set_param(flag & 0xF);
                else if (hi == 0xA0) {
                    write_reg_param(flag & 0xF);
                    r = 0;
                } else if (hi == 0xB0) r = reg_cmd((flag >> 3) & 1, flag & 7);
                else r = cmd(flag, 0);
            }
            if (r == 1) return 0;
            if (r == 3) return -1;
        }
        return -1;
    }
    int cmd_note_off(int flag) {
        if (flag == 0xF9) {
            int r30 = byte();
            flag = int(((exchange(r30 & 7) & 0xFF) + 0x80) & 0xFF);
            if (r30 & 0x80) flag |= 8;
        }
        int rel = 0;
        if (flag & 8) {
            rel = byte();
            if (rel > 100) rel = (rel - 98) * 20;
        }
        note_off(flag & 7, rel);
        return 0;
    }
    int cmd_note_on(int note);
    int cmd_set_param(int kind) {
        int target = byte();
        int k = kind & 0xC;
        long long d;
        if (k == 0) d = s16v(reg16(byte()));
        else if (k == 4) d = byte();
        else if (k == 8) {
            int b = byte();
            d = s16v(b & 0x80 ? (b << 8) : ((b << 8) | (b << 1)));
        } else d = s16v(read16());
        k = kind & 3;
        long long time;
        if (k == 0) time = -1;
        else if (k == 1) time = s16v(reg16(byte()));
        else if (k == 2) time = byte();
        else time = read16();
        set_param(target, (double)d / 32767.0, time);
        return 0;
    }
    int reg_cmd(int by_reg, int count) {
        int op = byte();
        if (by_reg) op = int(exchange(op) & 0xFF);
        int types = 0;
        if (by_reg == 0 || count) {
            int b = byte();
            int mask = 3;
            for (int i = 0; i < count + 1; i++) {
                if (b & 0x80) types |= mask;
                b = (b << 1) & 0xFF;
                mask <<= 2;
            }
        }
        return cmd(op, types);
    }
    int cmd(int op, int types);
    bool condition(int flag) const {
        long long v = regs[3] & 0xFFFF;
        int c = flag & 0xF;
        return c == 0 || (c == 1 && v == 0) || (c == 2 && v != 0) || (c == 3 && v == 1) || (c == 4 && v >= 0x8000) ||
               (c == 5 && v < 0x8000);
    }
};

// The sequence's root track, the channels and the voices they hold.
struct Engine {
    std::shared_ptr<JAudio> jaudio;
    std::vector<ChannelRef> voices;
    std::shared_ptr<Track> root;
    bool finished = false;
    long long order = 0, updates = 0;
    u32 rand_state[2] = {0x1000, 0x5555};

    Engine(std::shared_ptr<JAudio> j, std::shared_ptr<const Bytes> seq) : jaudio(std::move(j)) {
        root = std::make_shared<Track>(this, std::move(seq));
        root->mode = 3;
        root->start(0);
        root->activity = 1;
    }
    ~Engine() {
        // break the channel -> track -> channel references
        for (auto& v : voices) v->mgr.reset();
        if (root) root->close();
    }

    u32 random_s32() {
        u64 high = ((u64)rand_state[0] * 0x13579BDEULL) >> 4;
        u32 r = u32(rand_state[1] * (u32)(-0x6789ABCE) + 1u + (u32)high);
        rand_state[0] = rand_state[1];
        rand_state[1] = r;
        return r;
    }

    ChannelRef note_on(Track* mgr, int bank_no, int prog, int key, int vel) {
        if (bank_no < 0 || bank_no >= (int)jaudio->banks.size() || prog > 0xEF) return nullptr;
        const Bank& bank = *jaudio->banks[bank_no];
        auto it = bank.insts.find(prog);
        if (it == bank.insts.end()) return nullptr;
        InstParam p;
        if (!it->second->get_param(key, vel, p) || bank.ws >= jaudio->systems.size()) return nullptr;
        const Wave* wave = jaudio->systems[bank.ws]->wave(p.wave);
        if (!wave) return nullptr;
        auto ch = std::make_shared<Channel>(this, mgr->shared_from_this());
        ch->wave = wave;
        ch->vel = vel;
        ch->key = key;
        ch->base = p.pitch * (wave->rate / DAC_RATE);
        ch->pitch = ch->base * p.eff_pitch;
        if (p.drum == 0) {
            int r = std::min(0x7F, std::max(0, key + 0x3C - wave->root));
            ch->pitch *= C5BASE_PITCHTABLE[r];
        }
        ch->inst_vol = p.volume;
        double v = vel / 127.0;
        ch->volume = p.volume * (v * v) * p.eff_vol;
        ch->matrix[1][0] = clamp01(p.pan);
        ch->matrix[2][0] = clamp01(p.fx);
        ch->matrix[3][0] = clamp01(p.dolby);
        ch->matrix[1][1] = p.pan_eff;
        ch->matrix[2][1] = p.fx_eff;
        ch->matrix[3][1] = p.dolby_eff;
        for (size_t i = 0; i < p.oscs.size() && i < 4; i++) ch->set_osc_init((int)i, p.oscs[i]);
        ch->oscs[0].direct = p.release;
        ch->age = ++order;
        return ch;
    }

    void start_voice(const ChannelRef& ch) {
        if (voices.size() >= DSP_VOICES) {
            // the DSP takes the voice of a note already let go (the oldest), else the oldest one
            ChannelRef victim;
            for (auto& c : voices)
                if (!victim || std::make_pair(!c->released, c->age) < std::make_pair(!victim->released, victim->age))
                    victim = c;
            victim->finish();
        }
        voices.push_back(ch);
    }
    void end_voice(Channel* ch) {
        for (size_t i = 0; i < voices.size(); i++)
            if (voices[i].get() == ch) {
                voices.erase(voices.begin() + i);
                return;
            }
    }

    // One engine update (an 80-sample sub-frame): the channels, then the sequence.
    void update() {
        updates++;
        std::vector<ChannelRef> now = voices;
        for (auto& ch : now) ch->update();
        Track& t = *root;
        if (t.activity == 0) {
            finished = voices.empty();
            return;
        }
        t.accum += t.ticks;
        if (t.accum < 1.0) {
            t.update_seq(0, true);
        } else {
            while (t.accum >= 1.0) {
                t.accum -= 1.0;
                if (t.main_proc() == -1) {
                    t.update_seq(0, true);
                    t.close();
                    break;
                }
            }
        }
    }

    long long loops() const {
        long long best = 0;
        bool any = false;
        std::function<void(const Track&)> walk = [&](const Track& t) {
            if (t.back_jumps) {
                best = any ? std::min(best, t.back_jumps) : t.back_jumps;
                any = true;
            }
            for (auto& c : t.children)
                if (c) walk(*c);
        };
        walk(*root);
        return any ? best : 0;
    }
};

void Channel::play(long long d) {
    if (d == 0) d = -1;
    for (int i = 0; i < 6; i++) {
        line_cfg[i] = mgr->bus[i];
        line_bus[i] = (line_cfg[i] >> 8) & 0xFF;
    }
    // line 0 set to 0xFFFF: the DSP mixes the note itself (left/right and the echo of 0x0E80/0x0EE0)
    if (line_cfg[0] == 0xFFFF) {
        int auto_bus[6] = {1, 2, 5, 6, 0, 0};
        for (int i = 0; i < 6; i++) line_bus[i] = auto_bus[i];
    }
    duration = count = d;
    playing = true;
    for (int i = 0; i < 4; i++)
        if (oscs[i].osc) effect_osc(i, bank_osc_to_ofs(i));
    update_effector();
    engine->start_voice(shared_from_this());
}

void Channel::update_effector() {
    Track& m = *mgr;
    matrix[1][2] = m.u_pan;
    matrix[2][2] = m.u_fx;
    matrix[3][2] = m.u_dolby;
    for (int i = 0; i < 3; i++) calc[i] = m.calc_types_ch[i];
    double pan = calc[0] == 0 ? 0.5 : calc_pan(matrix[1], matrix[0], calc[0]);
    double vol = m.u_vol * (volume * mod_vol);
    pan = clamp01(pan);
    dsp_pitch = 4096.0 * (m.u_pitch * (pitch * mod_pitch));
    double fx = clamp01(calc_effect(matrix[2], matrix[0], calc[1]));
    vol_l = vol_r = 0.0;
    if (line_cfg[0] == 0xFFFF) {
        // updateAutoMixer, and the DSP's own mix as Dolphin has it (pan as X, no Dolby: all in front)
        int x = std::min(127, (int)(pan * 127.5));
        double left = DSP_SINE[x ^ 0x7F] / 32768.0, right = DSP_SINE[x] / 32768.0, front = DSP_SINE[0x7F] / 32768.0;
        double level = clamp01(vol) * 0x7FFF;
        double send = (double)(std::min(255, (int)(fx * 127.5)) << 8) / 65536.0;
        line_vol[0] = 0.25 * left * front * level;
        line_vol[1] = 0.25 * right * front * level;
        line_vol[2] = line_vol[0] * send;
        line_vol[3] = line_vol[1] * send;
        line_vol[4] = line_vol[5] = 0.0;
        vol_l = line_vol[0];
        vol_r = line_vol[1];
        return;
    }
    // TChannel::updateMixer: each line's volume, scaled by the pan and the effect send as it says
    for (int i = 0; i < 6; i++) {
        int c = line_cfg[i];
        if (((c >> 8) & 0xFF) == 0) {
            line_vol[i] = 0.0;
            continue;
        }
        double v = vol;
        for (int part : {(c >> 4) & 0xF, c & 0xF}) {
            double x;
            switch (part) {
            case 1: x = pan; break;
            case 2: x = fx; break;
            case 3: x = 0.0; break;
            case 5: x = 1.0 - pan; break;
            case 6: x = 1.0 - fx; break;
            case 7: x = 1.0; break;
            default: continue;
            }
            v *= sin_t(x);
        }
        line_vol[i] = clamp01(v) * CHANNEL_LEVEL;
        if (line_bus[i] == 1) vol_l += line_vol[i];
        if (line_bus[i] == 2) vol_r += line_vol[i];
    }
}

// updatecallDSPChannel(..., 0): every engine update.
void Channel::update() {
    if (done) return;
    mod_pitch = mod_vol = 1.0;
    matrix[1][1] = 0.5;
    matrix[2][1] = 0.0;
    matrix[3][1] = 0.0;
    int active = 0;
    for (int i = 0; i < 4; i++) {
        if (!oscs[i].osc) continue;
        effect_osc(i, bank_osc_to_ofs(i));
        if (i == 0 && oscs[i].state == 0) {
            finish();
            return;
        }
        active++;
    }
    if (active) update_effector();
    if (sweep_time) {
        double step = (sweep_target - pitch) / (double)std::max(1LL, sweep_time);
        pitch += step;
        sweep_time = std::max(0LL, sweep_time - 1);
    }
    if (!alive) return;
    if (count > 0) {
        count--;
        if (count == 0) {
            release_note();
            count = duration;
        }
    }
}

void Channel::finish() {
    done = true;
    alive = false;
    engine->end_voice(this);
}

int Track::main_proc() {
    int r = 0;
    if (child_tempo && parent) {
        double tmp = parent->tempo ? std::min(1.0, (double)tempo / (double)parent->tempo) : 1.0;
        accum += tmp;
        if (accum < 1.0) return 0;
        accum -= 1.0;
    }
    intr_req(7);
    timer_process();
    try_interrupt();
    if (paused == 0 || !(pause_status & 2)) {
        bool go = true;
        if (wait == -1) {
            if (check_note_stop(0)) wait = 0;
            else go = false;
        }
        if (go && wait > 0) {
            wait--;
            if (wait) go = false;
            else if (base_time != NO_LENGTH && connect == 0) notes[0].reset();
        }
        if (go) r = parse();
        update_timed();
    }
    update_seq(0, false);
    if (r < 0) return -1;
    for (int i = 0; i < 16; i++) {
        auto c = children[i];
        if (c && c->activity) {
            if (c->main_proc() == -1) {
                c->close();
                children[i].reset();
            }
        }
    }
    return 0;
}

int Track::note_on(int slot, int key, int vel, long long time, long long skip) {
    if (mute && pause_status & 0x40) return -1;
    note_off(slot, 0);
    auto vb = engine->jaudio->virtual_banks.find(u32(regs[6] >> 8));
    int bank = vb == engine->jaudio->virtual_banks.end() ? -1 : vb->second;
    int prog = int(regs[6] & 0xFF);
    ChannelRef ch = engine->note_on(note_mgr_track(), bank, prog, key, vel);
    if (!ch) return -1;
    notes[slot] = ch;
    ch->pos = (double)skip;
    ch->set_pan_power((double)regs[8], (double)regs[9], (double)regs[10]);
    for (int i = 0; i < 2; i++) {
        int r = osc_route[i];
        if (r == 0x0F) continue;
        int n = r & 3;
        if (r & 8) {
            if (!ch->oscs[n].osc) continue;
            osc_defs[i] = copy(ch->oscs[n].osc);
        } else if (r & 4) {
            Table rel = osc_defs[i]->rel_table;
            if (!ch->oscs[n].osc) continue;
            osc_defs[i] = copy(ch->oscs[n].osc);
            osc_defs[i]->rel_table = rel;
        }
        ch->overwrite_osc(n, osc_defs[i]);
    }
    if (release) ch->oscs[0].direct = release;
    ch->play(time);
    return 0;
}

int Track::cmd_note_on(int note) {
    int r27 = byte();
    if (r27 & 0x80) note = int(exchange(note) & 0xFF);
    note = (note + transposition()) & 0xFF;
    int r26 = (r27 >> 5) & 3;
    int r31 = 0;
    if ((r27 >> 5) & 2) {
        r31 = note;
        note = last_note;
    }
    int vel = byte();
    if (vel & 0x80) vel = int(exchange(vel & 0x7F) & 0xFF);
    int slot = r27 & 7;
    long long skip = 0, length, gate;
    if (!slot) {
        gate = byte();
        if (gate & 0x80) gate = exchange(int(gate & 0x7F)) & 0xFF;
        length = 0;
        int count = (r27 >> 3) & 3;
        for (int i = 0; i < count; i++) length = (length << 8) | byte();
        if (count == 1 && length & 0x80) length = exchange(int(length & 0x7F));
    } else {
        if ((r27 >> 3) & 3) slot = int(exchange(slot - 1) & 7);
        if (r26 & 1) {
            skip = exchange(byte());
            r26 ^= 1;
        }
        length = NO_LENGTH;
        gate = 100;
    }
    connect = r26;
    long long raw = length;
    long long time = length == NO_LENGTH ? -1 : length;
    if (tie) {
        if (connect & 1) time = -1;
        if (time != -1) time = seq_to_dsp_time(time, gate);
        if (!paused || !(pause_status & 0x10)) gate_on(slot, note, vel, time);
    } else {
        if (length != NO_LENGTH) time = seq_to_dsp_time(length, gate);
        if (connect & 1) time = -1;
        if (!paused || !(pause_status & 0x10)) note_on(slot, note, vel, time, skip);
    }
    base_time = length;
    tie = connect & 1;
    if (connect & 2) {
        long long val = time != -1 ? time : seq_to_dsp_time(raw, gate);
        ChannelRef ch = notes[0];
        if (ch) ch->set_key_sweep_target((r31 + transposition()) & 0xFF, val);
        note = r31;
    }
    last_note = note;
    if (length == NO_LENGTH) return 0;
    wait = length ? raw : -1;
    return 1;
}

long long shift_left(long long v, long long by) { return by >= 48 ? 0 : v << by; }
long long shift_right(long long v, long long by) { return by >= 63 ? (v < 0 ? -1 : 0) : v >> by; }

void Track::write_reg_param(int param) {
    int low = param & 0xF;
    int m, op, tbl_kind = 0;
    long long tbl_base = 0, tbl_ret = 0;
    if (low == 11) {
        m = 0;
        op = 11;
    } else if (low == 10) {
        int b = byte();
        m = b & 0xC;
        tbl_kind = (b >> 4) + 4;
        op = 10;
    } else if (low == 9) {
        int b = byte();
        m = b & 0xC;
        op = b & 0xF0;
        if (m == 8) m = 16;
    } else {
        m = param & 0xC;
        op = param & 0x3;
    }
    int target = byte();
    if (op == 10) tbl_base = reg32(byte());
    long long v;
    if (m == 0) v = s16v(reg16(byte()));
    else if (m == 4) v = byte();
    else if (m == 12) v = s16v(read16());
    else if (m == 8) {
        int b = byte();
        v = s16v(b & 0x80 ? (b << 8) : ((b << 8) | (b << 1)));
    } else v = -1;
    long long cur = s16v(reg16(target));
    if (op == 1) {
        if (m == 4) v = extend8(v);
        v = s16v(v + cur);
    } else if (op == 2) {
        long long r = (cur * v) & 0xFFFFFFFFLL;
        write_reg_direct(4, r >> 16);
        write_reg_direct(5, r & 0xFFFF);
        return;
    } else if (op == 3) {
        set_flag(cur - v);
        return;
    } else if (op == 11) {
        v = s16v(cur - v);
    } else if (op == 0x10 || op == 0x20) {
        if (m == 4) v = extend8(v);
        if (op == 0x10) {
            long long u = cur & 0xFFFF;
            v = s16v(v < 0 ? shift_right(u, -v) : shift_left(u, v));
        } else {
            v = s16v(v < 0 ? shift_right(cur, -v) : shift_left(cur, v));
        }
    } else if (op == 0x30) {
        v = s16v(v & cur);
    } else if (op == 0x40) {
        v = s16v(v | cur);
    } else if (op == 0x50) {
        v = s16v(v ^ cur);
    } else if (op == 0x60) {
        v = s16v(-cur);
    } else if (op == 0x90) {
        long long d = v & 0xFFFF;
        v = s16v(engine->random_s32() % (u32)(d ? d : 1));
    } else if (op == 10) {
        tbl_ret = load_tbl(tbl_base, v & 0xFFFF, tbl_kind);
        v = s16v(tbl_ret & 0xFFFF);
    }
    long long flag = v;
    if (target == 0 || target == 1 || target == 2) {
        v &= 0xFF;
        flag = extend8(v);
    } else if (target == 0x21) {
        v = ((regs[6] >> 8) << 8) | (v & 0xFF);
        target = 6;
    } else if (target == 0x20) {
        v = (regs[6] & 0xFF) | ((v & 0xFF) << 8);
        target = 6;
    } else if (target == 0x2E) {
        v = (regs[13] & 0xFF00) | (v & 0xFF);
        target = 13;
    } else if (target == 0x2F) {
        v = (regs[13] & 0xFF) | ((v & 0xFF) << 8);
        target = 13;
    } else if (target == 0x22) {
        write_reg_direct(0, (v >> 8) & 0xFF);
        target = 1;
        v &= 0xFF;
        flag = v;
    } else if (0x28 <= target && target <= 0x2B) {
        address[target - 0x28] = tbl_ret;
        return;
    }
    if (target < 0x40) regs[target] = v & 0xFFFF;
    set_flag(flag);
    if (target == 6) {
        osc_route[0] = osc_route[1] = 0x0F;
    } else if (target == 7) {
        update_flags |= 2;
    }
}

int Track::cmd(int op, int types) {
    if (op < 0xC0 || op > 0xFF) return 0;
    int n = ARGS[op - 0xC0][0];
    int kinds = ARGS[op - 0xC0][1] | types;
    long long a[8] = {0};
    for (int i = 0; i < n; i++) {
        int k = kinds & 3;
        if (k == 0) a[i] = byte();
        else if (k == 1) a[i] = read16();
        else if (k == 2) a[i] = read24();
        else a[i] = exchange(byte());
        kinds >>= 2;
    }
    switch (op) {
    case 0xC1:
    case 0xC2: {   // open a track (0xC2: a brother, under this one's parent)
        int no = int(a[0] & 0xF);
        int m = a[0] & 0x20 ? 4 : int((a[0] >> 6) & 3);
        Track* owner = op == 0xC2 ? parent : this;
        if (!owner) return 0;
        auto keep = shared_from_this();
        auto child = owner->open_child(no, m);
        child->start(a[1]);
        return 0;
    }
    case 0xC4: {   // call
        int flag = byte();
        long long d;
        if (flag & 0x80) {
            int c = byte();
            d = reg16(c);
            if (flag & 0x40) {
                long long offs = flag & 0x20 ? reg16(byte()) : read24();
                d = get(offs + d * 3, 3);
            }
        } else {
            d = read24();
        }
        if (condition(flag)) {
            loop_starts[depth & 7] = pc;
            depth++;
            pc = d;
        }
        return 0;
    }
    case 0xC6:   // return
        if (condition(int(a[0]))) {
            if (depth == 0) return 3;
            depth--;
            pc = loop_starts[depth & 7];
        }
        return 0;
    case 0xC8: {   // jump
        int flag = byte();
        long long d = 0;
        if (flag & 0x80) {
            int c = byte();
            if (flag & 0x40) {
                d = reg16(c) & 0xFFFF;
                long long offs = flag & 0x20 ? reg16(byte()) : read24();
                d = get(offs + d * 3, 3);
            } else {
                d = reg32(c);
            }
        } else {
            d = read24();
        }
        if (condition(flag)) {
            if (d < pc && (flag & 0xF) == 0) {
                // A loop of the music: a jump back at least 3 seconds after the track's last one
                // (tracks that wait for the game jump back many times a second while they poll a port).
                long long now = engine->updates;
                if ((double)(now - last_jump) >= 3.0 * UPDATES_PER_SECOND) back_jumps++;
                last_jump = now;
            }
            pc = d;
        }
        return 0;
    }
    case 0xC9:   // loop start
        loop_starts[depth & 7] = pc;
        loop_timers[depth & 7] = a[0] & 0xFFFF;
        depth++;
        return 0;
    case 0xCA: {   // loop end
        if (depth == 0) return 0;
        int k = (depth - 1) & 7;
        long long v = loop_timers[k];
        if (v) v--;
        if (v == 0) {
            depth--;
            return 0;
        }
        loop_timers[k] = v;
        pc = loop_starts[k];
        return 0;
    }
    case 0xCB:
        port_import[a[0] & 0xF] = 0;
        write_reg_direct(int(a[1]), port_value[a[0] & 0xF]);
        return 0;
    case 0xCC:
        port_export[a[0] & 0xF] = 1;
        port_value[a[0] & 0xF] = a[1] & 0xFFFF;
        return 0;
    case 0xCD: set_flag(port_import[a[0] & 0xF]); return 0;
    case 0xCE: set_flag(port_export[a[0] & 0xF]); return 0;
    case 0xCF:
    case 0xEA:
        wait = a[0];
        return a[0] ? 1 : 0;
    case 0xD1:
        if (parent) parent->write_port_app(int(a[0] & 0xF), a[1]);
        return 0;
    case 0xD2: {
        auto& c = children[(a[0] >> 4) & 0xF];
        if (c) c->write_port_app(int(a[0] & 0xF), a[1]);
        return 0;
    }
    case 0xD4: last_note = int((a[0] + transposition()) & 0xFF); return 0;
    case 0xD5: time_relate = int(a[0]); return 0;
    case 0xD6:
        if (a[0] == 0) osc_defs[1] = vibrato_def();
        else if (a[0] == 1) osc_defs[0] = tremolo_def();
        else if (a[0] == 2) osc_defs[1] = tremolo_def();
        return 0;
    case 0xD7:
        if (a[0] == 0) {
            osc_defs[0] = envelope_def();
            osc_defs[0]->table = osc_table(View{data->data(), data->size()}, (size_t)a[1]);
        } else if (a[0] == 1) {
            osc_defs[0]->rel_table = osc_table(View{data->data(), data->size()}, (size_t)a[1]);
        }
        return 0;
    case 0xD8:
        osc_defs[0] = adsr_def();
        ads[1] = s16v(a[0]);
        ads[4] = s16v(a[1]);
        ads[7] = s16v(a[2]);
        ads[8] = s16v(a[3]);
        osc_defs[0]->table = std::make_shared<const std::vector<int>>(ads);
        release = int(a[4] & 0xFFFF);
        return 0;
    case 0xD9: transpose = extend8(a[0]); return 0;
    case 0xDA: {
        auto c = children[a[0] & 0xF];
        if (c) {
            c->close();
            children[a[0] & 0xF].reset();
        }
        return 0;
    }
    case 0xDC: update_track(u32(a[0])); return 0;
    case 0xDD:
        if (a[0] < 6) bus[a[0]] = int(a[1] & 0xFFFF);
        return 0;
    case 0xDE: pause_status = int(a[0]); return 0;
    case 0xDF:
        intr_mask |= 1 << (a[0] & 7);
        intr_vectors[a[0] & 7] = a[1];
        return 0;
    case 0xE0: intr_mask &= ~(1 << (a[0] & 7)); return 0;
    case 0xE1:
        intr_enabled = 1;
        has_prev = false;
        return 0;
    case 0xE2: intr_enabled = 0; return 0;
    case 0xE3:
        intr_enabled = 1;
        if (has_prev) {
            wait = saved_wait;
            pc = prev_pc;
            has_prev = false;
        }
        try_interrupt();
        return 0;
    case 0xE4:
        intr_count = a[0];
        intr_timer = intr_interval = a[1];
        return 0;
    case 0xE5: vib_depth = (double)(((a[0] & 0xFF) << 8) | ((a[0] & 0xFF) << 1)) / 393204.0; return 0;
    case 0xE6: vib_depth = (double)a[0] / 393204.0; return 0;
    case 0xE7: set_flag(0xFFFF); return 0;
    case 0xE8: {   // every note of this track let go
        std::vector<ChannelRef> now = engine->voices;
        for (auto& ch : now)
            if (ch->mgr.get() == this) ch->stop(0);
        return 0;
    }
    case 0xEB:
        regs[8] = a[0] & 0xFFFF;
        regs[9] = a[1] & 0xFFFF;
        regs[10] = a[2] & 0xFFFF;
        regs[11] = (long long)(a[3] * 327.67) & 0xFFFF;
        regs[12] = (long long)(a[4] * 327.67) & 0xFFFF;
        return 0;
    case 0xEF: {
        static const int calc[7] = {0, 0, 0, 1, 1, 2, 2}, par[7] = {0, 1, 2, 0, 2, 0, 2};
        for (int i = 0; i < 3; i++) {
            int x = (int)std::min(6LL, a[i] >> 5);
            calc_types[i] = calc[x];
            parent_calc[i] = par[x];
            calc_types_ch[i] = (int)std::min(26LL, a[i] & 0x1F);
        }
        update_flags |= 4 | 8 | 0x10;
        return 0;
    }
    case 0xF0: osc_route[(a[0] >> 4) & 1] = int(a[0] & 0xF); return 0;
    case 0xF2: {
        long long p = a[0];
        int n = a[0] & 0x10 ? 1 : 0;
        if (p & 0x80) {
            osc_defs[n] = envelope_def();
            osc_defs[n]->target = int(p & 0xF);
            if ((p & 0xF) == 1) osc_defs[n]->vertex = 1.0;
        }
        if (p & 0x40) osc_defs[n]->table = osc_table(View{data->data(), data->size()}, (size_t)a[1]);
        if (p & 0x20) osc_defs[n]->rel_table = osc_table(View{data->data(), data->size()}, (size_t)a[2]);
        return 0;
    }
    case 0xF3: volume_mode = int(a[0]); return 0;
    case 0xF4: vib_pitch = (double)((((a[0] & 0xFF) << 8) | ((a[0] & 0xFF) << 1)) & 0xFFFF) / 294903.0; return 0;
    case 0xFA: set_flag(0); return 0;
    case 0xFB: {   // printf: its text and arguments skipped
        int count = 0;
        for (int i = 0; i < 128; i++) {
            int c = byte();
            if (!c) break;
            if (c == 0x5C) {
                if (!byte()) break;
                continue;
            }
            if (c != 0x25) continue;
            if (!byte()) break;
            count++;
        }
        for (int i = 0; i < count; i++) byte();
        return 0;
    }
    case 0xFD: set_tempo(a[0]); return 0;
    case 0xFE: set_timebase(a[0]); return 0;
    case 0xFF: return 3;
    }
    return 0;
}

// ------------------------------------------------------------------------- the songs list

struct GcSong : Song {
    std::string kind;                 // "song" or "program"
    std::string source;               // "seq" or "stream"
    std::shared_ptr<const Bytes> seq;
    std::string stream;
    int se_cat = -1, se_num = 0;      // a sound effect: its category and number
    std::string file;                 // the sequence's file in the archive
    mutable std::vector<std::string> part_names;
    mutable bool parts_known = false;
};

// An .afc stream: stereo AFC ADPCM, decoded once, played with its loop.
struct StreamPlayer {
    std::vector<float> left, right;
    double rate = 32000;
    bool looped = false;
    long long loop_start = 0, loop_end = 0;
    double pos = 0.0;
    long long laps = 0;
    bool done = false;

    StreamPlayer(const Disc& disc, const std::string& path) {
        View raw = disc.view(path);
        u32 size = raw.b32(0), count = raw.b32(4);
        int r = raw.b16(8), fmt_ = raw.b16(10), bits = raw.b16(12);
        u32 loop = raw.b32(16), start = raw.b32(20);
        size_t body = std::min<size_t>(raw.n, 0x20);
        size_t len = std::min<size_t>((size_t)size, raw.n - body);
        int frame = fmt_ == 4 || bits != 2 ? 9 : 5;
        auto l = afc(raw.p + body, len, frame, 2 * frame, 0);
        auto rr = afc(raw.p + body, len, frame, 2 * frame, 1);
        size_t n = std::min(l.size(), rr.size());
        n = std::min<size_t>(n, count ? count : l.size());
        left.resize(n);
        right.resize(n);
        for (size_t i = 0; i < n; i++) {
            left[i] = (float)l[i] / 32768.0f;
            right[i] = (float)rr[i] / 32768.0f;
        }
        rate = r;
        if (loop && start < n) {
            looped = true;
            loop_start = start;
            loop_end = (long long)n;
        }
    }

    void render(size_t count, int out_rate, std::vector<double>& out) {
        out.assign(count * 2, 0.0);
        long long n = (long long)left.size();
        if (done || !n) {
            done = true;
            return;
        }
        double step = rate / out_rate;
        for (size_t k = 0; k < count; k++) {
            double p = pos + step * (double)k;
            if (looped && p >= loop_end) p = loop_start + floormod(p - loop_start, (double)(loop_end - loop_start));
            long long i = std::min((long long)p, n - 1);
            double t = p - (double)i;
            long long j = std::min(i + 1, n - 1);
            if (!looped && p >= n) continue;
            out[2 * k] = left[i] + (double)(left[j] - left[i]) * t;
            out[2 * k + 1] = right[i] + (double)(right[j] - right[i]) * t;
        }
        double nxt = pos + step * (double)count;
        if (looped) {
            while (nxt >= loop_end) {
                nxt -= (double)(loop_end - loop_start);
                laps++;
            }
        } else if (nxt >= n) {
            done = true;
        }
        pos = nxt;
    }
};

class GcSet;

// hq off: 32 kHz (the DSP's own rate, 32028.5 Hz, taken as 32000); hq: 48 kHz.
class GcRenderer : public Renderer {
public:
    GcRenderer(std::shared_ptr<JAudio> jaudio, const GcSong& song, const Options& options) : options_(options) {
        hq = options.hq;
        rate = hq ? 48000 : RATE;
        if (song.source == "stream") {
            stream_ = std::make_unique<StreamPlayer>(*jaudio->disc, song.stream);
        } else {
            // The DSP's echo lines: a delay of so many 80-sample frames (at 32 kHz), filtered and fed back.
            for (int i = 0; i < 4; i++) {
                const auto& f = jaudio->fx[i];
                Echo& e = echo_[i];
                e.mode = f.mode;
                if (!e.mode) continue;
                e.line.assign((size_t)std::max(1LL, (long long)f.frames * 80 * rate / RATE), 0.0);
                for (int k = 0; k < 2; k++) {
                    e.to[k] = f.dest[k] == 0x0D00 ? 0 : f.dest[k] == 0x0D60 ? 1 : -1;
                    e.vol[k] = f.vol[k];
                }
                for (int k = 0; k < 8; k++) e.coef[k] = f.coef[k];
            }
            std::shared_ptr<JAudio> j = jaudio;
            engine_ = std::make_unique<Engine>(std::move(jaudio), song.seq);
            if (song.se_cat >= 0) start_effect(*j, song.se_cat, song.se_num);
        }
    }

    bool next(std::vector<float>& out) override {
        out.clear();
        if (done_ || elapsed_ >= options_.max_seconds) return false;
        std::vector<double> block;
        long long loops;
        if (stream_) {
            size_t n = (size_t)(rate / UPDATES_PER_SECOND * UPDATES_PER_BLOCK);
            stream_->render(n, rate, block);
            for (auto& v : block) v *= 0.9;
            loops = stream_->laps;
        } else if (engine_->finished) {
            // the song is over: what is left in the echo lines plays out
            size_t n = (size_t)(rate / UPDATES_PER_SECOND * UPDATES_PER_BLOCK);
            block.assign(n * 2, 0.0);
            for (auto& b : sends_) b.assign(n, 0.0);
            run_echo(block, n);
            for (auto& v : block) v *= DSP_LEVEL / 32768.0;
            loops = engine_->loops();
        } else {
            frame(block);
            for (auto& v : block) v *= DSP_LEVEL / 32768.0 * gain_;
            loops = engine_->loops();
        }
        size_t n = block.size() / 2;
        double seconds = (double)n / rate;
        if (fading_) {
            double last_t = 0;
            for (size_t i = 0; i < n; i++) {
                double t = elapsed_ - fade_at_ + (double)i / rate;
                double g = std::min(1.0, std::max(0.0, 1.0 - t / fade_));
                block[2 * i] *= g;
                block[2 * i + 1] *= g;
                last_t = t;
            }
            if (last_t >= fade_) done_ = true;
        }
        out.resize(block.size());
        double peak = 0;
        for (size_t i = 0; i < block.size(); i++) {
            out[i] = (float)block[i];
            peak = std::max(peak, std::fabs(block[i]));
        }
        if (done_) return true;
        elapsed_ += seconds;
        // a track turned off still counts as sound: the song is not over while it plays
        if (muted_heard_) peak = std::max(peak, 1.0);
        muted_heard_ = false;
        if (stream_ && stream_->done) {
            done_ = true;
            return true;
        }
        if (engine_ && engine_->finished) {
            tail_ += seconds;
            if (peak < 0.0005 || tail_ >= 4.0) done_ = true;
            return true;
        }
        if (options_.loops && !fading_ && (loops >= options_.loops || elapsed_ >= 300.0)) {
            fading_ = true;
            fade_at_ = elapsed_;
            fade_ = options_.fade_seconds;
            if (!options_.fade) {
                ramp_out(out, rate);
                done_ = true;
            }
        }
        quiet_ = peak >= 0.0005 ? 0.0 : quiet_ + seconds;
        if (effect_) {
            // a sound effect is over once it has been quiet for a moment (or never sounded)
            heard_ |= peak >= 0.0005;
            if ((heard_ && quiet_ >= 0.5) || (!heard_ && quiet_ >= 2.0)) done_ = true;
            if (!fading_ && elapsed_ >= 10.0) {
                fading_ = true;
                fade_at_ = elapsed_;
                fade_ = 2.0;
            }
            return true;
        }
        if (quiet_ >= 10.0 && elapsed_ > 1.0) done_ = true;
        return true;
    }

private:
    Options options_;
    std::unique_ptr<Engine> engine_;
    bool effect_ = false, heard_ = false;
    double gain_ = 1.0;

    // JAISeMgr::checkPlayingSe: the effect program sets up its tracks; the game then writes the
    // effect's number to port 4 of its category's first track, and 1 to port 0.
    void start_effect(const JAudio& j, int cat, int num) {
        effect_ = true;
        for (int k = 0; k < 200 && !engine_->finished; k++) engine_->update();
        int slot = j.se_slot[cat];
        Track* t = engine_->root.get();
        for (int index : {(slot >> 4) & 0xF, slot & 0xF}) {
            if (!t || !t->children[index]) {
                t = nullptr;
                break;
            }
            t = t->children[index].get();
        }
        if (!t) return;
        const auto& info = j.se[cat][num];
        gain_ = info.volume;
        t->write_port_app(3, 0);
        t->write_port_app(6, 0);
        t->write_port_app(4, num);
        t->write_port_app(0, 1);
    }
    std::unique_ptr<StreamPlayer> stream_;
    double phase_ = 0.0;
    bool fading_ = false, done_ = false, muted_heard_ = false;
    double fade_ = 8.0, fade_at_ = 0, elapsed_ = 0, quiet_ = 0, tail_ = 0;
    struct Echo {
        int mode = 0;
        std::vector<double> line;  // what was stored, read back one delay later
        size_t at = 0;
        double hist[8] = {};       // the last 8 samples read, for the filter
        int to[2] = {-1, -1};
        double vol[2] = {0, 0};
        double coef[8] = {};
    };
    Echo echo_[4];
    std::vector<double> sends_[4];  // buses 0x0DC0, 0x0E20, 0x0E80, 0x0EE0: what the notes send to each line
    std::vector<double> tmp_;

    // JAudio's DSP, as Dolphin's ZeldaAudioRenderer::ApplyReverb has it: each frame reads the line's
    // stored samples, filters them (8 taps over the previous samples), adds them to the outputs, and
    // stores them again with what the notes sent.
    void run_echo(std::vector<double>& out, size_t n) {
        for (int i = 0; i < 4; i++) {
            Echo& e = echo_[i];
            if (!e.mode) continue;
            const std::vector<double>& in = sends_[i];
            for (size_t j = 0; j < n; j++) {
                double raw = e.line[e.at];
                double y = 0.0;
                for (int k = 0; k < 8; k++) y += e.hist[k] * e.coef[k];
                y = std::max(-32768.0, std::min(32767.0, y));
                for (int k = 0; k < 7; k++) e.hist[k] = e.hist[k + 1];
                e.hist[7] = raw;
                double heard = (e.mode & 1) ? y : raw;
                double kept = (e.mode & 3) ? y : raw;
                for (int k = 0; k < 2; k++)
                    if (e.to[k] >= 0 && e.vol[k]) out[2 * j + e.to[k]] += heard * e.vol[k];
                e.line[e.at] = kept + (j < in.size() ? in[j] : 0.0);
                if (++e.at >= e.line.size()) e.at = 0;
            }
        }
    }

    void frame(std::vector<double>& out) {
        // a faster tempo: the engine's updates come closer together (the notes keep their pitch)
        double per_update = rate / (UPDATES_PER_SECOND * std::max(0.05, (double)tempo));
        double step_scale = (double)RATE / rate;
        u32 muted = mute;
        long long offset = 0;
        out.clear();
        for (auto& b : sends_) b.clear();
        for (int k = 0; k < UPDATES_PER_BLOCK; k++) {
            long long count = (long long)(phase_ + per_update);
            phase_ += per_update - (double)count;
            engine_->update();
            out.resize((size_t)(offset + count) * 2, 0.0);
            for (auto& b : sends_) b.resize((size_t)(offset + count), 0.0);
            std::vector<ChannelRef> now = engine_->voices;
            for (auto& ch : now) note(*ch, offset, count, step_scale, muted, out);
            offset += count;
        }
        run_echo(out, (size_t)offset);
    }

    void note(Channel& ch, long long offset, long long count, double step_scale, u32 muted, std::vector<double>& out) {
        const Wave* w = ch.wave;
        if (!w || ch.done) return;
        double step = ch.dsp_pitch / 4096.0 * step_scale;
        double v1[6];
        for (int i = 0; i < 6; i++) v1[i] = ch.line_vol[i];
        int part = muted && ch.mgr ? ch.mgr->part : -1;
        if (part >= 0 && part < 32 && (muted >> part & 1)) {
            // silent for now: the volume ramps down, and back up once heard again
            if (ch.vol_l || ch.vol_r || (ch.has_cur && (ch.cur_l || ch.cur_r))) muted_heard_ = true;
            for (double& v : v1) v = 0.0;
        }
        tmp_.assign((size_t)std::max(0LL, count), 0.0);
        resample(*w, count, ch.pos, step, tmp_);
        double l = 0.0, r = 0.0;
        for (int i = 0; i < 6; i++) {
            double v0 = ch.has_cur ? ch.line_cur[i] : v1[i];
            ch.line_cur[i] = v1[i];
            if (!v0 && !v1[i]) continue;
            int bus = ch.line_bus[i];
            if (bus == 1 || bus == 2) {
                (bus == 1 ? l : r) += v1[i];
                for (long long j = 0; j < count; j++) {
                    double g = v0 + (v1[i] - v0) * (double)(j + 1) / (double)count;
                    out[2 * (size_t)(offset + j) + (bus - 1)] += tmp_[(size_t)j] * g;
                }
            } else if (bus >= 3 && bus <= 6) {
                std::vector<double>& d = sends_[bus - 3];
                for (long long j = 0; j < count; j++) {
                    double g = v0 + (v1[i] - v0) * (double)(j + 1) / (double)count;
                    d[(size_t)(offset + j)] += tmp_[(size_t)j] * g;
                }
            }
        }
        ch.cur_l = l;
        ch.cur_r = r;
        ch.has_cur = true;
        double pos = ch.pos + step * (double)count;
        if (w->loop) {
            if (pos >= w->loop_end) {
                double span = (double)std::max(1LL, w->loop_end - w->loop_start);
                pos = w->loop_start + floormod(pos - w->loop_start, span);
            }
        } else if (pos >= w->loop_end) {
            ch.finish();
        }
        ch.pos = pos;
    }

    // The DSP's 4-tap resampler across one update.
    static void resample(const Wave& w, long long count, double start, double step, std::vector<double>& out) {
        const std::vector<float>& data = w.pcm;
        long long last = (long long)data.size() - 1;
        if (last < 0 || count <= 0) return;
        long long s = w.loop_start, e = w.loop_end;
        long long span = std::max(1LL, e - s);
        auto idx = [&](long long k) -> long long {
            if (w.loop) {
                if (k >= e) k = s + ((k - s) % span + span) % span;
                return std::min(k, last);
            }
            return std::min(std::max(k, 0LL), last);
        };
        for (long long j = 0; j < count; j++) {
            double pos = start + step * (double)j;
            bool valid = true;
            if (w.loop) {
                if (pos >= e) pos = s + floormod(pos - s, (double)span);
            } else {
                valid = pos < e;
            }
            long long i = (long long)pos;
            long long phase = std::min(127LL, (long long)((pos - (double)i) * 128));
            const int* taps = &RESAMPLE_FILTER[4 * phase];
            double sample = data[idx(std::max(i - 1, 0LL))] * (taps[0] / 32768.0) + data[idx(i)] * (taps[1] / 32768.0) +
                            data[idx(i + 1)] * (taps[2] / 32768.0) + data[idx(i + 2)] * (taps[3] / 32768.0);
            if (!valid) sample = 0.0;
            out[(size_t)j] = sample;
        }
    }
};

class GcSet : public SoundSet {
public:
    std::shared_ptr<JAudio> jaudio;
    std::string game_code;

    GcSet(const std::string& p, const Progress& progress) {
        path = p;
        kind = "gc";
        if (progress) progress("Reading the disc's file table...");
        auto disc = std::make_shared<Disc>(p);
        game_code = disc->game_code;
        title = disc->title;
        jaudio = std::make_shared<JAudio>(disc);
        // the official names, where the decompilation has them (data/gc_names.json, by game code)
        const Json& names = resource_json("gc_names.json")[game_code];
        auto official = [&](const char* group, const std::string& key) -> std::string {
            const Json& n = names[group][key];
            return n.is_string() ? n.str() : "";
        };
        auto same = [](std::string a, std::string b) {
            auto squash = [](std::string x) {
                std::string o;
                for (char c : x)
                    if (isalnum((unsigned char)c)) o += (char)tolower((unsigned char)c);
                return o;
            };
            return squash(a) == squash(b);
        };
        int number = 0;
        for (auto& sq : jaudio->sequences) {
            number++;
            auto s = std::make_unique<GcSong>();
            s->number = number;
            std::string name = sq.first;
            size_t dot = name.rfind('.');
            s->name = dot == std::string::npos ? name : name.substr(0, dot);
            s->file = name;
            std::string o = official("sequences", s->name);
            if (!o.empty() && !same(o, s->name)) s->name += ": " + o;
            s->kind = name == jaudio->se_program ? "program" : "song";
            s->is_music = s->kind == "song";
            s->loops = s->is_music;
            s->source = "seq";
            s->seq = std::make_shared<const Bytes>(sq.second);
            s->size = (long long)sq.second.size();
            s->tracks = 1;
            put(std::move(s));
        }
        for (auto& sp : jaudio->streams) {
            number++;
            auto s = std::make_unique<GcSong>();
            s->number = number;
            std::string file = sp.substr(sp.rfind('/') + 1);
            size_t dot = file.rfind('.');
            std::string base = dot == std::string::npos ? file : file.substr(0, dot);
            s->name = "Stream " + base;
            std::string o = official("streams", base);
            if (!o.empty() && !same(o, base)) s->name += ": " + o;
            s->kind = "song";
            s->source = "stream";
            s->stream = sp;
            s->tracks = 2;
            put(std::move(s));
        }
        // the sound effects, each one asked of the effect program as the game asks for it
        std::shared_ptr<const Bytes> program;
        for (auto& sq : jaudio->sequences)
            if (sq.first == jaudio->se_program) program = std::make_shared<const Bytes>(sq.second);
        size_t effects = 0;
        if (program)
            for (size_t c = 0; c < jaudio->se.size(); c++)
                for (size_t n = 0; n < jaudio->se[c].size(); n++) {
                    std::string key = fmt("%zu-%zu", c, n);
                    bool quiet = false;  // an effect number that makes no sound when asked for alone
                    for (auto& q : names["silent"].items()) quiet |= q.str() == key;
                    if (quiet) continue;
                    auto s = std::make_unique<GcSong>();
                    s->number = ++number;
                    std::string o = official("effects", key);
                    s->name = o.empty() ? fmt("Effect %zu-%03zu", c, n) : fmt("%s (%zu-%03zu)", o.c_str(), c, n);
                    s->kind = "effect";
                    s->is_music = false;
                    s->loops = false;
                    s->source = "seq";
                    s->seq = program;
                    s->se_cat = (int)c;
                    s->se_num = (int)n;
                    s->tracks = 1;
                    add(std::move(s));
                    effects++;
                }
        log.push_back(fmt("%s: %zu sequences and %zu streams; %zu instrument banks, %zu wave systems - JAudio, the game's "
                          "own sound engine (decompiled by zeldaret)",
                          title.c_str(), jaudio->sequences.size(), jaudio->streams.size(), jaudio->banks.size(),
                          jaudio->systems.size()));
    }

    // dict assignment: a name already there keeps its place and takes the new song.
    void put(std::unique_ptr<GcSong> s) {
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

    std::string player_name(const Song& song) override {
        return static_cast<const GcSong&>(song).source == "stream" ? "Stream" : "Sequence";
    }

    Lines describe(const Song& song) override {
        auto& s = static_cast<const GcSong&>(song);
        if (s.source == "stream") {
            auto it = jaudio->disc->files.find(s.stream);
            u32 size = it == jaudio->disc->files.end() ? 0 : it->second.second;
            return {s.name, "",
                    fmt("Stream %s: %s bytes (stereo AFC ADPCM), played from its own data with its loop.", s.stream.c_str(),
                        thousands(size).c_str())};
        }
        if (s.se_cat >= 0)
            return {s.name, "",
                    fmt("Sound effect %d of category %d, asked of the effect program (%s) as the game asks for it: the "
                        "number on port 4 of the category's first track, then 1 on port 0.",
                        s.se_num, s.se_cat, jaudio->se_program.c_str()),
                    "", "Played by a port of the game's own sound engine (JAudio, as the zeldaret/tww decompilation has it)."};
        return {s.name, "",
                fmt("Sequence %s: %s bytes in the sequence archive", s.file.c_str(), thousands(s.size).c_str()), "",
                "Played by a port of the game's own sound engine (JAudio, as the zeldaret/tww decompilation has it): its "
                "tracks, instruments, oscillators and channels at the engine's own timing."};
    }

    // The root track's children (each one a part of the music) that the sequence opens in its
    // first seconds, found by running the engine without sound.
    std::vector<std::string> parts(const Song& song) override {
        auto& s = static_cast<const GcSong&>(song);
        if (s.source != "seq" || s.se_cat >= 0) return {};
        if (!s.parts_known) {
            Engine e(jaudio, s.seq);
            int highest = -1;
            for (int k = 0; k < (int)(UPDATES_PER_SECOND * 6) && !e.finished; k++) {
                e.update();
                for (int i = 0; i < 16; i++)
                    if (e.root->children[i] && i > highest) highest = i;
            }
            s.part_names = numbered_parts("Track", highest + 1);
            s.parts_known = true;
        }
        return s.part_names;
    }
    bool can_tempo(const Song& song) override { return static_cast<const GcSong&>(song).source == "seq"; }

    std::unique_ptr<Renderer> render(const Song& song, const Options& options) override {
        return std::make_unique<GcRenderer>(jaudio, static_cast<const GcSong&>(song), options);
    }
};

}  // namespace

bool is_gamecube(const Bytes& head) { return head.size() >= 0x20 && be32(&head[0x1C]) == 0xC2339F3D; }

std::unique_ptr<SoundSet> open_gamecube(const std::string& path, const Progress& progress) {
    return std::make_unique<GcSet>(path, progress);
}

}  // namespace gc
