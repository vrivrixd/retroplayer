// Mega Drive games with Sega's SMPS sound driver on the 68000 (Sonic the Hedgehog): the game's own
// driver runs on an emulated 68000 (Musashi), called every frame as the game's video interrupt
// calls it, and the drum samples on the Z80 with the game's own Z80 code (the superzazu core); the
// sound chips are the YM2612 (Nuked-OPN2, which models the chip clock by clock) and the SN76489
// (sn76489.h). A sound is asked for the way the game asks: its number in the driver's queue byte.
#include <algorithm>
#include <array>
#include <cmath>
#include <mutex>

#include "../core/soundset.h"
#include "sn76489.h"

#include "../../native/musashi/m68k.h"
extern "C" {
#include "../../native/nuked_opn2/ym3438.h"
#include "../../native/z80/z80.h"
}

namespace md {

namespace {

const double MASTER = 53693175.0;            // NTSC master clock
const int SAMPLE_CYCLES = 144;               // 68000 cycles per YM2612 sample (6 per chip clock, 24 clocks)
const double RATE = MASTER / 7 / SAMPLE_CYCLES;   // 53267 Hz
const double FRAME_CYCLES = 3420.0 * 262 / 7;     // 68000 cycles per video frame (59.92 Hz)
const double Z80_PER_68K = 7.0 / 15.0;
const double PSG_TICKS = SAMPLE_CYCLES * Z80_PER_68K / 16;   // chip ticks per sample
const double FM_SCALE = 1.0 / 4096, PSG_LEVEL = 0.08;
const u32 STUB = 0x7F0000;                   // where our few instructions sit (nothing is mapped there)
const u32 STUB_IDLE = STUB + 6 + 4, STUB_VBLANK = STUB + 0x20;
const int TRACK = 0x30, MUSIC_TRACKS = 10, ALL_TRACKS = 18;

// Where the driver is: found by its code (Sonic 1's driver; games built on it alike).
struct Driver {
    u32 update = 0;      // UpdateMusic: run every frame
    u32 load = 0;        // DACDriverLoad: unpacks the Z80 program
    u32 ram = 0;         // the driver's variables (0xFFF000)
    u32 z80_program = 0;
    u32 jump = 0;        // the command table's entry for $F6 (jump): the songs' loops
};

long find_hex(const Bytes& data, const std::string& hex, size_t start = 0) {
    Bytes b = from_hex(hex);
    return find_bytes(data, b.data(), b.size(), start);
}

bool find_driver(const Bytes& rom, Driver& d) {
    // stopZ80; nop x3; btst #0,($A11100).l; bne.s *-8
    long update = find_hex(rom, "33FC010000A111004E714E714E710839000000A1110066F6");
    if (update < 0) return false;
    // lea (v_snddriver_ram).l,a6 soon after
    long lea = find_hex(rom, "4DF9", update);
    if (lea < 0 || lea - update > 0x60) return false;
    // nop; stopZ80; deassert reset; lea (DACDriver).l,a0; lea ($A00000).l,a1
    long load = find_hex(rom, "4E7133FC010000A1110033FC010000A1120041F9");
    if (load < 0 || be16(&rom[load + 24]) != 0x43F9 || be32(&rom[load + 26]) != 0xA00000) return false;
    d.update = (u32)update;
    d.ram = be32(&rom[lea + 2]) & 0xFFFFFF;
    d.load = (u32)load;
    d.z80_program = be32(&rom[load + 20]);
    // cfJumpTo: move.b (a4)+,d0; lsl.w #8,d0; move.b (a4)+,d0; adda.w d0,a4; subq.w #1,a4; rts
    long jump = find_hex(rom, "101CE148101CD8C0534C4E75", update);
    if (jump >= 0)
        for (long p = update; p + 4 < (long)rom.size() && p < jump; p += 2)
            if (be16(&rom[p]) == 0x6000 && p + 2 + (s16)be16(&rom[p + 2]) == jump) d.jump = (u32)p;
    return true;
}

// ------------------------------------------------------------------ the machine

struct Machine;
Machine* g_machine = nullptr;      // the one the 68000 is running for (under g_cpu_lock)
std::mutex g_cpu_lock;
bool g_cpu_ready = false;

struct Machine {
    const Bytes& rom;
    Driver drv;
    u8 ram[0x10000] = {};
    u8 zram[0x2000] = {};
    u8 stub[0x40] = {};
    ym3438_t ym;
    sega::Sn76489 psg;
    z80 z;
    std::vector<u8> context;
    bool busreq = false, zreset = true;
    u32 bank = 0;
    u8 mute_fm = 0;
    int jumps[ALL_TRACKS] = {};      // backward $F6 jumps each track has made

