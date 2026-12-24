// Nintendo 64: Super Mario 64 (sm64.py) - the four sound pieces of the cartridge (banks, samples,
// sequences and the banks each sequence loads), played by a port of the game's own sound engine
// (n64decomp/sm64 decompilation, US version) on the shared Nintendo 64 mixer.
#include <algorithm>
#include <cmath>
#include <deque>
#include <map>
#include <set>

#include "n64_mix.h"
#include "sm64_tables.h"

namespace n64 {

namespace {

using namespace sm64t;

const int UPDATES_PER_FRAME = 4;
const double FRAME_RATE = 60 / 1.00278;
const double UPDATES_PER_SECOND = FRAME_RATE * UPDATES_PER_FRAME;
const int UPDATES_PER_BLOCK = 16;
const long long TEMPO_INTERNAL = (long long)(UPDATES_PER_FRAME * 2880000.0 / 48 / 16.713);
const int TEMPO_SCALE = 48;
const int AI_FREQUENCY = 32006;
const int NUM_NOTES = 16;
const int NUM_LAYERS = 52;
const int NUM_CHANNELS = 32;
const int REVERB_WINDOW = 0x0C00, REVERB_GAIN = 0x2FFF;
const int ADSR_DISABLE = 0, ADSR_HANG = -1, ADSR_GOTO = -2, ADSR_RESTART = -3;
enum { ST_NONE = -1, ST_DISABLED, ST_INITIAL, ST_START_LOOP, ST_LOOP, ST_FADE, ST_HANG, ST_DECAY, ST_RELEASE, ST_SUSTAIN };
const int ACT_RELEASE = 0x10, ACT_DECAY = 0x20, ACT_HANG = 0x40;
const int PRIO_DISABLED = 0, PRIO_STOPPING = 1, PRIO_MIN = 2, PRIO_DEFAULT = 3;
const int ALLOC_LAYER = 1, ALLOC_CHANNEL = 2, ALLOC_SEQ = 4, ALLOC_GLOBAL = 8;
const int MUTE_STOP_SCRIPT = 0x80;

using Envelope = std::vector<std::pair<int, int>>;
using EnvRef = std::shared_ptr<const Envelope>;
const EnvRef& default_envelope() {
    static EnvRef e = std::make_shared<Envelope>(Envelope{{4, 32000}, {1000, 32000}, {ADSR_HANG, 0}});
    return e;
}

const char* SEQUENCES[][2] = {
    {"SOUND_PLAYER", "Sound effects"},
    {"EVENT_CUTSCENE_COLLECT_STAR", "Star Catch Fanfare"},
    {"MENU_TITLE_SCREEN", "Title Theme"},
    {"LEVEL_GRASS", "Bob-omb Battlefield"},
    {"LEVEL_INSIDE_CASTLE", "Inside the Castle Walls"},
    {"LEVEL_WATER", "Dire, Dire Docks"},
    {"LEVEL_HOT", "Lethal Lava Land"},
    {"LEVEL_BOSS_KOOPA", "Koopa's Theme"},
    {"LEVEL_SNOW", "Snow Mountain"},
    {"LEVEL_SLIDE", "Slider"},
    {"LEVEL_SPOOKY", "Haunted House"},
    {"EVENT_PIRANHA_PLANT", "Piranha Plant's Lullaby"},
    {"LEVEL_UNDERGROUND", "Cave Dungeon"},
    {"MENU_STAR_SELECT", "Star Select"},
    {"EVENT_POWERUP", "Powerful Mario (Wing Cap)"},
    {"EVENT_METAL_CAP", "Metallic Mario (Metal Cap)"},
    {"EVENT_KOOPA_MESSAGE", "Koopa's Message"},
    {"LEVEL_KOOPA_ROAD", "Koopa's Road"},
    {"EVENT_HIGH_SCORE", "High Score"},
    {"EVENT_MERRY_GO_ROUND", "Merry-Go-Round"},
    {"EVENT_RACE", "Race Fanfare"},
    {"EVENT_CUTSCENE_STAR_SPAWN", "Star Appears"},
    {"EVENT_BOSS", "Stage Boss"},
    {"EVENT_CUTSCENE_COLLECT_KEY", "Key Collected"},
    {"EVENT_ENDLESS_STAIRS", "Endless Stairs"},
    {"LEVEL_BOSS_KOOPA_FINAL", "Ultimate Koopa"},
    {"EVENT_CUTSCENE_CREDITS", "Staff Roll"},
    {"EVENT_SOLVE_PUZZLE", "Puzzle Solved"},
    {"EVENT_TOAD_MESSAGE", "Toad's Message"},
    {"EVENT_PEACH_MESSAGE", "Peach's Message"},
    {"EVENT_CUTSCENE_INTRO", "Opening"},
    {"EVENT_CUTSCENE_VICTORY", "Bowser Defeated"},
    {"EVENT_CUTSCENE_ENDING", "Ending"},
    {"MENU_FILE_SELECT", "File Select"},
    {"EVENT_CUTSCENE_LAKITU", "Lakitu"},
};
const size_t NUM_SEQUENCES = sizeof SEQUENCES / sizeof SEQUENCES[0];
const int DEFAULT_VOLUMES[] = {127, 80, 80, 75, 70, 75, 75, 75, 70, 65, 80, 65, 85, 75, 65, 70, 65, 70,
                               70, 65, 80, 70, 85, 75, 75, 85, 70, 80, 80, 70, 75, 80, 70, 65, 0};
const size_t NUM_VOLUMES = sizeof DEFAULT_VOLUMES / sizeof DEFAULT_VOLUMES[0];
const char* BANK_NAMES[] = {"Action", "Moving", "Mario voice", "General", "Environment", "Object", "Air", "Menu", "General 2", "Object 2"};

long long trunc_div(long long a, long long b) {
    long long q = std::llabs(a) / std::llabs(b);
    return (a >= 0) == (b >= 0) ? q : -q;
}
long long sign16(long long v) {
    v &= 0xFFFF;
    return v & 0x8000 ? v - 0x10000 : v;
}
long long sign8(long long v) {
    v &= 0xFF;
    return v & 0x80 ? v - 0x100 : v;
}
float be_float(const u8* p) {
    u32 v = be32(p);
    float f;
    memcpy(&f, &v, 4);
    return f;
}

// ------------------------------------------------------------------ the cartridge

using Rows = std::vector<std::pair<long long, long long>>;

bool seq_file(const Bytes& rom, size_t at, int rev, Rows& rows) {
    if (at + 4 > rom.size() || be16(&rom[at]) != rev) return false;
    int count = be16(&rom[at + 2]);
    if (count < 1 || count > 255 || at + 4 + 8 * count > rom.size()) return false;
    rows.clear();
    bool any = false;
    for (int i = 0; i < count; i++) {
        long long off = be32(&rom[at + 4 + 8 * i]), size = be32(&rom[at + 8 + 8 * i]);
        if (at + off + size > rom.size() || off < 4 + 8 * count) return false;
        rows.push_back({off, size});
        any |= size != 0;
    }
    if (count < 2 || rows[0].first != ((4 + 8 * count + 15) & ~15) || !any) return false;
    return true;
}

long long find_seq_file(const Bytes& rom, int rev, size_t start, Rows& rows) {
    for (size_t at = (start + 15) & ~(size_t)15; at + 2 <= rom.size(); at += 16) {
        if (rom[at] != (rev >> 8) || rom[at + 1] != (rev & 0xFF)) continue;
        if (seq_file(rom, at, rev, rows)) {
            bool ok = true;
            for (auto& [off, size] : rows)
                if (off % 16 && size) ok = false;
            if (ok) return (long long)at;
        }
    }
    return -1;
}

EnvRef read_envelope(const u8* data, size_t n, long long at) {
    auto points = std::make_shared<Envelope>();
    long long i = at;
    while (i >= 0 && i + 4 <= (long long)n && points->size() < 64) {
        int delay = (s16)be16(data + i), arg = (s16)be16(data + i + 2);
        points->push_back({delay, arg});
        i += 4;
        if (delay == ADSR_DISABLE || delay == ADSR_HANG || delay == ADSR_GOTO || delay == ADSR_RESTART) break;
    }
    return points->empty() ? default_envelope() : EnvRef(points);
}

struct Instrument {
    int range_lo, range_hi, release_rate;
    EnvRef envelope;
    TunedSample low, normal, high;
    const TunedSample* sound(long long semitone) const {
        if (semitone < range_lo) return &low;
        if (semitone <= range_hi) return &normal;
        return &high;
    }
};

struct Drum {
    int release_rate, pan;
    TunedSample sound;
    EnvRef envelope;
};

class Sm64Audio;

class Bank {
public:
    Bank(Sm64Audio& audio, int number);
    int number;
    long long num_instruments, num_drums;
    std::vector<std::unique_ptr<Instrument>> instruments;
    std::vector<std::unique_ptr<Drum>> drums;

private:
    Sm64Audio& audio_;
    Bytes data_;
    long long sample_base_;
    std::map<size_t, std::unique_ptr<Sample>> samples_;
    std::map<size_t, EnvRef> envelopes_;
    u32 be32_at(size_t at) const { return be32(&data_[at]); }
    std::unique_ptr<Instrument> instrument(size_t at);
    std::unique_ptr<Drum> drum(size_t at);
    TunedSample sound(size_t at) { return {sample(be32_at(at)), (double)be_float(&data_[at + 4])}; }
    EnvRef envelope(size_t at) {
        auto it = envelopes_.find(at);
        if (it != envelopes_.end()) return it->second;
        return envelopes_[at] = read_envelope(data_.data(), data_.size(), at);
    }
    const Sample* sample(size_t at);
};

class Sm64Audio {
public:
    const Bytes& rom;
    long long ctl, tbl, seq, bank_sets;
    Rows ctl_rows, tbl_rows, seq_rows;
    std::vector<std::vector<int>> seq_banks;

