// Rhythm Tengoku for the arcade (Sega NAOMI, the MAME set "rhytngk"), arcade.py + naomi.py: the
// cartridge's small file system, the sound list (snd_db.txt), and the game's own AICA sound driver
// run on the Highly Theoretical ARM7 + AICA emulation (native/aica, compiled in).
#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <set>

#include "../core/soundset.h"
#include "../core/zip.h"

extern "C" {
void* aica_new(void);
void aica_delete(void* state);
void aica_upload(void* state, unsigned int address, void* src, unsigned int len);
unsigned int aica_get32(void* state, unsigned int address);
void aica_set32(void* state, unsigned int address, unsigned int value);
int aica_run(void* state, int cycles, short* buffer, unsigned int samples, unsigned int* made);
void aica_reg_set(void* state, unsigned int address, unsigned int value);
void aica_read(void* state, unsigned int address, unsigned int* dest, unsigned int len);
}

namespace arcade {

namespace {

const int RATE = 44100;
const int FRAME = 735;
const u32 DATA = 0x10000;
const int LEARN = 120;

// ------------------------------------------------------------------ the M4 cartridge (naomi.py)

const int SBOXES[4][16] = {{9, 8, 2, 11, 1, 14, 5, 15, 12, 6, 0, 3, 7, 13, 10, 4},
                           {2, 10, 0, 15, 14, 1, 11, 3, 7, 12, 13, 8, 4, 9, 5, 6},
                           {4, 11, 3, 8, 7, 2, 15, 13, 1, 5, 14, 9, 6, 12, 0, 10},
                           {1, 13, 8, 2, 0, 5, 6, 14, 4, 11, 15, 10, 12, 3, 7, 9}};

u16 one_round(u16 value) {
    int nibbles[4], out[4] = {0, 0, 0, 0};
    for (int i = 0; i < 4; i++) nibbles[i] = (value >> (4 * i)) & 15;
    int aux = nibbles[3];
    for (int i = 0; i < 4; i++) {
        aux ^= SBOXES[i][nibbles[i]];
        for (int bit = 0; bit < 4; bit++) out[(i - bit) & 3] |= aux & (1 << bit);
    }
    return (u16)(out[0] | out[1] << 4 | out[2] << 8 | out[3] << 12);
}

// Decrypts whole 32-byte blocks.
Bytes decrypt(const Bytes& data, u16 k1, u16 k2) {
    Bytes out(data.size());
    for (size_t block = 0; block + 32 <= data.size(); block += 32) {
        u16 iv = 0;
        for (int i = 0; i < 16; i++) {
            u16 enc = (u16)(data[block + 2 * i] | data[block + 2 * i + 1] << 8);
            u16 dec = iv;
            iv = one_round((u16)((enc ^ iv) ^ k1)) ^ k1;
            dec ^= one_round((u16)(iv ^ k2)) ^ k2;
            out[block + 2 * i] = (u8)dec;
            out[block + 2 * i + 1] = (u8)(dec >> 8);
        }
    }
    return out;
}

bool starts(const std::string& s, const char* p) { return s.compare(0, strlen(p), p) == 0; }
bool ends(const std::string& s, const char* p) {
    size_t n = strlen(p);
    return s.size() >= n && s.compare(s.size() - n, n, p) == 0;
}

std::string latin1(const u8* p, size_t n) {
    std::string s;
    for (size_t i = 0; i < n; i++) {
        u8 c = p[i];
        if (c < 0x80) s += (char)c;
        else {
            s += (char)(0xC0 | c >> 6);
            s += (char)(0x80 | (c & 0x3F));
        }
    }
    return s;
}

class NaomiM4 {
public:
    std::unique_ptr<ZipFile> zip;
    std::vector<const ZipFile::Entry*> chips;
    u16 k1 = 0, k2 = 0;
    u64 chip_size = 0;

