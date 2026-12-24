// Nintendo Switch games, from the game card image (XCI) or an eShop package (NSP), with the
// user's own keys file (prod.keys, as dumped from their console; the program holds no key).
//
// XCI: a header ("HEAD" at 0x100) and an HFS0 file system whose "secure" partition holds the NCA
// files. NSP: a PFS0 file system holding the NCAs (and the tickets of titles that need them).
// An NCA's 0xC00-byte header is AES-XTS encrypted with the header key; its sections are AES-CTR
// encrypted with a key from the header's key area (decrypted with a key-area key of the NCA's key
// generation), or with the title key of its ticket. The program NCA's RomFS (in an IVFC hash tree)
// holds the game's files.
//
// Sound: Rhythm Heaven Groove's CWV files (as cwvtool by conhlee reads them): one byte a sample
// and channel, a step from a 256-value table added to the last sample; a 0x100-byte footer with
// the flags (bit 0: stereo), rate, sample count, loop start and length, volume, pitch and the
// sound's own name.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>

#include "../core/aes.h"
#include "../core/soundset.h"

namespace nx {

namespace {

// ------------------------------------------------------------------ keys

struct Keys {
    std::map<std::string, Bytes> named;     // prod.keys
    std::map<std::string, Bytes> titles;    // title.keys: rights id (hex) -> encrypted title key

    const Bytes* get(const std::string& name) const {
        auto it = named.find(name);
        return it == named.end() ? nullptr : &it->second;
    }
};

Bytes from_hex(const std::string& s) {
    Bytes out;
    auto digit = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
    for (size_t i = 0; i + 1 < s.size(); i += 2) {
        int a = digit(s[i]), b = digit(s[i + 1]);
        if (a < 0 || b < 0) return {};
        out.push_back(u8(a << 4 | b));
    }
    return out;
}

void read_key_file(const std::string& path, std::map<std::string, Bytes>& into) {
    std::string text = read_text(path);
    size_t at = 0;
    while (at < text.size()) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(at, end - at);
        at = end + 1;
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string name = lower(trim(line.substr(0, eq))), value = trim(line.substr(eq + 1));
        Bytes key = from_hex(value);
        if (!name.empty() && !key.empty()) into[name] = key;
    }
}

Keys load_keys() {
    const std::string& path = switch_keys_path();
    if (path.empty() || !file_exists(path))
        throw NeedsSwitchKeys("Switch games are encrypted: the program needs your keys file (prod.keys, dumped from "
                              "your own console) to read them. It holds no key of its own.");
    Keys k;
    read_key_file(path, k.named);
    std::string titles = path_join(path_parent(path), "title.keys");
    if (file_exists(titles)) read_key_file(titles, k.titles);
    const Bytes* header = k.get("header_key");
    if (!header || header->size() != 32)
        throw NeedsSwitchKeys("The keys file " + path_name(path) + " has no header_key: it is not a Switch keys file "
                              "(prod.keys).");
    return k;
}

// ------------------------------------------------------------------ containers

struct Entry {
    std::string name;
    u64 offset = 0, size = 0;   // in the file
};

// HFS0 (game card) or PFS0 (package) at `offset`.
std::vector<Entry> read_fs(const std::string& path, u64 offset) {
    Bytes head = read_file_part(path, offset, 16);
    if (head.size() < 16 || (memcmp(head.data(), "HFS0", 4) && memcmp(head.data(), "PFS0", 4)))
        throw Error("This Switch file's file system could not be read (no HFS0/PFS0 where it should be).");
    bool hfs = !memcmp(head.data(), "HFS0", 4);
    u32 count = le32(&head[4]), strings = le32(&head[8]);
    size_t entry = hfs ? 0x40 : 0x18;
    if (count > 100000) throw Error("This Switch file's file system is damaged.");
    Bytes table = read_file_part(path, offset + 16, count * entry + strings);
    u64 base = offset + 16 + count * entry + strings;
    std::vector<Entry> out;
    for (u32 i = 0; i < count; i++) {
        const u8* e = &table[i * entry];
        u32 name_at = le32(e + 16);
        std::string name;
        for (size_t k = count * entry + name_at; k < table.size() && table[k]; k++) name += (char)table[k];
        out.push_back({name, base + le64(e), le64(e + 8)});
    }
    return out;
}

// One NCA section, decrypted on reading.
struct Section {
    std::string path;
    u64 nca = 0;          // the NCA's offset in the file
    u64 start = 0;        // the section's offset in the NCA
    u8 key[16] = {};
    u8 ctr_high[8] = {};  // the upper half of the counter (the section's own value, reversed)
    bool plain = false;

