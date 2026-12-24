// Harvest Moon 64's sound: Software Creations' libmus ("Music Tools") player, ported from the
// harvestwhisperer/hm64-decomp decompilation (lib/libmus/src/player.c, player_commands.c,
// player_api.c; CC0), on the shared N64 mixer. The voices behave as libultra's (libnaudio
// n_env.c): the volume is squared, the pan and the dry/reverb split use its equal-power table;
// the reverb is libultra's AL_FX_BIGROOM (n_reverb.c, n_drvrNew.c), which the game sets up.
//
// The cartridge holds a pointer bank ("N64 PtrTablesV2": a list of ALWaveTables with a base note
// and a detune each) and its wave data ("N64 WaveTables"), the songs (one stream of notes per
// channel, with RLE streams for volume and pitch bend), a table of the songs, a table of the
// sound effects that are songs too, and a bank of short effect streams; all are found by content.
#include <algorithm>
#include <cmath>
#include <cstring>

#include "n64_mix.h"

namespace n64 {

namespace {

const int REST = 96;         // c8
const int BASEOFFSET = 48;   // c4: a sample's base note
const int VSYNCS = 60;       // osTvType NTSC: mus_vsyncs_per_second
const double FRAME_RATE = 1000000.0 / (1000000 / VSYNCS);   // __MusIntMain is called every 16666 us
const int MAX_CHANNELS = 32;                                // NU_AU_SYN_PVOICE_MAX
const int SONG_VOLUME = 128;                                // the game's SEQUENCE_VOLUME (volscale 0x80: as written)

const s16 EQPOWER[128] = {
    32767, 32764, 32757, 32744, 32727, 32704, 32677, 32644, 32607, 32564, 32517, 32464, 32407, 32344, 32277, 32205,
    32127, 32045, 31958, 31866, 31770, 31668, 31561, 31450, 31334, 31213, 31087, 30957, 30822, 30682, 30537, 30388,
    30234, 30075, 29912, 29744, 29572, 29395, 29214, 29028, 28838, 28643, 28444, 28241, 28033, 27821, 27605, 27385,
    27160, 26931, 26698, 26461, 26220, 25975, 25726, 25473, 25216, 24956, 24691, 24423, 24151, 23875, 23596, 23313,
    23026, 22736, 22442, 22145, 21845, 21541, 21234, 20924, 20610, 20294, 19974, 19651, 19325, 18997, 18665, 18331,
    17993, 17653, 17310, 16965, 16617, 16266, 15913, 15558, 15200, 14840, 14477, 14113, 13746, 13377, 13006, 12633,
    12258, 11881, 11503, 11122, 10740, 10357, 9971,  9584,  9196,  8806,  8415,  8023,  7630,  7235,  6839,  6442,
    6044,  5646,  5246,  4845,  4444,  4042,  3640,  3237,  2833,  2429,  2025,  1620,  1216,  810,   405,   0};

// Bytes each command takes after it (-1: one byte, or two when the first has its top bit set).
const int ARGS[0x2A] = {0, -1, 1, 0, 7, 1, 2, 1, 3, 3, 0, -1, 0, 1, 0, 1, -1, 0, 0, 0, 0, 1,
                        0, 3, 0, 0, 0, 1, 1, 2, 1, 0, 1, 6, 1, 2, 2, 2, 1, -1, 1, 1};

// The header's title: printable ASCII, anything else as a space.
std::string header_text(const u8* p, size_t n) {
    std::string s;
    for (size_t i = 0; i < n; i++) s += (p[i] >= 0x20 && p[i] < 0x7F) ? (char)p[i] : ' ';
    return s;
}

u32 be32_at(const Bytes& b, size_t at) { return at + 4 <= b.size() ? be32(b.data() + at) : 0; }

// --------------------------------------------------------------------------- the data

// A song (a libmus .seq): the number of channels, then offsets to the channel, volume and pitch
// bend tables, the envelope table and the drum table.
bool is_song(const Bytes& rom, u32 at, u32 end) {
    if (end <= at || end > rom.size() || end - at < 0x30 || end - at > 0x80000) return false;
    u32 size = end - at;
    u32 count = be32_at(rom, at);
    if (count < 1 || count > 32) return false;
    u32 chan = be32_at(rom, at + 4), vol = be32_at(rom, at + 8), pb = be32_at(rom, at + 12), env = be32_at(rom, at + 16),
        drums = be32_at(rom, at + 20);
    return chan == 0x18 && vol == chan + 4 * count && pb == vol + 4 * count && env == pb + 4 * count && drums >= env &&
           drums < size;
}

// An effect stream: commands and notes up to Cstop (no velocity bytes, as effects start).
long effect_end(const Bytes& rom, size_t at, size_t limit) {
    size_t p = at;
    bool velocity = false;
    while (p < limit) {
        int c = rom[p++];
        if (c < 0x80) {
            p += velocity;
            if (p >= limit) return -1;
            if (rom[p++] & 0x80) p++;
            continue;
        }
        if (c >= 0xAA || c == 0xA1 || c == 0x9E || c == 0x90) return -1;   // these need a song
        if (c == 0x99) velocity = true;
        if (c == 0x9A || c == 0x9B) velocity = false;
        int n = ARGS[c & 0x7F];
        if (n < 0) n = p < limit && (rom[p] & 0x80) ? 2 : 1;
        p += n;
        if (c == 0x80) return p <= limit ? (long)p : -1;
    }
    return -1;
}

struct LibmusData {
    size_t ptr_bank = 0, wave_data = 0;
    std::vector<TunedSample> waves;
    std::vector<std::unique_ptr<Sample>> samples;
    std::vector<float> detune;
    size_t music_table = 0, sfx_table = 0, type_table = 0, fx_list = 0;
    std::vector<std::pair<u32, u32>> music;       // ROM start, end
    std::vector<int> types;                       // per sound: 0xFF an effect, else a song
    std::vector<std::pair<u32, u32>> sfx_songs;   // per sound
    std::vector<u32> fx;                          // effect streams' ROM addresses (effect number n)

    explicit LibmusData(const Bytes& rom) {
        auto find = [&](const char* text, size_t from) {
            auto it = std::search(rom.begin() + std::min(from, rom.size()), rom.end(), text, text + strlen(text));
            return it == rom.end() ? std::string::npos : (size_t)(it - rom.begin());
        };
        ptr_bank = find("N64 PtrTablesV2", 0);
        if (ptr_bank == std::string::npos) throw Error("no libmus sample bank");
        wave_data = find("N64 WaveTables", 0);
        if (wave_data == std::string::npos) throw Error("no libmus wave data");
        read_bank(rom);
        find_songs(rom);
        if (music.empty()) throw Error("no libmus song table");
        find_effects(rom);
    }