    explicit Sm64Audio(const Bytes& r) : rom(r) {
        ctl = find_seq_file(rom, 1, 0, ctl_rows);
        if (ctl < 0) throw Error("the instrument banks were not found");
        tbl = find_seq_file(rom, 2, ctl, tbl_rows);
        seq = find_seq_file(rom, 3, ctl, seq_rows);
        if (tbl < 0 || seq < 0) throw Error("the samples or the sequences were not found");
        long long end = 0;
        for (auto& [off, size] : seq_rows) end = std::max(end, off + size);
        size_t sets = seq + ((end + 15) & ~15LL);
        size_t count = seq_rows.size();
        // Mario Kart 64 pads it with zeros to the next 16 bytes or so
        for (int pad = 0; pad < 16 && sets + 2 <= rom.size() && be16(&rom[sets]) == 0; pad++) sets += 16;
        if (sets + 2 > rom.size() || be16(&rom[sets]) != 2 * count) throw Error("the list of the sequences' banks was not found");
        bank_sets = sets;
        for (size_t n = 0; n < count; n++) {
            size_t at = sets + be16(&rom[sets + 2 * n]);
            int k = rom.at(at);
            std::vector<int> list;
            for (int j = 0; j < k && at + 1 + j < rom.size(); j++) list.push_back(rom[at + 1 + j]);
            seq_banks.push_back(list);
        }
    }

    Bank* bank(long long number) {
        if (number < 0 || number >= (long long)ctl_rows.size()) return nullptr;
        auto it = banks_.find((int)number);
        if (it != banks_.end()) return it->second.get();
        std::unique_ptr<Bank> b;
        try {
            b = std::make_unique<Bank>(*this, (int)number);
        } catch (const std::out_of_range&) {
        } catch (const Error&) {
        }
        return (banks_[(int)number] = std::move(b)).get();
    }

    std::vector<uint8_t> sequence(size_t index) const {
        auto [off, size] = seq_rows[index];
        size_t a = std::min<size_t>(seq + off, rom.size()), b = std::min<size_t>(seq + off + size, rom.size());
        return std::vector<uint8_t>(rom.begin() + a, rom.begin() + b);
    }

private:
    std::map<int, std::unique_ptr<Bank>> banks_;
};

Bank::Bank(Sm64Audio& audio, int number_) : number(number_), audio_(audio) {
    auto [off, size] = audio.ctl_rows[number];
    size_t head = audio.ctl + off;
    const Bytes& rom = audio.rom;
    if (head + 8 > rom.size()) throw Error("a bank past the cartridge's end");
    num_instruments = be32(&rom[head]);
    num_drums = be32(&rom[head + 4]);
    size_t a = std::min(rom.size(), head + 16), b = std::min(rom.size(), head + 16 + (size_t)size);
    data_.assign(rom.begin() + a, rom.begin() + std::max(a, b));
    long long tbl_off = (size_t)number < audio.tbl_rows.size() ? audio.tbl_rows[number].first : 0;
    sample_base_ = audio.tbl + tbl_off;
    size_t n = data_.size();
    for (long long i = 0; i < num_instruments; i++) {
        size_t at = 4 + 4 * i;
        u32 ptr = at + 4 <= n ? be32_at(at) : 0;
        instruments.push_back(ptr ? instrument(ptr) : nullptr);
    }
    u32 drums_at = n >= 4 ? be32_at(0) : 0;
    for (long long i = 0; i < (drums_at ? num_drums : 0); i++) {
        size_t at = drums_at + 4 * i;
        u32 ptr = at + 4 <= n ? be32_at(at) : 0;
        drums.push_back(ptr ? drum(ptr) : nullptr);
    }
}

std::unique_ptr<Instrument> Bank::instrument(size_t at) {
    if (at + 32 > data_.size()) return nullptr;
    auto inst = std::make_unique<Instrument>();
    inst->range_lo = data_[at + 1];
    inst->range_hi = data_[at + 2];
    inst->release_rate = data_[at + 3];
    inst->envelope = envelope(be32_at(at + 4));
    inst->low = sound(at + 8);
    inst->normal = sound(at + 16);
    inst->high = sound(at + 24);
    return inst;
}

std::unique_ptr<Drum> Bank::drum(size_t at) {
    if (at + 16 > data_.size()) return nullptr;
    auto d = std::make_unique<Drum>();
    d->release_rate = data_[at];
    d->pan = data_[at + 1];
    d->sound = sound(at + 4);
    d->envelope = envelope(be32_at(at + 12));
    return d;
}

const Sample* Bank::sample(size_t at) {
    size_t n = data_.size();
    if (!at || at + 20 > n) return nullptr;
    auto it = samples_.find(at);
    if (it != samples_.end()) return it->second.get();
    u32 addr = be32_at(at + 4), loop_at = be32_at(at + 8), book_at = be32_at(at + 12);
    std::unique_ptr<Sample> s;
    if ((size_t)loop_at + 12 <= n && (size_t)book_at + 8 <= n) {
        long long start = be32_at(loop_at), end = be32_at(loop_at + 4), count = (int32_t)be32_at(loop_at + 8);
        int order = (int32_t)be32_at(book_at), npred = (int32_t)be32_at(book_at + 4);
        long long nbytes = (end + 15) / 16 * 9;
        const Bytes& rom = audio_.rom;
        size_t ra = std::min<size_t>(rom.size(), sample_base_ + addr), rb = std::min<size_t>(rom.size(), sample_base_ + addr + nbytes);
        if (order == 2 && 0 < npred && npred <= 16 && (size_t)book_at + 8 + npred * 32 <= n && rb > ra) {
            std::vector<int16_t> book(npred * 16);
            for (int k = 0; k < npred * 16; k++) book[k] = (int16_t)be16(&data_[book_at + 8 + 2 * k]);
            std::vector<s16> pcm = vadpcm(rom.data() + ra, rb - ra, 9, book, npred);
            if (!pcm.empty()) {
                end = std::min(end, (long long)pcm.size());
                s = std::make_unique<Sample>();
                s->pcm.resize(pcm.size());
                for (size_t k = 0; k < pcm.size(); k++) s->pcm[k] = (float)pcm[k] / 32768.0f;
                s->loop_start = start;
                s->loop_end = end;
                s->loop_count = count;
                s->codec = 0;
            }
        }
    }
    return (samples_[at] = std::move(s)).get();
}

// ------------------------------------------------------------------ songs

struct Sm64Song : Song {
    int index = 0;
    std::string kind;
    bool has_sfx = false;
    int sfx_bank = 0, sfx_number = 0;
    std::string sfx_bank_name;
};

int count_channels(const std::vector<uint8_t>& seq) {
    std::set<int> count;
    size_t pc = 0;
    for (int k = 0; k < 200; k++) {
        if (pc >= seq.size()) break;
        int cmd = seq[pc++];
        if (0x90 <= cmd && cmd <= 0x9F) {
            count.insert(cmd & 0xF);
            pc += 2;
        } else if (cmd == 0xD7 || cmd == 0xD6 || cmd == 0xD2 || cmd == 0xD1) {
            if (cmd == 0xD7 && pc + 2 <= seq.size()) {
                int bits = be16(&seq[pc]);
                for (int i = 0; i < 16; i++)
                    if (bits >> i & 1) count.insert(i);
            }
            pc += 2;
        } else if (cmd == 0xDD || cmd == 0xDC || cmd == 0xDB || cmd == 0xDA || cmd == 0xD5 || cmd == 0xD3 || cmd == 0xD0 ||
                   cmd == 0xCC || cmd == 0xC9 || cmd == 0xC8 || cmd == 0xF2 || cmd == 0xDF || cmd == 0xDE) {
            pc += 1;
        } else if (cmd == 0xD4 || cmd == 0xF1 || cmd < 0x90) {
        } else {
            break;
        }
    }
    return std::max(1, (int)count.size());
}

// ------------------------------------------------------------------ the engine

struct Note;
struct NotePool;

struct NoteList {
    std::vector<Note*> v;
    NotePool* pool;
};

struct NotePool {
    NoteList disabled, decaying, releasing, active;
    NotePool() : disabled{{}, this}, decaying{{}, this}, releasing{{}, this}, active{{}, this} {}
    NotePool(const NotePool&) = delete;
    NoteList* lists(int i) { return i == 0 ? &disabled : i == 1 ? &decaying : i == 2 ? &releasing : &active; }
};

struct Adsr {
    int action = 0, state = ST_DISABLED;
    long long initial = 0, delay = 0, velocity = 0;
    EnvRef envelope = default_envelope();
    long long env_index = 0, current = 0, target = 0, hires = 0, sustain = 0, fade_out = 0;