    explicit NaomiM4(const std::string& path) : zip(std::make_unique<ZipFile>(path)) {
        std::vector<std::string> names;
        for (auto& e : zip->entries())
            if (starts(e.name, "fpr-") && e.name.find(".ic") != std::string::npos) names.push_back(e.name);
        std::sort(names.begin(), names.end());
        for (auto& n : names) chips.push_back(zip->find(n));
        const ZipFile::Entry* pic = nullptr;
        for (auto& e : zip->entries())
            if (starts(e.name, "317-") && ends(e.name, ".ic3")) {
                pic = &e;
                break;
            }
        if (!pic || chips.empty()) throw Error("this is not a NAOMI M4 cartridge set");
        Bytes p = zip->read(*pic, 0, (size_t)pic->size);
        if (p.size() < 0x5E7) throw Error("the cartridge's security chip dump is too short");
        k1 = (u16)(p[0x5E2] << 8 | p[0x5E0]);
        k2 = (u16)(p[0x5E6] << 8 | p[0x5E4]);
        chip_size = chips[0]->size;
    }

    Bytes read(u64 offset, size_t size, bool encrypted) const {
        u64 start = offset & ~31ULL, end = (offset + size + 31) & ~31ULL;
        Bytes out;
        out.reserve((size_t)(end - start));
        u64 at = start;
        while (at < end) {
            u64 chip = at / chip_size, local = at % chip_size;
            size_t take = (size_t)std::min(end - at, chip_size - local);
            if (chip >= chips.size()) {
                out.insert(out.end(), take, 0xFF);
            } else {
                Bytes part = zip->read(*chips[chip], local, take);
                out.insert(out.end(), part.begin(), part.end());
            }
            at += take;
        }
        if (encrypted) out = decrypt(out, k1, k2);
        size_t a = std::min<size_t>(out.size(), (size_t)(offset - start)), b = std::min<size_t>(out.size(), a + size);
        return Bytes(out.begin() + a, out.begin() + b);
    }
};

// ------------------------------------------------------------------ the sound list

// Python's int(text, 0); false where it raises ValueError.
bool py_int0(const std::string& text, long long& value) {
    std::string s;
    size_t i = 0, n = text.size();
    bool neg = false;
    if (i < n && (text[i] == '+' || text[i] == '-')) neg = text[i++] == '-';
    int base = 10;
    if (i + 1 < n && text[i] == '0' && strchr("xXoObB", text[i + 1])) {
        char c = (char)tolower(text[i + 1]);
        base = c == 'x' ? 16 : c == 'o' ? 8 : 2;
        i += 2;
        if (i < n && text[i] == '_') i++;
    }
    bool last_digit = false;
    for (; i < n; i++) {
        char c = text[i];
        if (c == '_') {
            if (!last_digit) return false;
            last_digit = false;
            continue;
        }
        int d = isdigit((u8)c) ? c - '0' : isalpha((u8)c) ? tolower(c) - 'a' + 10 : 99;
        if (d >= base) return false;
        s += c;
        last_digit = true;
    }
    if (s.empty() || !last_digit) return false;
    if (base == 10 && s.size() > 1 && s[0] == '0' && s.find_first_not_of('0') != std::string::npos) return false;
    value = 0;
    for (char c : s) value = value * base + (isdigit((u8)c) ? c - '0' : tolower(c) - 'a' + 10);
    if (neg) value = -value;
    return true;
}

bool py_space(u8 c) { return c == ' ' || (c >= 9 && c <= 13) || (c >= 0x1C && c <= 0x1F) || c == 0x85 || c == 0xA0; }

struct Entry {
    bool has_id = false, id_none = true;
    long long id = 0;
    bool has_req = false;
    long long req = 0;
    std::string type;
};

// Lines of latin-1 text as str.splitlines() makes them.
std::vector<std::string> split_lines(const Bytes& text) {
    std::vector<std::string> lines;
    std::string cur;
    for (size_t i = 0; i < text.size(); i++) {
        u8 c = text[i];
        if (c == '\n' || c == '\r' || c == 0x0B || c == 0x0C || c == 0x1C || c == 0x1D || c == 0x1E || c == 0x85) {
            if (c == '\r' && i + 1 < text.size() && text[i + 1] == '\n') i++;
            lines.push_back(cur);
            cur.clear();
        } else {
            cur += (char)c;
        }
    }
    if (!cur.empty()) lines.push_back(cur);
    return lines;
}

// ------------------------------------------------------------------ songs and the set

struct ArcadeSong : Song {
    std::string kind, pack;
    long long request = 0;
    bool id_none = true;
    long long sound_id = 0;
};

class ArcadeSet : public SoundSet {
public:
    std::unique_ptr<NaomiM4> cart;
    std::map<std::string, std::pair<u64, u64>> files;
    Bytes driver;