    void read_bank(const Bytes& rom) {
        size_t P = ptr_bank;
        int count = (int)be32_at(rom, P + 0x20);
        u32 basenote = be32_at(rom, P + 0x24), detunes = be32_at(rom, P + 0x28), list = be32_at(rom, P + 0x2C);
        if (count < 1 || count > 4096 || P + list + 4 * count > rom.size() || P + basenote + count > rom.size() ||
            P + detunes + 4 * count > rom.size())
            throw Error("the libmus sample bank is damaged");
        waves.resize(count);
        detune.resize(count);
        samples.resize(count);
        for (int i = 0; i < count; i++) {
            // __MusIntRemapPtrBank: detune in hundredths, plus the base note's distance from c4
            float d = (float)(s8)rom[P + detunes + 4 * i] / 100.0f;
            d += (float)(s8)(u8)(rom[P + basenote + i] - BASEOFFSET);
            detune[i] = d;
            samples[i] = wave(rom, P + be32_at(rom, P + list + 4 * i));
            waves[i] = TunedSample{samples[i].get(), 1.0};
        }
    }

    // An ALWaveTable: base (in the wave data), length in bytes, type, flags, then the loop and the
    // ADPCM book (offsets in the pointer bank).
    std::unique_ptr<Sample> wave(const Bytes& rom, size_t at) {
        if (at + 20 > rom.size()) return nullptr;
        u32 base = be32_at(rom, at), len = be32_at(rom, at + 4);
        int type = rom[at + 8];
        u32 loop = be32_at(rom, at + 12), book = be32_at(rom, at + 16);
        if ((base & 0xFF000000) == 0xFF000000) return nullptr;   // on the 64DD
        size_t start = wave_data + base;
        if (start >= rom.size() || len > 0x400000) return nullptr;
        len = (u32)std::min<size_t>(len, rom.size() - start);
        auto s = std::make_unique<Sample>();
        if (type == 0) {   // AL_ADPCM_WAVE
            size_t b = ptr_bank + book;
            if (!book || b + 8 > rom.size()) return nullptr;
            int order = (int)be32_at(rom, b), npred = (int)be32_at(rom, b + 4);
            if (order != 2 || npred < 1 || npred > 16 || b + 8 + npred * 32 > rom.size()) return nullptr;
            std::vector<int16_t> coefs(npred * 16);
            for (int k = 0; k < npred * 16; k++) coefs[k] = (int16_t)be16(&rom[b + 8 + 2 * k]);
            std::vector<s16> pcm = vadpcm(rom.data() + start, len, 9, coefs, npred);
            s->pcm.resize(pcm.size());
            for (size_t k = 0; k < pcm.size(); k++) s->pcm[k] = (float)pcm[k] / 32768.0f;
        } else if (type == 1) {   // AL_RAW16_WAVE
            s->pcm.resize(len / 2);
            for (size_t k = 0; k < s->pcm.size(); k++) s->pcm[k] = (float)(s16)be16(&rom[start + 2 * k]) / 32768.0f;
            s->codec = 1;
        } else {
            return nullptr;
        }
        if (s->pcm.empty()) return nullptr;
        s->loop_end = (long long)s->pcm.size();
        size_t l = ptr_bank + loop;
        if (loop && l + 12 <= rom.size()) {
            long long ls = be32_at(rom, l), le = be32_at(rom, l + 4), lc = (s32)be32_at(rom, l + 8);
            if (lc != 0 && ls < le && le <= (long long)s->pcm.size()) {
                s->loop_start = ls;
                s->loop_end = le;
                s->loop_count = lc;
            }
        }
        return s;
    }

    // The song table: (start, end) pairs, each a song. The first long run of them is the music.
    void find_songs(const Bytes& rom) {
        size_t n = rom.size() & ~(size_t)3;
        for (size_t p = 0; p + 8 <= n; p += 4) {
            size_t q = p;
            while (q + 8 <= n && is_song(rom, be32(&rom[q]), be32(&rom[q + 4]))) q += 8;
            if ((q - p) / 8 >= 8) {
                music_table = p;
                for (size_t k = p; k < q; k += 8) music.push_back({be32(&rom[k]), be32(&rom[k + 4])});
                return;
            }
        }
    }

    // After the music table: the sound effects that are songs (zero pairs for the others), then a
    // byte per sound: 0xFF for an effect, else the song player that plays it.
    void find_effects(const Bytes& rom) {
        size_t from = music_table + 8 * music.size();
        for (size_t b = from; b < from + 0x800 && b + 8 <= rom.size(); b += 8) {
            if (be32_at(rom, b) || be32_at(rom, b + 4)) continue;   // the table starts with effects (zero pairs) or a song
            for (int count = 16; count <= 256; count++) {
                size_t t = b + 8 * (size_t)count;
                if (t + count > rom.size()) break;
                std::vector<int> ty;
                for (int k = 0; k < count && rom[t + k]; k++) ty.push_back(rom[t + k]);
                if ((int)ty.size() < 16) continue;
                bool ok = true;
                int songs = 0;
                std::vector<std::pair<u32, u32>> rows;
                for (size_t k = 0; k < ty.size() && ok; k++) {
                    u32 s = be32_at(rom, b + 8 * k), e = be32_at(rom, b + 8 * k + 4);
                    if (ty[k] == 0xFF) ok = !s && !e;
                    else if (ty[k] < 8) ok = is_song(rom, s, e), songs++;
                    else ok = false;
                    rows.push_back({s, e});
                }
                if (!ok || songs < 3) continue;
                sfx_table = b;
                type_table = t;
                types = ty;
                sfx_songs = rows;
                find_fx_list(rom);
                return;
            }
        }
    }