    // time, in 68000 cycles
    long long cpu_time = 0, z80_time = 0, slice_start = 0;
    bool in_z80 = false;
    unsigned long z80_cyc0 = 0;
    long long z80_slice_start = 0;
    long long ym_clocks = 0, z80_int_until = -1;
    int ym_phase = 0;
    long acc_l = 0, acc_r = 0, raw_l = 0, raw_r = 0;
    std::vector<float> samples;      // made since the last take()
    // the lowest and highest sample as if nothing were muted, since the last reset (for silence)
    float raw_low = 1e9f, raw_high = -1e9f;

    Machine(const Bytes& r, const Driver& d) : rom(r), drv(d) {
        // the reset vectors and the video interrupt point at our code
        u8 code[] = {0x4E, 0xB9, 0, 0, 0, 0,          // jsr DACDriverLoad
                     0x46, 0xFC, 0x20, 0x00,          // move #$2000,sr
                     0x4E, 0x72, 0x20, 0x00,          // stop #$2000
                     0x60, 0xFA};                     // bra.s the stop
        memcpy(stub, code, sizeof code);
        put32(stub + 2, drv.load);
        u8 vblank[] = {0x48, 0xE7, 0xFF, 0xFE,        // movem.l d0-a6,-(sp)
                       0x4E, 0xB9, 0, 0, 0, 0,        // jsr UpdateMusic
                       0x4C, 0xDF, 0x7F, 0xFF,        // movem.l (sp)+,d0-a6
                       0x4E, 0x73};                   // rte
        put32(vblank + 6, drv.update);
        memcpy(stub + 0x20, vblank, sizeof vblank);
        OPN2_SetChipType(ym3438_mode_ym2612);   // the first Mega Drives' chip (with its DAC's distortion)
        OPN2_Reset(&ym);
        z80_init(&z);
        hook_z80();
        std::lock_guard<std::mutex> lock(g_cpu_lock);
        if (!g_cpu_ready) {
            m68k_init();
            g_cpu_ready = true;
        }
        g_machine = this;
        m68k_set_cpu_type(M68K_CPU_TYPE_68000);
        m68k_pulse_reset();
        context.resize(m68k_context_size());
        m68k_get_context(context.data());
    }

    static void put32(u8* p, u32 v) {
        p[0] = u8(v >> 24), p[1] = u8(v >> 16), p[2] = u8(v >> 8), p[3] = u8(v);
    }

    void hook_z80() {
        z.userdata = this;
        z.read_byte = [](void* u, uint16_t a) -> uint8_t { return static_cast<Machine*>(u)->z80_read(a); };
        z.write_byte = [](void* u, uint16_t a, uint8_t v) { static_cast<Machine*>(u)->z80_write(a, v); };
        z.port_in = [](z80*, uint8_t) -> uint8_t { return 0xFF; };
        z.port_out = [](z80*, uint8_t, uint8_t) {};
    }

    long long now() const {
        if (in_z80) return z80_slice_start + (long long)((z.cyc - z80_cyc0) / Z80_PER_68K);
        return slice_start + m68k_cycles_run();
    }