    explicit ArcadeSet(const std::string& p) {
        path = p;
        kind = "arcade";
        cart = std::make_unique<NaomiM4>(p);
        Bytes header = cart->read(0, 0x60, true);
        size_t end = 0x50;
        for (size_t i = 0x30; i + 1 < 0x50; i++)
            if (header[i] == ' ' && header[i + 1] == ' ') {
                end = i;
                break;
            }
        title = trim(latin1(header.data() + 0x30, end - 0x30));
        if (title.empty()) title = "NAOMI game";
        scan_files();
        if (!files.count("rom/aicadrv.bin") || !files.count("rom/snd_db.txt"))
            throw Error("this NAOMI set has no AICA sound driver and sound list this program knows");
        driver = file("rom/aicadrv.bin");
        const Json& all = resource_json("rom_names.json");
        static const Json empty = Json::object();
        const Json& names = all.has("songs") ? all["songs"] : empty;
        for (auto& [pack, entries] : sound_list()) {
            if (!files.count("rom/" + pack)) continue;
            for (auto& e : entries) {
                auto s = std::make_unique<ArcadeSong>();
                s->kind = e.type == "song" ? "song" : "sfx";
                s->pack = pack;
                s->request = e.req;
                s->id_none = e.id_none;
                s->sound_id = e.id;
                std::string key = e.id_none ? "None" : std::to_string(e.id);
                std::string name;
                bool found = names.has(key);
                if (found) name = names[key].str("");
                std::string sub = std::to_string(e.id >= 0 ? e.id / 100 : -((-e.id + 99) / 100));
                if (!found && !e.id_none && e.id >= 10000 && names.has(sub)) {
                    name = names[sub].str("") + fmt("_%02lld", e.id % 100);
                    found = true;
                }
                if (!found) name = pack.substr(0, pack.size() >= 4 ? pack.size() - 4 : 0) + "_" + (e.id_none ? "test" : std::to_string(e.id));
                s->name = name;
                s->is_music = s->kind == "song";
                s->tracks = 0;
                s->bank = ends(pack, ".bin") ? pack.substr(0, pack.size() - 4) : pack;
                s->loops = s->is_music;
                add(std::move(s));
            }
        }
        std::vector<ArcadeSong*> music;
        std::set<std::string> packs;
        for (auto& s : songs) {
            auto* a = static_cast<ArcadeSong*>(s.get());
            packs.insert(a->pack);
            if (a->kind == "song") music.push_back(a);
        }
        std::stable_sort(music.begin(), music.end(), [](ArcadeSong* a, ArcadeSong* b) {
            if (a->pack != b->pack) return a->pack < b->pack;
            return a->request < b->request;
        });
        for (size_t i = 0; i < music.size(); i++) music[i]->number = (int)i + 1;
        log.push_back(title + fmt(": %zu songs and %zu sound effects in %zu sound packs (the game's own AICA sound driver, emulated)",
                                  music.size(), songs.size() - music.size(), packs.size()));
    }

    Bytes file(const std::string& name) const {
        auto [offset, size] = files.at(name);
        return cart->read(offset, (size_t)size, false);
    }

    std::string player_name(const Song& song) override {
        return static_cast<const ArcadeSong&>(song).kind == "song" ? "Music" : "Effects";
    }

    Lines describe(const Song& song) override {
        auto& s = static_cast<const ArcadeSong&>(song);
        auto [offset, size] = files.at("rom/" + s.pack);
        int t = (int)(s.request & 0xFF);
        const char* kind = t == 0xA8 ? "song" : t == 0xA9 ? "stage sound" : t == 0xAA ? "sound effect / voice" : "sound";
        return {s.name,
                "",
                "Sound number " + (s.id_none ? std::string("None") : std::to_string(s.sound_id)) + " (" + kind + ")" +
                    fmt(": request 0x%06llX - index %lld, bank 0x%02llX", s.request, s.request >> 16, (s.request >> 8) & 0xFF),
                "In the pack rom/" + s.pack + " (" + thousands((long long)size) + fmt(" bytes, at 0x%08llX in the cartridge)", offset),
                "The name is the one the same sound number has in the Game Boy Advance game.",
                "",
                title + " for Sega NAOMI. Played by the game's own sound driver (Sega AM2 AICAsoundDrv) on an emulated ARM7 and AICA "
                        "sound chip."};
    }

