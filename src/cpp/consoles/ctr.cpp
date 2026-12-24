// Nintendo 3DS games (decrypted .3ds / .cci ROMs), as ctr.py reads them: the sound archive's
// sequences, wave sounds and streams (and Pokemon X/Y's cries), played by the NintendoWare engine
// of nw4r.cpp (the 3DS's nw::snd is the Wii library's descendant).
#include <cmath>
#include <map>
#include <unordered_map>

#include "nw4r.h"

namespace ctr {

using namespace nw4r;

std::vector<std::vector<float>> decode_aac(const u8* data, size_t size, long long& rate);   // aac.cpp

namespace {

const int DSP_RATE = 32728;
const int DSP_FRAME = 160;
const int STRM_INFO = 0x2201, WAVE_INFO = 0x2202, SEQ_INFO = 0x2203;
const int FILE_INTERNAL = 0x220C, FILE_EXTERNAL = 0x220D;

bool is_sfx(const std::string& name) {
    static const char* tokens[5] = {"SE", "SFX", "SYS", "VOICE", "VO"};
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

struct ShortRead {};   // Python's struct.error

// A little-endian view (of the mapped ROM or a part of it).
struct Raw {
    const u8* p = nullptr;
    size_t n = 0;
    void need(size_t i, size_t k) const {
        if (i + k > n || i + k < i) throw ShortRead();
    }
    u8 at(size_t i) const {
        need(i, 1);
        return p[i];
    }
    u32 u32_at(size_t i) const {
        need(i, 4);
        return le32(p + i);
    }
    int s32_at(size_t i) const { return (int)u32_at(i); }
    u16 u16_at(size_t i) const {
        need(i, 2);
        return le16(p + i);
    }
    u64 u64_at(size_t i) const {
        need(i, 8);
        return le64(p + i);
    }
    Raw sub(size_t at, size_t len) const {
        if (at > n) return {p + n, 0};
        return {p + at, std::min(len, n - at)};
    }
    bool starts(size_t at, const char* magic) const {
        size_t k = strlen(magic);
        return at + k <= n && !memcmp(p + at, magic, k);
    }
};

// (type id, absolute offset or -1) of a reference at `at`, relative to `base` (else `at`).
struct Ref {
    int type;
    long long at;
};
Ref ref(const Raw& b, size_t at, long long base = -1) {
    int off = b.s32_at(at + 4);
    return {b.u16_at(at), off == -1 ? -1 : (base < 0 ? (long long)at : base) + off};
}
std::vector<Ref> ref_table(const Raw& b, size_t at) {
    std::vector<Ref> out;
    for (u32 i = 0, c = b.u32_at(at); i < c; i++) out.push_back(ref(b, at + 4 + 8 * i, at));
    return out;
}

using Flags = std::map<int, u32>;
Flags flag_params(const Raw& b, size_t at) {
    u32 mask = b.u32_at(at);
    Flags values;
    size_t p = at + 4;
    for (int bit = 0; bit < 32; bit++)
        if (mask >> bit & 1) {
            values[bit] = b.u32_at(p);
            p += 4;
        }
    return values;
}
u32 get(const Flags& f, int k, u32 def) {
    auto it = f.find(k);
    return it == f.end() ? def : it->second;
}
float bits_float(u32 v) {
    float f;
    memcpy(&f, &v, 4);
    return f;
}

std::map<int, size_t> blocks(const Raw& b, size_t at) {
    std::map<int, size_t> out;
    for (u32 i = 0, c = b.u16_at(at + 0x10); i < c; i++) {
        size_t e = at + 0x14 + 12 * i;
        int off = b.s32_at(e + 4);
        if (off != -1) out[b.u16_at(e)] = at + off + 8;
    }
    return out;
}
size_t block(const Raw& b, size_t at, int type) {
    auto bl = blocks(b, at);
    auto it = bl.find(type);
    if (it == bl.end()) throw ShortRead();
    return it->second;
}

std::string utf16(const Raw& b, size_t at, size_t bytes) {
    b.need(at, bytes);
    std::wstring w;
    for (size_t i = 0; i + 1 < bytes; i += 2) w.push_back((wchar_t)le16(b.p + at + i));
    return narrow(w);
}

std::string cstring(const Raw& b, size_t at, size_t max) {
    Raw s = b.sub(at, max);
    size_t end = 0;
    while (end < s.n && s.p[end]) end++;
    return latin1_to_utf8(s.p, end);
}

// ------------------------------------------------------------------ the ROM

using Files = std::vector<std::pair<std::string, std::pair<u64, u64>>>;

Files romfs_files(const Raw& rom) {
    if (!rom.starts(0x100, "NCSD")) throw Error("not a 3DS ROM image (NCSD)");
    size_t ncch = (size_t)rom.u32_at(0x120) * 0x200;
    if (!rom.starts(ncch + 0x100, "NCCH")) throw Error("the ROM's first partition is not an NCCH");
    size_t romfs = ncch + (size_t)rom.u32_at(ncch + 0x1B0) * 0x200;
    // Decrypted copies usually say so (NoCrypto, flag 0x04); some decrypting tools leave the flag
    // as it was, so a RomFS that reads plainly counts as decrypted too.
    if (!rom.starts(romfs, "IVFC")) {
        if (!(rom.at(ncch + 0x18F) & 4)) throw Error("this 3DS ROM is encrypted; open a decrypted copy (as Citra/Azahar use)");
        throw Error("the ROM has no RomFS");
    }
    size_t blk = (size_t)1 << rom.u32_at(romfs + 0x4C);
    size_t lv3 = romfs + ((0x60 + blk - 1) & ~(blk - 1));
    size_t dirs = lv3 + rom.u32_at(lv3 + 0x0C), metas = lv3 + rom.u32_at(lv3 + 0x1C), data = lv3 + rom.u32_at(lv3 + 0x24);
    Files out;
    std::function<void(u32, const std::string&, int)> walk = [&](u32 d, const std::string& path, int depth) {
        if (depth > 32) return;
        u32 n = rom.u32_at(dirs + d + 0x14);
        std::string name = utf16(rom, dirs + d + 0x18, n);
        std::string here = d ? path + name + "/" : "";
        u32 f = rom.u32_at(dirs + d + 0x0C);
        while (f != 0xFFFFFFFF) {
            size_t e = metas + f;
            u32 fn = rom.u32_at(e + 0x1C);
            out.push_back({here + utf16(rom, e + 0x20, fn), {data + rom.u64_at(e + 8), rom.u64_at(e + 0x10)}});
            f = rom.u32_at(e + 4);
        }
        u32 c = rom.u32_at(dirs + d + 8);
        while (c != 0xFFFFFFFF) {
            walk(c, here, depth + 1);
            c = rom.u32_at(dirs + c + 4);
        }
    };
    walk(0, "", 0);
    return out;
}

WaveRef read_cwav(const Raw& b, size_t at);

class Csar {
public:
    Raw rom, b;
    std::unordered_map<std::string, std::pair<u64, u64>> fs;
    std::string path, root;
    size_t strings = 0;
    std::vector<Ref> sounds, banks, wave_archives, groups, file_table;
    std::unordered_map<long long, std::pair<u64, u64>> index;
    WaveCache<std::pair<long long, long long>> waves;

    Csar(Raw rom_, const Files& files, const std::string& path_) : rom(rom_), path(path_) {
        for (auto& f : files) fs[f.first] = f.second;
        auto [offset, size] = fs[path];
        size_t slash = path.rfind('/');
        root = (slash == std::string::npos ? std::string() : path.substr(0, slash)) + "/";
        b = rom.sub(offset, size);
        if (!b.starts(0, "CSAR")) throw Error(path + " is not a CTR sound archive");
        auto bl = blocks(b, 0);
        size_t strg = bl.at(0x2000), info = bl.at(0x2001);
        strings = ref(b, strg, strg).at;
        Ref refs[8];
        for (int i = 0; i < 8; i++) refs[i] = ref(b, info + 8 * i, info);
        if (refs[0].at >= 0) sounds = ref_table(b, refs[0].at);
        if (refs[2].at >= 0) banks = ref_table(b, refs[2].at);
        if (refs[3].at >= 0) wave_archives = ref_table(b, refs[3].at);
        if (refs[4].at >= 0) groups = ref_table(b, refs[4].at);
        if (refs[6].at >= 0) file_table = ref_table(b, refs[6].at);
        index_groups();
        auto fb = bl.find(0x2002);
        if (fb != bl.end()) index_internal(offset, fb->second);
    }

    // "" stands for None.
    std::string string(long long i) const {
        if (i < 0 || i >= (long long)b.u32_at(strings)) return "";
        size_t e = strings + 4 + 12 * i;
        size_t at = strings + b.s32_at(e + 4);
        return cstring(b, at, b.u32_at(e + 8));
    }
    long long string_id(const Flags& f) const {
        auto it = f.find(0);
        return it == f.end() ? -1 : (long long)it->second;
    }

    void index_groups() {
        for (auto& g : groups) {
            if (g.at < 0) continue;
            std::string name = string(string_id(flag_params(b, g.at + 4)));
            if (name.empty()) continue;
            auto entry = fs.find(root + "group/" + name + ".bcgrp");
            if (entry == fs.end()) continue;
            size_t go = entry->second.first;
            if (!rom.starts(go, "CGRP")) continue;
            Raw head = rom.sub(go, 0x40);
            auto gb = blocks(head, 0);
            size_t info = go + gb.at(0x7800), data = go + gb.at(0x7801);
            for (u32 i = 0, c = rom.u32_at(info); i < c; i++) {
                size_t ea = info + rom.s32_at(info + 4 + 8 * i + 4);
                u32 fid = rom.u32_at(ea);
                int off = rom.s32_at(ea + 8);
                u32 sz = rom.u32_at(ea + 12);
                if (off != -1 && !index.count(fid)) index[fid] = {data + off, sz};
            }
        }
    }

    void index_internal(size_t offset, size_t file_block) {
        for (size_t fid = 0; fid < file_table.size(); fid++) {
            long long at = file_table[fid].at;
            if (at < 0 || index.count(fid)) continue;
            Ref r = ref(b, at);
            if (r.type != FILE_INTERNAL || r.at < 0 || (size_t)r.at + 12 > b.n) continue;
            int off = b.s32_at(r.at + 4);
            u32 size = b.u32_at(r.at + 8);
            if (off == -1 || !size || file_block + off + size > b.n) continue;
            if (b.p[file_block + off] != 'C') continue;
            index[fid] = {offset + file_block + off, size};
        }
    }

    // The bytes of file `fid` (from its group), or of the external file it names; n == 0 for none.
    bool file(long long fid, Raw& out) const {
        auto it = index.find(fid);
        if (it != index.end()) {
            out = rom.sub(it->second.first, it->second.second);
            return true;
        }
        std::string p = external_path(fid);
        if (!p.empty()) {
            auto& e = fs.at(p);
            out = rom.sub(e.first, e.second);
            return true;
        }
        return false;
    }

    std::string external_path(long long fid) const {
        std::string ext = external(fid);
        if (ext.empty()) return "";
        size_t slash = ext.rfind('/');
        std::string candidates[2] = {root + ext, root + "aac/" + (slash == std::string::npos ? ext : ext.substr(slash + 1))};
        for (auto& c : candidates)
            if (fs.count(c)) return c;
        return "";
    }

    std::string external(long long fid) const {
        if (fid < 0 || (size_t)fid >= file_table.size() || file_table[fid].at < 0) return "";
        Ref r = ref(b, file_table[fid].at);
        if (r.type != FILE_EXTERNAL || r.at < 0) return "";
        return cstring(b, r.at, 256);
    }

    long long war_file(long long war) const {
        if (war < 0 || (size_t)war >= wave_archives.size() || wave_archives[war].at < 0) return -1;
        return b.u32_at(wave_archives[war].at);
    }
    long long bank_file(long long bank) const {
        if (bank < 0 || (size_t)bank >= banks.size() || banks[bank].at < 0) return -1;
        return b.u32_at(banks[bank].at);
    }

    WaveRef wave(long long war, long long idx) {
        return waves.get({war, idx}, [&]() -> WaveRef {
            long long fid = war_file(war);
            Raw data;
            if (fid < 0 || !file(fid, data) || !data.starts(0, "CWAR")) return nullptr;
            auto bl = blocks(data, 0);
            size_t info = bl.at(0x6800), body = bl.at(0x6801);
            if (idx < 0 || idx >= (long long)data.u32_at(info)) return nullptr;
            int off = data.s32_at(info + 4 + 12 * idx + 4);
            if (off == -1) return nullptr;
            return read_cwav(data, body + off);
        });
    }
};

std::vector<float> decode_channel(const Raw& b, int enc, size_t start, long long samples, long long adpcm_at) {
    std::vector<float> out;
    if (samples < 0) samples = 0;
    Raw src = b.sub(start, b.n);
    if (enc == 2) {
        int16_t coefs[16];
        for (int k = 0; k < 16; k++) coefs[k] = (int16_t)b.u16_at(adpcm_at + 2 * k);
        int yn1 = (s16)b.u16_at(adpcm_at + 0x22), yn2 = (s16)b.u16_at(adpcm_at + 0x24);
        for (s16 v : decode_dsp_adpcm(src.p, src.n, samples, coefs, yn1, yn2)) out.push_back((float)v / 32768.0f);
    } else if (enc == 1) {
        size_t n = std::min<size_t>(src.n / 2, (size_t)samples);
        for (size_t i = 0; i < n; i++) out.push_back((float)(s16)le16(src.p + 2 * i) / 32768.0f);
    } else if (enc == 0) {
        size_t n = std::min<size_t>(src.n, (size_t)samples);
        for (size_t i = 0; i < n; i++) out.push_back((float)(int8_t)src.p[i] / 128.0f);
    } else {
        out.assign((size_t)samples, 0.0f);   // IMA ADPCM waves are rare; left silent
    }
    return out;
}

WaveRef read_cwav(const Raw& b, size_t at) {
    auto bl = blocks(b, at);
    size_t info = bl.at(0x7000), data = bl.at(0x7001);
    int enc = b.at(info), loop = b.at(info + 1);
    long long rate = b.u32_at(info + 4), loop_start = b.u32_at(info + 8), loop_end = b.u32_at(info + 12);
    std::vector<std::vector<float>> channels;
    for (auto& r : ref_table(b, info + 0x14)) {
        if (r.at < 0) continue;
        long long sample = ref(b, r.at, data).at;
        long long adpcm = ref(b, r.at + 8, r.at).at;
        auto pcm = decode_channel(b, enc, (size_t)sample, loop_end, adpcm);
        if ((long long)pcm.size() < loop_end + 3) pcm.resize((size_t)(loop_end + 3), 0.0f);
        channels.push_back(std::move(pcm));
    }
    return std::make_shared<Wave>(std::move(channels), rate, loop, loop_start, loop_end);
}

class CtrBank {
public:
    CtrBank(Csar& csar, Raw data) : csar_(csar), b_(data) {
        size_t info = block(data, 0, 0x5800);
        long long w = ref(data, info).at;
        long long insts = ref(data, info + 8, info).at;
        if (w >= 0)
            for (u32 i = 0, c = data.u32_at(w); i < c; i++) waves_.push_back({data.u32_at(w + 4 + 8 * i) & 0xFFFFFF, data.u32_at(w + 8 + 8 * i)});
        if (insts >= 0) instruments_ = ref_table(data, insts);
    }

    bool instrument(long long prg, int key, int velocity, Inst& out) {
        if (prg < 0) prg += (long long)instruments_.size();
        if (prg < 0 || prg >= (long long)instruments_.size() || instruments_[prg].at < 0) return false;
        long long key_region = select(instruments_[prg].at, key);
        if (key_region < 0) return false;
        long long vel = select(key_region, velocity);
        if (vel < 0) return false;
        const Raw& b = b_;
        u32 wave_index = b.u32_at(vel);
        Flags f = flag_params(b, vel + 4);
        int org = get(f, 0, 60) & 0xFF, vol = get(f, 1, 127) & 0xFF, pan = get(f, 2, 64) & 0xFF;
        double tune = bits_float(get(f, 3, 0x3F800000));
        int a = 127, d = 127, s = 127, h = 0, r = 127;
        auto it = f.find(9);
        if (it != f.end() && it->second != 0xFFFFFFFF) {
            long long adshr = ref(b, vel + it->second).at;
            if (adshr >= 0) {
                a = b.at(adshr);
                d = b.at(adshr + 1);
                s = b.at(adshr + 2);
                h = b.at(adshr + 3);
                r = b.at(adshr + 4);
            }
        }
        if (wave_index >= waves_.size()) return false;
        out.wave = csar_.wave(waves_[wave_index].first, waves_[wave_index].second);
        out.a = a;
        out.d = d;
        out.s = s;
        out.r = r;
        out.org = org;
        out.vol = vol;
        out.pan = pan;
        out.tune = 0.01 < tune && tune < 100 ? tune : 1.0;
        out.hold = h;
        return true;
    }

private:
    Csar& csar_;
    Raw b_;
    std::vector<std::pair<long long, long long>> waves_;
    std::vector<Ref> instruments_;

    long long select(size_t at, int value) {
        const Raw& b = b_;
        Ref r = ref(b, at);
        if (r.at < 0) return -1;
        size_t target = r.at;
        if (r.type == 0x6000) return ref(b, target).at;
        if (r.type == 0x6002) {
            int first = b.at(target), last = b.at(target + 1);
            if (!(first <= value && value <= last)) return -1;
            return ref(b, target + 4 + 8 * (value - first), target).at;
        }
        if (r.type == 0x6001) {
            u32 n = b.u32_at(target);
            size_t refs = target + 4 + ((n + 3) & ~3u);
            for (u32 i = 0; i < n; i++) {
                int v = b.at(target + 4 + i);
                if ((v & 0x80 ? v - 256 : v) >= value) return ref(b, refs + 8 * i, target).at;
            }
            return -1;
        }
        return -1;
    }
};

// ------------------------------------------------------------------ songs

enum { SRC_SEQ, SRC_WSD, SRC_STRM, SRC_CRY };

struct CtrSong : Song {
    Csar* csar = nullptr;
    int index = 0, source = SRC_SEQ;
    long long file_id = -1, player_id = 0, data_offset = 0, alloc_track = 1, sub_no = 0, bank_no = -1;
    int vol = 127, pan_mode = 0, pan_curve = 0, player_priority = 64, channel_priority = 64;
    bool has_loop = false;
    long long loop_from = 0, loop_to = 0;
    // cries
    size_t cry_at = 0, cry_size = 0;

    bool wsd(WaveRef& wave, WsdParams& p) const {
        Raw b;
        if (!csar->file(file_id, b) || !b.starts(0, "CWSD")) return false;
        size_t info = block(b, 0, 0x6800);
        long long waves = ref(b, info).at;
        long long items = ref(b, info + 8, info).at;
        auto table = ref_table(b, items);
        if (sub_no >= (long long)table.size() || table[sub_no].at < 0) return false;
        size_t item = table[sub_no].at;
        long long winfo = ref(b, item).at;
        long long notes = ref(b, item + 16, item).at;
        Flags wf;
        if (winfo >= 0) wf = flag_params(b, winfo);
        p.pitch = bits_float(get(wf, 1, 0x3F800000));
        p.pan = get(wf, 0, 64) & 0xFF;
        p.main_send = 127;
        p.attack = p.decay = p.sustain = p.release = 127;
        p.hold = 0;
        auto it = wf.find(9);
        if (it != wf.end() && it->second != 0xFFFFFFFF) {
            long long adshr = ref(b, winfo + it->second).at;
            if (adshr >= 0) {
                p.attack = b.at(adshr);
                p.decay = b.at(adshr + 1);
                p.sustain = b.at(adshr + 2);
                p.hold = b.at(adshr + 3);
                p.release = b.at(adshr + 4);
            }
        }
        if (notes < 0) return false;
        auto note_table = ref_table(b, notes);
        if (note_table.empty() || note_table[0].at < 0) return false;
        u32 wave_index = b.u32_at(note_table[0].at);
        long long war = b.u32_at(waves + 4 + 8 * wave_index) & 0xFFFFFF;
        long long idx = b.u32_at(waves + 8 + 8 * wave_index);
        wave = csar->wave(war, idx);
        return true;
    }
};

std::vector<std::pair<size_t, size_t>> garc_entries(const Raw& rom, size_t at, bool& ok) {
    std::vector<std::pair<size_t, size_t>> out;
    ok = false;
    try {
        u32 head = rom.u32_at(at + 4);
        size_t data = at + rom.u32_at(at + 0x10);
        size_t p = at + head;
        if (!rom.starts(p, "OTAF")) return out;
        p += rom.u32_at(p + 4);
        if (!rom.starts(p, "BTAF")) return out;
        u32 count = rom.u32_at(p + 8);
        size_t q = p + 12;
        for (u32 k = 0; k < count; k++) {
            u32 bits = rom.u32_at(q);
            q += 4;
            bool have = false;
            std::pair<size_t, size_t> first;
            for (int j = 0; j < 32; j++)
                if (bits >> j & 1) {
                    if (!have) {
                        first = {data + rom.u32_at(q), rom.u32_at(q + 8)};
                        have = true;
                    }
                    q += 12;
                }
            if (have) out.push_back(first);
        }
        ok = true;
    } catch (const ShortRead&) {
        out.clear();
    }
    return out;
}

class CtrSet : public SoundSet {
public:
    std::unique_ptr<MappedFile> file_;
    Raw rom;
    Files files;
    std::unique_ptr<Csar> csar;
    std::string game_code, cry_pack;

    explicit CtrSet(const std::string& p) {
        path = p;
        kind = "ctr";
        file_ = std::make_unique<MappedFile>(p);
        rom = {file_->data(), file_->size()};
        try {
            open();
        } catch (const ShortRead&) {
            throw Error("the 3DS ROM is cut short or damaged");
        }
    }

    void open() {
        files = romfs_files(rom);
        std::string archive;
        for (auto& f : files)
            if (ends_with(lower(f.first), ".bcsar")) {
                archive = f.first;
                break;
            }
        if (archive.empty()) throw Error("this 3DS game has no sound archive (.bcsar)");
        csar = std::make_unique<Csar>(rom, files, archive);
        size_t ncch = (size_t)rom.u32_at(0x120) * 0x200;
        game_code = cstring(rom, ncch + 0x150, 16);
        title = path_stem(path);
        int counts[3] = {0, 0, 0};
        for (size_t i = 0; i < csar->sounds.size(); i++) {
            long long at = csar->sounds[i].at;
            if (at < 0) continue;
            auto song = make((int)i, (size_t)at);
            if (!available(*song)) continue;
            counts[song->source]++;
            add(std::move(song));
        }
        int cries = add_cries();
        int number = 0;
        for (auto& s : songs) s->number = ++number;
        log.push_back(game_code + fmt(": %d sequences, %d wave sounds and %d streams in ", counts[0], counts[1], counts[2]) + archive +
                      " (NintendoWare for CTR sound library)" + (cries ? fmt("; %d Pokemon cries in ", cries) + cry_pack : ""));
    }

    std::unique_ptr<CtrSong> make(int index, size_t at) {
        const Raw& b = csar->b;
        auto s = std::make_unique<CtrSong>();
        s->csar = csar.get();
        s->index = index;
        s->file_id = b.u32_at(at);
        s->player_id = b.u32_at(at + 4) & 0xFFFFFF;
        s->vol = b.at(at + 8) ? b.at(at + 8) : 127;
        Ref detail = ref(b, at + 0xC, at);
        Flags f = flag_params(b, at + 0x14);
        s->name = csar->string(csar->string_id(f));
        if (s->name.empty()) s->name = fmt("SOUND_%04d", index);
        u32 pf = get(f, 1, 0);
        s->pan_mode = pf & 0xFF;
        s->pan_curve = (pf >> 8) & 0xFF;
        s->player_priority = get(f, 2, 64) & 0xFF;
        s->bank = "None";
        if (detail.type == SEQ_INFO && detail.at >= 0) {
            s->source = SRC_SEQ;
            long long banks = ref(b, detail.at).at;
            if (banks >= 0 && b.u32_at(banks)) s->bank_no = b.u32_at(banks + 4) & 0xFFFFFF;
            s->alloc_track = b.u32_at(detail.at + 8);
            Flags sf = flag_params(b, detail.at + 0xC);
            s->data_offset = get(sf, 0, 0);
            s->channel_priority = get(sf, 1, 64) & 0xFF;
            if (s->bank_no >= 0) s->bank = std::to_string(s->bank_no);
        } else if (detail.type == WAVE_INFO && detail.at >= 0) {
            s->source = SRC_WSD;
            s->sub_no = b.u32_at(detail.at);
            s->alloc_track = b.u32_at(detail.at + 4);
            Flags wf = flag_params(b, detail.at + 8);
            s->channel_priority = get(wf, 0, 64) & 0xFF;
        } else {
            s->source = SRC_STRM;
            if (detail.at >= 0) {
                size_t params = b.u16_at(detail.at + 4) == 0x0101 ? detail.at + 0xC : detail.at + 4;
                Flags of;
                if (b.u32_at(params) < 0x100) of = flag_params(b, params);
                if (of.count(1) && of.count(2) && of[2] > of[1]) {
                    s->has_loop = true;
                    s->loop_from = of[1];
                    s->loop_to = of[2];
                }
            }
        }
        s->is_music = !is_sfx(s->name);
        if (s->source == SRC_SEQ) {
            int bits = 0;
            for (long long m = s->alloc_track; m; m >>= 1) bits += m & 1;
            s->tracks = bits ? bits : 1;
            s->loops = s->is_music;
        } else if (s->source == SRC_STRM) {
            s->tracks = 2;
            s->loops = s->has_loop;
        } else {
            s->tracks = 1;
        }
        auto it = csar->index.find(s->file_id);
        if (it != csar->index.end()) s->size = it->second.second;
        else {
            std::string ep = csar->external_path(s->file_id);
            s->size = ep.empty() ? 0 : csar->fs.at(ep).second;
        }
        return s;
    }

    bool available(const CtrSong& s) {
        if (s.source == SRC_STRM) return !csar->external_path(s.file_id).empty();
        auto it = csar->index.find(s.file_id);
        if (it == csar->index.end()) return false;
        if (s.source == SRC_SEQ) {
            size_t o = it->second.first, size = it->second.second;
            Raw head = rom.sub(o, 0x40);
            auto bl = blocks(head, 0);
            auto b5 = bl.find(0x5000);
            if (b5 != bl.end() && b5->second + s.data_offset < size)
                if (rom.at(o + b5->second + s.data_offset) == 0xFF) return false;
            long long bank = s.bank_no >= 0 ? csar->bank_file(s.bank_no) : -1;
            if (bank >= 0 && !csar->index.count(bank)) return false;
        }
        return true;
    }

    int add_cries() {
        for (auto& [fp, where] : files) {
            size_t o = where.first, n = where.second;
            if (n < 0x10000 || !rom.starts(o, "CRAG")) continue;
            bool ok;
            auto entries = garc_entries(rom, o, ok);
            if (!ok || entries.empty()) continue;
            std::vector<std::pair<size_t, size_t>> wars;
            for (auto& e : entries)
                if (rom.starts(e.first, "CWAR")) wars.push_back(e);
            if (wars.size() < 100) continue;
            cry_pack = fp;
            for (size_t k = 0; k < wars.size(); k++) {
                auto s = std::make_unique<CtrSong>();
                s->csar = csar.get();
                s->index = (int)k;
                s->name = fmt("Cry %03zu", k + 1);
                s->source = SRC_CRY;
                s->is_music = false;
                s->is_cry = true;
                s->address = wars[k].first;
                s->cry_at = wars[k].first;
                s->cry_size = wars[k].second;
                s->size = wars[k].second;
                s->bank = "None";
                s->tracks = 1;
                add(std::move(s));
            }
            return (int)wars.size();
        }
        return 0;
    }

    std::string player_name(const Song& song) override {
        static const char* names[4] = {"Sequence", "Wave", "Stream", "Cry"};
        return names[static_cast<const CtrSong&>(song).source];
    }

    Lines describe(const Song& song) override {
        auto& s = static_cast<const CtrSong&>(song);
        if (s.source == SRC_CRY)
            return {s.name, "",
                    fmt("Entry %d of the cry wave archives in ", s.index) + cry_pack + " (a CWAR of one wave, " + thousands(s.size) +
                        " bytes), played as its wave at its own rate.",
                    "Numbered in the pack's order: the first 721 are presumably the National Pokedex in order (Cry 025 Pikachu), the rest "
                    "the alternate forms; not checked by ear.",
                    "", game_code + ": the game loads a cry into one of its \"PV slot\" sequences when it is wanted."};
        Csar& c = *csar;
        Lines lines{s.name, ""};
        if (s.source == SRC_STRM) {
            lines.push_back(fmt("Stream sound %d: ", s.index) + c.external_path(s.file_id) + " (" + thousands(s.size) + " bytes)");
            if (s.has_loop) lines.push_back("Loops from sample " + thousands(s.loop_from) + " to " + thousands(s.loop_to));
        } else if (s.source == SRC_SEQ) {
            std::string bank;
            if (s.bank_no >= 0 && s.bank_no < (long long)c.banks.size() && c.banks[s.bank_no].at >= 0)
                bank = c.string(c.string_id(flag_params(c.b, c.banks[s.bank_no].at + 4)));
            lines.push_back(fmt("Sequence sound %d: CSEQ file %lld (", s.index, s.file_id) + thousands(s.size) +
                            fmt(" bytes), starting at 0x%llX; bank ", s.data_offset) + s.bank + (bank.empty() ? "" : " (" + bank + ")"));
        } else {
            lines.push_back(fmt("Wave sound %d: CWSD file %lld, entry %lld", s.index, s.file_id, s.sub_no));
        }
        lines.push_back(fmt("Volume %d, player %lld, priority %d", s.vol, s.player_id, s.player_priority));
        lines.push_back("");
        lines.push_back(game_code + ": played by a model of the 3DS's NintendoWare sound library; names from the archive's own symbol table.");
        return lines;
    }

    // sequence tracks by number (the bits of the sequence's track mask)
    std::vector<std::string> parts(const Song& song) override {
        auto& s = static_cast<const CtrSong&>(song);
        if (s.source != SRC_SEQ) return {};
        int top = 0;
        for (int b = 0; b < 16; b++)
            if (s.alloc_track >> b & 1) top = b + 1;
        return numbered_parts("Track", top ? top : 1);
    }
    bool can_tempo(const Song& song) override { return static_cast<const CtrSong&>(song).source == SRC_SEQ; }
    std::unique_ptr<Renderer> render(const Song& song, const Options& options) override;
};

// A BCSTM, AAC stream or cry wave, decoded once, played with its loop.
class StreamPlayer : public Engine {
public:
    std::vector<std::vector<float>> channels;
    long long rate = 0, length = 0;
    bool has_loop = false;
    long long loop0 = 0, loop1 = 0;
    double pos = 0.0, gain = 1.0;
    long long laps = 0;
    bool done = false;

    void check_loop() {
        length = channels.empty() ? 0 : (long long)channels[0].size();
        if (has_loop && !(0 <= loop0 && loop0 < loop1 && loop1 <= length)) has_loop = false;
    }
    long long loop_count() override { return laps; }
    bool finished() override { return done; }
    bool renders() const override { return true; }

    void render(int count, int out_rate, std::vector<double>& out) override {
        out.assign((size_t)count * 2, 0.0);
        if (done || !length) {
            done = true;
            return;
        }
        double step = (double)rate / out_rate;
        double end = (double)(has_loop ? loop1 : length);
        double span = (double)(loop1 - loop0);
        for (int j = 0; j < count; j++) {
            double p = pos + step * (double)j;
            bool valid = true;
            if (has_loop) {
                if (p >= end) {
                    double m = std::fmod(p - loop0, span);
                    if (m != 0 && m < 0) m += span;
                    p = loop0 + m;
                }
            } else {
                valid = p < length;
            }
            long long i = std::min((long long)p, length - 1);
            double t = p - (double)i;
            long long i1 = std::min(i + 1, length - 1);
            double v[2] = {0, 0};
            size_t used = std::min<size_t>(channels.size(), 2);
            for (size_t c = 0; c < used; c++) {
                float a = channels[c][i], b = channels[c][i1];
                double x = (double)a + (double)(b - a) * t;
                v[c] = valid ? x : 0.0;
            }
            if (channels.size() >= 2) {
                out[2 * j] = v[0] * gain;
                out[2 * j + 1] = v[1] * gain;
            } else if (!channels.empty()) {
                out[2 * j] = out[2 * j + 1] = v[0] * 0.7071 * gain;
            }
        }
        double nxt = pos + step * count;
        if (has_loop) {
            while (nxt >= end) {
                nxt -= (double)(loop1 - loop0);
                laps++;
            }
        } else if (nxt >= length) {
            done = true;
        }
        pos = nxt;
    }
};

void decode_bcstm(const Raw& b, StreamPlayer& sp) {
    auto bl = blocks(b, 0);
    size_t info = bl.at(0x4000), data = bl.at(0x4002);
    size_t sinfo = ref(b, info).at;
    size_t chans = ref(b, info + 16, info).at;
    int enc = b.at(sinfo), loop = b.at(sinfo + 1), nch = b.at(sinfo + 2);
    u32 v[9];
    for (int k = 0; k < 9; k++) v[k] = b.u32_at(sinfo + 4 + 4 * k);
    u32 rate = v[0], loop_start = v[1], frames = v[2], nblocks = v[3], bsize = v[4], lsize = v[6], lpadded = v[8];
    long long sample_ref = ref(b, sinfo + 0x30, data).at;
    size_t start = sample_ref >= 0 ? (size_t)sample_ref : data;
    auto tables = ref_table(b, chans);
    for (int c = 0; c < nch; c++) {
        std::vector<u8> raw;
        for (u32 k = 0; k < nblocks; k++) {
            bool last = k == nblocks - 1;
            size_t at = start + (size_t)k * bsize * nch + (size_t)c * (last ? lpadded : bsize);
            Raw part = b.sub(at, last ? lsize : bsize);
            raw.insert(raw.end(), part.p, part.p + part.n);
        }
        long long ci = c < (int)tables.size() ? tables[c].at : -1;
        long long adpcm = ci >= 0 ? ref(b, ci).at : -1;
        Raw rr{raw.data(), raw.size()};
        std::vector<float> pcm;
        if (enc == 2) {
            int16_t coefs[16];
            for (int k = 0; k < 16; k++) coefs[k] = (int16_t)b.u16_at(adpcm + 2 * k);
            int yn1 = (s16)b.u16_at(adpcm + 0x22), yn2 = (s16)b.u16_at(adpcm + 0x24);
            for (s16 x : decode_dsp_adpcm(raw.data(), raw.size(), frames, coefs, yn1, yn2)) pcm.push_back((float)x / 32768.0f);
        } else {
            pcm = decode_channel(rr, enc, 0, frames, adpcm >= 0 ? adpcm : 0);
        }
        sp.channels.push_back(std::move(pcm));
    }
    sp.rate = rate;
    sp.has_loop = loop != 0;
    sp.loop0 = loop_start;
    sp.loop1 = frames;
}

std::unique_ptr<Renderer> CtrSet::render(const Song& song, const Options& options) {
    auto& s = static_cast<const CtrSong&>(song);
    int rate = options.hq ? 48000 : DSP_RATE;
    auto r = std::make_unique<NwRenderer>(rate, DSP_FRAME * 1000.0 / DSP_RATE, options);
    Mixer& mixer = r->mixer;
    try {
        if (s.source == SRC_CRY || s.source == SRC_STRM) {
            auto sp = std::make_unique<StreamPlayer>();
            if (s.source == SRC_CRY) {
                Raw blob = rom.sub(s.cry_at, s.cry_size);
                auto bl = blocks(blob, 0);
                int off = blob.s32_at(bl.at(0x6800) + 8);
                WaveRef w = read_cwav(blob, bl.at(0x6801) + off);
                sp->channels = w->channels;
                sp->rate = w->rate;
            } else {
                std::string ext = csar->external(s.file_id);
                Raw data;
                if (!csar->file(s.file_id, data)) throw Error(s.name + ": " + ext + " is missing");
                if (ends_with(lower(ext), ".aac")) {
                    sp->channels = decode_aac(data.p, data.n, sp->rate);
                    sp->has_loop = s.has_loop;
                    sp->loop0 = s.loop_from;
                    sp->loop1 = s.loop_to;
                } else {
                    decode_bcstm(data, *sp);
                }
                sp->gain = s.vol / 127.0;
            }
            sp->check_loop();
            mixer.engine = std::move(sp);
        } else if (s.source == SRC_SEQ) {
            Raw data;
            if (!csar->file(s.file_id, data) || !data.starts(0, "CSEQ")) throw Error(s.name + ": its sequence file is missing");
            size_t base = block(data, 0, 0x5000);
            long long bank_file = s.bank_no >= 0 ? csar->bank_file(s.bank_no) : -1;
            Raw bank_data;
            std::shared_ptr<CtrBank> bank;
            if (bank_file >= 0 && csar->file(bank_file, bank_data) && bank_data.starts(0, "CBNK"))
                bank = std::make_shared<CtrBank>(*csar, bank_data);
            SeqPlayer::Params params;
            params.alloc_track = s.alloc_track;
            params.data_offset = s.data_offset;
            params.channel_priority = s.channel_priority;
            params.vol = s.vol;
            params.pan_mode = s.pan_mode;
            params.pan_curve = s.pan_curve;
            Instruments inst;
            if (bank) inst = [bank](long long prg, int key, int vel, Inst& out) { return bank->instrument(prg, key, vel, out); };
            mixer.engine = std::make_unique<SeqPlayer>(mixer, std::vector<u8>(data.p, data.p + data.n), base, params, inst);
        } else {
            WaveRef wave;
            WsdParams params;
            if (!s.wsd(wave, params) || !wave) throw Error(s.name + ": its wave is missing");
            mixer.engine = std::make_unique<WsdPlayer>(mixer, wave, params, s.channel_priority, s.vol, s.pan_mode, s.pan_curve);
        }
    } catch (const ShortRead&) {
        throw Error(s.name + ": its data is cut short");
    }
    return r;
}

}  // namespace

bool is_ctr(const Bytes& head) { return head.size() >= 0x104 && !memcmp(head.data() + 0x100, "NCSD", 4); }

std::unique_ptr<SoundSet> open_ctr(const std::string& path) { return std::make_unique<CtrSet>(path); }

}  // namespace ctr
