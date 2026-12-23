// Xevious (Namco, 1982), from its MAME set (xevious.zip). The board's third Z80 runs the game's
// own sound program (xvi_7.2c): the main processor asks for a sound by setting its byte at
// A000-A00E in the shared memory, and the sound Z80, woken twice a frame (on lines 64 and 192 of
// 264), plays it on the Namco WSG: three voices of 32-step, 4-bit waveforms from the sound PROM
// (xvi-2.7n), at 96 kHz. Explosions come from the Namco 54xx, a Fujitsu MB8844 microcontroller
// with its own program (54xx.bin) that the main processor sends a few bytes to through the 06xx;
// its three 4-bit outputs go through resistor ladders, op-amp band-pass filters and a mixer.
//
// From MAME (BSD-3-Clause): the MB88xx core (Ernesto Corvi), the 54xx's wiring (Aaron Giles), the
// Galaga/Xevious filter circuit (Derrick Renaud), the WSG's register layout (namco.cpp) and the
// board's timing (xevious.cpp, galaga.cpp).
#include <algorithm>
#include <cmath>
#include <cstring>

#include "../core/soundset.h"
#include "../core/zip.h"

extern "C" {
#include "../../native/z80/z80.h"
}

namespace xevious {

namespace {

const int RATE = 96000;
const double CPU_CLOCK = 3072000.0;                  // 18.432 MHz / 6
const double LINE_CYCLES = 192.0;                    // 384 pixels at 6.144 MHz
const double FRAME_RATE = 6144000.0 / (384 * 264);   // 60.606 Hz
const double MCU_RATE = 1536000.0 / 6;               // the 54xx's instruction cycles a second

// ------------------------------------------------------------------ the 54xx (MB8844)

class Mb88 {
public:
    u8 rom[1024] = {};
    u8 cmd = 0;                  // the byte the 06xx latched: K = high nibble, R0 = low nibble
    u8 out[3] = {0, 0, 0};       // O low, O high, R1: the three sound outputs

