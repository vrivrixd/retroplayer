// Rhythm Tengoku's sound library (tables.py, psg.py, mixer.py, engine.py): the sequencer of its
// MIDI library, the GBA's four PSG channels, and its DirectSound mixer, either bit-exact at 13379 Hz
// (FaithfulMixer) or in floating point at 48 kHz (HQMixer).
#pragma once

#include <array>
#include <cmath>
#include <optional>

#include "../core/common.h"

namespace gba {

const int AUDIO_SAMPLE_RATE = 13379;
const double GBA_FPS = 16777216.0 / 280896.0;
extern const int TUNING_TABLE[128];
extern const int PSG_NOISE_FREQ_TABLE[60];

const int INSTRUMENT_PCM_ALIGNED = 'A', INSTRUMENT_PCM_FIXED = 'F', INSTRUMENT_PSG = 'P', INSTRUMENT_PSG_ALT = 'Q',
          INSTRUMENT_SUB_RHYTHM = 'R', INSTRUMENT_SUB_SPLIT = 'S';

// struct SampleData
struct Sample {
    std::string name;
    u32 address = 0, wave_address = 0;
    int pitch = 60;
    long long loop_start = 0, loop_end = 0;
    long long length = 0;              // samples - 1
    int sample_rate = 13379;
    std::vector<int> data;             // signed 8-bit, 16 zeros after
    double fixed_step = 1.0;           // HQ: source samples per GBA tick when unpitched

    bool looped() const { return (loop_start | loop_end) != 0 && loop_start < loop_end; }
    const std::vector<double>& hq_data() const;

private:
    mutable std::vector<double> hq_;
};

struct Instrument;
using Bank = std::vector<Instrument*>;

// union Instrument (all variants)
struct Instrument {
    std::string name;
    int type = 0;
    int key = 0, fast_read = 0, panning = 0;
    Sample* sample = nullptr;
    const std::vector<int>* wavetable = nullptr;
    long long initial = 0, sustain = 0, attack = 0, decay = 0, fade = 0, release = 0;
    int channel = 0, length = 0, sweep = 0, duty_tone = 0, duty_noise = 0;
    int base_key = 0;
    bool has_key_split = false;
    std::vector<int> key_split;
    Bank* sub_bank = nullptr;
    u32 address = 0;
    bool is_psg() const { return type == INSTRUMENT_PSG || type == INSTRUMENT_PSG_ALT; }
};

// struct SongHeader
struct SongHeader {
    std::string name;
    Bytes midi;
    int player = 0, bank = 0, volume = 100, priority = 0;
    int number = -1;
};

// ------------------------------------------------------------------ PSG

class Psg {
public:
    explicit Psg(int rate);
    bool channel_on(int id) const { return ch_[id].on; }
    void write_soundcnt_l(int value) { soundcnt_l_ = value & 0xFFFF; }
    void write_sweep(int value) { sweep_reg_ = value & 0x7F; }
    void write_env(int id, int value);
    void write_freq(int id, int value);
    void load_wavetable(const std::vector<int>& nibbles);
    void render(int n, std::vector<double>& out);   // adds interleaved L, R
    bool is_silent() const;

// (public: the MP2K driver writes the chip registers itself)

    struct Channel {
        bool on = false, dac = false;
        int volume = 0, init_volume = 0, duty = 2, freq = 0;
        double phase = 0;
        int length = 0;
        bool length_enabled = false;
    };
    int rate_, oversample_;
    double internal_rate_;
    Channel ch_[4];
    int soundcnt_l_ = 0x77;
    int sequencer_step_ = 0;
    double to_next_step_;
    int sweep_reg_ = 0, sweep_shadow_ = 0, sweep_timer_ = 0;
    bool sweep_enabled_ = false;
    int wave_banks_[2][32] = {};
    int wave_bank_ = 0;
    bool wave_enabled_ = false;
    double wave_volume_ = 0;
    int noise_reg_ = 0;
    void trigger(int id);
    int sweep_target() const;
    void clock_sweep();
    void clock_sequencer();
    void generate(int id, int n, double* out);
};

// ------------------------------------------------------------------ mixers

struct SampleStream {
    bool active = false, has_frequency = false, fast_read = false, equalize = false;
    int volume = 0;
    int left_bias = -128, right_bias = -128;
    Sample* sample = nullptr;
    long long position = 0, loop_start = 0, loop_end = 0;
    long long frequency = 0x4000;
    long long rate = 0;
    double fpos = 0;
    bool has_gain = false;
    double gain[2] = {0, 0};
};

class Mixer {
public:
    explicit Mixer(int voices = 12) : streams(voices) {}
    virtual ~Mixer() = default;
    int rate = AUDIO_SAMPLE_RATE;
    std::vector<SampleStream> streams;

