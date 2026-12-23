// The NintendoWare sound library (wii.py's engine part); see nw4r.h.
#include "nw4r.h"

#include <algorithm>
#include <cmath>

#include "adpcm.h"
#include "nw4r_tables.h"

namespace nw4r {

namespace {

const double VOLUME_MIN_DB = -90.4, VOLUME_MAX_DB = 6.0;
const int SIN[33] = {0,  6,  12, 19, 25, 31, 37, 43, 49,  54,  60,  65,  71,  76,  81,  85, 90,
                     94, 98, 102, 106, 109, 112, 115, 117, 120, 122, 123, 125, 126, 126, 127, 127};

long long s16v(long long v) {
    v &= 0xFFFF;
    return v & 0x8000 ? v - 0x10000 : v;
}

double floormod(double a, double b) {
    double m = std::fmod(a, b);
    if (m != 0 && ((b < 0) != (m < 0))) m += b;
    return m;
}

struct OutOfData {};

}  // namespace

std::vector<s16> decode_dsp_adpcm(const u8* data, size_t avail, long long samples, const int16_t coefs[16], int yn1, int yn2) {
    if (samples <= 0) return {};
    size_t need = (size_t)((samples + 13) / 14) * 8;
    std::vector<u8> buf(need, 0);
    memcpy(buf.data(), data, std::min(need, avail));
    std::vector<s16> out((size_t)samples);
    dsp_adpcm_decode(buf.data(), (uint32_t)samples, out.data(), coefs, yn1, yn2);
    return out;
}

double volume_ratio(double db) {
    db = std::min(VOLUME_MAX_DB, std::max(VOLUME_MIN_DB, db));
    return DECIBEL[904 + (int)(10 * db)];
}

double pitch_ratio(long long pitch) {
    int octave = 0;
    while (pitch < 0) {
        octave--;
        pitch += 12 * 256;
    }
    while (pitch >= 12 * 256) {
        octave++;
        pitch -= 12 * 256;
    }
    double ratio = std::pow(2.0, octave);
    long long note = pitch / 256, micro = pitch % 256;
    if (note) ratio *= NOTE[note];
    if (micro) ratio *= PITCH[micro];
    return ratio;
}

double pan_ratio(double pan, int curve) {
    static const double* tables[3] = {PAN_SQRT, PAN_SINCOS, PAN_LINEAR};
    if (curve < 0 || curve >= 9) curve = 0;
    const double* table = tables[curve / 3];
    bool center_zero = curve % 3 >= 1, zero_clamp = curve % 3 == 2;
    pan = (std::min(1.0, std::max(-1.0, pan)) + 1.0) / 2.0;
    double ratio = table[(int)(pan * 256 + 0.5)];
    if (center_zero) ratio /= table[128];
    return std::min(zero_clamp ? 1.0 : 2.0, std::max(0.0, ratio));
}

// ------------------------------------------------------------------ envelope and LFO

EnvGenerator::EnvGenerator() {
    set_attack(127);
    set_decay(127);
    sustain = 127;
    set_release(127);
    hold = 0.0;
    reset();
}

void EnvGenerator::reset() {
    value = VOLUME_MIN_DB * 10.0;
    status = ENV_ATTACK;
    held = 0.0;
}

void EnvGenerator::set_hold(int h) {
    hold = h ? std::pow(std::min(127, h) + 1, 2) / 4.0 : 0.0;
}

void EnvGenerator::set_attack(int a) { attack = ATTACK[std::min(127, a)]; }

double EnvGenerator::calc_release(int r) {
    r = std::min(127, r);
    if (r == 127) return 65535.0;
    if (r == 126) return 24.0;
    if (r < 50) return (r * 2 + 1) / 128.0 / 5.0;
    return 60.0 / (126 - r) / 5.0;
}

double EnvGenerator::get() const {
    if (status == ENV_ATTACK && attack == 0.0) return 0.0;
    return value / 10.0;
}

void EnvGenerator::update(double msec) {
    if (status == ENV_ATTACK) {
        while (msec > 0) {
            value *= attack;
            msec -= 1;
            if (value > -(1.0 / 32.0)) {
                value = 0.0;
                status = hold ? ENV_HOLD : ENV_DECAY;
            }
        }
        if (status == ENV_ATTACK) return;
    }
    if (status == ENV_HOLD) {
        held += msec;
        if (held < hold) return;
        status = ENV_DECAY;
    }
    if (status == ENV_DECAY) {
        double level = DECIBEL_SQUARE[std::min(127, sustain)];
        value -= decay * msec;
        if (value <= level) {
            value = level;
            status = ENV_SUSTAIN;
        }
    } else if (status == ENV_RELEASE) {
        value -= release * msec;
    }
}

void Lfo::update(double msec) {
    if (delay_counter < delay) {
        if (delay_counter + msec <= delay) {
            delay_counter += msec;
            return;
        }
        msec -= delay - delay_counter;
        delay_counter = (double)delay;
    }
    counter += speed * msec / 1000.0;
    counter -= (double)(long long)counter;
}

double Lfo::get() const {
    if (depth == 0.0 || delay_counter < delay) return 0.0;
    int idx = (int)(4 * (32 * counter));
    int v;
    if (idx < 32) v = SIN[idx];
    else if (idx < 64) v = SIN[32 - (idx - 32)];
    else if (idx < 96) v = -SIN[idx - 64];
    else v = -SIN[32 - (idx - 96)];
    return v / 127.0 * depth * (double)range;
}

// ------------------------------------------------------------------ channels

Channel::Channel(WaveRef w, int priority_, SeqTrack* track_, int pan_mode, int pan_curve_)
    : wave(std::move(w)), priority(priority_), track(track_), pan_curve(pan_curve_) {
    part = track ? track->no : -1;
    size_t n = wave->channels.size();
    for (size_t c = 0; c < n; c++) {
        double pan = n == 2 ? (c == 0 ? -1.0 : 1.0) : 0.0;
        voices.push_back(std::make_shared<AxVoice>(wave, (int)c, pan_mode == 0 ? pan : 0.0));
    }
    balance = pan_mode == 1 && n > 1;
}

void Channel::release() {
    if (env.status != ENV_RELEASE) {
        if (!release_fix) priority = 1;
        env.status = ENV_RELEASE;
    }
}

void Channel::stop() {
    active = false;
    if (track) {
        track->remove(this);
        track = nullptr;
    }
}

double Channel::sweep_value() const {
    if (sweep_pitch == 0.0 || sweep_counter >= sweep_length) return 0.0;
    return sweep_pitch * ((double)sweep_length - sweep_counter) / (double)sweep_length;
}

void Channel::update(int out_rate, double msec) {
    if (!active) return;
    double l = lfo.get();
    double volume = init_volume * user_volume;
    double ve_init = volume_ratio(env.get());
    if (lfo_target == LFO_VOLUME) ve_init *= volume_ratio(VOLUME_MAX_DB * l);
    if (env.status == ENV_RELEASE) {
        if ((track ? ve_init : volume * ve_init) == 0.0) {
            stop();
            return;
        }
    }
    double cent = (double)(key - original_key) + sweep_value() + user_pitch;
    if (lfo_target == LFO_PITCH) cent += l;
    double pitch = pitch_ratio((long long)(256 * cent)) * tune * user_pitch_ratio;
    double pan = init_pan + user_pan + (lfo_target == LFO_PAN ? l : 0.0);
    if (auto_sweep) update_sweep(msec);
    lfo.update(msec);
    env.update(msec);
    double ve_target = volume_ratio(env.get());
    if (lfo_target == LFO_VOLUME) ve_target *= volume_ratio(VOLUME_MAX_DB * lfo.get());
    for (size_t i = 0; i < voices.size(); i++) {
        AxVoice& v = *voices[i];
        v.step = pitch * (double)wave->rate / out_rate;
        double left, right;
        if (balance) {
            left = i == 0 ? pan_ratio(pan, pan_curve) : 0.0;
            right = i == 1 ? pan_ratio(-pan, pan_curve) : 0.0;
        } else {
            double p = pan + v.voice_pan;
            left = pan_ratio(p, pan_curve);
            right = pan_ratio(-p, pan_curve);
        }
        double g = volume * main_send;
        v.pending = true;
        v.p_gi = g * ve_init;
        v.p_gt = g * ve_target;
        v.p_left = left;
        v.p_right = right;
    }
}

// ------------------------------------------------------------------ the sequencer

SeqTrack::SeqTrack(SeqPlayer* p, int n) : player(p), no(n) {
    for (auto& v : variables) v = -1;
    init();
}

void SeqTrack::init() {
    base = 0;
    pos = 0;
    has_pos = false;
    prg = 0;
    priority = 64;
    wait = 0;
    mute = note_finish_wait = porta = damper = false;
    volume = volume2 = 127;
    pan = 0;
    init_pan = 0;
    pitch_bend = 0;
    attack = decay = sustain = release = 0xFF;
    main_send = 127;
    bend_range = 2;
    porta_key = 60;
    porta_time = 0;
    sweep_pitch = 0.0;
    transpose = 0;
    lfo_depth = 0.0;
    lfo_range = 1;
    lfo_speed = 6.25;
    lfo_delay = 0;
    lfo_target = LFO_PITCH;
    note_wait = true;
    tie = false;
    cmp = true;
    stack.clear();
    moves.clear();
}

void SeqTrack::open(size_t base_, size_t offset) {
    close();
    init();
    base = base_;
    pos = base_ + offset;
    has_pos = true;
    opened = true;
}

void SeqTrack::close() {
    release_all(-1);
    free_all();
    opened = false;
}

void SeqTrack::remove(Channel* c) {
    auto it = std::find(channels.begin(), channels.end(), c);
    if (it != channels.end()) channels.erase(it);
}

void SeqTrack::release_all(int rel) {
    update_channel_param();
    for (Channel* c : channels)
        if (c->active) {
            if (rel >= 0) c->env.set_release(rel);
            c->release();
        }
}

void SeqTrack::free_all() {
    for (Channel* c : channels) c->track = nullptr;
    channels.clear();
}

void SeqTrack::update_channel_length() {
    if (!opened) return;
    std::vector<Channel*> list = channels;
    for (Channel* c : list) {
        if (c->length > 0) c->length--;
        if (c->length == 0 && c->env.status != ENV_RELEASE && !damper) c->release();
        if (!c->auto_sweep) c->update_sweep(1);
    }
}

void SeqTrack::update_channel_param() {
    if (!opened || channels.empty()) return;
    SeqPlayer& ply = *player;
    double vol = std::pow(volume / 127.0, 2) * std::pow(volume2 / 127.0, 2) * std::pow(ply.volume / 127.0, 2) * ply.ext_volume;
    double pitch = (pitch_bend / 128.0) * bend_range;
    double p = std::min(1.0, std::max(-1.0, pan / 63.0));
    double send = std::min(1.0, std::max(0.0, main_send / 127.0));
    for (Channel* c : channels) {
        c->user_volume = vol;
        c->user_pitch = pitch;
        c->user_pan = p;
        c->main_send = send;
        c->lfo.depth = lfo_depth;
        c->lfo.range = lfo_range;
        c->lfo.speed = lfo_speed;
        c->lfo.delay = lfo_delay;
        c->lfo_target = lfo_target;
    }
}

int SeqTrack::r8() {
    if (pos >= player->data.size()) throw OutOfData();
    return player->data[pos++];
}
int SeqTrack::r16() {
    int hi = r8();
    return hi << 8 | r8();
}
int SeqTrack::r24() {
    int a = r8(), b = r8();
    return a << 16 | b << 8 | r8();
}
long long SeqTrack::rvar() {
    long long v = 0;
    for (;;) {
        int b = r8();
        v = (v << 7) | (b & 0x7F);
        if (!(b & 0x80)) return v;
    }
}

enum { ARG_U8, ARG_S16, ARG_VMIDI };
enum { PRE_NONE, PRE_RANDOM, PRE_VARIABLE };

long long SeqTrack::arg(int kind, int prefix) {
    if (prefix == PRE_RANDOM) {
        long long lo = s16v(r16()), hi = s16v(r16());
        return lo + ((player->random() * (hi - lo + 1)) >> 16);
    }
    if (prefix == PRE_VARIABLE) {
        long long* p = player->variable(*this, r8());
        return p ? *p : 0;
    }
    if (kind == ARG_U8) return r8();
    if (kind == ARG_S16) return r16();
    return rvar();
}

int SeqTrack::parse_next_tick() {
    if (!opened) return 0;
    if (!moves.empty()) update_moves();
    if (note_finish_wait) {
        if (!channels.empty()) return 1;
        note_finish_wait = false;
    }
    if (wait > 0) {
        wait--;
        if (wait > 0) return 1;
    }
    if (has_pos) {
        int guard = 0;
        while (wait == 0 && !note_finish_wait) {
            if (++guard > 20000 || pos >= player->data.size()) return -1;
            bool finish;
            try {
                finish = parse();
            } catch (const OutOfData&) {
                throw Error("a sequence ends in the middle of a command");
            }
            if (finish) return -1;
        }
    }
    return 1;
}

namespace {
// Commands whose value the time prefixes can move: (attribute key, on the player?, offset).
struct Movable {
    int cmd, attr;
    bool player;
    int offset;
};
const Movable MOVABLE[6] = {{0xC1, 0, false, 0}, {0xD5, 1, false, 0}, {0xC2, 0, true, 0},
                            {0xC0, 2, false, 64}, {0xC4, 3, false, 0}, {0xDB, 4, false, 0}};
const Movable* movable(int cmd) {
    for (auto& m : MOVABLE)
        if (m.cmd == cmd) return &m;
    return nullptr;
}
}  // namespace

bool SeqTrack::parse() {
    int cmd = r8();
    bool execute = true;
    if (cmd == 0xA2) {
        cmd = r8();
        execute = cmp;
    }
    int timed = 0;
    if (cmd == 0xA3 || cmd == 0xA4 || cmd == 0xA5) {
        timed = cmd;
        cmd = r8();
    }
    int prefix = PRE_NONE;
    if (cmd == 0xA0) {
        cmd = r8();
        prefix = PRE_RANDOM;
    }
    if (cmd == 0xA1) {
        cmd = r8();
        prefix = PRE_VARIABLE;
    }
    if (!(cmd & 0x80)) {
        int velocity = r8();
        long long length = arg(ARG_VMIDI, prefix);
        time_arg(timed);
        long long key = cmd + transpose;
        if (!execute) return false;
        key = std::min(127LL, std::max(0LL, key));
        if (!mute) note_on((int)key, velocity, length > 0 ? length : -1);
        if (note_wait) {
            wait = length;
            if (length == 0) note_finish_wait = true;
        }
        return false;
    }
    int group = cmd & 0xF0;
    if (group == 0x80) {
        if (cmd == 0x80) {
            long long t = arg(ARG_VMIDI, prefix);
            if (execute) wait = t;
        } else if (cmd == 0x81) {
            long long a = arg(ARG_VMIDI, prefix);
            if (execute && a <= 0xFFFF) prg = a;
        } else if (cmd == 0x88) {
            int n = r8();
            size_t offset = r24();
            if (execute) {
                SeqTrack* trk = n < 16 ? player->tracks[n].get() : nullptr;
                if (trk && trk != this) trk->open(base, offset);
            }
        } else if (cmd == 0x89) {
            size_t offset = r24();
            if (execute) {
                if ((long long)(base + offset) <= (long long)pos - 4) loops++;
                pos = base + offset;
            }
        } else if (cmd == 0x8A) {
            size_t offset = r24();
            if (execute && stack.size() < 3) {
                stack.push_back({true, pos, 0});
                pos = base + offset;
            }
        }
    } else if (group == 0xB0 || group == 0xC0 || group == 0xD0) {
        long long a = arg(ARG_U8, prefix) & 0xFF;
        long long ticks = time_arg(timed);
        if (execute) {
            if (cmd == 0xC3 || cmd == 0xC4) a = a & 0x80 ? a - 256 : a;
            if (ticks && movable(cmd)) start_move(cmd, a, ticks);
            else command(cmd, a);
        }
    } else if (group == 0x90) {
    } else if (group == 0xE0) {
        long long a = s16v(arg(ARG_S16, prefix));
        time_arg(timed);
        if (execute) command(cmd, a);
    } else if (group == 0xF0) {
        if (cmd == 0xFE) {
            r16();
        } else if (cmd == 0xFF) {
            return true;
        } else if (cmd == 0xF0) {
            int ex = r8();
            if ((ex & 0xF0) == 0xE0) {
                arg(ARG_S16, prefix);
            } else if ((ex & 0xF0) == 0x80 || (ex & 0xF0) == 0x90) {
                int var = r8();
                long long value = s16v(arg(ARG_S16, prefix));
                if (execute) ex_command(ex, var, value);
            }
        } else if (execute) {
            command(cmd, 0);
        }
    }
    return false;
}

long long SeqTrack::time_arg(int timed) {
    if (timed == 0xA3) return r16();
    if (timed == 0xA4) {
        long long lo = r16(), hi = r16();
        return lo + ((player->random() * (hi - lo + 1)) >> 16);
    }
    if (timed == 0xA5) {
        long long* p = player->variable(*this, r8());
        return p ? std::max(0LL, *p) : 0;
    }
    return 0;
}

void SeqTrack::start_move(int cmd, long long target, long long ticks) {
    const Movable* m = movable(cmd);
    double* holder;
    if (m->player) holder = &player->volume;
    else if (m->attr == 0) holder = &volume;
    else if (m->attr == 1) holder = &volume2;
    else if (m->attr == 2) holder = &pan;
    else if (m->attr == 3) holder = &pitch_bend;
    else holder = &main_send;
    Move mv{m->attr, holder, *holder, (double)(target - m->offset), ticks, 0};
    for (auto& existing : moves)
        if (existing.attr == m->attr) {
            existing = mv;
            return;
        }
    moves.push_back(mv);
}

void SeqTrack::update_moves() {
    for (size_t i = 0; i < moves.size();) {
        Move& m = moves[i];
        m.done++;
        *m.holder = m.start + (m.target - m.start) * (double)m.done / (double)m.ticks;
        if (m.done >= m.ticks) moves.erase(moves.begin() + i);
        else i++;
    }
}

void SeqTrack::command(int cmd, long long a) {
    SeqPlayer& ply = *player;
    if (const Movable* m = movable(cmd)) {
        for (size_t i = 0; i < moves.size(); i++)
            if (moves[i].attr == m->attr) {
                moves.erase(moves.begin() + i);
                break;
            }
    }
    switch (cmd) {
        case 0xE1: ply.tempo = a; break;
        case 0xB0: ply.timebase = a; break;
        case 0xDD:
            if (a == 0) mute = false;
            else if (a == 1) {
                stop_all();
                mute = true;
            } else if (a == 2) {
                release_all(-1);
                free_all();
                mute = true;
            } else {
                mute = true;
            }
            break;
        case 0xC1: volume = (double)a; break;
        case 0xD5: volume2 = (double)a; break;
        case 0xC2: ply.volume = (double)a; break;
        case 0xC3: transpose = a; break;
        case 0xC4: pitch_bend = (double)a; break;
        case 0xC5: bend_range = (int)a; break;
        case 0xC0: pan = (double)(a - 64); break;
        case 0xDC: init_pan = (int)(a - 64); break;
        case 0xC6: priority = (int)a; break;
        case 0xC7: note_wait = a != 0; break;
        case 0xCF: porta_time = a; break;
        case 0xCA: lfo_depth = a / 128.0; break;
        case 0xCB: lfo_speed = a * (100.0 / 256.0); break;
        case 0xCC: lfo_target = (int)a; break;
        case 0xCD: lfo_range = a; break;
        case 0xE0: lfo_delay = a * 5; break;
        case 0xE3: sweep_pitch = a / 32.0; break;
        case 0xD0: attack = (int)a; break;
        case 0xD1: decay = (int)a; break;
        case 0xD2: sustain = (int)a; break;
        case 0xD3: release = (int)a; break;
        case 0xDF: damper = a >= 64; break;
        case 0xC8:
            tie = a != 0;
            release_all(-1);
            free_all();
            break;
        case 0xC9:
            porta_key = a + transpose;
            porta = true;
            break;
        case 0xCE: porta = a != 0; break;
        case 0xDB: main_send = (double)a; break;
        case 0xFD:
            if (!stack.empty()) {
                pos = stack.back().pos;
                stack.pop_back();
            }
            break;
        case 0xD4:
            if (stack.size() < 3) stack.push_back({false, pos, a});
            break;
        case 0xFC:
            if (!stack.empty()) {
                Frame& entry = stack.back();
                long long count = entry.count;
                if (count != 0) {
                    count--;
                    if (count == 0) {
                        stack.pop_back();
                        return;
                    }
                } else {
                    loops++;
                }
                entry.count = count;
                pos = entry.pos;
            }
            break;
    }
}

void SeqTrack::ex_command(int ex, int var, long long value) {
    long long* p = player->variable(*this, var);
    if (!p) return;
    long long cur = *p;
    switch (ex) {
        case 0x80: cur = value; break;
        case 0x81: cur += value; break;
        case 0x82: cur -= value; break;
        case 0x83: cur *= value; break;
        case 0x84:
            if (value) cur = (long long)((double)cur / (double)value);
            break;
        case 0x85:
            if (value >= 0) cur = value >= 16 ? 0 : cur * (1LL << value);
            else cur = -value >= 63 ? (cur < 0 ? -1 : 0) : cur >> -value;
            break;
        case 0x86: {
            bool neg = value < 0;
            long long r = (player->random() * (std::llabs(value) + 1)) >> 16;
            cur = neg ? -r : r;
            break;
        }
        case 0x87: cur &= value; break;
        case 0x88: cur |= value; break;
        case 0x89: cur ^= value; break;
        case 0x8A: cur = ~(value & 0xFFFF); break;
        case 0x8B:
            if (value) cur = cur % value;
            break;
        default:
            if (0x90 <= ex && ex <= 0x95) {
                switch (ex) {
                    case 0x90: cmp = cur == value; break;
                    case 0x91: cmp = cur >= value; break;
                    case 0x92: cmp = cur > value; break;
                    case 0x93: cmp = cur <= value; break;
                    case 0x94: cmp = cur < value; break;
                    default: cmp = cur != value;
                }
                return;
            }
    }
    *p = s16v(cur);
}

void SeqTrack::stop_all() {
    for (Channel* c : channels) {
        c->active = false;
        c->track = nullptr;
    }
    channels.clear();
}

void SeqTrack::note_on(int key, int velocity, long long length) {
    SeqPlayer& ply = *player;
    Channel* channel = nullptr;
    if (tie && !channels.empty()) {
        channel = channels[0];
        channel->key = key;
        channel->init_volume = std::pow(velocity / 127.0, 2);
    }
    if (!channel) {
        channel = ply.note_on(*this, key, velocity, tie ? -1 : length, ply.priority + priority);
        if (!channel) return;
        channels.insert(channels.begin(), channel);
    }
    if (attack != 0xFF) channel->env.set_attack(attack);
    if (decay != 0xFF) channel->env.set_decay(decay);
    if (sustain != 0xFF) channel->env.sustain = sustain;
    if (release != 0xFF) channel->env.set_release(release);
    double sweep = sweep_pitch;
    if (porta) sweep += (double)(porta_key - key);
    if (porta_time == 0) {
        channel->sweep_pitch = sweep;
        channel->sweep_length = length;
        channel->auto_sweep = false;
    } else {
        long long t = (long long)((double)(porta_time * porta_time) * std::fabs(sweep));
        t = (t >> 5) * 5;
        channel->sweep_pitch = sweep;
        channel->sweep_length = t;
        channel->auto_sweep = true;
    }
    channel->sweep_counter = 0;
    porta_key = key;
}

SeqPlayer::SeqPlayer(Mixer& m, std::vector<u8> d, size_t base, const Params& p, Instruments inst)
    : mixer(m), data(std::move(d)), params(p), instruments(std::move(inst)) {
    priority = p.channel_priority;
    ext_volume = p.vol / 127.0;
    for (auto& v : local) v = -1;
    tracks.resize(16);
    for (int i = 0; i < 16; i++)
        if (p.alloc_track >> i & 1) tracks[i] = std::make_unique<SeqTrack>(this, i);
    if (!tracks[0]) tracks[0] = std::make_unique<SeqTrack>(this, 0);
    tracks[0]->open(base, (size_t)p.data_offset);
}

long long SeqPlayer::random() { return mixer.random(); }

long long* SeqPlayer::variable(SeqTrack& track, int idx) {
    if (idx < 16) return &local[idx];
    if (idx < 32) return &mixer.globals[idx - 16];
    if (idx < 48) return &track.variables[idx - 32];
    return nullptr;
}

Channel* SeqPlayer::note_on(SeqTrack& track, int key, int velocity, long long length, int prio) {
    Inst inst;
    if (!instruments || !instruments(track.prg, key, velocity, inst)) return nullptr;
    if (!inst.wave || inst.wave->channels.empty()) return nullptr;
    Channel* channel = mixer.alloc(inst.wave, prio, &track, params.pan_mode, params.pan_curve);
    if (!channel) return nullptr;
    channel->key = key;
    channel->original_key = inst.org;
    channel->init_volume = std::pow(velocity / 127.0, 2) * inst.vol / 127.0;
    channel->tune = inst.tune;
    channel->env.set_attack(inst.a);
    channel->env.set_decay(inst.d);
    channel->env.sustain = inst.s;
    channel->env.set_hold(inst.hold);
    channel->env.set_release(inst.r);
    channel->init_pan = (inst.pan - 64) / 63.0 + track.init_pan / 63.0;
    channel->length = length;
    return channel;
}

void SeqPlayer::update() {
    if (active) {
        double tick_per_ms = (double)(timebase * tempo) * mixer.speed / 60000.0;
        if (tick_per_ms != 0.0) {
            double rest = mixer.frame_ms;
            double nxt = tick_fraction / tick_per_ms;
            bool broke = false;
            while (nxt < rest) {
                rest -= nxt;
                if (parse_next_tick()) {
                    finish();
                    broke = true;
                    break;
                }
                tick_per_ms = (double)(timebase * tempo) * mixer.speed / 60000.0;
                if (tick_per_ms == 0.0) {
                    broke = true;
                    break;
                }
                nxt = 1.0 / tick_per_ms;
            }
            if (!broke) {
                nxt -= rest;
                tick_fraction = nxt * tick_per_ms;
            }
        }
    }
    for (auto& t : tracks)
        if (t) t->update_channel_param();
}

bool SeqPlayer::parse_next_tick() {
    bool any = false;
    for (auto& t : tracks) {
        if (!t) continue;
        t->update_channel_length();
        if (t->parse_next_tick() < 0) t->close();
        if (t->opened) any = true;
    }
    return !any;
}

void SeqPlayer::finish() {
    active = false;
    for (auto& t : tracks)
        if (t && t->opened) t->close();
}

long long SeqPlayer::loop_count() {
    long long best = -1;
    for (auto& t : tracks)
        if (t && t->opened) best = best < 0 ? t->loops : std::min(best, t->loops);
    return best < 0 ? 0 : best;
}

bool SeqPlayer::finished() { return !active && mixer.channels.empty(); }

WsdPlayer::WsdPlayer(Mixer& mixer, WaveRef wave, const WsdParams& p, int channel_priority, int vol, int pan_mode,
                     int pan_curve)
    : mixer_(mixer) {
    if (!wave) throw Error("its wave is missing");
    channel_ = mixer.alloc(wave, channel_priority + 64, nullptr, pan_mode, pan_curve);
    Channel& c = *channel_;
    c.env.set_attack(p.attack);
    c.env.set_decay(p.decay);
    c.env.sustain = p.sustain;
    c.env.set_hold(p.hold);
    c.env.set_release(p.release);
    c.length = -1;
    c.user_pan = p.pan <= 1 ? (p.pan - 63) / 63.0 : (p.pan - 64) / 63.0;
    c.user_volume = vol / 127.0;
    c.user_pitch_ratio = 0.01 < p.pitch && p.pitch < 100 ? p.pitch : 1.0;
    c.main_send = std::min(1.0, std::max(0.0, p.main_send / 127.0));
    voices_ = c.voices;
}

long long WsdPlayer::loop_count() {
    long long best = -1;
    for (auto& v : voices_) best = best < 0 ? v->laps : std::min(best, v->laps);
    return best < 0 ? 0 : best;
}

bool WsdPlayer::finished() { return mixer_.channels.empty(); }

// ------------------------------------------------------------------ the mixer

void Mixer::remove(Channel* c) {
    for (size_t i = 0; i < channels.size(); i++)
        if (channels[i].get() == c) {
            channels.erase(channels.begin() + i);
            return;
        }
}

Channel* Mixer::alloc(WaveRef wave, int priority, SeqTrack* track, int pan_mode, int pan_curve) {
    size_t voices = 0;
    for (auto& c : channels)
        if (c->active) voices += c->voices.size();
    if (voices + wave->channels.size() > (size_t)MAX_VOICES) {
        Channel* victim = nullptr;
        for (auto& c : channels)
            if (c->active && (!victim || c->priority < victim->priority)) victim = c.get();
        if (!victim || victim->priority > priority) return nullptr;
        victim->stop();
        remove(victim);
    }
    channels.push_back(std::make_unique<Channel>(wave, priority, track, pan_mode, pan_curve));
    return channels.back().get();
}

void Mixer::frame(std::vector<double>& out) {
    if (engine->renders()) {
        double per = rate * frame_ms / 1000.0 * FRAMES_PER_BLOCK;
        int count = (int)(phase_ + per);
        phase_ += per - count;
        engine->render(count, rate, out);
        return;
    }
    double per_frame = rate * frame_ms / 1000.0;
    int offset = 0;
    std::vector<std::shared_ptr<AxVoice>> voices;
    for (int k = 0; k < FRAMES_PER_BLOCK; k++) {
        int count = (int)(phase_ + per_frame);
        phase_ += per_frame - count;
        engine->update();
        std::vector<Channel*> list;
        for (auto& c : channels) list.push_back(c.get());
        for (Channel* c : list) {
            c->update(rate, frame_ms);
            if (!c->active) remove(c);
        }
        random();
        list.clear();
        for (auto& c : channels) list.push_back(c.get());
        for (Channel* c : list) {
            bool all_done = true;
            bool silent = mute && c->part >= 0 && c->part < 32 && (mute >> c->part & 1);
            for (auto& vp : c->voices) {
                AxVoice& v = *vp;
                if (v.pending && !v.done) {
                    if (v.segments.empty()) voices.push_back(vp);
                    if (silent) {
                        v.segments.push_back({offset, count, v.pos, v.step, 0.0, 0.0, v.p_left, v.p_right});
                        if (v.p_gi || v.p_gt) muted_heard = true;
                    }
                    else v.segments.push_back({offset, count, v.pos, v.step, v.p_gi, v.p_gt, v.p_left, v.p_right});
                    advance(v, count);
                }
                v.pending = false;
                all_done = all_done && v.done;
            }
            if (all_done) {
                c->stop();
                remove(c);
            }
        }
        offset += count;
    }
    out.assign((size_t)offset * 2, 0.0);
    for (auto& v : voices) mix(*v, out);
}

void Mixer::advance(AxVoice& v, int count) {
    const Wave& w = *v.wave;
    double pos = v.pos + v.step * count;
    if (pos >= w.length) {
        if (w.loop) {
            long long span = w.length - w.loop_start;
            while (pos >= w.length) {
                pos -= span;
                v.laps++;
            }
        } else {
            v.done = true;
        }
    }
    v.pos = pos;
}

void Mixer::mix(AxVoice& v, std::vector<double>& out) {
    if (v.segments.empty()) return;
    std::vector<AxVoice::Segment> seg;
    seg.swap(v.segments);
    const Wave& w = *v.wave;
    const std::vector<float>& data = *v.data;
    long long last = (long long)data.size() - 1;
    double span = (double)(w.length - w.loop_start);
    for (const auto& s : seg) {
        if (!v.have_prev) {
            v.prev_l = s.left;
            v.prev_r = s.right;
            v.have_prev = true;
        }
        double denom = std::max(1, s.count);
        for (int j = 0; j < s.count; j++) {
            double pos = s.pos + s.step * (double)j;
            bool valid = true;
            if (w.loop) {
                if (pos >= w.length) pos = w.loop_start + floormod(pos - w.loop_start, span);
            } else {
                valid = pos < w.length;
            }
            long long i = (long long)pos;
            double t = pos - (double)i;
            float y0 = data[std::min(last, std::max(0LL, i - 1))];
            float y1 = data[std::min(i, last)];
            float y2 = data[std::min(i + 1, last)];
            float y3 = data[std::min(i + 2, last)];
            float c1 = 0.5f * (y2 - y0);
            float c2 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
            float c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
            double sample = (((double)c3 * t + (double)c2) * t + (double)c1) * t + (double)y1;
            if (!valid) sample = 0.0;
            double f = (double)j / denom;
            double ramp = s.gi + (s.gt - s.gi) * f;
            double ml = v.prev_l + (s.left - v.prev_l) * f;
            double mr = v.prev_r + (s.right - v.prev_r) * f;
            size_t k = (size_t)(s.offset + j);
            out[2 * k] += sample * ramp * ml;
            out[2 * k + 1] += sample * ramp * mr;
        }
        v.prev_l = s.left;
        v.prev_r = s.right;
    }
}

bool NwRenderer::next(std::vector<float>& out) {
    out.clear();
    if (done_ || elapsed_ >= options_.max_seconds) return false;
    mixer.mute = mute;
    mixer.speed = tempo;
    std::vector<double> block;
    mixer.frame(block);
    size_t n = block.size() / 2;
    double seconds = (double)n / rate;
    long long loop_count = mixer.engine->loop_count();
    if (fading_) {
        double last_t = 0;
        for (size_t i = 0; i < n; i++) {
            double t = elapsed_ - fade_at_ + (double)i / rate;
            double g = std::min(1.0, std::max(0.0, 1.0 - t / options_.fade_seconds));
            block[2 * i] *= g;
            block[2 * i + 1] *= g;
            last_t = t;
        }
        if (last_t >= options_.fade_seconds) done_ = true;
    }
    out.resize(block.size());
    double peak = 0;
    for (size_t i = 0; i < block.size(); i++) {
        out[i] = (float)block[i];
        peak = std::max(peak, std::fabs(block[i]));
    }
    if (done_) return true;
    elapsed_ += seconds;
    if (mixer.engine->finished()) {
        done_ = true;
        return true;
    }
    if (options_.loops && !fading_ && (loop_count >= options_.loops || elapsed_ >= 300.0)) {
        fading_ = true;
        fade_at_ = elapsed_;
        if (!options_.fade) {
            ramp_out(out, rate);
            done_ = true;
        }
    }
    // a track turned off still counts as sound: the song is not over while it plays
    quiet_ = peak >= 0.0005 || mixer.muted_heard ? 0.0 : quiet_ + seconds;
    mixer.muted_heard = false;
    if (quiet_ >= 10.0 && elapsed_ > 1.0) done_ = true;
    return true;
}

}  // namespace nw4r