    void reset() {
        PC = PA = SI = A = X = Y = 0;
        st = 1;
        zf = cf = vf = sf = 0;
        pio = TH = TL = SB = 0;
        TP = 0;
        pend = 0;
        in_irq = false;
        memset(SP, 0, sizeof SP);
        memset(ram, 0, sizeof ram);
        r1 = oout = 0;
        out[0] = out[1] = out[2] = 0;
    }
    void irq(bool on) {
        if (!ifl && on && (pio & 4)) pend |= 4;
        ifl = on;
    }
    // Runs one instruction; its cycles.
    int step() {
        u8 op = fetch(), arg;
        int oc = 1;
        switch (op) {
            case 0x00: st = 1; break;
            case 0x01: write_o(u8(cf << 4 | A)); st = 1; break;
            case 0x02: st = 1; break;
            case 0x03: write_r(Y & 3, A); st = 1; break;
            case 0x04: Y = A; st = 1; break;
            case 0x05: TH = A; st = 1; break;
            case 0x06: TL = A; st = 1; break;
            case 0x07: SB = A; st = 1; break;
            case 0x08: Y++; st_c(Y); Y &= 15; zf = Y == 0; break;
            case 0x09: arg = u8(rd(ea()) + 1); st_c(arg); arg &= 15; zf = arg == 0; wr(ea(), arg); break;
            case 0x0a: wr(ea(), A); Y++; st_c(Y); Y &= 15; zf = Y == 0; break;
            case 0x0b: arg = rd(ea()); wr(ea(), A); A = arg; zf = A == 0; st = 1; break;
            case 0x0c: A = u8(A << 1 | cf); st_c(A); cf = st ^ 1; A &= 15; zf = A == 0; break;
            case 0x0d: A = rd(ea()); zf = A == 0; st = 1; break;
            case 0x0e: arg = u8(rd(ea()) + A + cf); st_c(arg); cf = st ^ 1; A = arg & 15; zf = A == 0; break;
            case 0x0f: A &= rd(ea()); zf = A == 0; st = zf ^ 1; break;
            case 0x10: if (cf || A > 9) A += 6; st_c(A); cf = st ^ 1; A &= 15; break;
            case 0x11: if (cf || A > 9) A += 10; st_c(A); cf = st ^ 1; A &= 15; break;
            case 0x12: A = (cmd >> 4) & 15; zf = A == 0; st = 1; break;
            case 0x13: A = read_r(Y & 3); zf = A == 0; st = 1; break;
            case 0x14: A = Y; zf = A == 0; st = 1; break;
            case 0x15: A = TH; zf = A == 0; st = 1; break;
            case 0x16: A = TL; zf = A == 0; st = 1; break;
            case 0x17: A = SB; zf = A == 0; st = 1; break;
            case 0x18: Y--; st_c(Y); Y &= 15; break;
            case 0x19: arg = u8(rd(ea()) - 1); st_c(arg); arg &= 15; zf = arg == 0; wr(ea(), arg); break;
            case 0x1a: wr(ea(), A); Y--; st_c(Y); Y &= 15; zf = Y == 0; break;
            case 0x1b: arg = X; X = A; A = arg; zf = A == 0; st = 1; break;
            case 0x1c: A = u8(A | cf << 4); st_c(u8(A << 4)); cf = st ^ 1; A >>= 1; A &= 15; zf = A == 0; break;
            case 0x1d: wr(ea(), A); st = 1; break;
            case 0x1e: arg = u8(rd(ea()) - A - cf); st_c(arg); cf = st ^ 1; A = arg & 15; zf = A == 0; break;
            case 0x1f: A |= rd(ea()); zf = A == 0; st = zf ^ 1; break;
            case 0x20: arg = read_r(Y >> 2); write_r(Y >> 2, u8(arg | 1 << (Y & 3))); st = 1; break;
            case 0x21: cf = 1; st = 1; break;
            case 0x22: arg = read_r(Y >> 2); write_r(Y >> 2, u8(arg & ~(1 << (Y & 3)))); st = 1; break;
            case 0x23: cf = 0; st = 1; break;
            case 0x24: st = (read_r(Y >> 2) >> (Y & 3) & 1) ? 0 : 1; break;
            case 0x25: st = ifl ^ 1; break;
            case 0x26: st = vf ^ 1; vf = 0; break;
            case 0x27: st = sf ^ 1; sf = 0; break;
            case 0x28: st = cf ^ 1; break;
            case 0x29: st = zf ^ 1; break;
            case 0x2a: wr(ea(), SB); zf = SB == 0; st = 1; break;
            case 0x2b: SB = rd(ea()); zf = SB == 0; st = 1; break;
            case 0x2c: SI = (SI - 1) & 3; PC = SP[SI] & 0x3f; PA = (SP[SI] >> 6) & 0x1f; st = 1; break;
            case 0x2d: A = u8(~A + 1) & 15; st = A != 0; break;
            case 0x2e: arg = u8(rd(ea()) - A); cf = (arg & 0x10) != 0; arg &= 15; st = arg != 0; zf = st ^ 1; break;
            case 0x2f: A ^= rd(ea()); st = A != 0; zf = st ^ 1; break;
            case 0x3c:
                in_irq = false;
                SI = (SI - 1) & 3;
                PC = SP[SI] & 0x3f;
                PA = (SP[SI] >> 6) & 0x1f;
                st = (SP[SI] >> 13) & 1;
                zf = (SP[SI] >> 14) & 1;
                cf = (SP[SI] >> 15) & 1;
                break;
            case 0x3d: PA = rom[pc() & 0x3ff] & 0x1f; PC = u8(A * 4); oc++; st = 1; break;
            case 0x3e: pio |= fetch(); oc++; st = 1; break;
            case 0x3f: pio &= u8(~fetch()); oc++; st = 1; break;
            default:
                if (op >= 0x30 && op <= 0x33) { arg = rd(ea()); wr(ea(), u8(arg | 1 << (op & 3))); st = 1; }
                else if (op >= 0x34 && op <= 0x37) { arg = rd(ea()); wr(ea(), u8(arg & ~(1 << (op & 3)))); st = 1; }
                else if (op >= 0x38 && op <= 0x3b) st = (rd(ea()) >> (op & 3) & 1) ? 0 : 1;
                else if (op >= 0x40 && op <= 0x43) { write_r(0, u8(read_r(0) | 1 << (op & 3))); st = 1; }
                else if (op >= 0x44 && op <= 0x47) { write_r(0, u8(read_r(0) & ~(1 << (op & 3)))); st = 1; }
                else if (op >= 0x48 && op <= 0x4b) st = (read_r(2) >> (op & 3) & 1) ? 0 : 1;
                else if (op >= 0x4c && op <= 0x4f) st = (A >> (op & 3) & 1) ? 0 : 1;
                else if (op >= 0x50 && op <= 0x53) { arg = rd(op & 3); wr(op & 3, A); A = arg; zf = A == 0; st = 1; }
                else if (op >= 0x54 && op <= 0x57) { arg = rd((op & 3) + 4); wr((op & 3) + 4, Y); Y = arg; zf = Y == 0; st = 1; }
                else if (op >= 0x58 && op <= 0x5f) { X = op & 7; zf = X == 0; st = 1; }
                else if (op >= 0x60 && op <= 0x67) {
                    arg = fetch();
                    oc++;
                    if (st) {
                        SP[SI] = pc();
                        SI = (SI + 1) & 3;
                        PC = arg & 0x3f;
                        PA = u8((op & 7) << 2 | arg >> 6);
                    }
                    st = 1;
                } else if (op >= 0x68 && op <= 0x6f) {
                    arg = fetch();
                    oc++;
                    if (st) {
                        PC = arg & 0x3f;
                        PA = u8((op & 7) << 2 | arg >> 6);
                    }
                    st = 1;
                } else if (op >= 0x70 && op <= 0x7f) { arg = u8((op & 15) + A); st_c(arg); cf = st ^ 1; A = arg & 15; zf = A == 0; }
                else if (op >= 0x80 && op <= 0x8f) { Y = op & 15; zf = Y == 0; st = 1; }
                else if (op >= 0x90 && op <= 0x9f) { A = op & 15; zf = A == 0; st = 1; }
                else if (op >= 0xa0 && op <= 0xaf) { arg = u8((op & 15) - Y); cf = (arg & 0x10) != 0; arg &= 15; st = arg != 0; zf = st ^ 1; }
                else if (op >= 0xb0 && op <= 0xbf) { arg = u8((op & 15) - A); cf = (arg & 0x10) != 0; arg &= 15; st = arg != 0; zf = st ^ 1; }
                else { if (st) PC = op & 0x3f; st = 1; }   // jmp
        }
        return burn(oc);
    }

private:
    u8 ram[64] = {};
    u8 PC = 0, PA = 0, SI = 0, A = 0, X = 0, Y = 0;
    u8 st = 1, zf = 0, cf = 0, vf = 0, sf = 0, ifl = 0;
    u8 pio = 0, TH = 0, TL = 0, SB = 0, pend = 0, r1 = 0, oout = 0;
    u16 SP[4] = {};
    int TP = 0;
    bool in_irq = false;