    void sampler_load(int id, Sample* sample);
    void sampler_start(int id);
    void sampler_stop(int id) { streams[id].active = false; }
    void sampler_set_stereo_bias(int id, int left, int right) {
        streams[id].left_bias = left;
        streams[id].right_bias = right;
    }
    void sampler_set_volume(int id, long long volume) { streams[id].volume = (int)(volume & 0xFF); }
    void sampler_set_frequency(int id, long long frequency);
    void sampler_set_enable_fast_resample(int id, bool enable) { streams[id].fast_read = enable; }
    void sampler_set_enable_eq(int id, bool enable) { streams[id].equalize = enable; }
    bool sampler_is_active(int id) const { return streams[id].active; }
    void set_reverb(int wet, int phase, int decay, int low_cut) {
        reverb1_wet_ = wet;
        reverb2_phase_ = phase;
        reverb3_decay_ = decay;
        reverb4_low_cut_ = low_cut;
    }
    void equalizer_set_position(int position) {
        if (!eq_is_global_) eq_position_ = position;
    }
    void equalizer_set_high_gain(int gain) {
        if (!eq_is_global_) eq_high_gain_ = gain & 0xFF;
    }
    virtual void equalizer_init();
    void equalizer_reset() {
        if (!eq_is_global_) equalizer_init();
    }
    void equalizer_set(bool enable, int position, int gain);
    // n samples, interleaved L, R.
    virtual void render(int n, std::vector<double>& out) = 0;

protected:
    int reverb1_wet_ = 0, reverb2_phase_ = 0, reverb3_decay_ = 2, reverb4_low_cut_ = 4;
    int eq_position_ = 0;
    long long eq_state_[2] = {0, 0};
    int eq_prev_pos_ = 0;
    int eq_high_gain_ = 4;
    bool eq_is_global_ = false;
    virtual void clear_eq_scratch() {}
    int eq_high_gain_for(const SampleStream& s, int position) const {
        return (int)(((long long)s.volume * (256 - position) * eq_high_gain_ >> 7) & 0xFFFF);
    }
};

class FaithfulMixer : public Mixer {
public:
    FaithfulMixer();
    void render(int n, std::vector<double>& out) override;

private:
    static const int SIZE = 1568, SCRATCH = 0x80;
    long long buf_r_[SIZE] = {}, buf_l_[SIZE] = {};
    int write_pos_ = 0;
    long long scratch_r_[SCRATCH] = {}, scratch_l_[SCRATCH] = {};
    long long reverb_scratch_[4] = {0, 0, 0, 0};
    int sample_table_[0x400];
    void clear_eq_scratch() override {
        scratch_r_[SCRATCH / 2 - 1] = 0;
        scratch_l_[SCRATCH / 2 - 1] = 0;
    }
    void update_scratch(int n);
    void read_pcm(SampleStream& s, int n, int gain);
    void apply_eq(int n);
};

class HqMixer : public Mixer {
public:
    explicit HqMixer(int rate = 48000, int voices = 12);
    void equalizer_init() override;
    void render(int n, std::vector<double>& out) override;

private:
    double scale_;
    int hist_len_;
    std::vector<double> hist_[2];
    int hist_pos_ = 0;
    double reverb_state_[4] = {0, 0, 0, 0};
    double eq_state_f_[2] = {0, 0};
    double last_out_[2] = {0, 0};
    int max_block_;
    double rate_coeff(double feedback) const { return feedback > 0.0 ? std::pow(feedback, 1.0 / scale_) : 0.0; }
    void reverb(int n, double* acc_r, double* acc_l);
    void read_pcm(SampleStream& s, int n, double* acc_r, double* acc_l, int gain, const double* ramp);
    void apply_eq(int n, double* acc_r, double* acc_l);
};

// ------------------------------------------------------------------ sequencer

struct GameData {
    std::vector<Bank*> banks;          // by bank number (nullptr: none)
};

class Engine {
public:
    struct MidiChannel {
        int volume_wheel = 0;
        bool disabled = false, fixed_pitch = false;
        int inst_patch = 0, bank_select = 0, volume = 100, panning = 64, expression = 127;
        int mod_depth = 0, mod_type = 0, mod_range = 1, mod_speed = 60 << 8, mod_count = 0, mod_delay = 0,
            mod_delay_count = 0, mod_result = 0;
        int pitch_wheel = 0x2000, pitch_range = 2, priority = 0;
        bool filter_eq = false, phase_stereo = false;
        int random_pitch_result = 1 << 8, random_pitch_floor = 1 << 8, random_pitch_range = 0;
        int key_mod_depth = 0, key_mod_interval = 0, key_mod_count = 0;
        void init();
    };
    struct MidiBus {
        std::vector<MidiChannel> channels;
        Bank* sound_bank = nullptr;
        long long volume_a = 100, volume_b = 100;
        int volume_track_map = 0, key = 0, panning = 0, pitch = 0;
        int total_channels = 0, priority = 0;
        int key_mod_scale[12] = {};
        void init();
    };
    struct TrackReader {
        bool active = false, active_at_loop = false;
        int command = 0, command_at_loop = 0;
        bool within_loop = false;
        size_t start_pos = 0, current_pos = 0, loop_start_pos = 0;
        long long clocks_this_frame = 0, clocks_passed = 0;
    };
    struct SoundPlayer {
        int index, total_tracks;
        bool priority_enabled;
        const SongHeader* song = nullptr;
        const Bytes* midi = nullptr;
        MidiBus bus;
        std::vector<TrackReader> readers;
        long long song_volume = 100;
        int used_tracks = 0;
        bool within_loop = false, is_paused = false;
        int midi_tempo = 0;
        int volume_fade_type = 0;
        long long clocks_per_frame = 0, midi_quarter_note = 0;
        long long volume_a = 0, volume_b = 0;
        int volume_track_map = 0;
        long long player_speed = 0, volume_fade_env = 0, volume_fade_spd = 0;
        int rvb1_wet = 0, rvb2_phase = 0, rvb3_decay = 0, rvb4_low_cut = 0;
        long long clocks_passed_at_loop = 0;
        int loop_count = 0;
    };

