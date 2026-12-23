// SNES music: SPC files and ROMs, played by blargg's SPC700 + S-DSP emulator (snes_spc).
#pragma once

#include <unordered_map>

#include "../core/soundset.h"

class Snes_Spc;
class SPC_Filter;

namespace snes {

constexpr int RATE = 32000;

// The sound chip: snes_spc with the SNES's output filter (as spc_wrap.cpp had it).
class Spc {
public:
    Spc();
    ~Spc();
    std::string load(const Bytes& image);               // "" or the error
    const char* play(s16* out, int count);               // count samples (count / 2 stereo pairs); error or null
    void render(int frames);                             // played and thrown away
    void write_port(int port, int value);
    void mute(int voices);                               // bit i: voice i not heard
    void tempo(double speed);                            // 1: normal (the chip's timers run faster or slower)
    bool voices_sounding(u32 voices) const;              // any of these voices has a non-zero envelope
    int dsp(int address) const;                          // a DSP register
    int pc();                                            // the SPC700's program counter (tests)
    void silence();                                      // every voice and the echo quiet at once
    int read_port(int port);
    u8* ram();
private:
    Snes_Spc* spc_;
    SPC_Filter* filter_;
};

struct SnesSong : Song {
    std::string kind = "song";       // "song", "sfx", "spc"
    std::string spc_path;
    int song_id = -1;
    int port = 2;
    std::string game;
    int length = 0;                  // seconds, from SPC tags
    int fade = 0;                    // ms
    // Per driver
    int source = -1;                 // index of the driver's song (N-SPC, Capcom) or bank (profiles)
    int bank_game = -1;              // profile: index of the game; bank: index of the bank
    int bank_index = -1;
    int number_in_game = -1;
    // what the game does around the song: songs started first (their echo stays on, as in a
    // cave), and (port, value) writes after it (Super Mario World: Yoshi's drums, hurry up)
    std::vector<int> before;
    std::vector<std::pair<int, int>> first, after;   // (port, value) writes before and after it
};

class SnesRenderer;

class SnesSet : public SoundSet {
public:
    SnesSet() { kind = "snes"; }
    std::string player_name(const Song& s) override {
        const auto& g = static_cast<const SnesSong&>(s).game;
        return g.empty() ? "Music" : g;
    }
    std::unique_ptr<Renderer> render(const Song& song, const Options& options) override;
    std::vector<std::string> parts(const Song&) override { return numbered_parts("Voice", 8); }
    bool can_tempo(const Song&) override { return true; }
    virtual Bytes spc_image(const SnesSong&) { return {}; }
    // Sets up the chip for `song` its own way; false: load the image and send the song id.
    virtual bool prelude(SnesRenderer&, const SnesSong&) { return false; }
    std::vector<int> loop_ignore;
    // N-SPC: where the driver keeps its place in the song's list of patterns. Its going back with
    // the repeat counter at FF (forever) is the song's loop: exact, where watching the RAM for a
    // repeat misses loops that do not last a whole number of blocks.
    int pattern_pointer = -1;
    // Seconds the song is played unheard before it starts for real. In the game the chip always
    // played something before (the Nintendo logo at least), so the driver's per-track note pitches
    // are never 0. From a cold start Super Mario World's vibrato, starting over a rest, works
    // around note 0, goes below it and wraps to an octave its pitch routine takes ~250 loops to
    // reach: the driver falls behind and the music drags for about a second (Bowser's Castle
    // Emerges, Fortress, World Clear, Super Mario Bros.' title in All-Stars).
    double prime = 0;
    Bytes rom;
};

// An SPC file image of a sound RAM that starts its driver at `entry`.
Bytes spc_image(const Bytes& ram, int entry);
u16 word16(const u8* ram, int at);

// (stereo output as int16, the RAM afterwards)
struct Probe {
    std::vector<s16> buf;
    Bytes ram;
};
Probe probe(const Bytes& image, int port, int value, double seconds, bool want_ram = false);

// A sound's loudness 10 ms at a time (scaled to 1), and how many of those are heard.
struct Shape {
    std::vector<double> env;
    int length = 0;
};
Shape shape_of(const std::vector<s16>& buf);
bool same_sound(const Shape& a, const Shape& b);
int peak(const std::vector<s16>& buf);

// Every (port, value) that makes the driver play a sound (cached).
std::vector<std::pair<int, int>> find_effects(const Bytes& image, const std::vector<int>& ports, const Progress& progress,
                                              const std::vector<int>& skip = {});

class SnesRenderer : public Renderer {
public:
    SnesRenderer(SnesSet& data, const Options& options);
    void start(const SnesSong& song);
    bool next(std::vector<float>& out) override;
    void render(int frames) { spc.render(frames); }
    Spc spc;
private:
    SnesSet& data_;
    const SnesSong* song_ = nullptr;
    Options options_;
    std::vector<s16> buffer_;
    double history_[4][2] = {};
    double phase_ = 0;
    // loop watching
    int frames_ = 0;
    int period_ = 0;
    std::vector<u8> mask_;
    std::vector<std::vector<u8>> learning_;
    std::unordered_map<u64, int> seen_;
    u64 last_ = 0;
    bool has_last_ = false;
    int loop_count_ = 0, player_period_ = 0, next_loop_ = 0;
    int last_pattern_ = -1, pattern_loops_ = 0;
    // blocks()
    double elapsed_ = 0, quiet_ = 0, fade_at_ = -1, fade_ = 8.0, limit_ = 300.0;
    u32 muted_ = 0;
    double speed_ = 1.0;
    bool done_ = false;

    void watch_loop(bool audible);
    void note(const std::vector<u8>& state, int n);
    void resample(const std::vector<double>& block, std::vector<double>& out);
};

std::string header_title(const Bytes& rom);
std::string title(const Bytes& rom);

// The drivers (snes_nspc.cpp, snes_capcom.cpp, snes_square.cpp, snes_rare.cpp)
std::unique_ptr<SoundSet> open_nspc(const std::string& path, const Bytes& rom, const Progress& progress);
std::unique_ptr<SoundSet> open_capcom(const std::string& path, const Bytes& rom, const Progress& progress);
std::unique_ptr<SoundSet> open_square(const std::string& path, const Bytes& rom, const Progress& progress);
std::unique_ptr<SoundSet> open_rare(const std::string& path, const Bytes& rom, const Progress& progress);

// snes_capcom.cpp's helpers, used by the others
std::string mapping(const Bytes& rom);
long snes_offset(const Bytes& rom, const std::string& kind, u32 address);   // -1: none

// snes_nspc.cpp's helpers
struct Block {
    int address;
    size_t at;
    int length;
};
struct Transfer {
    size_t offset = 0, length = 0;
    std::vector<Block> blocks;
    int entry = 0;
    size_t data_length() const {
        size_t n = 0;
        for (auto& b : blocks) n += b.length;
        return n;
    }
    void apply(Bytes& ram, const Bytes& rom) const {
        for (auto& b : blocks) put(ram, b.address, rom, b.at, b.length);
    }
};
std::optional<Transfer> read_transfer(const Bytes& rom, long offset, bool ends_with_address = true);
std::vector<Transfer> find_containing(const Bytes& rom, long place);

std::unique_ptr<SoundSet> open_snes(const std::string& path, const Progress& progress);

}  // namespace snes