    // ---- the YM2612, clocked up to the moment it is used
    void ym_clock() {
        Bit16s buf[2];
        OPN2_Clock(&ym, buf);
        acc_l += buf[0];
        acc_r += buf[1];
        raw_l += ym.raw_l;
        raw_r += ym.raw_r;
        ym_clocks++;
        if (++ym_phase == 24) {
            ym_phase = 0;
            double p = psg.sample(PSG_TICKS, PSG_LEVEL);
            samples.push_back((float)(acc_l * FM_SCALE + p));
            samples.push_back((float)(acc_r * FM_SCALE + p));
            for (long raw : {raw_l, raw_r}) {
                float v = (float)(raw * FM_SCALE + psg.unmuted);
                raw_low = std::min(raw_low, v);
                raw_high = std::max(raw_high, v);
            }
            acc_l = acc_r = raw_l = raw_r = 0;
        }
    }
    void ym_sync(long long t) {
        long long target = t / 6;
        while (ym_clocks < target) ym_clock();
    }
    void ym_write(int port, u8 v) {
        ym_sync(now());
        if (ym.write_a_en || ym.write_d_en) ym_clock();   // the chip takes one write a clock
        OPN2_Write(&ym, (Bit32u)port, v);
    }
    u8 ym_read(int port) {
        ym_sync(now());
        return OPN2_Read(&ym, (Bit32u)port);
    }

    // ---- the 68000's view
    u8 read8(u32 a) {
        a &= 0xFFFFFF;
        if (a < 0x400000) {
            if (a < 8) {
                static const u8 vectors[8] = {0x00, 0xFF, 0xFE, 0x00, u8(STUB >> 24), u8(STUB >> 16), u8(STUB >> 8), u8(STUB)};
                return vectors[a];
            }
            if (a >= 0x78 && a < 0x7C) return u8(STUB_VBLANK >> (8 * (3 - (a - 0x78))));
            return a < rom.size() ? rom[a] : 0xFF;
        }
        if (a >= STUB && a < STUB + sizeof stub) return stub[a - STUB];
        if (a >= 0xE00000) return ram[a & 0xFFFF];
        if (a >= 0xA00000 && a < 0xA10000) {
            u32 z80a = a & 0x7FFF;
            if (z80a < 0x4000) return zram[z80a & 0x1FFF];
            if (z80a < 0x6000) return ym_read(z80a & 3);
            return 0xFF;
        }
        if (a == 0xA10001) return 0xA0;              // overseas, NTSC
        if (a == 0xA11100) return busreq && !zreset ? 0 : 1;
        return 0;
    }
    void write8(u32 a, u8 v) {
        a &= 0xFFFFFF;
        if (a >= 0xE00000) {
            ram[a & 0xFFFF] = v;
        } else if (a >= 0xA00000 && a < 0xA10000) {
            u32 z80a = a & 0x7FFF;
            if (z80a < 0x4000) zram[z80a & 0x1FFF] = v;
            else if (z80a < 0x6000) ym_write(z80a & 3, v);
        } else if (a == 0xA11100) {
            busreq = v & 1;
        } else if (a == 0xA11200) {
            bool reset = !(v & 1);
            if (zreset && !reset) {
                // the reset line also resets the YM2612
                ym_sync(now());
                OPN2_Reset(&ym);
                ym.mute = mute_fm;
                unsigned long cyc = z.cyc;
                z80_init(&z);
                z.cyc = cyc;
                hook_z80();
            }
            zreset = reset;
        } else if (a >= 0xC00011 && a <= 0xC00017 && (a & 1)) {
            psg.write(v);
        }
    }

    // ---- the Z80's view
    u8 z80_read(u16 a) {
        if (a < 0x4000) return zram[a & 0x1FFF];
        if (a < 0x6000) return ym_read(a & 3);
        if (a >= 0x8000) return read8(bank | (a & 0x7FFF));
        return 0xFF;
    }
    void z80_write(u16 a, u8 v) {
        if (a < 0x4000) zram[a & 0x1FFF] = v;
        else if (a < 0x6000) ym_write(a & 3, v);
        else if (a < 0x6100) bank = ((bank >> 1) | (u32(v & 1) << 23)) & 0xFF8000;
        else if (a == 0x7F11) psg.write(v);
    }