    std::unique_ptr<Renderer> render(const Song& song, const Options& options) override;

private:
    // {name: (offset in the cart, size)}, reading each flash chip once, from start to end.
    void scan_files() {
        const size_t chunk = 8 << 20;
        Bytes data(chunk);
        for (size_t index = 0; index < cart->chips.size(); index++) {
            u64 base = index * cart->chip_size;
            auto inf = cart->zip->open(*cart->chips[index]);
            Bytes tail;
            u64 at = 0;
            for (;;) {
                size_t got = inf->read(data.data(), chunk);
                if (!got) break;
                Bytes block = tail;
                block.insert(block.end(), data.begin(), data.begin() + got);
                u64 start = base + at - tail.size();
                const u8* b = block.data();
                size_t n = block.size();
                for (size_t i = 0; i + 4 <= n;) {
                    const void* r = memchr(b + i, 'r', n - i - 3);
                    if (!r) break;
                    i = (const u8*)r - b;
                    if (!memcmp(b + i, "rom/", 4)) {
                        if (i >= 0x80 && i + 0x80 <= n) {
                            size_t head = i - 0x80;
                            bool erased = true;
                            for (size_t k = head + 0x20; k < head + 0x80; k++)
                                if (b[k] != 0xFF) {
                                    erased = false;
                                    break;
                                }
                            if (erased) {
                                size_t len = 0;
                                while (len < 0x80 && b[i + len]) len++;
                                std::string name = latin1(b + i, len);
                                u64 size = b[head + 12] | b[head + 13] << 8 | b[head + 14] << 16 | (u64)b[head + 15] << 24;
                                files.emplace(name, std::make_pair(start + head + 0x100, size));
                            }
                        }
                    }
                    i++;
                }
                tail.assign(block.end() - std::min<size_t>(block.size(), 0x200), block.end());
                at += got;
            }
        }
    }

    std::vector<std::pair<std::string, std::vector<Entry>>> sound_list() {
        Bytes text = file("rom/snd_db.txt");
        std::vector<std::pair<std::string, std::map<long long, Entry>>> packs;   // in order of first naming
        std::map<std::string, std::string> names;
        auto find_pack = [&](const std::string& name) -> std::map<long long, Entry>* {
            for (auto& p : packs)
                if (p.first == name) return &p.second;
            return nullptr;
        };
        for (auto& line : split_lines(text)) {
            if (line.compare(0, 4, "pack")) continue;
            size_t i = 4;
            size_t d0 = i;
            while (i < line.size() && isdigit((u8)line[i])) i++;
            if (i == d0 || i >= line.size() || line[i] != '.') continue;
            std::string number = line.substr(d0, i - d0);
            i++;
            auto value_at = [&](size_t from, std::string& v) {
                size_t j = from;
                while (j < line.size() && !py_space((u8)line[j])) j++;
                v = line.substr(from, j - from);
                return !v.empty();
            };
            std::string value;
            if (line.compare(i, 5, "name=") == 0 && value_at(i + 5, value)) {
                std::string name = latin1((const u8*)value.data(), value.size());
                names[number] = name;
                if (auto* p = find_pack(name)) p->clear();
                else packs.push_back({name, {}});
                continue;
            }
            size_t e0 = i;
            while (i < line.size() && isdigit((u8)line[i])) i++;
            if (i == e0 || i >= line.size() || line[i] != '.') continue;
            long long entry_no = std::stoll(line.substr(e0, i - e0));
            i++;
            std::string field;
            for (const char* f : {"id", "req", "type"})
                if (line.compare(i, strlen(f) + 1, std::string(f) + "=") == 0) {
                    field = f;
                    break;
                }
            if (field.empty() || !value_at(i + field.size() + 1, value)) continue;
            if (!names.count(number)) continue;
            auto* p = find_pack(names[number]);
            Entry& e = (*p)[entry_no];
            if (field == "type") {
                e.type = value;
            } else {
                long long v;
                bool ok = py_int0(value, v);
                if (field == "id") {
                    e.has_id = true;
                    e.id_none = !ok;
                    e.id = ok ? v : 0;
                } else {
                    e.has_req = true;
                    e.req = ok ? v : 0;
                }
            }
        }
        std::vector<std::pair<std::string, std::vector<Entry>>> out;
        for (auto& [name, entries] : packs) {
            std::vector<Entry> list;
            for (auto& [k, e] : entries)
                if (e.has_req) list.push_back(e);
            out.push_back({name, list});
        }
        return out;
    }
};

// ------------------------------------------------------------------ the renderer

class ArcadeRenderer : public Renderer {
public:
    ArcadeRenderer(ArcadeSet& set, const ArcadeSong& song, const Options& options) : set_(set), options_(options) {
        hq = options.hq;
        rate = hq ? 48000 : RATE;
        state_ = aica_new();
        if (!state_) throw Error("the AICA sound emulation could not start");
        aica_upload(state_, 0, set.driver.data(), (unsigned)set.driver.size());
        run((int)(RATE * 0.3));
        aica_reg_set(state_, 0x2800, 0x000F);
        hold_ = song.kind == "sfx" ? 1.0 : 2.5;
        load_pack(song.pack);
        command((u32)song.request);
    }
    ~ArcadeRenderer() override {
        if (state_) aica_delete(state_);
    }