    void init(EnvRef env) {
        action = 0;
        state = ST_DISABLED;
        initial = 0;
        delay = 0;
        velocity = 0;
        envelope = env;
    }
    // adsr_update; false when disabled (vol untouched).
    bool update(long long& vol) {
        int st = state;
        if (st == ST_DISABLED) return false;
        if (st == ST_INITIAL) {
            current = initial;
            target = initial;
            if (action & ACT_HANG) {
                state = ST_HANG;
                st = ST_NONE;
            } else {
                st = ST_START_LOOP;
            }
        }
        if (st == ST_START_LOOP) {
            env_index = 0;
            hires = current << 16;
            state = st = ST_LOOP;
        }
        if (st == ST_LOOP) {
            const Envelope& env = *envelope;
            long long n = (long long)env.size();
            if (env_index >= n) {
                state = ST_HANG;
            } else {
                if (env_index < -n) throw Error("an envelope points before its start");
                auto [d, arg] = env[env_index >= 0 ? env_index : n + env_index];
                delay = d;
                if (d == ADSR_DISABLE) state = ST_DISABLED;
                else if (d == ADSR_HANG) state = ST_HANG;
                else if (d == ADSR_GOTO) env_index = arg;
                else if (d == ADSR_RESTART) state = ST_INITIAL;
                else {
                    target = arg;
                    velocity = trunc_div((target - current) * 65536, d);
                    state = ST_FADE;
                    env_index++;
                }
            }
            st = state == ST_FADE ? ST_FADE : ST_NONE;
        }
        if (st == ST_FADE) {
            hires = (hires + velocity) & 0xFFFFFFFFLL;
            if (hires & 0x80000000LL) hires -= 1LL << 32;
            current = sign16(hires >> 16);
            delay--;
            if (delay <= 0) state = ST_LOOP;
        } else if (st == ST_DECAY || st == ST_RELEASE) {
            current = sign16(current - fade_out);
            if (sustain != 0 && st == ST_DECAY) {
                if (current < sustain) {
                    current = sustain;
                    delay = trunc_div(sustain, 16);
                    state = ST_SUSTAIN;
                }
            } else if (current < 100) {
                current = 0;
                state = ST_DISABLED;
            }
        } else if (st == ST_SUSTAIN) {
            delay--;
            if (delay == 0) state = ST_RELEASE;
        }
        if (action & ACT_DECAY) {
            state = ST_DECAY;
            action &= ~ACT_DECAY;
        }
        if (action & ACT_RELEASE) {
            state = ST_RELEASE;
            action &= ~(ACT_RELEASE | ACT_DECAY);
        }
        vol = current;
        return true;
    }
};

struct Portamento {
    long long mode = 0;
    double cur = 0.0, speed = 0.0, extent = 0.0;
};

struct Layer;
struct Channel;

struct Note : MixNote {
    int index = 0;
    NoteList* in_list = nullptr;
    NotePool* pool = nullptr;
    int priority = PRIO_DISABLED;
    Layer* parent = nullptr;
    Layer* wanted = nullptr;
    Layer* prev_parent = nullptr;
    Adsr adsr;
    long long adsr_vol = 0;
    bool vib_active = false;
    Channel* vib_channel = nullptr;
    long long vib_time = 0, vib_rate = 0, vib_extent = 0, vib_rate_timer = 0, vib_extent_timer = 0, vib_delay = 0;
    double vib_scale = 1.0;
    Portamento porta;
    double porta_scale = 1.0;
    double attr_freq = 0.0, attr_vel = 0.0, attr_pan = 0.5;
    long long attr_reverb = 0;
    const TunedSample* sound = nullptr;
    long long sample_count = 0, inst_or_wave = 0;
    bool stereo_fx = false;
};

struct Script {
    long long pc = 0;
    long long stack[4] = {0, 0, 0, 0};
    long long rem[4] = {0, 0, 0, 0};
    long long depth = 0;
};

struct Layer : Script {
    bool in_free = true;
    Channel* channel = nullptr;
    bool enabled = false, finished = false, stop_something = false, continuous = false;
    EnvRef envelope = default_envelope();
    int release_rate = 0;
    Portamento portamento;
    long long porta_target = 0, porta_time = 0;
    int status = 0;
    long long note_duration = 0x80, transposition = 0, delay = 0, duration = 0;
    Note* note = nullptr;
    const Instrument* instrument = nullptr;
    double velocity_square = 0.0, pan = 0.5;
    long long play_percentage = 0, default_play_percentage = 0;
    const TunedSample* sound = nullptr;
    double freq_scale = 1.0, note_freq = 0.0, note_vel = 0.0, note_pan = 0.5;
};

struct Engine;

struct Channel : Script {
    Engine* player = nullptr;
    Layer* layers[4] = {nullptr, nullptr, nullptr, nullptr};
    NotePool* pool = nullptr;
    bool enabled = false, finished = false;
    long long value = 0;
    bool stop_script = false, stop_something2 = false, has_instrument = false, stereo_fx = false;
    long long transposition = 0;
    bool large_notes = false;
    double volume = 1.0, volume_scale = 1.0, freq_scale = 1.0, pan = 0.5, pan_weight = 1.0;
    long long reverb = 0;
    int priority = PRIO_DEFAULT;
    long long delay = 0;
    EnvRef envelope = default_envelope();
    int release_rate = 0x20;
    long long sustain = 0;
    long long vib_rate_target = 0x800, vib_rate_start = 0x800, vib_extent_target = 0, vib_extent_start = 0;
    long long vib_rate_delay = 0, vib_extent_delay = 0, vib_delay = 0;
    long long io[8];
    long long inst_or_wave = 0;
    const Instrument* instrument = nullptr;
    bool instrument_true = false;   // the "True" the 0x7F instrument sets
    long long bank_id = 0, dyn_table = 0, mute_behavior = 0, alloc_policy = 0;

    void init(NotePool* new_pool) {
        enabled = finished = false;
        stop_script = stop_something2 = has_instrument = stereo_fx = false;
        transposition = 0;
        large_notes = false;
        depth = 0;
        volume = volume_scale = freq_scale = 1.0;
        pan = 0.5;
        pan_weight = 1.0;
        reverb = 0;
        priority = PRIO_DEFAULT;
        delay = 0;
        envelope = default_envelope();
        release_rate = 0x20;
        sustain = 0;
        vib_rate_target = vib_rate_start = 0x800;
        vib_extent_target = vib_extent_start = 0;
        vib_rate_delay = vib_extent_delay = vib_delay = 0;
        for (auto& v : io) v = -1;
        inst_or_wave = 0;
        instrument = nullptr;
        instrument_true = false;
        bank_id = dyn_table = mute_behavior = alloc_policy = 0;
        pc = 0;
        for (int i = 0; i < 4; i++) stack[i] = rem[i] = 0;
        pool = new_pool;
    }
};

void push_back(NoteList& lst, Note* note) {
    if (!note->in_list) {
        lst.v.push_back(note);
        note->in_list = &lst;
        note->pool = lst.pool;
    }
}
void push_front(NoteList& lst, Note* note) {
    if (!note->in_list) {
        lst.v.insert(lst.v.begin(), note);
        note->in_list = &lst;
        note->pool = lst.pool;
    }
}
void list_remove(Note* note) {
    if (note->in_list) {
        auto& v = note->in_list->v;
        auto it = std::find(v.begin(), v.end(), note);
        if (it != v.end()) v.erase(it);
        note->in_list = nullptr;
    }
}
Note* pop_back(NoteList& lst) {
    if (lst.v.empty()) return nullptr;
    Note* note = lst.v.back();
    lst.v.pop_back();
    note->in_list = nullptr;
    return note;
}

struct Engine : Script {
    Sm64Audio& audio;
    std::deque<std::unique_ptr<NotePool>> pools;
    std::vector<std::unique_ptr<Note>> note_store;
    std::vector<Note*> notes;
    NotePool* free;
    std::vector<std::unique_ptr<Layer>> layer_store;
    std::vector<Layer*> layer_free;
    std::vector<std::unique_ptr<Channel>> channel_store;
    std::vector<Channel*> channels;
    Channel none_store;
    Channel* NONE = &none_store;
    size_t seq_id;
    std::set<int> loaded_banks;
    std::vector<uint8_t> data;
    std::map<std::pair<long long, int>, std::unique_ptr<Sample>> waves;
    bool enabled = true, finished = false, muted = false;
    long long delay = 0;
    int state = 0;
    long long fade_frames = 0, tempo_acc = 0, tempo = 120 * TEMPO_SCALE, transposition = 0;
    long long mute_behavior = 0xE0, alloc_policy = 0;
    int short_vel[16], short_dur[16];
    double fade_volume = 1.0, fade_velocity = 0.0, volume = 1.0, mute_scale = 0.5;
    long long variation = 0;
    long long default_bank = 0;
    NotePool* player_pool;
    Channel* slots[16];
    long long value = 0, loops = 0;

    NotePool* new_pool() {
        pools.push_back(std::make_unique<NotePool>());
        return pools.back().get();
    }

    Engine(const Sm64Song& song, Sm64Audio& a) : audio(a) {
        free = new_pool();
        for (int i = 0; i < NUM_NOTES; i++) {
            note_store.push_back(std::make_unique<Note>());
            note_store.back()->index = i;
            notes.push_back(note_store.back().get());
            push_back(free->disabled, notes.back());
        }
        for (int i = 0; i < NUM_LAYERS; i++) {
            layer_store.push_back(std::make_unique<Layer>());
            layer_free.push_back(layer_store.back().get());
        }
        for (int i = 0; i < NUM_CHANNELS; i++) {
            channel_store.push_back(std::make_unique<Channel>());
            channels.push_back(channel_store.back().get());
            channels.back()->pool = new_pool();
            channels.back()->init(new_pool());
        }
        none_store.init(new_pool());
        seq_id = song.index;
        const auto& banks = audio.seq_banks[song.index];
        loaded_banks = std::set<int>(banks.begin(), banks.end());
        for (int b : banks) audio.bank(b);
        data = audio.sequence(song.index);
        for (int i = 0; i < 16; i++) {
            short_vel[i] = SHORT_VELOCITIES[i];
            short_dur[i] = SHORT_DURATIONS[i];
        }
        double v = (size_t)song.index < NUM_VOLUMES ? DEFAULT_VOLUMES[song.index] / 127.0 : 1.0;
        fade_volume = v != 0.0 ? v : 1.0;
        volume = fade_volume;
        default_bank = banks.empty() ? 0 : banks.back();
        player_pool = new_pool();
        for (auto& s : slots) s = NONE;
    }

    Bank* bank(long long id) {
        if (!loaded_banks.count((int)id)) return nullptr;
        return audio.bank(id);
    }

    int u8(Script& st) {
        int v = st.pc >= 0 && st.pc < (long long)data.size() ? data[st.pc] : 0xFF;
        st.pc++;
        return v;
    }
    long long rs16(Script& st) {
        int hi = u8(st);
        return sign16((hi << 8) | u8(st));
    }
    long long cu16(Script& st) {
        long long v = u8(st);
        if (v & 0x80) v = ((v << 8) & 0x7F00) | u8(st);
        return v;
    }
    // data[i] with Python's indexing (negative from the end).
    int byte_at(long long i) {
        long long n = (long long)data.size();
        if (i < 0) i += n;
        if (i < 0 || i >= n) throw Error("a sequence read past its data");
        return data[i];
    }

    void pool_clear(NotePool& pool) {
        for (int k = 0; k < 4; k++) {
            NoteList& src = *pool.lists(k);
            NoteList& dst = *free->lists(k);
            while (!src.v.empty()) {
                Note* n = src.v.front();
                list_remove(n);
                push_back(dst, n);
            }
        }
    }
    void pool_fill(NotePool& pool, int count) {
        pool_clear(pool);
        int j = 0;
        for (int k = 0; k < 4; k++) {
            NoteList& src = *free->lists(k);
            NoteList& dst = *pool.lists(k);
            while (j < count) {
                Note* n = pop_back(src);
                if (!n) break;
                push_back(dst, n);
                j++;
            }
            if (j >= count) return;
        }
    }