    Bytes read(u64 offset, size_t size) const {
        u64 first = offset & ~15ULL, last = (offset + size + 15) & ~15ULL;
        Bytes data = read_file_part(path, nca + start + first, (size_t)(last - first));
        if (!plain && !data.empty()) {
            u8 counter[16];
            memcpy(counter, ctr_high, 8);
            u64 block = (start + first) >> 4;
            for (int i = 0; i < 8; i++) counter[15 - i] = u8(block >> (8 * i));
            Aes128(key).ctr(data.data(), data.size(), counter);
        }
        size_t skip = (size_t)(offset - first);
        if (skip >= data.size()) return {};
        return Bytes(data.begin() + skip, data.begin() + skip + std::min(size, data.size() - skip));
    }
};

struct Nca {
    std::string name;
    u64 offset = 0, size = 0;
    Bytes header;        // decrypted
    int type = -1;       // 0 program, 1 meta, 2 control, 3 manual, 4 data, 5 public data
    int generation = 0;  // master key index
};

// The file's NCAs, their headers decrypted.
std::vector<Nca> list_ncas(const std::string& path, const Keys& keys, std::vector<Entry>& files) {
    Bytes head = read_file_part(path, 0, 0x200);
    if (head.size() >= 0x104 && !memcmp(&head[0x100], "HEAD", 4)) {
        auto parts = read_fs(path, le64(&head[0x130]));
        auto secure = std::find_if(parts.begin(), parts.end(), [](const Entry& e) { return e.name == "secure"; });
        if (secure == parts.end()) throw Error("This game card image has no secure partition.");
        files = read_fs(path, secure->offset);
    } else {
        files = read_fs(path, 0);
    }
    std::vector<Nca> out;
    for (auto& f : files) {
        if (!ends_with(lower(f.name), ".nca") || f.size < 0xC00) continue;
        Nca n;
        n.name = f.name;
        n.offset = f.offset;
        n.size = f.size;
        n.header = read_file_part(path, f.offset, 0xC00);
        if (n.header.size() < 0xC00) continue;
        xts_decrypt(keys.get("header_key")->data(), n.header.data(), 0xC00, 0);
        if (memcmp(&n.header[0x200], "NCA3", 4)) continue;
        n.type = n.header[0x205];
        int g = std::max(n.header[0x206], n.header[0x220]);
        n.generation = g > 0 ? g - 1 : 0;
        out.push_back(std::move(n));
    }
    if (out.empty())
        throw Error("No NCA in this file could be read with these keys (are they this console's prod.keys, and new "
                    "enough for this game?).");
    return out;
}

// The NCA's section key: from its key area, or its ticket's title key.
void section_key(const std::string& path, const Keys& keys, const Nca& n, const std::vector<Entry>& files, u8 out[16]) {
    const u8* rights = &n.header[0x230];
    bool has_rights = std::any_of(rights, rights + 16, [](u8 b) { return b != 0; });
    if (has_rights) {
        std::string id;
        for (int i = 0; i < 16; i++) id += fmt("%02x", rights[i]);
        Bytes title;
        // the package's ticket, or title.keys
        for (auto& f : files)
            if (lower(f.name) == id + ".tik") {
                Bytes tik = read_file_part(path, f.offset, (size_t)std::min<u64>(f.size, 0x400));
                if (tik.size() >= 0x2C0 && le32(&tik[0]) == 0x10004 && tik[0x281] == 0)   // RSA-2048, a common ticket
                    title.assign(tik.begin() + 0x180, tik.begin() + 0x190);
            }
        if (title.empty()) {
            auto it = keys.titles.find(id);
            if (it != keys.titles.end() && it->second.size() == 16) title = it->second;
        }
        if (title.empty())
            throw Error("This title's key is not here: its ticket is not in the file and title.keys (next to prod.keys) "
                        "does not have it.");
        const Bytes* kek = keys.get(fmt("titlekek_%02x", n.generation));
        if (!kek || kek->size() != 16)
            throw NeedsSwitchKeys(fmt("The keys file has no titlekek_%02x, which this game needs (a newer prod.keys).", n.generation));
        Aes128(kek->data()).decrypt(title.data(), out);
        return;
    }
    static const char* kinds[3] = {"application", "ocean", "system"};
    int kind = std::min<int>(n.header[0x207], 2);
    std::string name = fmt("key_area_key_%s_%02x", kinds[kind], n.generation);
    const Bytes* kak = keys.get(name);
    if (!kak || kak->size() != 16)
        throw NeedsSwitchKeys("The keys file has no " + name + ", which this game needs (a newer prod.keys).");
    u8 area[64];
    memcpy(area, &n.header[0x300], 64);
    Aes128(kak->data()).decrypt_ecb(area, 64);
    memcpy(out, area + 0x20, 16);   // the CTR key
}

// ------------------------------------------------------------------ RomFS

struct RomFile {
    std::string path;
    u64 offset = 0, size = 0;   // in the section
};

std::vector<RomFile> read_romfs(const Section& sec, u64 romfs) {
    Bytes h = sec.read(romfs, 0x50);
    if (h.size() < 0x50) throw Error("The game's RomFS could not be read.");
    u64 dir_meta = le64(&h[0x18]), dir_size = le64(&h[0x20]), file_meta = le64(&h[0x38]), file_size = le64(&h[0x40]),
        data = le64(&h[0x48]);
    if (dir_size > (64u << 20) || file_size > (64u << 20)) throw Error("The game's RomFS is damaged.");
    Bytes dirs = sec.read(romfs + dir_meta, (size_t)dir_size), files = sec.read(romfs + file_meta, (size_t)file_size);
    std::vector<RomFile> out;
    std::vector<std::pair<u32, std::string>> todo = {{0, ""}};
    int guard = 0;
    while (!todo.empty() && guard++ < 1000000) {
        auto [d, prefix] = todo.back();
        todo.pop_back();
        if ((size_t)d + 24 > dirs.size()) continue;
        u32 child = le32(&dirs[d + 8]), file = le32(&dirs[d + 12]), len = le32(&dirs[d + 20]);
        std::string name((const char*)&dirs[d + 24], std::min<size_t>(len, dirs.size() - d - 24));
        std::string path = d == 0 ? "" : prefix + "/" + name;
        for (u32 f = file; f != 0xFFFFFFFF && (size_t)f + 32 <= files.size() && guard++ < 1000000;) {
            u32 nlen = le32(&files[f + 28]);
            std::string fname((const char*)&files[f + 32], std::min<size_t>(nlen, files.size() - f - 32));
            out.push_back({path + "/" + fname, romfs + data + le64(&files[f + 8]), le64(&files[f + 16])});
            f = le32(&files[f + 4]);
        }
        for (u32 c = child; c != 0xFFFFFFFF && (size_t)c + 24 <= dirs.size() && guard++ < 1000000; c = le32(&dirs[c + 4]))
            todo.push_back({c, path});
    }
    return out;
}

// ------------------------------------------------------------------ CWV

const u16 CWV_STEPS[256] = {
#include "nx_cwv_steps.inc"
};

struct CwvSong : Song {
    u64 offset = 0, file_size = 0;   // in the section
    u32 rate = 48000, count = 0, loop_start = 0, loop_end = 0;
    int channels = 1;
    float volume = 1, pitch = 1;
    std::string inner, folder, rom_path;
};

class NxSet : public SoundSet {
public:
    Section sec;
    std::string game_note;