    bool next(std::vector<float>& out) override {
        out.clear();
        if (done_ || elapsed_ >= options_.max_seconds) return false;
        std::vector<double> block = frame();
        size_t n = block.size() / 2;
        if (!n) return false;
        double seconds = (double)n / rate;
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
        if (options_.loops && !fading_ && (loops_ >= options_.loops || elapsed_ >= 300.0)) {
            fading_ = true;
            fade_at_ = elapsed_;
            if (!options_.fade) {
                ramp_out(out, rate);
                done_ = true;
            }
        }
        quiet_ = peak >= 0.002 ? 0.0 : quiet_ + seconds;
        if (quiet_ >= hold_ && elapsed_ > 1.0) done_ = true;
        return true;
    }

private:
    ArcadeSet& set_;
    Options options_;
    void* state_ = nullptr;
    double hold_ = 2.5;
    bool done_ = false, fading_ = false;
    double elapsed_ = 0, fade_at_ = 0, quiet_ = 0;
    long long loops_ = 0;
    // the loop watch
    long long frames_ = 0, last_loop_ = 0;
    bool have_slot_ = false;
    int slot_ = 0;
    std::vector<std::pair<int, std::set<u32>>> moves_;
    u32 start_ = 0, last_ptr_ = 0, lo_ = 0, hi_ = 0;
    // the resampler
    double history_[8] = {0};
    double phase_ = 0.0;

    u32 get(u32 a) { return aica_get32(state_, a); }
    void set(u32 a, u32 v) { aica_set32(state_, a, v); }

    void run(int samples) {
        std::vector<short> buf(samples * 2);
        int done = 0;
        while (done < samples) {
            unsigned made = 0;
            aica_run(state_, 0x7FFFFFFF, buf.data() + done * 2, std::min(4096, samples - done), &made);
            if (!made) break;
            done += made;
        }
    }

    void command(u32 word) {
        u32 i = get(0x44) & 0xFC;
        for (int k = 0; k < 64; k++) {
            if (!get(0x400 + i)) break;
            i = (i + 4) & 0xFF;
        }
        set(0x400 + i, word);
    }

    void load_pack(const std::string& pack) {
        u32 base = get(0xC280);
        if (!base) base = DATA;
        Bytes data = set_.file("rom/" + pack);
        aica_upload(state_, base, data.data(), (unsigned)data.size());
        lo_ = base;
        hi_ = base + (u32)data.size();
        set(0x60, 1);
        for (int k = 1; k < 8; k++) set(0x60 + 4 * k, 0xFFFFFFFF);
        set(0xB0, 0);
        command(0x000018A0);
        for (int k = 0; k < 50; k++) {
            run(441);
            if (get(0xB4)) break;
        }
        set(0xB0, 1);
        for (int k = 0; k < 50; k++) {
            run(441);
            if (!get(0xB4)) break;
        }
    }

    std::vector<double> frame() {
        short buf[FRAME * 2];
        int done = 0;
        while (done < FRAME) {
            unsigned made = 0;
            aica_run(state_, 0x7FFFFFFF, buf + done * 2, FRAME - done, &made);
            if (!made) break;
            done += made;
        }
        std::vector<double> block(done * 2);
        for (int i = 0; i < done * 2; i++) block[i] = buf[i] / 32768.0;
        watch_loop();
        return hq ? resample(block) : block;
    }