    void channel_init_layers_free(Channel& c, int i) {
        Layer* layer = c.layers[i];
        if (layer) {
            if (!layer->in_free) {
                layer->in_free = true;
                layer_free.push_back(layer);
            }
            layer_disable(layer);
            c.layers[i] = nullptr;
        }
    }
    void layer_disable(Layer* layer) {
        if (layer) {
            note_decay(layer);
            layer->enabled = false;
            layer->finished = true;
        }
    }
    int set_layer(Channel& c, int i) {
        Layer* layer = c.layers[i];
        if (!layer) {
            if (layer_free.empty()) return -1;
            layer = layer_free.back();
            layer_free.pop_back();
            layer->in_free = false;
            c.layers[i] = layer;
        } else {
            note_decay(layer);
        }
        layer->channel = &c;
        layer->envelope = c.envelope;
        layer->release_rate = 0;
        layer->enabled = true;
        layer->stop_something = false;
        layer->continuous = false;
        layer->finished = false;
        layer->portamento.mode = 0;
        layer->depth = 0;
        layer->status = 0;
        layer->note_duration = 0x80;
        layer->transposition = 0;
        layer->delay = 0;
        layer->duration = 0;
        layer->note = nullptr;
        layer->instrument = nullptr;
        layer->velocity_square = 0.0;
        layer->pan = 0.5;
        return 0;
    }
    void channel_disable(Channel& c) {
        for (int i = 0; i < 4; i++) channel_init_layers_free(c, i);
        pool_clear(*c.pool);
        c.enabled = false;
        c.finished = true;
    }
    void init_channels(long long bits) {
        for (int i = 0; i < 16; i++) {
            if (bits & 1) {
                Channel* c = slots[i];
                if (c != NONE && c->player == this) {
                    channel_disable(*c);
                    c->player = nullptr;
                }
                c = NONE;
                for (Channel* ch : channels)
                    if (!ch->player) {
                        c = ch;
                        break;
                    }
                slots[i] = c;
                if (c != NONE) {
                    c->init(new_pool());
                    c->player = this;
                    c->bank_id = default_bank;
                    c->mute_behavior = mute_behavior;
                    c->alloc_policy = alloc_policy;
                }
            }
            bits >>= 1;
        }
    }
    void disable_channels(long long bits) {
        for (int i = 0; i < 16; i++) {
            if (bits & 1) {
                Channel* c = slots[i];
                if (c != NONE) {
                    if (c->player == this) {
                        channel_disable(*c);
                        c->player = nullptr;
                    }
                    slots[i] = NONE;
                }
            }
            bits >>= 1;
        }
    }
    void channel_enable(int index, long long at) {
        Channel* c = slots[index];
        if (c == NONE) return;
        c->enabled = true;
        c->finished = false;
        c->depth = 0;
        c->pc = at;
        c->delay = 0;
        for (int i = 0; i < 4; i++)
            if (c->layers[i]) channel_init_layers_free(*c, i);
    }
    void player_disable() {
        disable_channels(0xFFFF);
        pool_clear(*player_pool);
        finished = true;
        enabled = false;
    }

    template <class T>
    std::pair<long long, const Instrument*> get_instrument(Channel& c, long long inst_id, T& target) {
        Bank* b = bank(c.bank_id);
        if (!b) return {0, nullptr};
        if (inst_id >= b->num_instruments) {
            inst_id = b->num_instruments;
            if (inst_id == 0) return {0, nullptr};
            inst_id--;
        }
        auto at = [&](long long i) -> const Instrument* {
            return i >= 0 && i < (long long)b->instruments.size() ? b->instruments[i].get() : nullptr;
        };
        const Instrument* inst = at(inst_id);
        while (!inst && inst_id != 0xFF) {
            inst = at(inst_id);
            if (inst) break;
            inst_id = (inst_id - 1) & 0xFF;
        }
        if (!inst) return {0, nullptr};
        target.envelope = inst->envelope;
        target.release_rate = inst->release_rate;
        return {inst_id + 1, inst};
    }
    void set_instrument(Channel& c, long long inst_id) {
        if (inst_id >= 0x80) {
            c.inst_or_wave = inst_id;
            c.instrument = nullptr;
            c.instrument_true = false;
        } else if (inst_id == 0x7F) {
            c.inst_or_wave = 0;
            c.instrument = nullptr;
            c.instrument_true = true;
        } else {
            auto r = get_instrument(c, inst_id, c);
            c.inst_or_wave = r.first;
            c.instrument = r.second;
            c.instrument_true = false;
            if (c.inst_or_wave == 0) {
                c.has_instrument = false;
                return;
            }
        }
        c.has_instrument = true;
    }

    void process_sequence();
    void seq_command(int cmd);
    void channel_script(Channel& c);
    void channel_low(Channel& c, int cmd);
    void channel_command(Channel& c, int cmd);
    void layer_script(Layer& layer);
    void decay_release(Layer* layer, int target);
    void note_decay(Layer* layer) { decay_release(layer, ST_DECAY); }
    void note_release(Layer* layer) { decay_release(layer, ST_RELEASE); }
    void synthetic_wave(Note& note, Layer& layer);
    void init_synthetic_wave(Note& note, Layer& layer) {
        long long count = note.sample_count;
        synthetic_wave(note, layer);
        if (count) note.pos *= (double)(note.sample_count / count);
        else note.pos = 0.0;
    }
    void note_init_for_layer(Note& note, Layer& layer);
    void note_disable(Note& note) {
        if (note.needs_init) note.needs_init = false;
        else note.vol_l = note.vol_r = 0;
        note.priority = PRIO_DISABLED;
        note.enabled = false;
        note.finished = false;
        note.parent = nullptr;
        note.prev_parent = nullptr;
    }
    void release_and_take(Note& note, Layer& layer) {
        note.wanted = &layer;
        note.priority = PRIO_STOPPING;
        note.adsr.fade_out = 0x8000 / UPDATES_PER_FRAME;
        note.adsr.action |= ACT_RELEASE;
    }
    Note* from_disabled(NotePool& pool, Layer& layer) {
        Note* note = pop_back(pool.disabled);
        if (note) {
            note_init_for_layer(*note, layer);
            push_front(pool.active, note);
        }
        return note;
    }
    Note* from_decaying(NotePool& pool, Layer& layer) {
        Note* note = pop_back(pool.decaying);
        if (note) {
            release_and_take(*note, layer);
            push_back(pool.releasing, note);
        }
        return note;
    }
    Note* from_active(NotePool& pool, Layer& layer) {
        auto& lst = pool.active.v;
        if (lst.empty()) return nullptr;
        Note* best = lst[0];
        for (Note* n : lst)
            if (best->priority >= n->priority) best = n;
        if (layer.channel->priority < best->priority) return nullptr;
        list_remove(best);
        note_release(best->parent);
        best->wanted = &layer;
        push_back(pool.releasing, best);
        return best;
    }
    Note* alloc_note(Layer& layer);
    void vibrato_init(Note& note);
    void vibrato_update(Note& note);
    static double vibrato_scale(Note& note);
    void reclaim_notes() {
        for (Note* note : notes) {
            Layer* layer = note->parent;
            if (layer && !layer->enabled && note->priority >= PRIO_MIN) {
                note_release(layer);
                list_remove(note);
                push_front(note->pool->disabled, note);
                note->priority = PRIO_STOPPING;
            }
        }
    }
    void process_notes();
    static void vel_pan_reverb(Note& note, double freq, double vel, double pan, long long reverb);
    void process_sound();