    // The effects' pointers (RAM addresses, in order); the streams are just before the list.
    void find_fx_list(const Bytes& rom) {
        size_t need = types.size() + 1;
        size_t n = rom.size() & ~(size_t)3;
        for (size_t p = 0; p + 4 * need <= n; p += 4) {
            u32 first = be32(&rom[p]);
            if ((first >> 24) != 0x80) continue;
            size_t k = 1;
            u32 prev = first;
            while (p + 4 * k + 4 <= n) {
                u32 v = be32(&rom[p + 4 * k]);
                if ((v >> 24) != 0x80 || v <= prev || v - prev > 64 || (v - prev) % 4) break;
                prev = v;
                k++;
            }
            if (k < need) {
                p += 4 * (k - 1);
                continue;
            }
            // the streams end where the list starts: try each size for the last one
            for (u32 last = 4; last <= 64; last += 4) {
                if (p < (size_t)(prev - first) + last) break;
                size_t rom_first = p - (prev - first) - last;
                bool ok = true;
                for (size_t j = 0; j < k && ok; j++) {
                    size_t at = rom_first + (be32(&rom[p + 4 * j]) - first);
                    size_t limit = j + 1 < k ? rom_first + (be32(&rom[p + 4 * j + 4]) - first) : p;
                    long e = effect_end(rom, at, limit);
                    ok = e > 0 && (size_t)((e + 3) & ~3L) == limit;
                }
                if (!ok) continue;
                fx_list = p;
                for (size_t j = 0; j < k; j++) fx.push_back((u32)(rom_first + (be32(&rom[p + 4 * j]) - first)));
                return;
            }
            p += 4 * (k - 1);
        }
    }
};

// --------------------------------------------------------------------------- the player

struct LmSong : Song {
    int kind = 0;   // 0 music, 1 a sound effect that is a song, 2 an effect stream
    u32 start = 0, end = 0;
    int sound = -1, fx_number = -1, channels = 0;
};

// One player channel (channel_t), with its synthesizer voice.
struct Chan {
    const Bytes* data = nullptr;   // the song's bytes (or the effect bank's)
    long pdata = -1, pbase = -1, pvolume = -1, ppitchbend = -1, pvolumebase = -1, ppitchbendbase = -1, pdrums = -1;
    bool song = false;   // song_addr set
    long env_table = -1, drum_table = -1;
    int song_channel = -1;
    int pending = -1;   // the wave waiting to start
    u32 channel_frame = 0;
    int stopping = -1;
    u32 volume_frame = 0, pitchbend_frame = 0;
    int stopping_speed = 0;
    float vib_amount = 0, pitchbend_precalc = 0, old_frequency = 0, base_note = 0, freqoffset = 0;
    u32 note_end_frame = 0, note_start_frame = 0;
    long handle = 0;
    int priority = 0;
    float last_note = 0, port_base = 0;
    u32 release_frame = 0;
    float env_attack_calc = 0, env_decay_calc = 0, env_release_calc = 0;
    int env_speed_calc = 0;
    float vibrato = 0, bendrange = 0, pitchbend = 0, distort = 0;
    u32 sweep_frame = 0;
    s16 temscale = 0;
    u16 length = 0, channel_tempo = 0;
    s16 volscale = 0;
    u16 old_volume = 0, cont_vol_repeat_count = 0, cont_pb_repeat_count = 0, IsFX = 0, channel_tempo_save = 0, count = 0,
        fixed_length = 0, wave = 0;
    s16 panscale = 0;
    u16 cutoff = 0, endit = 0;
    u8 vib_delay = 0, ignore = 0, port = 0;
    s8 transpose = 0;
    u8 ignore_transpose = 0, velocity = 0, volume = 0, pan = 0, old_pan = 0, env_speed = 0, env_init_vol = 0,
       env_max_vol = 0, env_sustain_vol = 0, env_phase = 0, env_current = 0, env_count = 0, env_attack_speed = 0,
       env_decay_speed = 0, env_release_speed = 0, playing = 0, reverb = 0, reverb_base = 0, old_reverb = 0,
       release_start_vol = 0, wobble_on_speed = 0, wobble_off_speed = 0, wobble_count = 0;
    s8 wobble_current = 0;
    u8 velocity_on = 0, default_velocity = 0, sweep_speed = 0, vib_speed = 0, env_trigger_off = 0, trigger_off = 0;
    s8 wobble_amount = 0;
    u8 sweep_timer = 0, sweep_dir = 0, for_stack_count = 0;
    long for_stack[4] = {}, for_stackvol[4] = {}, for_stackpb[4] = {};
    u16 for_vol_count[4] = {}, for_pb_count[4] = {};
    u8 for_count[4] = {}, for_volume[4] = {}, for_pitchbend[4] = {};
    long loops = 0;   // times it went back (a goto, or an endless for-next)

    // the voice (n_env.c): em_volume, em_pan, the fx mix, the pitch, the wave
    bool voice_on = false, voice_start = false;
    int voice_wave = -1;
    s32 voice_volume = 1;
    int voice_pan = 64, voice_fx = 0;
    float voice_pitch = 1.0f;

    u8 at(long p) const { return data && p >= 0 && (size_t)p < data->size() ? (*data)[p] : 0x80; }
};

class Player {
public:
    Player(const LibmusData& d, const Bytes& rom) : chans(MAX_CHANNELS), d_(d), rom_(rom) {
        for (auto& c : chans) init_channel(c);
    }

    std::vector<Chan> chans;
    int first_tempo = 0;

    void start_song(const Bytes& song) {
        song_ = &song;
        u32 count = be32_at(song, 0);
        u32 chan = be32_at(song, 4), vol = be32_at(song, 8), pb = be32_at(song, 12);
        long env = be32_at(song, 16), drums = be32_at(song, 20);
        long handle = handle_++;
        int part = 0;   // the channels there are, in order (Options::mute's bits)
        for (u32 i = 0; i < count && i < 32; i++) {
            u32 data = be32_at(song, chan + 4 * i);
            if (!data) continue;
            Chan& c = chans[find_channel()];
            init_channel(c);
            c.data = &song;
            c.song = true;
            c.song_channel = part++;
            c.env_table = env;
            c.drum_table = drums;
            u32 v = be32_at(song, vol + 4 * i), p = be32_at(song, pb + 4 * i);
            c.pvolume = c.pvolumebase = v ? (long)v : -1;
            c.ppitchbend = c.ppitchbendbase = p ? (long)p : -1;
            c.pdata = c.pbase = data;
            c.handle = handle;
            c.volscale = SONG_VOLUME;
        }
    }

    void start_effect(int number, int volume = 0x80, int pan = 0x80, int priority = 0) {
        if (number < 0 || number >= (int)d_.fx.size()) return;
        for (auto& c : chans)
            if (c.pdata < 0) {
                init_channel(c);
                c.data = &rom_;
                c.IsFX = (u16)number;
                c.volscale = (s16)volume;
                c.panscale = (s16)pan;
                c.handle = handle_++;
                c.priority = priority;
                c.pdata = c.pbase = d_.fx[number];
                return;
            }
    }

    // __MusIntMain: one video frame.
    void frame() {
        for (size_t x = 0; x < chans.size(); x++) {
            Chan& c = chans[x];
            if (c.pdata < 0) continue;
            if (c.pending >= 0) flush_pending(c);
            c.channel_frame += c.channel_tempo;
            if (c.length != 0x7FFF) {
                int guard = 0;
                while (c.note_end_frame < c.channel_frame && c.pdata >= 0 && guard++ < 10000) get_new_note(c);
                if (c.pdata < 0) continue;
            }
            // (the volume stream is checked against the pitch bend frame, as in libmus)
            if (c.pvolume >= 0 && c.pitchbend_frame < c.channel_frame) continuous_volume(c);
            if (c.ppitchbend >= 0 && c.pitchbend_frame < c.channel_frame) continuous_pitchbend(c);
            if (c.stopping != -1) {
                c.stopping--;
                if (c.stopping == -1) {
                    c.pdata = fstop(c);
                    if (c.playing) {
                        c.playing = 0;
                        stop_voice(c);
                    }
                }
            }
            if (c.playing) {
                if (c.env_phase) process_envelope(c);
                if (c.sweep_speed && c.sweep_frame < c.channel_frame) process_sweep(c);
                float total = c.freqoffset;
                if (c.vib_speed) total += process_vibrato(c);
                if (c.wobble_on_speed) total += process_wobble(c);
                if (c.pending < 0) {
                    set_pitch(c, total);
                    set_volume_and_pan(c);
                }
            }
            c.count = (u16)((c.channel_frame - c.note_start_frame) >> 8);
        }
    }