    // ---- running
    // Runs both processors and the chips for one sample's time.
    void step() {
        long long target = cpu_time - cpu_time % SAMPLE_CYCLES + SAMPLE_CYCLES;
        if (z80_int_until >= 0 && cpu_time >= z80_int_until) {
            z.int_pending = 0;
            z80_int_until = -1;
        }
        while (cpu_time < target) {
            slice_start = cpu_time;
            cpu_time += m68k_execute((int)(target - cpu_time));
        }
        slice_start = cpu_time;
        if (busreq || zreset) {
            z80_time = target;
        } else {
            in_z80 = true;
            while (z80_time < target) {
                z80_slice_start = z80_time;
                z80_cyc0 = z.cyc;
                z80_step(&z);
                z80_time += (long long)std::ceil((z.cyc - z80_cyc0) / Z80_PER_68K);
            }
            in_z80 = false;
        }
        ym_sync(target);
    }

    void enter() {
        g_machine = this;
        m68k_set_context(context.data());
    }
    void leave() { m68k_get_context(context.data()); }

    void vblank() {
        m68k_set_irq(6);
        z80_gen_int(&z, 0xFF);
        z80_int_until = cpu_time + 488;   // the line is held for about one scanline
    }

    void on_jump() {
        u32 a5 = m68k_get_reg(nullptr, M68K_REG_A5) & 0xFFFF, a4 = m68k_get_reg(nullptr, M68K_REG_A4) & 0xFFFFFF;
        int track = ((int)a5 - (int)((drv.ram + 0x40) & 0xFFFF)) / TRACK;
        if (track < 0 || track >= ALL_TRACKS || a4 + 2 > rom.size()) return;
        u32 target = a4 + 1 + (s16)be16(&rom[a4]);
        if (target < a4) jumps[track]++;
    }

    bool idle() const { return m68k_get_reg(nullptr, M68K_REG_PC) == STUB_IDLE + 4; }
    bool track_on(int i) const { return ram[(drv.ram + 0x40 + i * TRACK) & 0xFFFF] & 0x80; }
};

}  // namespace
}  // namespace md

// Musashi's memory interface
extern "C" {
void md_instruction_hook(unsigned int pc) {
    auto* m = md::g_machine;
    if (m && pc == m->drv.jump && pc) m->on_jump();
}
unsigned int m68k_read_memory_8(unsigned int a) { return md::g_machine->read8(a); }
unsigned int m68k_read_memory_16(unsigned int a) {
    auto* m = md::g_machine;
    a &= 0xFFFFFF;
    if (a >= 8 && a + 1 < m->rom.size() && a < 0x400000 && (a < 0x78 || a >= 0x7C)) return be16(&m->rom[a]);
    return m->read8(a) << 8 | m->read8(a + 1);
}
unsigned int m68k_read_memory_32(unsigned int a) { return m68k_read_memory_16(a) << 16 | m68k_read_memory_16(a + 2); }
unsigned int m68k_read_disassembler_8(unsigned int a) { return m68k_read_memory_8(a); }
unsigned int m68k_read_disassembler_16(unsigned int a) { return m68k_read_memory_16(a); }
unsigned int m68k_read_disassembler_32(unsigned int a) { return m68k_read_memory_32(a); }
void m68k_write_memory_8(unsigned int a, unsigned int v) { md::g_machine->write8(a, (u8)v); }
void m68k_write_memory_16(unsigned int a, unsigned int v) {
    md::g_machine->write8(a, u8(v >> 8));
    md::g_machine->write8(a + 1, u8(v));
}
void m68k_write_memory_32(unsigned int a, unsigned int v) {
    m68k_write_memory_16(a, v >> 16);
    m68k_write_memory_16(a + 2, v & 0xFFFF);
}
}

namespace md {
namespace {

// ------------------------------------------------------------------ the songs

struct MdSong : Song {
    int id = 0;
};

class MdSet : public SoundSet {
public:
    Bytes rom;
    Driver drv;
    std::string serial;