    void update() {
        if (enabled) {
            process_sequence();
            if (enabled) process_sound();
        }
        reclaim_notes();
        process_notes();
    }
};

void Engine::process_sequence() {
    if (!enabled) return;
    if (muted && (mute_behavior & MUTE_STOP_SCRIPT)) return;
    tempo_acc += tempo;
    if (tempo_acc < TEMPO_INTERNAL) return;
    tempo_acc -= TEMPO_INTERNAL;
    Script& st = *this;
    if (delay > 1) {
        delay--;
    } else {
        for (int k = 0; k < 10000; k++) {
            int cmd = u8(st);
            if (cmd == 0xFF) {
                if (st.depth == 0) {
                    player_disable();
                    break;
                }
                st.depth--;
                st.pc = st.stack[st.depth & 3];
            }
            if (cmd == 0xFD) {
                delay = cu16(st);
                break;
            }
            if (cmd == 0xFE) {
                delay = 1;
                break;
            }
            if (cmd >= 0xC0) {
                seq_command(cmd);
            } else {
                int lo = cmd & 0xF, hi = cmd & 0xF0;
                if (hi == 0x00) {
                    Channel* c = slots[lo];
                    if (c != NONE) value = c->finished ? 1 : 0;
                } else if (hi == 0x50) {
                    value -= variation;
                } else if (hi == 0x70) {
                    variation = value;
                } else if (hi == 0x80) {
                    value = variation;
                } else if (hi == 0x90) {
                    long long at = rs16(st) & 0xFFFF;
                    channel_enable(lo, at);
                }
            }
        }
    }
    for (Channel* c : slots)
        if (c != NONE) channel_script(*c);
}

void Engine::seq_command(int cmd) {
    Script& st = *this;
    if (cmd == 0xFC) {
        long long target = rs16(st) & 0xFFFF;
        st.stack[st.depth & 3] = st.pc;
        st.depth++;
        st.pc = target;
    } else if (cmd == 0xF8) {
        st.rem[st.depth & 3] = u8(st);
        st.stack[st.depth & 3] = st.pc;
        st.depth++;
    } else if (cmd == 0xF7) {
        long long k = (st.depth - 1) & 3;
        st.rem[k] = (st.rem[k] - 1) & 0xFF;
        if (st.rem[k] != 0) st.pc = st.stack[k];
        else st.depth--;
    } else if (cmd == 0xFB || cmd == 0xFA || cmd == 0xF9 || cmd == 0xF5) {
        long long target = rs16(st) & 0xFFFF;
        if (cmd == 0xFA && value != 0) return;
        if (cmd == 0xF9 && value >= 0) return;
        if (cmd == 0xF5 && value < 0) return;
        if (cmd == 0xFB && target < st.pc) loops++;
        st.pc = target;
    } else if (cmd == 0xF2) {
        pool_clear(*player_pool);
        pool_fill(*player_pool, u8(st));
    } else if (cmd == 0xF1) {
        pool_clear(*player_pool);
    } else if (cmd == 0xDF || cmd == 0xDE) {
        if (cmd == 0xDF) transposition = 0;
        transposition += sign8(u8(st));
    } else if (cmd == 0xDD || cmd == 0xDC) {
        int temp = u8(st);
        if (cmd == 0xDD) tempo = temp * TEMPO_SCALE;
        else tempo = (tempo + sign8(temp) * TEMPO_SCALE) & 0xFFFF;
        if (tempo > TEMPO_INTERNAL) tempo = TEMPO_INTERNAL;
        if (sign16(tempo) <= 0) tempo = 1;
    } else if (cmd == 0xDB) {
        int v = u8(st);
        if (state == 2 && fade_frames) fade_velocity = (v / 127.0 - fade_volume) / fade_frames;
        else if (state == 0 || state == 2) fade_volume = v / 127.0;
        else if (state == 1 || state == 4) volume = v / 127.0;
    } else if (cmd == 0xDA) {
        fade_volume += sign8(u8(st)) / 127.0;
    } else if (cmd == 0xD7) {
        init_channels(rs16(st) & 0xFFFF);
    } else if (cmd == 0xD6) {
        disable_channels(rs16(st) & 0xFFFF);
    } else if (cmd == 0xD5) {
        mute_scale = sign8(u8(st)) / 127.0;
    } else if (cmd == 0xD4) {
        muted = true;
    } else if (cmd == 0xD3) {
        mute_behavior = u8(st);
    } else if (cmd == 0xD2 || cmd == 0xD1) {
        long long at = rs16(st) & 0xFFFF;
        int* table = cmd == 0xD2 ? short_vel : short_dur;
        for (int i = 0; i < 16; i++) table[i] = at + i < (long long)data.size() ? data[at + i] : 0;
    } else if (cmd == 0xD0) {
        alloc_policy = u8(st);
    } else if (cmd == 0xCC) {
        value = u8(st);
    } else if (cmd == 0xC9) {
        value = u8(st) & value;
    } else if (cmd == 0xC8) {
        value = value - u8(st);
    }
}

void Engine::channel_script(Channel& c) {
    if (!c.enabled) return;
    if (c.stop_script) {
        for (Layer* layer : c.layers)
            if (layer) layer_script(*layer);
        return;
    }
    if (muted && (c.mute_behavior & MUTE_STOP_SCRIPT)) return;
    if (c.delay) c.delay--;
    Script& st = c;
    if (c.delay == 0) {
        for (int k = 0; k < 10000; k++) {
            int cmd = u8(st);
            if (cmd == 0xFF) {
                if (st.depth == 0) {
                    channel_disable(c);
                    break;
                }
                st.depth--;
                st.pc = st.stack[st.depth & 3];
            }
            if (cmd == 0xFE) break;
            if (cmd == 0xFD) {
                c.delay = cu16(st);
                break;
            }
            if (cmd == 0xF3) {
                c.stop_script = true;
                break;
            }
            if (cmd > 0xC0) channel_command(c, cmd);
            else channel_low(c, cmd);
        }
    }
    for (Layer* layer : c.layers)
        if (layer) layer_script(*layer);
}

void Engine::channel_low(Channel& c, int cmd) {
    Script& st = c;
    int lo = cmd & 0xF, hi = cmd & 0xF0;
    if (hi == 0x00) {
        if (c.layers[lo & 3] && lo < 4) c.value = c.layers[lo]->finished ? 1 : 0;
    } else if (hi == 0x70) {
        if (lo < 8) c.io[lo] = c.value;
    } else if (hi == 0x80) {
        if (lo < 8) {
            c.value = c.io[lo];
            if (lo < 4) c.io[lo] = -1;
        }
    } else if (hi == 0x50) {
        if (lo < 8) c.value = sign8((c.value - c.io[lo]) & 0xFF);
    } else if (hi == 0x90) {
        long long at = rs16(st) & 0xFFFF;
        if (lo < 4 && set_layer(c, lo) == 0) c.layers[lo]->pc = at;
    } else if (hi == 0xA0) {
        if (lo < 4) channel_init_layers_free(c, lo);
    } else if (hi == 0xB0) {
        if (c.value != -1 && lo < 4 && set_layer(c, lo) != -1) {
            long long at = c.dyn_table + 2 * c.value;
            c.layers[lo]->pc = at + 1 < (long long)data.size() ? (byte_at(at) << 8) + byte_at(at + 1) : 0;
        }
    } else if (hi == 0x60) {
        c.priority = lo;
    } else if (hi == 0x10) {
        long long at = rs16(st) & 0xFFFF;
        channel_enable(lo, at);
    } else if (hi == 0x20) {
        Channel* other = slots[lo];
        if (other != NONE) channel_disable(*other);
    } else if (hi == 0x30) {
        int k = u8(st);
        Channel* other = slots[lo];
        if (other != NONE && k < 8) other->io[k] = c.value;
    } else if (hi == 0x40) {
        int k = u8(st);
        Channel* other = slots[lo];
        c.value = k < 8 ? other->io[k] : 0;
    }
}

void Engine::channel_command(Channel& c, int cmd) {
    Script& st = c;
    switch (cmd) {
        case 0xFC: {
            long long target = rs16(st) & 0xFFFF;
            st.stack[st.depth & 3] = st.pc;
            st.depth++;
            st.pc = target;
            break;
        }
        case 0xF8:
            st.rem[st.depth & 3] = u8(st);
            st.stack[st.depth & 3] = st.pc;
            st.depth++;
            break;
        case 0xF7: {
            long long k = (st.depth - 1) & 3;
            st.rem[k] = (st.rem[k] - 1) & 0xFF;
            if (st.rem[k] != 0) st.pc = st.stack[k];
            else st.depth--;
            break;
        }
        case 0xF6: st.depth--; break;
        case 0xFB: case 0xFA: case 0xF9: case 0xF5: {
            long long target = rs16(st) & 0xFFFF;
            if (cmd == 0xFA && c.value != 0) return;
            if (cmd == 0xF9 && c.value >= 0) return;
            if (cmd == 0xF5 && c.value < 0) return;
            st.pc = target;
            break;
        }
        case 0xF2:
            pool_clear(*c.pool);
            pool_fill(*c.pool, u8(st));
            break;
        case 0xF1: pool_clear(*c.pool); break;
        case 0xC2: c.dyn_table = rs16(st) & 0xFFFF; break;
        case 0xC5:
            if (c.value != -1) {
                long long at = c.dyn_table + 2 * c.value;
                c.dyn_table = ((byte_at(at) << 8) + byte_at(at + 1)) & 0xFFFF;
            }
            break;
        case 0xC1: set_instrument(c, u8(st)); break;
        case 0xC3: c.large_notes = false; break;
        case 0xC4: c.large_notes = true; break;
        case 0xDF: c.volume = u8(st) / 127.0; break;
        case 0xE0: c.volume_scale = u8(st) / 128.0; break;
        case 0xDE: c.freq_scale = (rs16(st) & 0xFFFF) / 32768.0; break;
        case 0xD3: c.freq_scale = PITCH_BEND[std::min(254, (u8(st) + 127) & 0xFF)]; break;
        case 0xDD: c.pan = u8(st) / 128.0; break;
        case 0xDC: c.pan_weight = u8(st) / 128.0; break;
        case 0xDB: c.transposition = sign8(u8(st)); break;
        case 0xDA: c.envelope = read_envelope(data.data(), data.size(), rs16(st) & 0xFFFF); break;
        case 0xD9: c.release_rate = u8(st); break;
        case 0xD8:
            c.vib_extent_target = u8(st) * 8;
            c.vib_extent_start = 0;
            c.vib_extent_delay = 0;
            break;
        case 0xD7:
            c.vib_rate_start = c.vib_rate_target = u8(st) * 32;
            c.vib_rate_delay = 0;
            break;
        case 0xE2:
            c.vib_extent_start = u8(st) * 8;
            c.vib_extent_target = u8(st) * 8;
            c.vib_extent_delay = u8(st) * 16;
            break;
        case 0xE1:
            c.vib_rate_start = u8(st) * 32;
            c.vib_rate_target = u8(st) * 32;
            c.vib_rate_delay = u8(st) * 16;
            break;
        case 0xE3: c.vib_delay = u8(st) * 16; break;
        case 0xE9: c.priority = u8(st); break;   // the later engine (Mario Kart 64): the notes' priority
        case 0xD6: u8(st); break;
        case 0xD4: c.reverb = u8(st); break;
        case 0xC6: {
            int k = u8(st);
            const Bytes& rom = audio.rom;
            size_t sets = audio.bank_sets;
            long long at = be16(&rom.at(sets + 2 * seq_id));
            int count = rom.at(sets + at);
            int bank_id = rom.at(sets + ((at + count - k) & 0xFFFF));
            if (bank(bank_id)) c.bank_id = bank_id;
            break;
        }
        case 0xC7: {
            int k = u8(st);
            long long at = rs16(st) & 0xFFFF;
            if (at < (long long)data.size()) data[at] = (uint8_t)((c.value + k) & 0xFF);
            break;
        }
        case 0xC8: case 0xC9: case 0xCC: {
            long long temp = sign8(u8(st));
            if (cmd == 0xC8) c.value = sign8((c.value - temp) & 0xFF);
            else if (cmd == 0xCC) c.value = temp;
            else c.value = sign8((c.value & temp) & 0xFF);
            break;
        }
        case 0xCA: c.mute_behavior = u8(st); break;
        case 0xCB: {
            long long at = (rs16(st) & 0xFFFF) + c.value;
            c.value = 0 <= at && at < (long long)data.size() ? sign8(data[at]) : 0;
            break;
        }
        case 0xD0: c.stereo_fx = u8(st) != 0; break;
        case 0xD1: c.alloc_policy = u8(st); break;
        case 0xD2: c.sustain = (long long)u8(st) << 8; break;
        case 0xE4:
            if (c.value != -1) {
                long long at = c.dyn_table + 2 * c.value;
                st.stack[st.depth & 3] = st.pc;
                st.depth++;
                st.pc = 0 <= at + 1 && at + 1 < (long long)data.size() ? (byte_at(at) << 8) + byte_at(at + 1) : 0;
            }
            break;
    }
}

void Engine::layer_script(Layer& layer) {
    bool same_sound = true;
    if (!layer.enabled) return;
    if (layer.delay > 1) {
        layer.delay--;
        if (!layer.stop_something && layer.delay <= layer.duration) {
            note_decay(&layer);
            layer.stop_something = true;
        }
        return;
    }
    if (!layer.continuous) note_decay(&layer);
    long long pm = layer.portamento.mode & 0x7F;
    if (pm == 1 || pm == 2) layer.portamento.mode = 0;
    Channel& c = *layer.channel;
    Script& st = layer;
    int cmd = 0;
    for (int k = 0; k < 10000; k++) {
        cmd = u8(st);
        if (cmd <= 0xC0) break;
        if (cmd == 0xFF) {
            if (st.depth == 0) {
                layer_disable(&layer);
                return;
            }
            st.depth--;
            st.pc = st.stack[st.depth & 3];
        } else if (cmd == 0xFC) {
            long long target = rs16(st) & 0xFFFF;
            st.stack[st.depth & 3] = st.pc;
            st.depth++;
            st.pc = target;
        } else if (cmd == 0xF8) {
            st.rem[st.depth & 3] = u8(st);
            st.stack[st.depth & 3] = st.pc;
            st.depth++;
        } else if (cmd == 0xF7) {
            long long j = (st.depth - 1) & 3;
            st.rem[j] = (st.rem[j] - 1) & 0xFF;
            if (st.rem[j] != 0) st.pc = st.stack[j];
            else st.depth--;
        } else if (cmd == 0xFB) {
            st.pc = rs16(st) & 0xFFFF;
        } else if (cmd == 0xC1 || cmd == 0xCA) {
            long long v = u8(st);
            if (cmd == 0xC1) layer.velocity_square = (double)(v * v);
            else layer.pan = v / 128.0;
        } else if (cmd == 0xC2 || cmd == 0xC9) {
            int v = u8(st);
            if (cmd == 0xC9) layer.note_duration = v;
            else layer.transposition = v;
        } else if (cmd == 0xC4 || cmd == 0xC5) {
            layer.continuous = cmd == 0xC4;
            note_decay(&layer);
        } else if (cmd == 0xC3) {
            layer.default_play_percentage = cu16(st);
        } else if (cmd == 0xC6) {
            int v = u8(st);
            if (v < 127) layer.instrument = get_instrument(c, v, layer).second;
        } else if (cmd == 0xC7) {
            layer.portamento.mode = u8(st);
            long long semi = (u8(st) + c.transposition + layer.transposition + transposition) & 0xFF;
            if (semi >= 0x80) semi = 0;
            layer.porta_target = semi;
            if (layer.portamento.mode & 0x80) layer.porta_time = u8(st);
            else layer.porta_time = cu16(st);
        } else if (cmd == 0xC8) {
            layer.portamento.mode = 0;
        } else if ((cmd & 0xF0) == 0xD0) {
            long long v = short_vel[cmd & 0xF];
            layer.velocity_square = (double)(v * v);
        } else if ((cmd & 0xF0) == 0xE0) {
            layer.note_duration = short_dur[cmd & 0xF];
        }
    }
    if (cmd == 0xC0) {
        layer.delay = cu16(st);
        layer.stop_something = true;
    } else {
        layer.stop_something = false;
        int kind = cmd & 0xC0;
        long long pct;
        if (c.large_notes) {
            long long vel;
            if (kind == 0x00) {
                pct = cu16(st);
                vel = u8(st);
                layer.note_duration = u8(st);
                layer.play_percentage = pct;
            } else if (kind == 0x40) {
                pct = cu16(st);
                vel = u8(st);
                layer.note_duration = 0;
                layer.play_percentage = pct;
            } else {
                pct = layer.play_percentage;
                vel = u8(st);
                layer.note_duration = u8(st);
            }
            layer.velocity_square = (double)(vel * vel);
        } else {
            if (kind == 0x00) {
                pct = cu16(st);
                layer.play_percentage = pct;
            } else if (kind == 0x40) {
                pct = layer.default_play_percentage;
            } else {
                pct = layer.play_percentage;
            }
        }
        long long semi = cmd - kind;
        pct &= 0xFFFF;
        layer.delay = pct;
        layer.duration = (layer.note_duration * pct) >> 8;
        if ((muted && (c.mute_behavior & 0x40)) || c.stop_something2 || !c.has_instrument) {
            layer.stop_something = true;
        } else if (c.inst_or_wave == 0) {
            semi = (semi + c.transposition + layer.transposition) & 0xFF;
            Bank* b = bank(c.bank_id);
            long long drums = b ? b->num_drums : 0;
            if (semi >= drums) {
                semi = drums;
                if (semi == 0) layer.stop_something = true;
                semi--;
            }
            if (!layer.stop_something) {
                const Drum* drum = semi >= 0 && semi < (long long)b->drums.size() ? b->drums[semi].get() : nullptr;
                if (!drum) {
                    layer.stop_something = true;
                } else {
                    layer.envelope = drum->envelope;
                    layer.release_rate = drum->release_rate;
                    layer.pan = drum->pan / 128.0;
                    layer.sound = &drum->sound;
                    layer.freq_scale = drum->sound.tuning;
                }
            }
        } else {
            semi = (semi + transposition + c.transposition + layer.transposition) & 0xFF;
            if (semi >= 0x80) {
                layer.stop_something = true;
            } else {
                const Instrument* inst = layer.instrument ? layer.instrument : (c.instrument_true ? nullptr : c.instrument);
                if (layer.portamento.mode != 0) {
                    long long used = layer.porta_target < semi ? semi : layer.porta_target;
                    double tuning;
                    if (inst) {
                        const TunedSample* sound = inst->sound(used);
                        same_sound = sound == layer.sound;
                        layer.sound = sound;
                        tuning = sound->tuning;
                    } else {
                        layer.sound = nullptr;
                        tuning = 1.0;
                    }
                    double f2 = NOTE_FREQUENCIES[semi] * tuning;
                    double f12 = NOTE_FREQUENCIES[layer.porta_target] * tuning;
                    long long mode = layer.portamento.mode & 0x7F;
                    double other, scale;
                    if (mode == 1 || mode == 3 || mode == 5) {
                        other = f2;
                        scale = f12;
                    } else if (mode == 2 || mode == 4) {
                        scale = f2;
                        other = f12;
                    } else {
                        other = f2;
                        scale = f12;
                    }
                    Portamento& p = layer.portamento;
                    p.extent = other / scale - 1.0;
                    if (p.mode & 0x80) {
                        double denom = (double)layer.delay * TEMPO_INTERNAL * (double)layer.porta_time;
                        p.speed = denom != 0.0 ? 32512.0 * tempo / denom : 0.0;
                    } else {
                        p.speed = layer.porta_time ? 127.0 / layer.porta_time : 0.0;
                    }
                    p.cur = 0.0;
                    layer.freq_scale = scale;
                    if (mode == 5) layer.porta_target = semi;
                } else if (inst) {
                    const TunedSample* sound = inst->sound(semi);
                    same_sound = sound == layer.sound;
                    layer.sound = sound;
                    layer.freq_scale = NOTE_FREQUENCIES[semi] * sound->tuning;
                } else {
                    layer.sound = nullptr;
                    layer.freq_scale = NOTE_FREQUENCIES[semi];
                }
            }
        }
    }
    if (layer.stop_something) {
        if (layer.note || layer.continuous) note_decay(&layer);
        return;
    }
    bool fresh = false;
    if (!layer.continuous) {
        fresh = true;
    } else if (!layer.note || layer.status == 0) {
        fresh = true;
    } else if (!same_sound) {
        note_decay(&layer);
        fresh = true;
    } else if (!layer.sound) {
        init_synthetic_wave(*layer.note, layer);
    }
    if (fresh) layer.note = alloc_note(layer);
    if (layer.note && layer.note->parent == &layer) vibrato_init(*layer.note);
}

void Engine::decay_release(Layer* layer, int target) {
    if (!layer || !layer->note) return;
    Note* note = layer->note;
    if (layer->channel && layer->channel->alloc_policy == 0) layer->note = nullptr;
    if (note->wanted == layer) note->wanted = nullptr;
    if (note->parent != layer) return;
    layer->status = 0;
    if (note->adsr.state != ST_DECAY) {
        note->attr_freq = layer->note_freq;
        note->attr_vel = layer->note_vel;
        note->attr_pan = layer->note_pan;
        if (layer->channel) note->attr_reverb = layer->channel->reverb;
        note->priority = PRIO_STOPPING;
        note->prev_parent = note->parent;
        note->parent = nullptr;
        if (target == ST_RELEASE) {
            note->adsr.fade_out = 0x8000 / UPDATES_PER_FRAME;
            note->adsr.action |= ACT_RELEASE;
        } else {
            note->adsr.action |= ACT_DECAY;
            int rate = layer->release_rate ? layer->release_rate : layer->channel->release_rate;
            note->adsr.fade_out = sign16(rate * 24);
            note->adsr.sustain = sign16(trunc_div(note->adsr.current * layer->channel->sustain, 0x10000));
        }
    }
    if (target == ST_DECAY) {
        list_remove(note);
        push_front(note->pool->decaying, note);
    }
}

void Engine::synthetic_wave(Note& note, Layer& layer) {
    long long orig = note.sample_count;
    double f = layer.freq_scale;
    int step;
    if (f < 1.0) {
        note.sample_count = 64;
        layer.freq_scale = f * 1.0465;
        step = 1;
    } else if (f < 2.0) {
        note.sample_count = 32;
        layer.freq_scale = f * 0.52325;
        step = 2;
    } else if (f < 4.0) {
        note.sample_count = 16;
        layer.freq_scale = f * 0.26263;
        step = 4;
    } else {
        note.sample_count = 8;
        layer.freq_scale = f * 0.13081;
        step = 8;
    }
    long long wave_id = layer.channel->inst_or_wave;
    if (note.sample_count == orig && wave_id == note.inst_or_wave && note.wave) return;
    note.inst_or_wave = wave_id & 0xFF;
    auto key = std::make_pair(wave_id, step);
    auto it = waves.find(key);
    if (it == waves.end()) {
        auto s = std::make_unique<Sample>();
        const int* w = WAVES[(wave_id - 0x80) & 3];
        for (int i = 0; i < 64; i += step) s->pcm.push_back((float)w[i] / 32768.0f);
        s->loop_start = 0;
        s->loop_end = (long long)s->pcm.size();
        s->loop_count = -1;
        s->codec = -1;
        it = waves.emplace(key, std::move(s)).first;
    }
    note.wave = it->second.get();
}

void Engine::note_init_for_layer(Note& note, Layer& layer) {
    Channel& c = *layer.channel;
    note.prev_parent = nullptr;
    note.parent = &layer;
    note.priority = c.priority;
    note.stereo_fx = c.stereo_fx;
    note.sound = layer.sound;
    layer.status = 3;
    layer.note = &note;
    if (!note.sound) synthetic_wave(note, layer);
    else note.wave = nullptr;
    note.tuned = note.sound;
    note.adsr.init(layer.release_rate == 0 ? c.envelope : layer.envelope);
    note.adsr.state = ST_INITIAL;
    note.vol_l = note.vol_r = 0;
    note.enabled = true;
    note.needs_init = true;
    note.finished = false;
}

Note* Engine::alloc_note(Layer& layer) {
    Channel& c = *layer.channel;
    long long policy = c.alloc_policy;
    if (policy & ALLOC_LAYER) {
        Note* n = layer.note;
        if (n && n->prev_parent == &layer) {
            release_and_take(*n, layer);
            list_remove(n);
            push_back(free->releasing, n);
            return n;
        }
    }
    using Fn = Note* (Engine::*)(NotePool&, Layer&);
    std::vector<std::pair<Fn, NotePool*>> order;
    Fn D = &Engine::from_disabled, Y = &Engine::from_decaying, A = &Engine::from_active;
    if (policy & ALLOC_CHANNEL) order = {{D, c.pool}, {Y, c.pool}, {A, c.pool}};
    else if (policy & ALLOC_SEQ)
        order = {{D, c.pool}, {D, player_pool}, {Y, c.pool}, {Y, player_pool}, {A, c.pool}, {A, player_pool}};
    else if (policy & ALLOC_GLOBAL) order = {{D, free}, {Y, free}, {A, free}};
    else
        order = {{D, c.pool}, {D, player_pool}, {D, free}, {Y, c.pool}, {Y, player_pool},
                 {Y, free}, {A, c.pool}, {A, player_pool}, {A, free}};
    for (auto& [fn, pool] : order) {
        Note* n = (this->*fn)(*pool, layer);
        if (n) return n;
    }
    layer.status = 0;
    return nullptr;
}

void Engine::vibrato_init(Note& note) {
    note.vib_scale = 1.0;
    note.porta_scale = 1.0;
    Layer& layer = *note.parent;
    Channel& c = *layer.channel;
    if (c.vib_extent_start == 0 && c.vib_extent_target == 0 && layer.portamento.mode == 0) {
        note.vib_active = false;
        return;
    }
    note.vib_active = true;
    note.vib_time = 0;
    note.vib_channel = &c;
    note.vib_extent_timer = c.vib_extent_delay;
    note.vib_extent = note.vib_extent_timer == 0 ? c.vib_extent_target : c.vib_extent_start;
    note.vib_rate_timer = c.vib_rate_delay;
    note.vib_rate = note.vib_rate_timer == 0 ? c.vib_rate_target : c.vib_rate_start;
    note.vib_delay = c.vib_delay;
    note.porta = layer.portamento;
}

void Engine::vibrato_update(Note& note) {
    if (!note.vib_active) return;
    Portamento& p = note.porta;
    if (p.mode == 0) {
        note.porta_scale = 1.0;
    } else {
        p.cur += p.speed;
        long long v = p.cur > 0 ? (long long)p.cur : 0;
        if (v >= 127) v = 127;
        note.porta_scale = 1.0 + p.extent * (PITCH_BEND[v + 127] - 1.0);
    }
    if (note.parent) note.vib_scale = vibrato_scale(note);
}

double Engine::vibrato_scale(Note& note) {
    if (note.vib_delay) {
        note.vib_delay--;
        return 1.0;
    }
    Channel& c = *note.vib_channel;
    if (note.vib_extent_timer) {
        if (note.vib_extent_timer == 1) note.vib_extent = c.vib_extent_target;
        else note.vib_extent = (note.vib_extent + trunc_div(c.vib_extent_target - note.vib_extent, note.vib_extent_timer)) & 0xFFFF;
        note.vib_extent_timer--;
    } else if (c.vib_extent_target != note.vib_extent) {
        note.vib_extent_timer = c.vib_extent_delay;
        if (note.vib_extent_timer == 0) note.vib_extent = c.vib_extent_target;
    }
    if (note.vib_rate_timer) {
        if (note.vib_rate_timer == 1) note.vib_rate = c.vib_rate_target;
        else note.vib_rate = (note.vib_rate + trunc_div(c.vib_rate_target - note.vib_rate, note.vib_rate_timer)) & 0xFFFF;
        note.vib_rate_timer--;
    } else if (c.vib_rate_target != note.vib_rate) {
        note.vib_rate_timer = c.vib_rate_delay;
        if (note.vib_rate_timer == 0) note.vib_rate = c.vib_rate_target;
    }
    if (note.vib_extent == 0) return 1.0;
    note.vib_time = (note.vib_time + note.vib_rate) & 0xFFFFFFFFLL;
    int index = (int)((note.vib_time >> 10) & 0x3F);
    int part = index & 0x30;
    long long change;
    if (part == 0x10) change = VIBRATO_CURVE[31 - index];
    else if (part == 0x00) change = VIBRATO_CURVE[index];
    else if (part == 0x20) change = -VIBRATO_CURVE[index - 0x20];
    else change = -VIBRATO_CURVE[63 - index];
    change = sign8(change & 0xFF);
    double extent = note.vib_extent / 4096.0;
    return 1.0 + extent * (PITCH_BEND[change + 127] - 1.0);
}

void Engine::process_notes() {
    for (Note* np : notes) {
        Note& note = *np;
        if (note.priority == PRIO_DISABLED) continue;
        if (note.priority == PRIO_STOPPING || note.finished) {
            if (note.adsr_vol == 0 || note.finished) {
                if (note.wanted) {
                    Layer* wanted = note.wanted;
                    note_disable(note);
                    if (wanted->channel) {
                        note_init_for_layer(note, *wanted);
                        vibrato_init(note);
                        list_remove(&note);
                        push_back(note.pool->active, &note);
                        note.wanted = nullptr;
                    } else {
                        note_disable(note);
                        list_remove(&note);
                        push_back(note.pool->disabled, &note);
                        note.wanted = nullptr;
                        continue;
                    }
                } else {
                    note_disable(note);
                    list_remove(&note);
                    push_back(note.pool->disabled, &note);
                    continue;
                }
            }
        } else if (note.adsr.state == ST_DISABLED) {
            note_disable(note);
            list_remove(&note);
            push_back(note.pool->disabled, &note);
            continue;
        }
        long long vol;
        if (note.adsr.update(vol)) note.adsr_vol = vol;
        vibrato_update(note);
        double freq, vel, pan;
        long long reverb;
        if (note.priority == PRIO_STOPPING) {
            freq = note.attr_freq;
            vel = note.attr_vel;
            pan = note.attr_pan;
            reverb = note.attr_reverb;
        } else {
            Layer* layer = note.parent;
            if (!layer) continue;
            freq = layer->note_freq;
            vel = layer->note_vel;
            pan = layer->note_pan;
            reverb = layer->channel->reverb;
        }
        double scale = note.adsr_vol * 4.3498e-5;
        freq *= note.vib_scale * note.porta_scale;
        freq *= 32000.0 / AI_FREQUENCY;
        freq = std::min(freq, 3.99992);
        vel = vel * scale * scale;
        vel_pan_reverb(note, freq, vel, pan, reverb);
    }
}

void Engine::vel_pan_reverb(Note& note, double freq, double vel, double pan, long long reverb) {
    note.freq = freq;
    long long index = (long long)(pan * 127.5) & 127;
    bool strong_left = false, strong_right = false;
    double left, right;
    if (note.stereo_fx) {
        left = STEREO_PAN[index];
        right = STEREO_PAN[127 - index];
        strong_left = index < 0x20;
        strong_right = index > 0x60;
    } else {
        left = DEFAULT_PAN[index];
        right = DEFAULT_PAN[127 - index];
    }
    vel = std::max(vel, 0.0);
    long long vl = ((long long)(vel * left) & 0xFFFF) & ~0x80FFLL;
    long long vr = ((long long)(vel * right) & 0xFFFF) & ~0x80FFLL;
    if (!vl) vl = 1;
    if (!vr) vr = 1;
    note.vol_l = strong_right ? -2 * vl : 2 * vl;
    note.vol_r = strong_left ? -2 * vr : 2 * vr;
    note.reverb_vol = reverb & 0xFF;
}

void Engine::process_sound() {
    if (fade_frames) {
        fade_volume = std::min(1.0, std::max(0.0, fade_volume + fade_velocity));
        fade_frames--;
        if (fade_frames == 0) {
            if (state == 1) {
                player_disable();
                return;
            }
            if (state == 2 || state == 3) state = 0;
        }
    }
    for (Channel* c : slots) {
        if (c != NONE && c->enabled) {
            double v = c->volume * c->volume_scale * fade_volume;
            if (muted && (c->mute_behavior & 0x20)) v *= mute_scale;
            double pan_from = c->pan * c->pan_weight;
            double weight = 1.0 - c->pan_weight;
            for (Layer* layer : c->layers) {
                if (layer && layer->enabled && layer->note) {
                    layer->note_freq = layer->freq_scale * c->freq_scale;
                    layer->note_vel = layer->velocity_square * v;
                    layer->note_pan = layer->pan * weight + pan_from;
                }
            }
        }
    }
}

// ------------------------------------------------------------------ the set and its renderer

class Sm64Set;

class Sm64Renderer : public MixRenderer {
public:
    Sm64Renderer(Sm64Set& set, const Sm64Song& song, const Options& options);

protected:
    void update() override { engine_->update(); }
    void for_each_note(const std::function<void(MixNote&)>& fn) override {
        for (Note* n : engine_->notes) fn(*n);
    }
    long long loop_count() override { return engine_->loops; }
    int note_part(MixNote& n) override {
        // a note dying away has left its layer (prev_parent): it still belongs to that channel
        Note& note = static_cast<Note&>(n);
        Layer* layer = note.parent ? note.parent : note.prev_parent;
        if (!layer || !layer->channel) return -1;
        auto& list = engine_->channels;
        auto it = std::find(list.begin(), list.end(), layer->channel);
        return it == list.end() ? -1 : (int)(it - list.begin());
    }
    bool finished() override { return engine_->finished; }

private:
    std::unique_ptr<Engine> engine_;
};

std::string ascii_replace(const u8* p, size_t n) {
    std::string s;
    for (size_t i = 0; i < n; i++) s += p[i] < 0x80 ? std::string(1, (char)p[i]) : std::string("\xEF\xBF\xBD");
    return s;
}

class Sm64Set : public SoundSet {
public:
    Bytes rom;
    std::unique_ptr<Sm64Audio> audio;
    std::string game_code;
    bool us = false;
    bool mario = true;   // Super Mario 64 itself (names, sound effects); else a game with the same sound engine
    std::vector<std::string> names;   // the other games' sequence names, when known