    bool any_playing() const {
        for (auto& c : chans)
            if (c.pdata >= 0) return true;
        return false;
    }

    // The song has gone back this many times: the fewest of the channels still going (one held
    // for ever does not count).
    long loops() const {
        long n = -1;
        for (auto& c : chans)
            if (c.pdata >= 0 && c.length != 0x7FFF) n = n < 0 ? c.loops : std::min(n, c.loops);
        return std::max(0L, n);
    }

private:
    const LibmusData& d_;
    const Bytes& rom_;
    const Bytes* song_ = nullptr;
    long handle_ = 1;
    long seed_ = 0x12345678;
    u16 master_songs_ = 0x7FFF, master_effects_ = 0x7FFF;

    int find_channel() {
        for (size_t i = 0; i < chans.size(); i++)
            if (chans[i].pdata < 0) return (int)i;
        for (size_t i = 0; i < chans.size(); i++)
            if (chans[i].IsFX) return (int)i;
        return 0;
    }

    void init_channel(Chan& c) {
        u8 playing = c.playing;
        bool on = c.voice_on;
        int vw = c.voice_wave, vp = c.voice_pan, vf = c.voice_fx;
        s32 vv = c.voice_volume;
        float pitch = c.voice_pitch;
        c = Chan();
        c.voice_on = on, c.voice_wave = vw, c.voice_pan = vp, c.voice_fx = vf, c.voice_volume = vv, c.voice_pitch = pitch;
        c.old_volume = 0xFFFF;
        c.old_reverb = 0xFF;
        c.old_pan = 0xFF;
        c.old_frequency = 99.9f;
        c.channel_tempo = c.channel_tempo_save = 96 * 256 / VSYNCS;
        c.length = 1;
        c.velocity_on = 0;
        c.default_velocity = 127;
        c.volume = 127;
        c.bendrange = 2 * (1.0f / 64.0f);
        c.pan = 64;
        c.cont_vol_repeat_count = 1;
        c.cont_pb_repeat_count = 1;
        c.stopping = -1;
        c.volscale = 0x80;
        c.panscale = 0x80;
        c.temscale = 0x80;
        c.env_speed = 1;
        c.env_attack_speed = 1;
        c.env_attack_calc = 1.0f;
        c.env_max_vol = 127;
        c.env_decay_speed = 255;
        c.env_decay_calc = 1.0f / 255.0f;
        c.env_sustain_vol = 127;
        c.env_release_speed = 15;
        c.env_release_calc = 1.0f / 15.0f;
        c.playing = playing;
    }

    // ---- the synthesizer calls
    void set_vol(Chan& c, u32 volume) {
        s32 v = (s32)std::min<u32>(volume, 32767);
        c.voice_volume = (v * v) >> 15;
    }
    void stop_voice(Chan& c) {
        c.voice_on = false;
        c.voice_volume = 1;   // AL_FILTER_RESET
    }
    void start_voice(Chan& c, int wave) {
        c.voice_on = true;
        c.voice_start = true;
        c.voice_wave = wave;
    }

    // ---- the music data
    int random(int range) {
        for (int x = 0; x < 8; x++) {
            long temp = seed_ & 0x48000000;
            seed_ = (long)(s32)((u32)seed_ << 1);
            if (temp == 0x48000000 || temp == 0x08000000) seed_ |= 1;
        }
        float f = (float)(s32)seed_ / (1 << 16);
        f /= (1 << 16);
        return (int)((float)range * f);
    }

    static float power_of_2(float x) {
        if (x == 0) return 1;
        bool neg = x < 0;
        if (neg) x = -x;
        float x2 = x * x;
        float r = (float)(1 + (x * .693147180559945) + (x2 * .240226506959101) + (x2 * x * 5.55041086648216E-02) +
                          (x2 * x2 * 9.61812910762848E-03) + (x2 * x2 * x * 1.33335581464284E-03) +
                          (x2 * x2 * x2 * 1.54035303933816E-04));
        return neg ? 1 / r : r;
    }

    long fstop(Chan& c) {
        c.pvolume = -1;
        c.ppitchbend = -1;
        c.song = false;
        c.IsFX = 0;
        c.handle = 0;
        return -1;
    }

    long fdefa(Chan& c, long p) {
        u8 value = c.at(p++);
        if (value == 0) value = 1;
        c.env_speed = value;
        c.env_speed_calc = 1024 / value;
        c.env_init_vol = c.at(p++);
        value = c.at(p++);
        if (value == 0) value = 1;
        c.env_attack_speed = value;
        c.env_max_vol = c.at(p++);
        c.env_attack_calc = (float)((1.0 / (float)value) * (float)(c.env_max_vol - c.env_init_vol));
        value = c.at(p++);
        if (value == 0) value = 1;
        c.env_decay_speed = value;
        c.env_sustain_vol = c.at(p++);
        c.env_decay_calc = (float)((1.0 / (float)value) * (float)(c.env_sustain_vol - c.env_max_vol));
        value = c.at(p++);
        if (value == 0) value = 1;
        c.env_release_speed = value;
        c.env_release_calc = (float)(1.0 / (float)value);
        return p;
    }

