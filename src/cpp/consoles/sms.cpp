// Master System games with Sonic the Hedgehog's sound driver: the game's own Z80 code (its sound
// bank, with eight entry jumps at its start: update, play music, play a sound effect...) runs on an
// emulated Z80 (the superzazu core), called every frame as the game's video interrupt calls it, and
// plays on the SN76489 (sn76489.h).
#include <algorithm>
#include <cmath>

#include "../core/soundset.h"
#include "sn76489.h"

extern "C" {
#include "../../native/z80/z80.h"
}

namespace sms {

namespace {

const double CLOCK = 3579545.0;                 // NTSC
const double FRAME_CYCLES = 228.0 * 262;        // 59.92 frames a second
const int RATE = 48000;
const u16 RETURN = 0xC0F0;                      // where our calls come back to (jr $ placed there)
const u16 TRACKS = 0xDC26, TRACK = 0x2D;        // the driver's five tracks (four music, one effect)

struct Driver {
    u8 bank = 0;                 // the ROM bank holding the driver, paged at 0x4000
    u16 music_table = 0, sfx_table = 0;
    int music_count = 0, sfx_count = 0;
    u16 loop = 0;                // where a track's end goes back to its loop point
};

bool find_driver(const Bytes& rom, Driver& d) {
    for (size_t bank = 1; (bank + 1) * 0x4000 <= rom.size(); bank++) {
        const u8* p = &rom[bank * 0x4000];
        bool jumps = true;
        for (int k = 0; k < 8; k++) {
            u16 to = u16(p[3 * k + 1] | p[3 * k + 2] << 8);
            jumps &= p[3 * k] == 0xC3 && to >= 0x4018 && to < 0x8000;
        }
        if (!jumps) continue;
        auto at = [&](u16 a) { return rom[bank * 0x4000 + (a - 0x4000)]; };
        u16 play_music = u16(p[19] | p[20] << 8), play_sfx = u16(p[22] | p[23] << 8);
        // push hl; ld hl,table  /  push hl; push de; ld hl,table
        if (at(play_music) != 0xE5 || at(play_music + 1) != 0x21) continue;
        if (at(play_sfx) != 0xE5 || at(play_sfx + 1) != 0xD5 || at(play_sfx + 2) != 0x21) continue;
        d.bank = (u8)bank;
        d.music_table = u16(at(play_music + 2) | at(play_music + 3) << 8);
        d.sfx_table = u16(at(play_sfx + 3) | at(play_sfx + 4) << 8);
        if (d.sfx_table <= d.music_table) return false;
        d.music_count = (d.sfx_table - d.music_table) / 2;
        u16 first_song = 0xFFFF;
        for (int i = 0; i < d.music_count; i++)
            first_song = std::min<u16>(first_song, u16(at(d.music_table + 2 * i) | at(d.music_table + 2 * i + 1) << 8));
        d.sfx_count = first_song > d.sfx_table ? (first_song - d.sfx_table) / 4 : 0;
        // the end of a track: ld l,(ix+$22); ld h,(ix+$23); ld a,l; or h; jr z,stop; ex de,hl
        const u8 end[] = {0xDD, 0x6E, 0x22, 0xDD, 0x66, 0x23, 0x7D, 0xB4, 0x28};
        for (u32 a = 0; a + sizeof end + 2 < 0x4000; a++)
            if (!memcmp(p + a, end, sizeof end) && p[a + sizeof end + 1] == 0xEB) d.loop = u16(0x4000 + a + sizeof end + 1);
        return true;
    }
    return false;
}

// The console: ROM through Sega's mapper, 8 KB of RAM, the sound chip on port 0x7F.
struct Machine {
    const Bytes& rom;
    const Driver& drv;
    u8 ram[0x2000] = {};
    u8 slot[3] = {0, 1, 2};
    z80 z;
    sega::Sn76489 psg;
    int jumps[4] = {};

    Machine(const Bytes& r, const Driver& d) : rom(r), drv(d) {
        z80_init(&z);
        z.userdata = this;
        z.read_byte = [](void* u, uint16_t a) -> uint8_t { return static_cast<Machine*>(u)->read(a); };
        z.write_byte = [](void* u, uint16_t a, uint8_t v) { static_cast<Machine*>(u)->write(a, v); };
        z.port_in = [](z80*, uint8_t) -> uint8_t { return 0xFF; };
        z.port_out = [](z80* z, uint8_t port, uint8_t v) {
            if ((port & 0xC0) == 0x40) {
                static_cast<Machine*>(z->userdata)->psg.write(v);
            }
        };
        ram[RETURN - 0xC000] = 0x18;   // jr $
        ram[RETURN - 0xC000 + 1] = 0xFE;
        slot[1] = drv.bank;
    }