    Sm64Set(const std::string& p, Bytes r) : rom(std::move(r)) {
        path = p;
        kind = "n64";
        title = trim(ascii_replace(rom.data() + 0x20, 0x14));
        game_code = ascii_replace(rom.data() + 0x3B, 4);
        audio = std::make_unique<Sm64Audio>(rom);
        us = game_code.size() >= 4 && game_code[3] == 'E';
        mario = upper(title) == "SUPER MARIO 64";
        if (!mario) {
            const Json& known = resource_json("n64_names.json")["sm64_engine_games"][upper(title)];
            for (auto& e : known.items()) names.push_back(e.str(""));
        }
        int count = 0;
        for (size_t index = 0; index < audio->seq_rows.size(); index++) {
            if (!audio->seq_rows[index].second || audio->seq_banks[index].empty()) continue;
            std::string name = mario && index < NUM_SEQUENCES ? fmt("%02zX ", index) + SEQUENCES[index][1]
                               : !mario && index < names.size() && !names[index].empty() ? fmt("%02zX ", index) + names[index]
                               : index == 0 ? "00 Sound effects" : fmt("sequence_%02zX", index);
            auto s = std::make_unique<Sm64Song>();
            s->number = (int)index;
            s->index = (int)index;
            s->name = name;
            s->kind = index == 0 ? "program" : "song";
            s->is_music = s->kind == "song";
            auto [off, size] = audio->seq_rows[index];
            s->size = size;
            s->address = audio->seq + off;
            const auto& banks = audio->seq_banks[index];
            s->bank = banks.empty() ? "-" : std::to_string(banks.back());
            s->tracks = count_channels(audio->sequence(index));
            s->loops = s->is_music;
            count += s->kind == "song";
            put(std::move(s));
        }
        int effects = mario ? add_effects() : 0;
        std::string version = us ? "" : " (made for the US version; this cartridge is another)";
        if (!mario)
            log.push_back(fmt("%s - %d sequences (and the sound-effect program), %zu instrument banks - Super Mario 64's sound "
                              "engine (decompiled by n64decomp), which this game uses too%s",
                              title.c_str(), count, audio->ctl_rows.size(),
                              names.empty() ? "" : "; names from the n64decomp/mk64 decompilation"));
        else log.push_back(fmt("Super Mario 64 - %d sequences (and the sound-effect program) and %d sound effects, %zu instrument banks - the "
                          "game's own sound engine (decompiled by n64decomp)",
                          count, effects, audio->ctl_rows.size()) +
                      version);
    }