    MdSet(const std::string& p, Bytes data) : rom(std::move(data)) {
        path = p;
        kind = "megadrive";
        if (!find_driver(rom, drv))
            throw Error("This Mega Drive game's sound driver is not one this program knows (it plays Sega's SMPS "
                        "driver as Sonic the Hedgehog has it).");
        title = trim(latin1_to_utf8(&rom[0x150], 48));
        serial = trim(latin1_to_utf8(&rom[0x180], 14));
        const Json& all = resource_json("md_names.json");
        const Json& names = all[serial];
        if (names.has("title")) title = names["title"].str();
        names_source_ = names["source"].str("");
        add_range(names["music"], 0x81, 0x93, true, "Music");
        add_range(names["sfx"], 0xA0, 0xD0, false, "Sound");
        if (names["sfx"].has("E1")) add_one(0xE1, names["sfx"]["E1"].str(), false);
        log.push_back(fmt("%zu sounds; Sega's SMPS sound driver (the game's own code, emulated: 0x%X every frame, "
                          "its variables at 0x%06X)", songs.size(), drv.update, drv.ram | 0xFF0000));
    }

    std::string player_name(const Song& s) override { return s.is_music ? "Music" : "Sound effects"; }
    std::vector<std::string> parts(const Song&) override {
        return {"FM 1", "FM 2", "FM 3", "FM 4", "FM 5", "FM 6", "DAC (samples)", "PSG 1", "PSG 2", "PSG 3", "Noise"};
    }
    bool can_tempo(const Song&) override { return true; }

    Lines describe(const Song& song) override {
        auto& s = static_cast<const MdSong&>(song);
        Lines lines{s.name, ""};
        lines.push_back(fmt("Sound number $%02X, asked for as the game asks: written to the driver's queue at 0x%06X",
                            s.id, (drv.ram + 0x0A) | 0xFF0000));
        lines.push_back(fmt("Sound driver: Sega's SMPS on the 68000, its update routine at 0x%06X run every video "
                            "frame (59.92 a second), as the game's interrupt runs it", drv.update));
        lines.push_back(fmt("Drum samples: the game's Z80 program (unpacked from 0x%06X by the routine at 0x%06X)",
                            drv.z80_program, drv.load));
        lines.push_back("Sound chips: YM2612 (FM, Nuked-OPN2) and SN76489 (PSG), at the chip's own rate of 53,267 Hz");
        if (!names_source_.empty()) lines.push_back("Names: " + names_source_);
        return lines;
    }

    std::unique_ptr<Renderer> render(const Song& song, const Options& options) override;

private:
    std::string names_source_;

    void add_one(int id, const std::string& name, bool music) {
        auto s = std::make_unique<MdSong>();
        s->id = id;
        s->number = id;
        s->name = name;
        s->is_music = music;
        s->tracks = music ? 10 : 0;
        add(std::move(s));
    }
    void add_range(const Json& names, int first, int last, bool music, const char* word) {
        for (int id = first; id <= last; id++) {
            std::string key = fmt("%02X", id);
            if (!names.is_null() && !names.has(key)) continue;
            add_one(id, names.has(key) ? names[key].str() : fmt("%s %02X", word, id), music);
        }
    }
};

// ------------------------------------------------------------------ playing

class MdRenderer : public Renderer {
public:
    MdRenderer(MdSet& data, const MdSong& song, const Options& options)
        : options_(options), song_(song), machine_(std::make_unique<Machine>(data.rom, data.drv)) {
        rate = (int)std::lround(RATE);
        hq = options.hq;
        Machine& m = *machine_;
        m.mute_fm = u8(mute & 0x7F);
        m.ym.mute = m.mute_fm;
        m.psg.mute = (mute >> 7) & 15;
        // the game's start: the Z80 program unpacked, then some frames of nothing
        std::lock_guard<std::mutex> lock(g_cpu_lock);
        m.enter();
        for (int i = 0; i < 4000 && !m.idle(); i++) m.step();
        for (int i = 0; i < 3; i++) frame(m);
        m.ram[(m.drv.ram + 0x0A) & 0xFFFF] = (u8)song.id;
        m.leave();
        m.samples.clear();
    }