    long command(Chan& c, int cmd, long p) {
        switch (cmd) {
        case 0x80: return fstop(c);
        case 0x81: {
            u16 wave = c.at(p++);
            if (wave & 0x80) wave = (u16)(((wave & 0x7F) << 8) | c.at(p++));
            c.wave = wave;
            return p;
        }
        case 0x82:
            c.port = c.at(p++);
            if (c.port) c.port_base = c.base_note;
            return p;
        case 0x83: c.port = 0; return p;
        case 0x84: return fdefa(c, p);
        case 0x85: {
            int temp = c.at(p++) * 256 * 96 / 120 / VSYNCS;
            if (!first_tempo) first_tempo = c.at(p - 1);
            int temp2 = (temp * c.temscale) >> 7;
            if (c.IsFX) {
                c.channel_tempo = (u16)temp;
            } else {
                for (auto& s : chans)
                    if (s.song && s.data == c.data) {
                        s.channel_tempo_save = (u16)temp;
                        s.channel_tempo = (u16)temp2;
                    }
            }
            return p;
        }
        case 0x86: {
            s16 tmp = (s16)(c.at(p) << 8 | c.at(p + 1));
            p += 2;
            c.cutoff = (u16)tmp;
            c.endit = 0;
            return p;
        }
        case 0x87: c.endit = c.at(p++); c.cutoff = 0; return p;
        case 0x88:
        case 0x89:
            c.vib_delay = c.at(p++);
            c.vib_speed = c.at(p++);
            c.vib_amount = (float)((cmd == 0x88 ? (float)c.at(p) : -(float)c.at(p)) / 50.0);
            return p + 1;
        case 0x8A: c.vib_speed = 0; c.vibrato = 0; return p;
        case 0x8B: {
            u8 value = c.at(p++);
            if (value < 128) c.fixed_length = value;
            else c.fixed_length = (u16)((value & 0x7F) * 256 + c.at(p++));
            return p;
        }
        case 0x8C: c.ignore = 1; return p;
        case 0x8D: c.transpose = (s8)c.at(p++); return p;
        case 0x8E: c.ignore_transpose = 1; return p;
        case 0x8F: {
            float f = (float)((s8)c.at(p++)) / 100.0f;
            c.freqoffset -= c.distort;
            c.freqoffset += f;
            c.distort = f;
            return p;
        }
        case 0x90: {
            int tmp = c.at(p++);
            if (tmp & 0x80) tmp = ((tmp & 0x7F) << 8) | c.at(p++);
            if (c.song && c.env_table >= 0) fdefa(c, c.env_table + (long)tmp * 7);
            return p;
        }
        case 0x91: c.env_trigger_off = 1; return p;
        case 0x92: c.env_trigger_off = 0; return p;
        case 0x93: c.trigger_off = 1; return p;
        case 0x94: c.trigger_off = 0; return p;
        case 0x95: {
            int i = std::min<int>(c.for_stack_count, 3);
            c.for_count[i] = c.at(p++);
            c.for_stack[i] = p;
            c.for_stackvol[i] = c.pvolume;
            c.for_stackpb[i] = c.ppitchbend;
            c.for_volume[i] = c.volume;
            c.for_pitchbend[i] = (u8)(int)c.pitchbend;
            c.for_vol_count[i] = c.cont_vol_repeat_count;
            c.for_pb_count[i] = c.cont_pb_repeat_count;
            c.for_stack_count = (u8)(i + 1);
            return p;
        }
        case 0x96: {
            int i = c.for_stack_count - 1;
            if (i < 0) return p;
            if (c.for_count[i] != 0xFF) {
                if (--c.for_count[i] == 0) {
                    c.for_stack_count = (u8)i;
                    i = -1;
                }
            } else {
                c.loops++;
            }
            if (i > -1) {
                p = c.for_stack[i];
                c.pvolume = c.for_stackvol[i];
                c.ppitchbend = c.for_stackpb[i];
                c.volume = c.for_volume[i];
                c.pitchbend = c.for_pitchbend[i];
                c.cont_vol_repeat_count = c.for_vol_count[i];
                c.cont_pb_repeat_count = c.for_pb_count[i];
                c.pitchbend_precalc = c.pitchbend * c.bendrange;
            }
            return p;
        }
        case 0x97:
            c.wobble_amount = (s8)c.at(p++);
            c.wobble_on_speed = c.at(p++);
            c.wobble_off_speed = c.at(p++);
            return p;
        case 0x98: c.wobble_on_speed = 0; return p;
        case 0x99: c.velocity_on = 1; return p;
        case 0x9A: c.velocity_on = 0; return p;
        case 0x9B: c.default_velocity = c.at(p++); c.velocity_on = 0; return p;
        case 0x9C: c.pan = (u8)(c.at(p++) / 2); return p;
        case 0x9D: return p + 2;
        case 0x9E: {
            u8 i = c.at(p++);
            if (c.song && c.drum_table >= 0) c.pdrums = (long)be32_at(*c.data, c.drum_table + 4 * i);
            return p;
        }
        case 0x9F: c.pdrums = -1; return p;
        case 0xA0: return p + 1;
        case 0xA1: {
            int off1 = c.at(p) << 8 | c.at(p + 1);
            int offv = c.at(p + 2) << 8 | c.at(p + 3);
            int offp = c.at(p + 4) << 8 | c.at(p + 5);
            if (c.pvolumebase >= 0) c.pvolume = c.pvolumebase + offv;
            c.cont_vol_repeat_count = 1;
            if (c.ppitchbendbase >= 0) c.ppitchbend = c.ppitchbendbase + offp;
            c.cont_pb_repeat_count = 1;
            long target = c.pbase + off1;
            if (target <= p) c.loops++;
            return target;
        }
        case 0xA2: c.reverb = c.at(p++); return p;
        case 0xA3: {
            int range = c.at(p++);
            c.transpose = (s8)random(range);
            c.transpose = (s8)(c.transpose + (s8)c.at(p++));
            return p;
        }
        case 0xA4: {
            int range = c.at(p++);
            c.volume = (u8)random(range);
            c.volume = (u8)(c.volume + c.at(p++));
            return p;
        }
        case 0xA5: {
            int range = c.at(p++);
            c.pan = (u8)random(range);
            c.pan = (u8)(c.pan + c.at(p++));
            return p;
        }
        case 0xA6: c.volume = c.at(p++); return p;
        case 0xA7: {
            int num = c.at(p++);
            if (num >= 0x80) num = ((num & 0x7F) << 8) + c.at(p++);
            start_effect(num, c.volume, c.pan, c.priority + 1);
            return p;
        }
        case 0xA8:
            c.bendrange = (float)c.at(p++) * (1.0f / 64.0f);
            c.pitchbend_precalc = c.pitchbend * c.pitchbend;   // (sic)
            return p;
        case 0xA9: c.sweep_speed = c.at(p++); return p;
        default: return fstop(c);   // past Clast: corrupt data
        }
    }