    void put(std::unique_ptr<Sm64Song> s) {
        auto it = by_name.find(s->name);
        if (it != by_name.end()) {
            for (auto& slot : songs)
                if (slot.get() == it->second) {
                    Song* raw = s.get();
                    slot = std::move(s);
                    it->second = raw;
                    return;
                }
        }
        add(std::move(s));
    }

    int add_effects() {
        const Sm64Song* program = nullptr;
        for (auto& s : songs)
            if (static_cast<Sm64Song&>(*s).index == 0) {
                program = static_cast<Sm64Song*>(s.get());
                break;
            }
        if (!program || !us) return 0;
        const Json& table = resource_json("n64_names.json")["sm64_sfx"];
        size_t k = 0;
        for (auto& e : table.items()) {
            int b = (int)e[0].integer(), number = (int)e[1].integer();
            auto s = std::make_unique<Sm64Song>(*program);
            s->name = std::string(BANK_NAMES[b]) + fmt(" %02X ", number) + e[2].str("");
            s->kind = "sfx";
            s->is_music = false;
            s->number = 0x10000 + (int)k;
            s->tracks = 1;
            s->has_sfx = true;
            s->sfx_bank = b;
            s->sfx_number = number;
            s->sfx_bank_name = BANK_NAMES[b];
            put(std::move(s));
            k++;
        }
        return (int)table.size();
    }