    void watch_loop() {
        long long n = ++frames_;
        u32 words[0x100];
        aica_read(state_, 0xF400, words, 0x400);
        if (!have_slot_) {
            for (int i = 0; i < 0x100; i++) {
                if (words[i] >= lo_ && words[i] < hi_) {
                    auto it = std::find_if(moves_.begin(), moves_.end(), [i](auto& m) { return m.first == i; });
                    if (it == moves_.end()) {
                        moves_.push_back({i, {}});
                        it = moves_.end() - 1;
                    }
                    it->second.insert(words[i]);
                }
            }
            if (n >= LEARN && !moves_.empty()) {
                size_t best = 0;
                for (size_t k = 1; k < moves_.size(); k++)
                    if (moves_[k].second.size() > moves_[best].second.size()) best = k;
                slot_ = moves_[best].first;
                start_ = *moves_[best].second.begin();
                last_ptr_ = words[slot_];
                have_slot_ = true;
            }
            return;
        }
        long long pointer = words[slot_];
        long long last = last_ptr_;
        last_ptr_ = (u32)pointer;
        long long half = last - (long long)start_;
        half = half >= 0 ? half / 2 : -((-half + 1) / 2);   // Python's //
        if (pointer < last && last - pointer > half && n - last_loop_ >= 60) {
            last_loop_ = n;
            loops_++;
        }
    }

    std::vector<double> resample(const std::vector<double>& block) {
        size_t n = block.size() / 2;
        std::vector<double> data(8 + block.size());
        std::copy(history_, history_ + 8, data.begin());
        std::copy(block.begin(), block.end(), data.begin() + 8);
        size_t frames = n + 4;
        double step = (double)RATE / rate;
        // numpy.arange(phase, n, step)
        std::vector<double> positions;
        double len = std::ceil(((double)n - phase_) / step);
        if (len > 0) {
            size_t count = (size_t)len;
            double first = phase_, delta = (phase_ + step) - phase_;
            positions.resize(count);
            positions[0] = first;
            if (count > 1) positions[1] = first + delta;
            for (size_t i = 2; i < count; i++) positions[i] = first + (double)i * delta;
        }
        phase_ = !positions.empty() ? positions.back() + step - (double)n : phase_ - (double)n;
        std::vector<double> out(positions.size() * 2);
        for (size_t k = 0; k < positions.size(); k++) {
            double p = positions[k];
            long long i = (long long)p;
            double t = p - (double)i;
            i += 2;
            for (int ch = 0; ch < 2; ch++) {
                auto at = [&](long long j) { return data[(size_t)j * 2 + ch]; };
                double y0 = at(i - 1), y1 = at(i), y2 = at(i + 1), y3 = at(std::min<long long>(i + 2, (long long)frames - 1));
                double c1 = 0.5 * (y2 - y0);
                double c2 = y0 - 2.5 * y1 + 2.0 * y2 - 0.5 * y3;
                double c3 = 0.5 * (y3 - y0) + 1.5 * (y1 - y2);
                out[2 * k + ch] = ((c3 * t + c2) * t + c1) * t + y1;
            }
        }
        std::copy(data.end() - 8, data.end(), history_);
        return out;
    }
};

std::unique_ptr<Renderer> ArcadeSet::render(const Song& song, const Options& options) {
    return std::make_unique<ArcadeRenderer>(*this, static_cast<const ArcadeSong&>(song), options);
}

}  // namespace

bool is_arcade_set(const std::string& path) {
    std::string lower = path;
    for (auto& c : lower) c = (char)tolower((u8)c);
    if (!ends(lower, ".zip")) return false;
    try {
        ZipFile zip(path);
        bool fpr = false, pic = false;
        for (auto& e : zip.entries()) {
            fpr |= starts(e.name, "fpr-");
            pic |= starts(e.name, "317-");
        }
        return fpr && pic;
    } catch (const Error&) {
        return false;
    }
}

std::unique_ptr<SoundSet> open_arcade(const std::string& path) { return std::make_unique<ArcadeSet>(path); }

}  // namespace arcade