    void get_new_note(Chan& c) {
        long ptr = c.pdata;
        int cmd;
        int guard = 0;
        while (ptr >= 0 && (cmd = c.at(ptr)) > 127 && guard++ < 4096) ptr = command(c, cmd, ptr + 1);
        if (guard >= 4096) ptr = fstop(c);
        c.pdata = ptr;
        if (ptr >= 0) {
            c.last_note = c.port_base;
            int note = c.at(c.pdata++);
            c.velocity = c.velocity_on ? c.at(c.pdata++) : c.default_velocity;
            if (c.fixed_length && !c.ignore) {
                c.length = c.fixed_length;
            } else {
                if (c.fixed_length) c.ignore = 0;
                u8 v = c.at(c.pdata++);
                c.length = v < 128 ? v : (u16)(((v & 0x7F) << 8) + c.at(c.pdata++));
            }
            c.note_start_frame = c.note_end_frame;
            c.note_end_frame += (u32)c.length * 256;
            c.count = 0;
            c.wobble_count = c.wobble_off_speed;
            c.wobble_current = 0;
            if (note != REST) {
                if (c.pdrums >= 0) {
                    long d = c.pdrums + note * 4;
                    c.wave = c.at(d);
                    c.pan = (u8)(c.at(d + 2) / 2);
                    if (c.env_table >= 0) fdefa(c, c.env_table + (long)c.at(d + 1) * 7);
                    note = c.at(d + 3);
                }
                if (!c.env_trigger_off) init_envelope(c);
                if (c.sweep_speed) {
                    c.sweep_frame = c.note_start_frame;
                    c.sweep_timer = 0;
                    c.sweep_dir = c.pan & 0x40;
                }
                if (c.wave >= d_.waves.size()) c.wave = 0;
                int wave = c.wave;
                if (!c.trigger_off) {
                    c.pending = wave;
                    if (c.playing && c.old_volume) {
                        c.old_volume = 0;
                        set_vol(c, 0);
                    } else {
                        flush_pending(c);
                    }
                }
                c.base_note = (float)note + d_.detune[wave];
                if (c.reverb != c.old_reverb) {
                    u8 work = c.reverb_base;
                    work = (u8)(work + (((128 - work) * c.reverb) >> 7));
                    c.old_reverb = c.reverb;
                    c.voice_fx = std::min<int>(work, 127);
                }
            } else if (c.env_phase < 4) {
                c.env_phase = 4;
                c.release_frame = c.channel_frame;
                c.env_count = 1;
                c.release_start_vol = c.env_current;
            }
        } else if (c.playing) {
            c.playing = 0;
            set_vol(c, 0);
            stop_voice(c);
        }
    }

    void flush_pending(Chan& c) {
        if (c.playing) stop_voice(c);
        c.playing = 1;
        start_voice(c, c.pending);
        c.pending = -1;
    }

    void set_volume_and_pan(Chan& c) {
        u32 volume = ((u32)c.volume * (u32)c.env_current * (u32)c.velocity * (u32)(s32)c.volscale) >> 13;
        if (volume > 32767) volume = 32767;
        volume *= c.IsFX ? master_effects_ : master_songs_;
        volume >>= 15;
        if (c.stopping != -1) volume = (volume * c.stopping) / std::max(1, c.stopping_speed);
        if (volume != c.old_volume) {
            c.old_volume = (u16)volume;
            set_vol(c, volume);
        }
        if (c.pan != c.old_pan) {
            u32 p = ((c.pan * c.panscale) >> 7) & 0x7F;
            c.old_pan = (u8)p;
            c.voice_pan = (int)p;
        }
    }

    void set_pitch(Chan& c, float offset) {
        float frequency = c.base_note;
        if (c.port != 0) {
            if (c.count <= c.port) {
                float temp = (frequency - c.last_note) / (float)c.port;
                temp *= (float)c.count;
                frequency = c.last_note + temp;
            }
            c.port_base = frequency;
        }
        int calc = c.transpose * (1 - c.ignore_transpose);
        c.ignore_transpose = 0;
        frequency += offset + c.pitchbend_precalc + (float)calc;
        if (frequency == c.old_frequency) return;
        c.old_frequency = frequency;
        frequency = power_of_2((float)(frequency * (1.0 / 12.0)));
        if (frequency <= 0) frequency = 1.0f;
        if (frequency > 2.0f) {
            frequency = 2.0f;
            c.velocity = 0;
        }
        c.voice_pitch = frequency;
    }

    void init_envelope(Chan& c) {
        if (c.length != 0x7FFF) {
            if (c.cutoff != 0) c.release_frame = c.note_start_frame + ((u32)c.cutoff << 8);
            else c.release_frame = c.note_end_frame - ((u32)c.endit << 8);
        } else {
            c.release_frame = 0x7FFFFFFF;
        }
        c.env_current = c.env_init_vol;
        c.env_count = c.env_speed;
        c.env_phase = 1;
    }

    void process_envelope(Chan& c) {
        if (c.channel_frame >= c.release_frame && c.env_phase < 4) {
            c.env_phase = 4;
            c.env_count = 1;
            c.release_start_vol = c.env_current;
        }
        c.env_count--;
        if (c.env_count) return;
        c.env_count = c.env_speed;
        int n;
        switch (c.env_phase) {
        case 1:
            n = (int)((((c.channel_frame - c.note_start_frame) >> 8) * (u32)c.env_speed_calc) >> 10);
            if (n < c.env_attack_speed) c.env_current = (u8)((int)c.env_init_vol + (int)((float)(c.env_attack_calc * (float)n)));
            else c.env_phase++, c.env_current = c.env_max_vol;
            return;
        case 2:
            n = (int)(((((c.channel_frame - c.note_start_frame) >> 8) - c.env_attack_speed) * (u32)c.env_speed_calc) >> 10);
            if (n < c.env_decay_speed) c.env_current = (u8)((int)c.env_max_vol + (int)((float)(c.env_decay_calc * (float)n)));
            else c.env_phase++, c.env_current = c.env_sustain_vol;
            return;
        case 4:
            n = (int)((((c.channel_frame - c.release_frame) >> 8) * (u32)c.env_speed_calc) >> 10);
            if (n < c.env_release_speed)
                c.env_current = (u8)((int)c.release_start_vol -
                                     (int)((float)(c.env_release_calc * (float)n * (float)c.release_start_vol)));
            else c.env_phase++, c.env_current = 0;
            return;
        default: return;
        }
    }

    void process_sweep(Chan& c) {
        do {
            c.sweep_frame += 256;
            u32 calc = c.sweep_timer + c.sweep_speed;
            if (calc < 64) {
                c.sweep_timer = (u8)calc;
                continue;
            }
            c.sweep_timer = calc & 63;
            calc >>= 6;
            if (!c.sweep_dir) {
                c.pan = (u8)(c.pan + calc);
                if (c.pan > 0x7F) c.pan = 0x7F, c.sweep_dir = 1;
            } else {
                c.pan = (u8)(c.pan - calc);
                if (c.pan >= 0x80 || c.pan == 0) c.pan = 0, c.sweep_dir = 0;
            }
        } while (c.sweep_frame < c.channel_frame);
    }

    float process_wobble(Chan& c) {
        c.wobble_count--;
        if (!c.wobble_count) {
            if (c.wobble_current == 0) c.wobble_current = c.wobble_amount, c.wobble_count = c.wobble_on_speed;
            else c.wobble_current = 0, c.wobble_count = c.wobble_off_speed;
        }
        return (float)c.wobble_current;
    }

    float process_vibrato(Chan& c) {
        int temp = c.count - c.vib_delay;
        if (temp > 0) c.vibrato = sinf((float)temp / c.vib_speed * 2 * 3.1415926f) * c.vib_amount;
        return c.vibrato;
    }