    std::string player_name(const Song& song) override {
        return static_cast<const Sm64Song&>(song).kind == "song" ? "Music" : "Sound program";
    }

    Lines describe(const Song& song) override {
        auto& s = static_cast<const Sm64Song&>(song);
        if (s.kind == "sfx")
            return {s.name, "",
                    fmt("Sound effect 0x%02X of the ", s.sfx_number) + s.sfx_bank_name +
                        fmt(" bank (bank %d), played by sequence 0 on its channel %d: the game writes the number to that channel's port 4 "
                            "and 1 to its port 0.",
                            s.sfx_bank, s.sfx_bank),
                    "", "Names from the n64decomp/sm64 decompilation's include/sounds.h."};
        auto [off, size] = audio->seq_rows[s.index];
        const auto& banks = audio->seq_banks[s.index];
        std::string ident = mario && (size_t)s.index < NUM_SEQUENCES ? SEQUENCES[s.index][0] : fmt("%02X", s.index);
        std::string list;
        for (size_t i = 0; i < banks.size(); i++) list += (i ? ", " : "") + fmt("0x%02X", banks[i]);
        Lines lines{s.name, "",
                    "SEQ_" + ident + fmt(" (sequence 0x%02X): ", s.index) + thousands(size) +
                        fmt(" bytes at ROM 0x%llX", (unsigned long long)(audio->seq + off)),
                    "Instrument banks it loads: " + list + (banks.empty() ? "" : fmt("; it plays with bank 0x%02X", banks.back()))};
        if (!banks.empty()) {
            Bank* b = audio->bank(banks.back());
            if (b) lines.push_back(fmt("Bank 0x%02X: %lld instruments, %lld drums", banks.back(), b->num_instruments, b->num_drums));
        }
        if (mario && (size_t)s.index < NUM_VOLUMES) lines.push_back(fmt("The game starts it at volume %d of 127.", DEFAULT_VOLUMES[s.index]));
        if (s.kind != "song")
            lines.push_back("This sequence is the program the game steers to play its sound effects; left alone it plays nothing.");
        lines.push_back("");
        lines.push_back(fmt("Banks at ROM 0x%llX, samples at 0x%llX, sequences at 0x%llX, the banks each sequence loads at 0x%llX. Played "
                            "by a port of Super Mario 64's sound engine (n64decomp/sm64 decompilation, US version)%s.",
                            audio->ctl, audio->tbl, audio->seq, audio->bank_sets,
                            mario ? "" : ", which this game's sound data is made for too"));
        return lines;
    }

    std::vector<std::string> parts(const Song& s) override { return s.is_music ? numbered_parts("Channel", 16) : std::vector<std::string>{}; }
    bool can_tempo(const Song& s) override { return s.is_music; }
    std::unique_ptr<Renderer> render(const Song& song, const Options& options) override {
        return std::make_unique<Sm64Renderer>(*this, static_cast<const Sm64Song&>(song), options);
    }
};

Sm64Renderer::Sm64Renderer(Sm64Set& set, const Sm64Song& song, const Options& options)
    : MixRenderer(options, UPDATES_PER_SECOND, UPDATES_PER_BLOCK) {
    engine_ = std::make_unique<Engine>(song, *set.audio);
    effect = song.has_sfx;
    if (effect) {
        for (int i = 0; i < 40; i++) engine_->update();
        Channel* c = engine_->slots[song.sfx_bank];
        c->io[4] = song.sfx_number;
        c->io[0] = 1;
    }
    double scale = (double)rate / RATE;
    if (set.mario) {
        reverbs.emplace_back((size_t)(REVERB_WINDOW * scale), REVERB_GAIN / 32768.0, 1.0);
    } else {
        // Mario Kart 64's later engine (n64decomp/mk64, audio_session_presets.c): a 0x28 x 64-sample
        // window at its 26800 Hz, gain 0x4FFF
        reverbs.emplace_back((size_t)(0x28 * 64 * (double)rate / 26800), 0x4FFF / 32768.0, 1.0);
    }
}

}  // namespace

bool is_sm64(const Bytes& rom) {
    if (rom.size() < 0x34) return false;
    return upper(trim(ascii_replace(rom.data() + 0x20, 0x14))) == "SUPER MARIO 64";
}

// Another game with Super Mario 64's sound engine and data layout (Mario Kart 64 and its hacks):
// its three sound files are there, one after another.
bool has_sm64_sound(const Bytes& rom) {
    try {
        Sm64Audio audio(rom);
        return audio.seq_rows.size() >= 2;
    } catch (const std::exception&) {
        return false;
    }
}

std::unique_ptr<SoundSet> open_sm64(const std::string& path, Bytes rom) { return std::make_unique<Sm64Set>(path, std::move(rom)); }

}  // namespace n64