    u8 read(u16 a) {
        if (a >= 0xC000) return ram[a & 0x1FFF];
        size_t bank = a < 0x400 ? 0 : slot[a >> 14];
        size_t at = bank * 0x4000 + (a & 0x3FFF);
        return at < rom.size() ? rom[at] : 0xFF;
    }
    void write(u16 a, u8 v) {
        if (a < 0xC000) return;
        ram[a & 0x1FFF] = v;
        if (a >= 0xFFFD) slot[a - 0xFFFD] = u8(v % std::max<size_t>(1, rom.size() / 0x4000));
    }

    // Calls a routine of the driver (with A set) and runs it to its return.
    void call(u16 address, u8 a = 0) {
        z.sp = 0xDFF0;
        z.sp -= 2;
        write(z.sp, RETURN & 0xFF);
        write(z.sp + 1, RETURN >> 8);
        z.pc = address;
        z.a = a;
        z.iff1 = z.iff2 = 0;
        z.halted = 0;
        for (long n = 0; n < 2000000 && z.pc != RETURN; n++) {
            if (z.pc == drv.loop && drv.loop) {
                int track = (z.ix - TRACKS) / TRACK;
                if (track >= 0 && track < 4) jumps[track]++;
            }
            z80_step(&z);
        }
    }

    bool track_on(int i) const { return ram[(TRACKS + i * TRACK + 0x28) & 0x1FFF] & 2; }
};

struct SmsSong : Song {
    int index = 0;
};

class SmsSet : public SoundSet {
public:
    Bytes rom;
    Driver drv;

    SmsSet(const std::string& p, Bytes data) : rom(std::move(data)) {
        path = p;
        kind = "sms";
        mono_game = true;
        if (!find_driver(rom, drv))
            throw Error("This Master System game's sound driver is not one this program knows (it plays the driver "
                        "of Sonic the Hedgehog).");
        std::string sha = sha1_hex(rom.data(), rom.size());
        const Json& names = resource_json("sms_names.json")[sha];
        title = names["title"].str("Master System game");
        names_source_ = names["source"].str("");
        auto ptr = [&](u16 a) { return u16(at(a) | at(a + 1) << 8); };
        std::vector<u16> seen;
        for (int i = 0; i < drv.music_count; i++) {
            u16 song = ptr(drv.music_table + 2 * i);
            // several numbers can name the same song: listed once
            if (std::find(seen.begin(), seen.end(), song) != seen.end()) continue;
            seen.push_back(song);
            std::string key = fmt("%02X", i);
            add_one(i, names["music"].has(key) ? names["music"][key].str() : fmt("Music %02X", i), true,
                    drv.bank * 0x4000 + (song - 0x4000), 4);
        }
        int music = (int)songs.size();
        // effects: several numbers can play the same sound (at other priorities): listed once, by
        // the number that has a name if one does
        std::vector<u16> done;
        for (int i = 0; i < drv.sfx_count; i++) {
            u16 at = ptr(drv.sfx_table + 4 * i);
            if (std::find(done.begin(), done.end(), at) != done.end()) continue;
            done.push_back(at);
            int pick = i;
            for (int k = i; k < drv.sfx_count; k++)
                if (ptr(drv.sfx_table + 4 * k) == at && names["sfx"].has(fmt("%02X", k))) {
                    pick = k;
                    break;
                }
            std::string key = fmt("%02X", pick);
            add_one(pick, names["sfx"].has(key) ? names["sfx"][key].str() : fmt("Sound %02X", pick), false,
                    drv.bank * 0x4000 + (at - 0x4000), 0);
        }
        log.push_back(fmt("%d songs and %d sound effects; the game's own sound driver (emulated: bank %d, its update "
                          "routine at 0x4000 every frame)", music, (int)songs.size() - music, drv.bank));
    }

    std::string player_name(const Song& s) override { return s.is_music ? "Music" : "Sound effects"; }
    std::vector<std::string> parts(const Song&) override { return {"Tone 1", "Tone 2", "Tone 3", "Noise"}; }
    bool can_tempo(const Song&) override { return true; }

    Lines describe(const Song& song) override {
        auto& s = static_cast<const SmsSong&>(song);
        Lines lines{s.name, ""};
        lines.push_back(fmt("%s number $%02X: data at ROM 0x%05llX, its pointer in the table at 0x%04X (bank %d)",
                            s.is_music ? "Song" : "Sound effect", s.index, (unsigned long long)s.address,
                            s.is_music ? drv.music_table + 2 * s.index : drv.sfx_table + 4 * s.index, drv.bank));
        lines.push_back(fmt("Sound driver: the game's own Z80 code in ROM bank %d (0x%05X), its update routine run "
                            "every video frame (59.92 a second), as the game's interrupt runs it", drv.bank,
                            drv.bank * 0x4000));
        lines.push_back("Sound chip: SN76489 (PSG): three tone channels and noise, mono");
        if (!names_source_.empty()) lines.push_back("Names: " + names_source_);
        return lines;
    }

    std::unique_ptr<Renderer> render(const Song& song, const Options& options) override;

private:
    std::string names_source_;