    u16 pc() const { return u16(PA << 6 | PC); }
    u8 fetch() {
        u8 v = rom[pc() & 0x3ff];
        if (++PC >= 0x40) {
            PC = 0;
            PA++;
        }
        return v;
    }
    u8 ea() const { return u8(X << 4 | Y); }
    u8 rd(u8 a) const { return ram[a & 63] & 15; }
    void wr(u8 a, u8 v) { ram[a & 63] = v & 15; }
    void st_c(u8 v) { st = (v & 0x10) ? 0 : 1; }
    // the 54xx's wiring: R0 is the command's low nibble, R1 the third output; the rest read 0
    u8 read_r(int p) const { return p == 0 ? (cmd & 15) : p == 1 ? r1 : 0; }
    void write_r(int p, u8 v) {
        if (p == 1) out[2] = r1 = v & 15;
    }
    void write_o(u8 index) {   // 8-bit O port: bit 4 picks the nibble
        int shift = (index & 0x10) ? 4 : 0;
        u8 mask = u8(0xf << shift);
        oout = u8((oout & ~mask) | ((index << shift) & mask));
        out[0] = oout & 15;
        out[1] = oout >> 4;
    }
    void timer() {
        TL = (TL + 1) & 15;
        if (!TL) {
            TH = (TH + 1) & 15;
            if (!TH) {
                vf = 1;
                pend |= 2;
            }
        }
    }
    int burn(int cycles) {
        if (pio & 0x80) {
            TP += cycles;
            while (TP >= 32) {
                TP -= 32;
                timer();
            }
        }
        if (!in_irq && (pend & pio)) {
            in_irq = true;
            SP[SI] = u16(pc() | cf << 15 | zf << 14 | st << 13);
            SI = (SI + 1) & 3;
            PC = (pend & pio & 4) ? 2 : (pend & pio & 2) ? 4 : 6;
            PA = 0;
            st = 1;
            pend = 0;
            cycles += 3;
        }
        return cycles;
    }
};

// The board's circuit after the 54xx (MAME's galaga_discrete): each output through a 4-bit
// resistor ladder (47k, 22k, 10k, 4.7k from 4 V) into a multiple-feedback band-pass op-amp
// filter, then an op-amp mixer, a 0.1 uF coupling capacitor and the board's gain.
struct BandPass {
    double a1 = 0, a2 = 0, b0 = 0, b2 = 0, k = 0, x1 = 0, x2 = 0, y1 = 0, y2 = 0;
    void init(double r1, double r3, double rf, double c1, double c2) {
        double rt = 1.0 / (1.0 / r1 + 1.0 / r3);
        k = rt / r1;
        double fc = 1.0 / (2 * 3.14159265358979323846 * std::sqrt(rt * rf * c1 * c2));
        double d = (c1 + c2) / std::sqrt(rf / rt * c1 * c2);
        double gain = -rf / rt * c2 / (c1 + c2);
        double wc = RATE * 2.0 * std::tan(3.14159265358979323846 * fc / RATE), t = 2.0 * RATE, den = t * t + d * wc * t + wc * wc;
        a1 = 2.0 * (wc * wc - t * t) / den;
        a2 = (t * t - d * wc * t + wc * wc) / den;
        b0 = d * wc * t / den * gain;
        b2 = -b0;
    }
    double step(double vin, double vref) {
        double v = (vin - vref) * k;
        double o = -a1 * y1 - a2 * y2 + b0 * v + b2 * x2 + vref;
        x2 = x1;
        x1 = v;
        y2 = y1;
        o = std::min(3.5, std::max(0.0, o));   // the op-amp's rails (5 V less 1.5, and 0)
        y1 = o - vref;
        return o;
    }
};

class Filters {
public:
    Filters() {
        double r[4] = {47e3, 22e3, 10e3, 4.7e3}, total = 0;
        for (double x : r) total += 1 / x;
        for (int i = 0; i < 16; i++) {
            double cur = 0;
            for (int b = 0; b < 4; b++)
                if (i >> b & 1) cur += 4.0 / r[b];
            dac_[i] = cur / total;
        }
        double dac_r = 1 / total;
        ch_[0].init(dac_r + 100e3, 22e3, 220e3, 0.001e-6, 0.001e-6);   // fed by R1 (output 2)
        ch_[1].init(dac_r + 47e3, 10e3, 150e3, 0.01e-6, 0.01e-6);      // O high (output 1)
        ch_[2].init(dac_r + 150e3, 22e3, 470e3, 0.01e-6, 0.01e-6);     // O low (output 0)
        amp_ = 1.0 - std::exp(-1.0 / RATE / (100e3 * 0.1e-6));
    }
    // One sample from the three outputs, as a fraction of full scale; `mute` silences them.
    double step(const u8 out[3], bool mute) {
        const double vref = 5.0 * 2200 / (3300 + 2200);
        double o1 = ch_[0].step(dac_[out[2]], vref), o2 = ch_[1].step(dac_[out[1]], vref),
               o3 = ch_[2].step(dac_[out[0]], vref);
        double i = (vref - o1) / 33e3 + (vref - o2) / 33e3 + (vref - o3) / 10e3, v = i * 3300;
        cap_ += (v - cap_) * amp_;
        v -= cap_;
        return mute ? 0.0 : v * 40800 / 32768 * 0.90;
    }

private:
    double dac_[16];
    BandPass ch_[3];
    double amp_ = 0, cap_ = 0;
};

// ------------------------------------------------------------------ the sounds

struct Effect54 {
    const char* name;
    const char* note;
    u8 bytes[7];
};
// The three byte strings the main program sends the 54xx (its 06xx sends at 0F12-0F4A): 3x and
// 4x set a sound's parameters (4 bytes), 1x and 2x play it.
const Effect54 EFFECTS54[] = {
    {"Solvalou explosion", "sent at 1511, where the game stops the in-game music (the player's ship is hit)",
     {0x30, 0x40, 0x00, 0x02, 0xdf, 0x10, 0x10}},
    {"Explosion (with sound 06)", "sent at 28A1 with sound 06", {0x30, 0x80, 0x80, 0x01, 0xff, 0x10, 0x10}},
    {"Explosion (54xx type B)", "sent at 1A20", {0x40, 0x40, 0x40, 0x01, 0xff, 0x20, 0x20}},
};

struct XevSong : Song {
    int request = -1;    // the sound program's number (its byte at A000 + number), or none
    int effect54 = -1;   // an EFFECTS54 entry sent at the same time, or none
    bool repeat = false; // the game asks for it again whenever it ends (the in-game music)
};

struct Rom {
    Bytes sound, mcu, waves;
};

class XevRenderer;

class XevSet : public SoundSet {
public:
    Rom rom;