    void continuous_volume(Chan& c) {
        int guard = 0;
        do {
            c.volume_frame += 256;
            c.cont_vol_repeat_count--;
            if (c.cont_vol_repeat_count == 0) {
                u8 w = c.at(c.pvolume++);
                if (w > 127) {
                    c.volume = w & 0x7F;
                    w = c.at(c.pvolume++);
                    if (w > 127) c.cont_vol_repeat_count = (u16)((w & 0x7F) * 256 + c.at(c.pvolume++) + 2);
                    else c.cont_vol_repeat_count = (u16)(w + 2);
                } else {
                    c.volume = w;
                    c.cont_vol_repeat_count = 1;
                }
            }
        } while (c.volume_frame < c.channel_frame && guard++ < 100000);
    }

    void continuous_pitchbend(Chan& c) {
        int guard = 0;
        do {
            c.pitchbend_frame += 256;
            c.cont_pb_repeat_count--;
            if (c.cont_pb_repeat_count == 0) {
                u8 w = c.at(c.ppitchbend++);
                if (w > 127) {
                    c.pitchbend = (float)(w & 0x7F) - 64.0f;
                    c.pitchbend_precalc = c.pitchbend * c.bendrange;
                    w = c.at(c.ppitchbend++);
                    if (w > 127) c.cont_pb_repeat_count = (u16)((w & 0x7F) * 256 + c.at(c.ppitchbend++) + 2);
                    else c.cont_pb_repeat_count = (u16)(w + 2);
                } else {
                    c.pitchbend = (float)w - 64.0f;
                    c.pitchbend_precalc = c.pitchbend * c.bendrange;
                    c.cont_pb_repeat_count = 1;
                }
            }
        } while (c.pitchbend_frame < c.channel_frame && guard++ < 100000);
    }
};

// --------------------------------------------------------------------------- libultra's reverb

// AL_FX_BIGROOM (n_drvrNew.c): a 100 "ms" mono delay line (the "ms" there is 40 samples), the
// left and right sends mixed at .707 each into it, four all-pass/comb sections, the last one
// low-pass filtered (n_reverb.c n_alFxPull); the result goes to both sides. The hardware works
// in 160-sample blocks; this works sample by sample.
class BigRoom {
public:
    explicit BigRoom(int rate) {
        double s = rate / 32000.0;
        auto ms = [&](int v) { return (size_t)std::lround(v * 40 * s); };
        len_ = ms(100);
        buf_.assign(len_, 0.0);
        sec_ = {{0, ms(66), 9830, -9830, 0, false},
                {ms(22), ms(54), 3276, -3276, 0x3FFF, false},
                {ms(66), ms(91), 3276, -3276, 0x3FFF, false},
                {0, ms(94), 8000, 0, 0, true}};
        // _init_lpfilter: fc 0x5000 -> a one-pole low-pass, pole 0.625 at 32000 Hz
        double pole = (0x5000 * 16384 >> 15) / 16384.0;
        lp_a_ = std::pow(pole, 32000.0 / rate);
        lp_g_ = 1.0 - lp_a_;
    }
    void run(const std::vector<double>& send, std::vector<double>& dry) {
        size_t n = send.size() / 2;
        for (size_t i = 0; i < n; i++) {
            buf_[pos_] = 0.70709 * (send[2 * i] + send[2 * i + 1]);
            double out = 0;
            for (auto& s : sec_) {
                size_t xi = (pos_ + len_ - s.in) % len_, yi = (pos_ + len_ - s.out) % len_;
                double x = buf_[xi], y = buf_[yi];
                if (s.ff) y += s.ff / 32768.0 * x;
                if (s.fb) {
                    x += s.fb / 32768.0 * y;
                    buf_[xi] = x;
                }
                if (s.lp) y = lp_ = lp_g_ * y + lp_a_ * lp_;
                buf_[yi] = y;
                if (s.gain) out += s.gain / 32768.0 * y;
            }
            dry[2 * i] += out;
            dry[2 * i + 1] += out;
            pos_ = (pos_ + 1) % len_;
        }
    }

private:
    struct Section {
        size_t in, out;
        int fb, ff, gain;
        bool lp;
    };
    std::vector<double> buf_;
    std::vector<Section> sec_;
    size_t len_ = 1, pos_ = 0;
    double lp_a_ = 0, lp_g_ = 1, lp_ = 0;
};

// --------------------------------------------------------------------------- the renderer

class LibmusRenderer : public MixRenderer {
public:
    LibmusRenderer(const LibmusData& d, const Bytes& rom, const LmSong& song, const Options& options)
        : MixRenderer(options, FRAME_RATE, 4), d_(d), player_(d, rom), notes_(MAX_CHANNELS), room_(rate) {
        effect = song.kind != 0;
        if (song.kind == 2) {
            player_.start_effect(song.fx_number);
        } else {
            data_.assign(rom.begin() + song.start, rom.begin() + song.end);
            player_.start_song(data_);
        }
        reverbs.emplace_back(1, 0.0, 0.0);   // the send; process_reverb plays it through BigRoom
        if (!options.reverb) reverbs.clear();
    }

protected:
    void update() override {
        player_.frame();
        if (!player_.any_playing()) tail_++;
    }
    void for_each_note(const std::function<void(MixNote&)>& fn) override {
        for (size_t i = 0; i < notes_.size(); i++) {
            Chan& c = player_.chans[i];
            MixNote& n = notes_[i];
            if (c.voice_start) {
                c.voice_start = false;
                n.needs_init = true;
                n.start_sample = 0;
            }
            n.enabled = c.voice_on && c.voice_wave >= 0 && d_.waves[c.voice_wave].sample;
            if (n.enabled) n.tuned = &d_.waves[c.voice_wave];
            n.freq = c.voice_pitch;
            // n_env.c: volume x equal-power pan (Q15), then the dry and reverb amounts of the fx mix
            long long l = ((long long)c.voice_volume * EQPOWER[c.voice_pan]) >> 15;
            long long r = ((long long)c.voice_volume * EQPOWER[127 - c.voice_pan]) >> 15;
            int dry = EQPOWER[c.voice_fx], wet = EQPOWER[127 - c.voice_fx];
            n.vol_l = 2 * l * dry / 32768;
            n.vol_r = 2 * r * dry / 32768;
            n.wet = dry ? (double)wet / dry : 0.0;
            n.reverb_index = 0;
            fn(n);
        }
    }
    int note_part(MixNote& n) override {
        size_t i = &n - notes_.data();
        return i < player_.chans.size() && player_.chans[i].song ? player_.chans[i].song_channel : -1;
    }
    long long loop_count() override { return player_.loops(); }
    bool finished() override { return tail_ > (int)FRAME_RATE * 2; }   // two seconds after the last channel stops
    void process_reverb(size_t, const std::vector<double>& send, std::vector<double>& dry) override { room_.run(send, dry); }

private:
    const LibmusData& d_;
    Bytes data_;
    Player player_;
    std::vector<MixNote> notes_;
    BigRoom room_;
    int tail_ = 0;
};

// --------------------------------------------------------------------------- the set

std::string json_name(const Json& j, const std::string& key) { return j[key].str(""); }

class LibmusSet : public SoundSet {
public:
    Bytes rom;
    std::unique_ptr<LibmusData> data;