    bool next(std::vector<float>& out) override {
        out.clear();
        if (done_) return false;
        Machine& m = *machine_;
        m.mute_fm = u8(mute & 0x7F);
        m.ym.mute = m.mute_fm;
        m.psg.mute = (mute >> 7) & 15;
        {
            std::lock_guard<std::mutex> lock(g_cpu_lock);
            m.enter();
            for (int i = 0; i < 4; i++) frame(m);
            m.leave();
        }
        out.swap(m.samples);
        double seconds = out.size() / 2.0 / rate;
        elapsed_ += seconds;
        // how much the sound moves (the chip's output rests at a small offset, not at 0), heard
        // as if no part were muted: a muted or soloed part does not end the song early
        double peak = m.raw_high >= m.raw_low ? (m.raw_high - m.raw_low) / 2 : 0;
        m.raw_low = 1e9f;
        m.raw_high = -1e9f;
        if (fading_ >= 0) {
            for (size_t i = 0; i < out.size(); i += 2) {
                double g = std::max(0.0, 1.0 - (fading_ + (double)i / 2 / rate) / options_.fade_seconds);
                out[i] *= (float)g;
                out[i + 1] *= (float)g;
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
        // over: every track stopped and the processor back at rest, then the sound dies away
        quiet_ = peak < 0.002 ? quiet_ + seconds : 0;
        if (finished_) {
            tail_ += seconds;
            if (quiet_ >= 0.25 || tail_ >= 4) done_ = true;
        } else if (heard_ && quiet_ >= 3) {
            done_ = true;   // tracks still waiting, but nothing more is heard (the end of the credits)
        }
        if (elapsed_ >= options_.max_seconds) done_ = true;
        return true;
    }

private:
    Options options_;
    const MdSong& song_;
    std::unique_ptr<Machine> machine_;
    double frame_left_ = 0, elapsed_ = 0, fading_ = -1, quiet_ = 0, tail_ = 0;
    bool done_ = false, finished_ = false, heard_ = false;
    int frames_ = 0, loops_ = 0;
    int jumped_[MUSIC_TRACKS] = {};   // each track's jump count when the last loop was counted

    // One video frame: the interrupt, then the frame's time.
    void frame(Machine& m) {
        m.vblank();
        double t = tempo;
        frame_left_ += FRAME_CYCLES / std::max(0.25, std::min(4.0, t));
        while (frame_left_ >= SAMPLE_CYCLES) {
            m.step();
            frame_left_ -= SAMPLE_CYCLES;
        }
        frames_++;
        bool any = false;
        for (int i = 0; i < ALL_TRACKS; i++) any |= m.track_on(i);
        heard_ |= any;
        if (!finished_ && m.idle() && !any && (heard_ || frames_ > 30)) finished_ = true;
        // A loop: every playing track has jumped back ($F6) since the last one. (The tracks loop on
        // their own - Green Hill Zone's drums three times in the song's one loop - and the tempo's
        // skipped frames keep the driver's state from ever coming back exactly.)
        if (song_.is_music && !finished_) {
            bool all = true, any = false;
            for (int t = 0; t < MUSIC_TRACKS; t++)
                if (m.track_on(t)) {
                    any = true;
                    all &= m.jumps[t] > jumped_[t];
                }
            if (any && all) {
                loops_++;
                for (int t = 0; t < MUSIC_TRACKS; t++) jumped_[t] = m.jumps[t];
            }
        }
    }
};

std::unique_ptr<Renderer> MdSet::render(const Song& song, const Options& options) {
    return std::make_unique<MdRenderer>(*this, static_cast<const MdSong&>(song), options);
}

}  // namespace

bool is_megadrive(const std::string& path, const Bytes& head) {
    std::string ext = path_ext(path);
    if (head.size() >= 0x110 && (!memcmp(&head[0x100], "SEGA", 4) || !memcmp(&head[0x101], "SEGA", 4))) return true;
    return ext == ".md" || ext == ".gen";
}

std::unique_ptr<SoundSet> open_megadrive(const std::string& path) {
    Bytes rom = read_file(path);
    if (rom.size() < 0x200) throw Error("This file is too small to be a Mega Drive ROM.");
    return std::make_unique<MdSet>(path, std::move(rom));
}

}  // namespace md