    XevSet(const std::string& p) {
        path = p;
        kind = "xevious";
        mono_game = true;
        title = "Xevious (Namco, 1982)";
        ZipFile zip(path);
        auto get = [&](const char* name, size_t size) {
            for (auto& e : zip.entries())
                if (lower(e.name) == name) {
                    Bytes b = zip.read(e, 0, (size_t)e.size);
                    if (b.size() < size) break;
                    return b;
                }
            throw Error(std::string("This Xevious set has no ") + name + " (or it is damaged).");
        };
        rom.sound = get("xvi_7.2c", 0x1000);
        rom.mcu = get("54xx.bin", 0x400);
        rom.waves = get("xvi-2.7n", 0x100);
        static const char* names[15] = {
            "Credit", "Game start", "Name entry (1)", "Name entry (2)", "Extra Solvalou", nullptr, nullptr, nullptr,
            nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, "In-game music"};
        for (int i = 0; i < 15; i++) {
            auto s = std::make_unique<XevSong>();
            s->request = i;
            s->name = names[i] ? names[i] : fmt("Sound %02X", i);
            if (i == 6) {
                s->effect54 = 1;
                s->name = "Sound 06 (with an explosion)";
            }
            s->number = i;
            s->address = 0xA000 + i;
            s->is_music = i == 1 || i == 2 || i == 3 || i == 14;
            s->repeat = i == 14;
            s->loops = s->repeat;
            s->bank = "Sound Z80";
            add(std::move(s));
        }
        for (int i = 0; i < 3; i++) {
            if (i == 1) continue;   // played with sound 06, above
            auto s = std::make_unique<XevSong>();
            s->effect54 = i;
            s->name = EFFECTS54[i].name;
            s->number = 15 + i;
            s->bank = "54xx";
            add(std::move(s));
        }
        log.push_back(fmt("%d sounds: the game's sound program on its Z80, the WSG and the 54xx", (int)songs.size()));
    }