    NxSet(const std::string& p) {
        path = p;
        kind = "switch";
        Keys keys = load_keys();
        std::vector<Entry> files;
        auto ncas = list_ncas(path, keys, files);
        auto program = std::max_element(ncas.begin(), ncas.end(), [](const Nca& a, const Nca& b) {
            return (a.type == 0) != (b.type == 0) ? a.type != 0 : a.size < b.size;
        });
        if (program->type != 0) throw Error("This Switch file holds no game program (it may be an update or extra content alone).");
        const Bytes& h = program->header;
        // the RomFS section: a file system of type 0 with an IVFC hash tree, CTR-encrypted
        int which = -1;
        for (int i = 0; i < 4; i++) {
            const u8* fs = &h[0x400 + 0x200 * i];
            if (le32(&h[0x240 + 16 * i + 4]) && fs[2] == 0 && fs[3] == 3 && !memcmp(fs + 8, "IVFC", 4)) which = i;
        }
        if (which < 0) throw Error("This game's program has no RomFS (its files) that can be read.");
        const u8* fs = &h[0x400 + 0x200 * which];
        if (fs[4] != 3 && fs[4] != 1)
            throw Error("This game's RomFS is stored as an update patch; open the game itself (the base game).");
        sec.path = path;
        sec.nca = program->offset;
        sec.start = u64(le32(&h[0x240 + 16 * which])) * 0x200;
        sec.plain = fs[4] == 1;
        for (int i = 0; i < 8; i++) sec.ctr_high[i] = fs[0x140 + 7 - i];
        if (!sec.plain) section_key(path, keys, *program, files, sec.key);
        u64 romfs = le64(fs + 8 + 0x10 + 0x18 * 5);
        auto rom = read_romfs(sec, romfs);
        if (rom.empty()) throw Error("The game's files could not be read: are the keys right for this game?");
        u64 title_id = le64(&h[0x210]);
        title = fmt("Switch game %016llX", (unsigned long long)title_id);
        if (title_id == 0x0100D9F01D474000ULL || title_id == 0x0100D9F01D475000ULL) title = "Rhythm Heaven Groove";
        game_note = fmt("NCA %s, key generation %d", program->name.c_str(), program->generation + 1);
        std::vector<RomFile> cwv;
        for (auto& f : rom)
            if (ends_with(lower(f.path), ".cwv") && f.size > 0x100) cwv.push_back(f);
        if (cwv.empty())
            throw Error("This Switch game's sound is not in a form the program knows yet (it plays Rhythm Heaven "
                        "Groove's CWV sounds).");
        std::sort(cwv.begin(), cwv.end(), [](const RomFile& a, const RomFile& b) { return a.path < b.path; });
        int number = 0;
        for (auto& f : cwv) {
            Bytes foot = sec.read(f.offset + f.size - 0x100, 0x100);
            if (foot.size() < 0x100 || (le32(&foot[0]) >> 1) != 1) continue;
            auto s = std::make_unique<CwvSong>();
            s->offset = f.offset;
            s->file_size = f.size;
            s->channels = (foot[0] & 1) ? 2 : 1;
            s->rate = le32(&foot[4]);
            s->count = le32(&foot[8]);
            // The second loop field is the loop's length (in 109 of Groove's 138 looping songs the
            // start plus it is exactly the file's end); an end point is taken only if a length
            // cannot be.
            s->loop_start = le32(&foot[16]);
            u32 loop_field = le32(&foot[20]);
            if (loop_field && (u64)s->loop_start + loop_field <= s->count) s->loop_end = s->loop_start + loop_field;
            else s->loop_end = loop_field;
            u32 v = le32(&foot[24]), pt = le32(&foot[28]);
            memcpy(&s->volume, &v, 4);
            memcpy(&s->pitch, &pt, 4);
            if (!(s->volume > 0 && s->volume <= 4)) s->volume = 1;
            if (!(s->pitch > 0.1 && s->pitch <= 8)) s->pitch = 1;
            for (int i = 0x4C; i < 0x100 && foot[i]; i++) s->inner += (char)foot[i];
            if ((u64)s->count * s->channels > f.size - 0x100 || !s->rate) continue;
            if (s->loop_end > s->count || s->loop_start >= s->loop_end) s->loop_end = 0;
            s->rom_path = f.path;
            std::string rel = starts_with(f.path, "/sound/sm/") ? f.path.substr(10) : f.path.substr(1);
            size_t slash = rel.rfind('/');
            s->folder = slash == std::string::npos ? "" : rel.substr(0, slash);
            std::string file = rel.substr(slash == std::string::npos ? 0 : slash + 1);
            file = file.substr(0, file.size() - 4);   // ".cwv"
            s->name = file;
            s->number = number++;
            s->address = f.offset;
            s->size = (long long)f.size;
            s->bank = s->folder.empty() ? "-" : s->folder;
            s->loops = s->loop_end > 0;
            s->is_music = is_music(*s);
            add(std::move(s));
        }
        int music = 0;
        for (auto& s : songs) music += s->is_music;
        log.push_back(fmt("%d sounds, %d of them music (%s)", (int)songs.size(), music, game_note.c_str()));
    }