    u8 at(u16 a) const {
        size_t i = drv.bank * 0x4000 + (a - 0x4000);
        return i < rom.size() ? rom[i] : 0;
    }
    void add_one(int index, const std::string& name, bool music, size_t address, int tracks) {
        auto s = std::make_unique<SmsSong>();
        s->index = index;
        s->number = index;
        s->name = name;
        s->is_music = music;
        s->address = address;
        s->tracks = tracks;
        add(std::move(s));
    }
};

class SmsRenderer : public Renderer {
public:
    SmsRenderer(SmsSet& data, const SmsSong& song, const Options& options)
        : options_(options), song_(song), machine_(data.rom, data.drv) {
        rate = RATE;
        hq = options.hq;
        machine_.call(0x4006);   // stop: the driver's variables set up
        machine_.call(song.is_music ? 0x4012 : 0x4015, (u8)song.index);
    }

    bool next(std::vector<float>& out) override {
        out.clear();
        if (done_) return false;
        Machine& m = machine_;
        m.psg.mute = mute & 15;
        double t = std::max(0.25, std::min(4.0, (double)tempo));
        float low = 1e9f, high = -1e9f;
        for (int f = 0; f < 4; f++) {
            m.call(0x4000);
            frames_++;
            owed_ += RATE * FRAME_CYCLES / CLOCK / t;
            int n = (int)owed_;
            owed_ -= n;
            double ticks = CLOCK / 16 / RATE;
            for (int i = 0; i < n; i++) {
                float v = (float)m.psg.sample(ticks, 0.25);
                out.push_back(v);
                out.push_back(v);
                // the silence is judged as if nothing were muted: a soloed part does not end the song
                low = std::min(low, (float)m.psg.unmuted);
                high = std::max(high, (float)m.psg.unmuted);
            }
            bool any = false;
            for (int i = 0; i < 5; i++) any |= m.track_on(i);
            heard_ |= any;
            if (!any && (heard_ || frames_ > 30)) finished_ = true;
            if (song_.is_music && !finished_) count_loop(m);
        }
        double seconds = out.size() / 2.0 / rate;
        elapsed_ += seconds;
        double peak = out.empty() ? 0 : (high - low) / 2;
        if (fading_ >= 0) {
            for (size_t i = 0; i < out.size(); i += 2) {
                float g = (float)std::max(0.0, 1.0 - (fading_ + (double)i / 2 / rate) / options_.fade_seconds);
                out[i] *= g;
                out[i + 1] *= g;
            }
            fading_ += seconds;
            if (fading_ >= options_.fade_seconds) done_ = true;
        } else if (options_.loops && song_.is_music && loops_ >= options_.loops) {
            if (options_.fade) fading_ = 0;
            else {
                ramp_out(out, rate);
                done_ = true;
            }
        }
        quiet_ = peak < 0.002 ? quiet_ + seconds : 0;
        sounded_ |= peak >= 0.002;
        if (finished_ && (quiet_ >= 0.1 || ++tail_frames_ > 60)) done_ = true;
        // Jingles end in a silent loop that waits for the game's next song: over after 2 s of it.
        if (sounded_ && quiet_ >= 2) done_ = true;
        // Effects that sound until the game stops them (rumbling) end after 10 s, fading for 2.
        if (!song_.is_music && fading_ < 0 && elapsed_ >= 10) {
            options_.fade_seconds = 2;
            fading_ = 0;
        }
        if (elapsed_ >= options_.max_seconds) done_ = true;
        return true;
    }

private:
    Options options_;
    const SmsSong& song_;
    Machine machine_;
    double owed_ = 0, elapsed_ = 0, fading_ = -1, quiet_ = 0;
    bool done_ = false, finished_ = false, heard_ = false, sounded_ = false;
    int frames_ = 0, loops_ = 0, tail_frames_ = 0;
    int jumped_[4] = {};

    // A loop: every playing track has gone back to its loop point since the last one.
    void count_loop(Machine& m) {
        bool all = true, any = false;
        for (int t = 0; t < 4; t++)
            if (m.track_on(t)) {
                any = true;
                all &= m.jumps[t] > jumped_[t];
            }
        if (any && all) {
            loops_++;
            for (int t = 0; t < 4; t++) jumped_[t] = m.jumps[t];
        }
    }
};

std::unique_ptr<Renderer> SmsSet::render(const Song& song, const Options& options) {
    return std::make_unique<SmsRenderer>(*this, static_cast<const SmsSong&>(song), options);
}

}  // namespace

bool is_sms(const std::string& path, const Bytes& rom_head_at_7ff0) {
    if (path_ext(path) == ".sms") return true;
    return rom_head_at_7ff0.size() >= 8 && !memcmp(rom_head_at_7ff0.data(), "TMR SEGA", 8);
}

std::unique_ptr<SoundSet> open_sms(const std::string& path) {
    Bytes rom = read_file(path);
    if (rom.size() < 0x8000) throw Error("This file is too small to be a Master System ROM.");
    return std::make_unique<SmsSet>(path, std::move(rom));
}

}  // namespace sms