    std::string player_name(const Song& song) override {
        auto& s = static_cast<const XevSong&>(song);
        if (s.request < 0) return "54xx (noise)";
        return s.is_music ? "Music" : "Sound effects";
    }
    std::vector<std::string> parts(const Song&) override { return {"WSG voice 1", "WSG voice 2", "WSG voice 3", "54xx noise"}; }

    Lines describe(const Song& song) override {
        auto& s = static_cast<const XevSong&>(song);
        Lines l{s.name, ""};
        if (s.request >= 0) {
            l.push_back(fmt("Sound %02X of the sound program (xvi_7.2c): asked for by setting A%03X", s.request,
                            s.request));
            l.push_back("Played by the game's own sound Z80 (emulated) on the Namco WSG (3 voices, 4-bit waveforms "
                        "from xvi-2.7n)");
        }
        if (s.repeat)
            l.push_back("The game asks for it again each time it ends, the whole time you play: that is its loop");
        if (s.effect54 >= 0) {
            const Effect54& e = EFFECTS54[s.effect54];
            std::string bytes;
            for (u8 b : e.bytes) bytes += fmt("%02X ", b);
            l.push_back("54xx bytes " + bytes + "(" + e.note + "), on its own program (54xx.bin, an MB8844 "
                        "emulated) and the board's filters");
        }
        return l;
    }