    std::string player_name(const Song& song) override {
        auto& s = static_cast<const CwvSong&>(song);
        return s.folder.empty() ? "Sound" : s.folder;
    }

    Lines describe(const Song& song) override {
        auto& s = static_cast<const CwvSong&>(song);
        Lines l{s.name, ""};
        l.push_back("File: " + s.rom_path + (s.inner.empty() ? "" : " (its own name: " + s.inner + ")"));
        l.push_back(fmt("%s, %u Hz, %.2f seconds (%u samples)", s.channels == 2 ? "Stereo" : "Mono", s.rate,
                        (double)s.count / s.rate, s.count));
        if (s.loop_end)
            l.push_back(fmt("Loops from %.2f s back to %.2f s (samples %u to %u)%s", (double)s.loop_end / s.rate,
                            (double)s.loop_start / s.rate, s.loop_end, s.loop_start,
                            s.loop_end < s.count ? fmt(", %.2f s after the loop end", (double)(s.count - s.loop_end) / s.rate).c_str() : ""));
        else
            l.push_back("No loop: played once");
        l.push_back(fmt("Volume %.3f (the game's own, applied)%s", s.volume,
                        s.pitch != 1 ? fmt(", pitch x%.3f (applied)", s.pitch).c_str() : ""));
        l.push_back("Format: CWV, Rhythm Heaven Groove's own: one byte a sample, a step from a table (as cwvtool by "
                    "conhlee reads it)");
        l.push_back("Read from: " + game_note + ", decrypted with your keys file");
        return l;
    }