    LibmusSet(const std::string& p, Bytes r) : rom(std::move(r)) {
        path = p;
        kind = "n64";
        title = trim(header_text(rom.data() + 0x20, 0x14));
        data = std::make_unique<LibmusData>(rom);
        const Json& known = resource_json("n64_names.json")["libmus_games"][upper(title)];
        std::vector<std::string> music_names;
        for (auto& e : known["music"].items()) music_names.push_back(e.str(""));

        int n_music = 0;
        for (size_t i = 0; i < data->music.size(); i++) {
            auto s = std::make_unique<LmSong>();
            s->kind = 0;
            s->number = (int)i;
            s->start = data->music[i].first;
            s->end = data->music[i].second;
            s->name = i < music_names.size() && !music_names[i].empty() ? music_names[i] : fmt("Song %02zu", i);
            survey(*s);
            add(std::move(s));
            n_music++;
        }
        int n_fx = 0;
        for (size_t k = 0; k < data->types.size(); k++) {
            auto s = std::make_unique<LmSong>();
            s->is_music = false;
            s->number = (int)k;
            s->sound = (int)k;
            std::string name;
            if (data->types[k] != 0xFF) {
                s->kind = 1;
                s->start = data->sfx_songs[k].first;
                s->end = data->sfx_songs[k].second;
                // the decompilation's effect names first (sfxs.h): its song file names are partly guesses
                name = json_name(known["effects"], std::to_string(k));
                if (name.empty()) name = json_name(known["sequences"], std::to_string(k));
            } else {
                s->kind = 2;
                s->fx_number = (int)k + 1;   // playSfx(index): setSfx(index + 1)
                if (s->fx_number >= (int)data->fx.size()) continue;
                u32 at = data->fx[s->fx_number];
                if (rom[at] == 0x80) continue;   // an empty stream
                s->address = at;
                name = json_name(known["effects"], std::to_string(k));
            }
            s->name = name.empty() ? fmt("Sound effect %02zu", k) : name;
            if (!survey(*s)) continue;   // it never sounds (its note is past the highest pitch, which libmus silences)
            add(std::move(s));
            n_fx++;
        }
        log.push_back(fmt("%s - %d songs and %d sound effects, %zu samples - Software Creations' libmus sound player", title.c_str(),
                          n_music, n_fx, data->waves.size()));
    }

    // How it ends, how many channels and the first tempo, from the music data alone; false if it
    // never makes a sound.
    bool survey(LmSong& s) {
        if (s.kind != 2) {
            s.address = s.start;
            s.size = (long long)s.end - s.start;
            s.channels = 0;
            u32 count = be32_at(rom, s.start), chan = be32_at(rom, s.start + 4);
            for (u32 i = 0; i < count && i < 32; i++) s.channels += be32_at(rom, s.start + chan + 4 * i) != 0;
        } else {
            s.channels = 1;
            s.size = effect_end(rom, s.address, rom.size()) - (long)s.address;
        }
        s.tracks = s.channels;
        Player player(*data, rom);
        Bytes song;
        if (s.kind == 2) {
            player.start_effect(s.fx_number);
        } else {
            song.assign(rom.begin() + s.start, rom.begin() + s.end);
            player.start_song(song);
        }
        bool loops = false, heard = false;
        for (int f = 0; f < VSYNCS * 60 * 20; f++) {
            player.frame();
            for (auto& c : player.chans) heard = heard || (c.voice_on && c.voice_volume > 1);
            if (!player.any_playing()) break;
            if (player.loops() > 0) {
                loops = true;
                break;
            }
        }
        s.loops = loops;
        s.tempo = player.first_tempo;
        return heard;
    }

    std::string player_name(const Song& song) override { return song.is_music ? "Music" : "Sound effect"; }

    Lines describe(const Song& song) override {
        auto& s = static_cast<const LmSong&>(song);
        Lines lines{s.name, ""};
        if (s.kind == 2) {
            lines.push_back(fmt("Sound effect %d: effect stream %d of the effect bank, ", s.sound, s.fx_number) + thousands(s.size) +
                            fmt(" bytes at ROM 0x%X (the game plays it with setSfx(%d), libmus MusStartEffect).", (unsigned)s.address,
                                s.fx_number));
        } else {
            lines.push_back((s.kind == 0 ? fmt("Song %d: ", s.number) : fmt("Sound effect %d, a song: ", s.sound)) +
                            thousands(s.size) + fmt(" bytes at ROM 0x%X, %d channels", (unsigned)s.start, s.channels) +
                            (s.tempo ? fmt(", tempo %d", s.tempo) : std::string()) + ".");
            lines.push_back(s.loops ? "It loops." : "It plays once and stops.");
        }
        lines.push_back("");
        lines.push_back(fmt("Samples: pointer bank at ROM 0x%zX (%zu samples), wave data at 0x%zX. Songs table at 0x%zX, sound "
                            "effect songs at 0x%zX, effect bank pointers at 0x%zX.",
                            data->ptr_bank, data->waves.size(), data->wave_data, data->music_table, data->sfx_table,
                            data->fx_list));
        lines.push_back("Played by a port of Software Creations' libmus player (harvestwhisperer/hm64-decomp decompilation), with "
                        "libultra's voices and its big room reverb, at 32000 Hz.");
        if (upper(title) == "HARVESTMOON64") lines.push_back("Names from the hm64-decomp decompilation.");
        return lines;
    }

    std::vector<std::string> parts(const Song& s) override {
        auto& song = static_cast<const LmSong&>(s);
        if (song.kind == 2) return {};
        return numbered_parts("Channel", song.channels);
    }
    bool can_tempo(const Song& s) override { return s.is_music; }
    std::unique_ptr<Renderer> render(const Song& song, const Options& options) override {
        return std::make_unique<LibmusRenderer>(*data, rom, static_cast<const LmSong&>(song), options);
    }
};

}  // namespace

bool has_libmus_sound(const Bytes& rom) {
    static const char* tag = "N64 PtrTablesV2";
    return std::search(rom.begin(), rom.end(), tag, tag + strlen(tag)) != rom.end();
}

std::unique_ptr<SoundSet> open_libmus(const std::string& path, Bytes rom) { return std::make_unique<LibmusSet>(path, std::move(rom)); }

}  // namespace n64