    std::unique_ptr<Renderer> render(const Song& song, const Options& options) override;
};

class XevRenderer : public Renderer {
public:
    XevRenderer(const Rom& rom, const XevSong& song, const Options& options) : rom_(rom), song_(song), options_(options) {
        rate = RATE;
        memset(mem_, 0, sizeof mem_);
        memcpy(mem_, rom.sound.data(), 0x1000);
        z80_init(&z_);
        z_.userdata = this;
        z_.read_byte = [](void* u, u16 a) -> u8 { return static_cast<XevRenderer*>(u)->mem_[a]; };
        z_.write_byte = [](void* u, u16 a, u8 v) { static_cast<XevRenderer*>(u)->write(a, v); };
        z_.port_in = [](z80*, u8) -> u8 { return 0xFF; };
        z_.port_out = [](z80*, u8, u8) {};
        memcpy(mcu_.rom, rom.mcu.data(), 0x400);
        mcu_.reset();
        // the board running for a moment first (the sound program clears its memory; the filters settle)
        for (int i = 0; i < RATE / 2; i++) sample();
        if (song.request >= 0) mem_[0xA000 + song.request] = 1;
        if (song.effect54 >= 0) {
            const u8* b = EFFECTS54[song.effect54].bytes;
            send_.assign(b, b + 7);
        }
    }

    bool next(std::vector<float>& out) override {
        out.clear();
        if (done_) return false;
        const int n = RATE / 50;
        double peak = 0;
        for (int i = 0; i < n; i++) {
            double heard;
            double v = sample(&heard);
            peak = std::max(peak, std::fabs(heard));
            if (fading_ >= 0) v *= std::max(0.0, 1.0 - (fading_ + (double)i / RATE) / options_.fade_seconds);
            out.push_back((float)v);
            out.push_back((float)v);
        }
        double seconds = (double)n / RATE;
        elapsed_ += seconds;
        if (fading_ >= 0) {
            fading_ += seconds;
            if (fading_ >= options_.fade_seconds) done_ = true;
        } else if (song_.repeat && options_.loops && laps_ >= options_.loops) {
            if (options_.fade) fading_ = 0;
            else {
                ramp_out(out, rate);
                done_ = true;
            }
        }
        bool busy = song_.request >= 0 && (mem_[0xA000 + song_.request] || mem_[0xA014 + song_.request]);
        quiet_ = peak < 0.001 ? quiet_ + seconds : 0;
        if (!busy && send_.empty() && quiet_ >= 0.25) done_ = true;
        if (!song_.is_music && fading_ < 0 && elapsed_ >= 10) {
            options_.fade_seconds = 2;
            fading_ = 0;
        }
        if (elapsed_ >= options_.max_seconds) done_ = true;
        return true;
    }

private:
    const Rom& rom_;
    const XevSong& song_;
    Options options_;
    z80 z_;
    u8 mem_[0x10000];
    Mb88 mcu_;
    Filters filters_;
    // the WSG
    u8 regs_[32] = {};
    u32 freq_[3] = {}, count_[3] = {};
    int wave_[3] = {}, vol_[3] = {};
    // timing
    double cpu_owed_ = 0, mcu_owed_ = 0;
    long line_ = 0;           // the sound Z80's cycles until its next wake-up
    double until_nmi_ = 64 * LINE_CYCLES;
    bool nmi_late_ = false;
    std::vector<u8> send_;    // bytes still to go to the 54xx
    double send_clock_ = 0;   // the 06xx's period (1/6000 s with Xevious's setting 0x68), in samples
    bool cs_ = false;
    int laps_ = 0;
    bool done_ = false;
    double elapsed_ = 0, fading_ = -1, quiet_ = 0;