    std::unique_ptr<Renderer> render(const Song& song, const Options& options) override;

private:
    static bool is_music(const CwvSong& s) {
        std::string inner = upper(s.inner), name = lower(s.name);
        if (s.folder == "bgm" || s.folder == "showtime" || s.folder == "tutorial") return true;
        if (inner.find("ENV") != std::string::npos || inner.find("KANKYO") != std::string::npos) return false;
        if (inner.find("BGM") != std::string::npos || name.find("bgm") != std::string::npos ||
            inner.find("JINGLE") != std::string::npos)
            return true;
        double seconds = (double)s.count / s.rate;
        return seconds >= 10 && (starts_with(name, "n_") || starts_with(name, "p_") || starts_with(name, "t_"));
    }
};

class CwvRenderer : public Renderer {
public:
    CwvRenderer(const Section& sec, const CwvSong& s, const Options& o) : sec_(sec), s_(s), options_(o) {
        rate = (int)std::lround(s.rate * s.pitch);
        if (rate < 4000) rate = 4000;
    }

    bool next(std::vector<float>& out) override {
        out.clear();
        if (done_) return false;
        const int frames = 2048;
        const int ch = s_.channels;
        const float gain = s_.volume / 32768.0f;
        for (int k = 0; k < frames && !done_; k++) {
            if (pos_ == s_.loop_start && !saved_) {
                saved_ = true;
                saved_acc_[0] = acc_[0];
                saved_acc_[1] = acc_[1];
            }
            if (s_.loop_end && pos_ == s_.loop_end) {
                laps_++;
                pos_ = s_.loop_start;
                acc_[0] = saved_acc_[0];
                acc_[1] = saved_acc_[1];
            }
            if (pos_ >= s_.count) {
                done_ = true;
                break;
            }
            for (int c = 0; c < ch; c++) acc_[c] = s16(acc_[c] + (s16)CWV_STEPS[byte((u64)pos_ * ch + c)]);
            pos_++;
            float l = acc_[0] * gain, r = (ch == 2 ? acc_[1] : acc_[0]) * gain;
            if (fading_ >= 0) {
                float g = (float)std::max(0.0, 1.0 - fading_ / options_.fade_seconds);
                l *= g;
                r *= g;
                fading_ += 1.0 / rate;
                if (fading_ >= options_.fade_seconds) done_ = true;
            }
            out.push_back(l);
            out.push_back(r);
            if (s_.loop_end && options_.loops && laps_ >= options_.loops && fading_ < 0) {
                if (options_.fade) {
                    fading_ = 0;
                } else {
                    ramp_out(out, rate);
                    done_ = true;
                }
            }
        }
        elapsed_ += out.size() / 2.0 / rate;
        if (elapsed_ >= options_.max_seconds) done_ = true;
        return true;
    }

private:
    const Section& sec_;
    const CwvSong& s_;
    Options options_;
    u32 pos_ = 0;
    s16 acc_[2] = {0, 0}, saved_acc_[2] = {0, 0};
    bool saved_ = false, done_ = false;
    int laps_ = 0;
    double fading_ = -1, elapsed_ = 0;
    Bytes chunk_;
    u64 chunk_at_ = ~0ULL;

    // The sound's bytes are read (and decrypted) a chunk at a time.
    u8 byte(u64 i) {
        const u64 CHUNK = 1 << 18;
        u64 base = i & ~(CHUNK - 1);
        if (base != chunk_at_) {
            chunk_at_ = base;
            u64 total = (u64)s_.count * s_.channels;
            chunk_ = sec_.read(s_.offset + base, (size_t)std::min<u64>(CHUNK, total - base));
        }
        u64 k = i - base;
        return k < chunk_.size() ? chunk_[k] : 0;
    }
};

std::unique_ptr<Renderer> NxSet::render(const Song& song, const Options& options) {
    return std::make_unique<CwvRenderer>(sec, static_cast<const CwvSong&>(song), options);
}

}  // namespace

bool is_switch(const std::string& path, const Bytes& head) {
    std::string ext = path_ext(path);
    if (ext == ".xci" || ext == ".nsp") return true;
    return head.size() >= 0x104 && !memcmp(&head[0x100], "HEAD", 4) && head.size() >= 0x200;
}

std::unique_ptr<SoundSet> open_switch(const std::string& path) { return std::make_unique<NxSet>(path); }

}  // namespace nx