    Engine(const GameData& data, Mixer& mixer, Psg& psg);
    SoundPlayer& play(const SongHeader& song);
    void midi_player_set_speed(SoundPlayer& p, long long speed);
    void midi_player_fade_out_to_stop(SoundPlayer& p, long long duration);
    void midi_player_set_reverb(int a, int b, int c, int d) {
        reverb_controls_[0] = a;
        reverb_controls_[1] = b;
        reverb_controls_[2] = c;
        reverb_controls_[3] = d;
    }
    void midi_sound_main();
    bool is_idle() const;
    std::vector<SoundPlayer> players;
    u32 mute_mask = 0;   // bit i: the notes of track i are silent

private:
    struct SoundChannel {
        bool active = false;
        int key = 0, play_key = 0, velocity = 0;
        long long frequency = 0;
        const Instrument* instrument = nullptr;
        MidiBus* bus = nullptr;
        MidiChannel* channel = nullptr;
        long long pitch_dec_freq = 0, pitch_inc_freq = 0, mod_step_freq = 0;
        int priority = 0;
        bool just_started = false;
        int panning = 0, adsr_stage = 0;
        long long adsr_envelope = 0;
    };
    struct Lfo {
        int delay = 0, attack = 0, rate = 0, offset = 0, end_pos = 0, stage = 0, output = 0;
        long long clocks = 0;
    };
    const GameData& data_;
    Mixer& mixer_;
    Psg& psg_;
    int random_state_ = 0;
    SoundChannel psg_pool_[4];
    bool psg_just_started_[4] = {};
    int psg_prev_vol_[4] = {}, psg_prev_freq_[4] = {};
    int voices_;
    std::vector<SoundChannel> pool_;
    int comm_vars_[4] = {};
    int comm_var_current_ = 0;
    struct Note {
        int track, key, velocity;
    };
    std::vector<Note> note_queue_;
    long long new_delta_time_ = 0;
    Lfo lfo_;
    int lfo_mode_ = 0, lfo_depth_ = 0;
    SoundPlayer* lfo_player_ = nullptr;
    int reverb_controls_[4] = {0, 0, 0, 0};