    void write(u16 a, u8 v) {
        if (a < 0x1000) return;
        if (a >= 0x6800 && a < 0x6820) {
            wsg(a & 31, v);
            return;
        }
        if (song_.repeat && a == 0xA000u + song_.request && v == 0 && mem_[a]) {
            // the sound ended: the game's main loop asks for it again at once
            laps_++;
            return;
        }
        mem_[a] = v;
    }

    // namco.cpp's pacman_sound_w: voices' waveforms at 05/0A/0F, frequencies 10-14, 16-19, 1B-1E
    // (20 bits, the first voice's lowest nibble at 10), volumes 15, 1A, 1F.
    void wsg(int o, u8 v) {
        v &= 15;
        regs_[o] = v;
        if (o == 5 || o == 10 || o == 15) {
            wave_[(o - 5) / 5] = v & 7;
            return;
        }
        if (o < 0x10) return;
        int c = o <= 0x15 ? 0 : o <= 0x1a ? 1 : 2;
        if (o == 0x15 || o == 0x1a || o == 0x1f) {
            vol_[c] = v;
            return;
        }
        freq_[c] = (c == 0 ? regs_[0x10] : 0) + (regs_[c * 5 + 0x11] << 4) + (regs_[c * 5 + 0x12] << 8) +
                   (regs_[c * 5 + 0x13] << 12) + (regs_[c * 5 + 0x14] << 16);
    }

    // One output sample at the WSG's own rate (96 kHz): the WSG, the 54xx and its filters.
    double sample(double* unmuted = nullptr) {
        // the sound Z80, woken on lines 64 and 192
        cpu_owed_ += CPU_CLOCK / RATE;
        while (cpu_owed_ > 0) {
            if (until_nmi_ <= 0) {
                z80_gen_nmi(&z_);
                nmi_late_ = !nmi_late_;
                until_nmi_ += (nmi_late_ ? 136 : 128) * LINE_CYCLES;
            }
            unsigned long before = z_.cyc;
            z80_step(&z_);
            double c = (double)(z_.cyc - before);
            cpu_owed_ -= c;
            until_nmi_ -= c;
        }
        // the 06xx: a byte at each period, the 54xx's chip select (its interrupt) for the first half
        if (!send_.empty()) {
            if (send_clock_ <= 0) {
                mcu_.cmd = send_.front();
                mcu_.irq(true);
                cs_ = true;
                send_clock_ += RATE / 6000.0;
            }
            send_clock_ -= 1;
            if (cs_ && send_clock_ < RATE / 12000.0) {
                mcu_.irq(false);
                cs_ = false;
                send_.erase(send_.begin());
            }
        }
        mcu_owed_ += MCU_RATE / RATE;
        while (mcu_owed_ > 0) mcu_owed_ -= mcu_.step();
        u32 muted = mute.load();
        double sum = 0, all = 0;
        for (int c = 0; c < 3; c++) {
                count_[c] = (count_[c] + freq_[c]) & 0xFFFFF;
                int w = ((rom_.waves[wave_[c] * 32 + (count_[c] >> 15)] & 15) - 8) * vol_[c];
                all += w;
                if (!(muted >> c & 1)) sum += w;
        }
        const double WSG_GAIN = 0.90 * 10.0 / 16.0 / (128 * 3);   // MAME's mix level
        double noise = filters_.step(mcu_.out, false), noise_out = (muted >> 3 & 1) ? 0 : noise;
        if (unmuted) *unmuted = all * WSG_GAIN + noise;
        return sum * WSG_GAIN + noise_out;
    }
};

std::unique_ptr<Renderer> XevSet::render(const Song& song, const Options& options) {
    return std::make_unique<XevRenderer>(rom, static_cast<const XevSong&>(song), options);
}

}  // namespace

bool is_xevious(const std::string& path) {
    if (lower(path_ext(path)) != ".zip") return false;
    try {
        ZipFile zip(path);
        bool sound = false, mcu = false;
        for (auto& e : zip.entries()) {
            sound |= lower(e.name) == "xvi_7.2c";
            mcu |= lower(e.name) == "54xx.bin";
        }
        return sound && mcu;
    } catch (const Error&) {
        return false;
    }
}

std::unique_ptr<SoundSet> open_xevious(const std::string& path) { return std::make_unique<XevSet>(path); }

}  // namespace xevious
