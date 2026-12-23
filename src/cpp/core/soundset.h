// What every console's module gives the window: a set of songs, their details, and a renderer.
#pragma once

#include <atomic>
#include <map>

#include "common.h"
#include "json.h"

struct Song {
    std::string name;
    int number = -1;              // -1: none
    u64 address = 0;              // "Stored at" (0: not shown)
    long long size = 0;           // bytes, 0: not shown
    int tracks = 0;
    int tempo = 0;                // first tempo in BPM, 0: none
    std::string bank = "-";
    bool is_music = true;
    bool is_cry = false;
    bool loops = true;
    virtual ~Song() = default;
};

// The Sound menu's choices, and how long to play.
struct Options {
    bool hq = false;
    bool reverb = true;
    std::string channels = "default";
    int loops = 2;                // how many times the end is reached before it stops (0: forever)
    bool fade = true;             // fade out at the end, or stop where the loop goes back
    double fade_seconds = 8.0;
    u32 mute = 0;                 // bit i: part i (SoundSet::parts) silent
    double tempo = 1.0;           // 1: the song's own speed
    double max_seconds = 900.0;
};

// Plays one song: a block of interleaved stereo samples (-1..1) at a time.
struct Renderer {
    int rate = 32000;
    bool hq = false;
    bool native_channels = false;     // the game's own mono setting is used (no mixing down here)
    std::string note;                 // shown in the status bar
    // Changed by the window while it plays (SoundSet::parts and can_tempo say what applies).
    std::atomic<u32> mute{0};
    std::atomic<double> tempo{1.0};
    virtual ~Renderer() = default;
    // Clears `out` and puts the next block in it. False once the song is over (`out` may still
    // hold its last samples).
    virtual bool next(std::vector<float>& out) = 0;
};

struct SoundSet {
    std::string kind;                 // "snes", "nes", "gb", "mp2k", ...
    std::string title;
    std::string path;
    std::vector<std::unique_ptr<Song>> songs;
    Lines log;
    std::vector<std::string> channel_modes;   // Pokemon Yellow's earphone modes
    bool mono_game = false;                   // no stereo setting at all (NES, Pokemon Red/Blue)

    virtual ~SoundSet() = default;
    virtual Lines describe(const Song& song) { return {song.name}; }
    virtual std::string player_name(const Song&) { return "Music"; }
    virtual std::unique_ptr<Renderer> render(const Song& song, const Options& options) = 0;
    // The parts of a song that can be silent one by one (tracks or sound channels), and whether
    // its speed can change; none and no by default.
    virtual std::vector<std::string> parts(const Song&) { return {}; }
    virtual bool can_tempo(const Song&) { return false; }

    // Adds a song, renaming it "name (2)" and so on if the name is taken.
    Song* add(std::unique_ptr<Song> song);
    std::map<std::string, Song*> by_name;
};

// Switch games need the user's own keys file (prod.keys); the window sets its path from its
// settings, rpcli from --keys. Opening a Switch file without it (or with a file that lacks a key
// the game needs) throws NeedsSwitchKeys, so the window can ask for the file.
std::string& switch_keys_path();
struct NeedsSwitchKeys : Error {
    explicit NeedsSwitchKeys(const std::string& text) : Error(text) {}
};

// Every supported kind of file; throws Error with the reason when nothing can read it.
std::unique_ptr<SoundSet> open_rom(const std::string& path, const Progress& progress = nullptr, long song_table = -1);

// Files the program keeps next to itself.
std::string user_file(const std::string& name);
// A data file built into the program (the name tables, profiles).
const std::string& resource(const std::string& name);
const Json& resource_json(const std::string& name);

// retro_player_cache.json: results of slow searches, by key.
Json cache_get(const std::string& key);
// True if the key is there (its value may be null).
bool cache_lookup(const std::string& key, Json& value);
void cache_put(const std::string& key, const Json& value);

// "Track 1", "Track 2"... (at most 32: the bits of Options::mute)
std::vector<std::string> numbered_parts(const std::string& word, int count);
// render() with the options' parts and tempo already set on the renderer.
std::unique_ptr<Renderer> make_renderer(SoundSet& set, const Song& song, const Options& options);
// Stops the sound smoothly over the last 10 ms of a block (where a song is cut off).
void ramp_out(std::vector<float>& block, int rate);
// Fades a block that starts `t0` seconds into the fade; true once the fade is over.
bool fade_block(std::vector<double>& block, int rate, double t0, double length);

// The song's blocks put together, as Export WAV writes them (loops twice, then a fade).
std::vector<float> render_all(Renderer& r, const std::string& channels);
// Mono for games whose sound has no mono setting of its own.
void apply_channels(const Renderer& r, std::vector<float>& block, const std::string& channels);
bool write_wav(const std::string& path, const std::vector<float>& audio, int rate, bool normalize = true);