    int midi_random(int range);
    void lfo_init(int delay, int attack, int period, int offset, int end_pos);
    void lfo_start();
    void lfo_stop();
    void lfo_update(long long clocks);
    void channel_update_mod(MidiBus& bus, int track);
    void channel_cut(MidiBus& bus, int track);
    void channel_stop(MidiBus& bus, int track);
    void channel_set_priority(MidiBus& bus, int track, int priority);
    void channel_set_panning(MidiBus& bus, int track, int panning);
    int channel_get_panning(MidiBus& bus, int track);
    void channel_update_panning(MidiBus& bus, int track);
    void channel_set_bankselect(MidiBus& bus, int track, int args);
    void channel_set_random_pitch(MidiBus& bus, int track, int range);
    long long note_update_pitch(SoundChannel& sc);
    void set_sampler_pitch(int id, SoundChannel& sc);
    long long note_update_volume(const SoundChannel& sc) const;
    bool note_update_adsr(SoundChannel& sc);
    void note_update_id(int id);
    int note_get_first_active(MidiChannel* ch, int key);
    int note_get_quietest_released();
    int note_get_least_significant(MidiBus& bus, int track, int velocity);
    void note_stop(MidiBus& bus, int track, int key);
    void note_start(MidiBus& bus, int track, int key, int velocity);
    void psg_start_id(int id);
    void psg_silence(int id, SoundChannel& sc);
    void psg_update_id(int id);
    void psg_update();
    void play_header(SoundPlayer& p, const SongHeader& song);
    void player_stop(SoundPlayer& p);
    void player_set_pause(SoundPlayer& p, bool pause);
    bool player_is_playing(const SoundPlayer& p) const;
    void set_volume_fade(SoundPlayer& p, int type, long long duration);
    void parse_sysex(SoundPlayer& p, size_t pos);
    int parse_meta(SoundPlayer& p, size_t& pos);
    void parse_controller(SoundPlayer& p, int track, int controller, int value);
    int read_track(SoundPlayer& p, int track);
    void update_track(SoundPlayer& p, int track);
    void update_volume_fade(SoundPlayer& p);
    void update_sequence(SoundPlayer& p);
    int at(const SoundPlayer& p, size_t i) const { return i < p.midi->size() ? (*p.midi)[i] : 0; }
    long long variable_length(const SoundPlayer& p, size_t& pos) const;
};

// Ties the sequencer, mixer and PSG together (render.py's Renderer): one video frame at a time.
class Player {
public:
    Player(const GameData& data, bool hq, bool reverb);
    Engine::SoundPlayer& play(const SongHeader& song, std::optional<long long> game_speed);
    void frame(std::vector<double>& out);   // interleaved L, R
    int rate;
    bool hq;
    std::unique_ptr<Mixer> mixer;
    std::unique_ptr<Psg> psg;
    std::unique_ptr<Engine> engine;

private:
    double owed_ = 0;
};

}  // namespace gba
