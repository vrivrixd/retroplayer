// Rhythm Tengoku and its hacks (rom.py's RomData): the music found inside the ROM without fixed
// addresses - sequences by their "MThd" headers, the song headers pointing at them, the song table
// and the instrument bank table by their shape - named from rom_names.json, and played through the
// port of the game's own sound library (gba_audio).
#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>

#include "../core/soundset.h"
#include "gba_audio.h"

namespace gba {

namespace {

const u32 ROM_BASE = 0x08000000;
const int MAX_BANK = 128;
const char* PLAYERS[13] = {"Music 1",   "Music 2",   "Music 3",   "Effects 1", "Effects 2",
                           "Effects 3", "Effects 4", "Effects 5", "Effects 6", "Effects 7",
                           "Effects 8", "Effects 9", "Effects 10"};

std::string address_text(u64 value) { return value ? fmt("0x%08llX", (unsigned long long)value) : "-"; }

bool is_type(int t) {
    return t == INSTRUMENT_PCM_ALIGNED || t == INSTRUMENT_PCM_FIXED || t == INSTRUMENT_PSG || t == INSTRUMENT_PSG_ALT ||
           t == INSTRUMENT_SUB_RHYTHM || t == INSTRUMENT_SUB_SPLIT;
}

// (tracks, ticks per beat, first tempo in BPM or 0, loops?) of a MIDI file.
struct MidiFacts {
    int tracks, division, tempo;
    bool loops;
};
MidiFacts midi_facts(const Bytes& midi) {
    MidiFacts f;
    f.tracks = midi.size() >= 12 ? be16(&midi[10]) : 0;
    f.division = midi.size() >= 14 ? be16(&midi[12]) : 0;
    long at = find_bytes(midi, (const u8*)"\xff\x51\x03", 3);
    f.tempo = 0;
    if (at >= 0) {
        long long v = 0;
        for (size_t i = at + 3; i < (size_t)at + 6 && i < midi.size(); i++) v = v << 8 | midi[i];
        f.tempo = (int)std::nearbyint(60e6 / (double)std::max(1LL, v));
    }
    f.loops = find_bytes(midi, (const u8*)"\xff\x06\x01]", 4) >= 0;
    return f;
}

// {program: [keys played]} for a MIDI file, following each track's current program (remaster.py).
std::map<int, std::vector<int>> notes_used(const Bytes& midi, int max_tracks = 16) {
    std::map<int, std::vector<int>> used;
    auto at = [&](size_t i) -> int { return i < midi.size() ? midi[i] : 0; };
    int tracks = midi.size() >= 12 ? be16(&midi[10]) : 0;
    size_t pos = 14;
    for (int t = 0; t < std::min(tracks, max_tracks); t++) {
        if (pos + 8 > midi.size()) break;
        size_t length = be32(&midi[pos + 4]);
        size_t p = pos + 8, end = pos + 8 + length;
        pos = end;
        int status = 0, program = 0;
        while (p < end && p < midi.size()) {
            while (at(p) & 0x80) p++;
            p++;
            if (at(p) & 0x80) status = at(p++);
            int kind = status & 0xF0;
            if (status >= 0xF0) {
                if (status == 0xFF) p++;
                size_t size = 0;
                for (;;) {
                    int byte = at(p++);
                    size = (size << 7) | (byte & 0x7F);
                    if (!(byte & 0x80) || p > midi.size()) break;
                }
                p += size;
            } else if (kind == 0xC0 || kind == 0xD0) {
                if (kind == 0xC0) program = at(p) & 0x7F;
                p++;
            } else {
                if (kind == 0x90 && at(p + 1) > 0) used[program].push_back(at(p));
                p += 2;
            }
        }
    }
    return used;
}

std::string json_string(const std::string& s) {
    std::string out = "\"";
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') out += '\\', out += (char)c;
        else if (c < 0x20) out += fmt("\\u%04x", c);
        else out += (char)c;
    }
    return out + "\"";
}

// A Python dict of names: assigning to a name that is there keeps its place and drops the old value.
template <typename T>
struct OrderedNames {
    std::vector<std::pair<std::string, T*>> items;
    std::unordered_map<std::string, size_t> index;
    bool has(const std::string& k) const { return index.count(k) != 0; }
    void set(const std::string& k, T* v) {
        auto it = index.find(k);
        if (it != index.end()) items[it->second].second = v;
        else {
            index[k] = items.size();
            items.push_back({k, v});
        }
    }
};

struct TengokuSong : Song {
    SongHeader header;
    u32 midi_address = 0;
    long long header_address = -1;   // -1: none
    TengokuSong* borrowed_from = nullptr;
};

class TengokuRom : public SoundSet {
public:
    Bytes rom;
    std::vector<u32> words;
    std::vector<TengokuSong*> song_table;
    long long song_table_address = -1, bank_table_address = -1;
    GameData game;
    std::map<std::string, int> base_tempos, script_tempos;
    std::string game_code;

    TengokuRom(const std::string& p, const Progress& progress) {
        path = p;
        kind = "tengoku";
        rom = read_file(p);
        if (rom.size() < 0x200 || rom.size() % 4) rom.resize(rom.size() + (4 - rom.size() % 4) % 4, 0);
        {
            std::string t;
            for (size_t i = 0xA0; i < 0xAC && i < rom.size(); i++) t += (char)rom[i];
            while (!t.empty() && t.back() == 0) t.pop_back();
            title = t;
            for (size_t i = 0xAC; i < 0xB0 && i < rom.size(); i++) game_code += (char)rom[i];
        }
        words.resize(rom.size() / 4);
        memcpy(words.data(), rom.data(), words.size() * 4);
        if (progress) progress("Looking for sequences...");
        find_songs();
        if (progress) progress("Looking for the instrument banks...");
        find_banks();
        if (progress) progress("Naming things...");
        apply_names();
        int banks_used = 0;
        for (Bank* b : game.banks) banks_used += b && !b->empty();
        log.push_back(fmt("%zu songs, %d instrument banks, %zu instruments, %zu samples", songs.size(), banks_used,
                          instrument_names_.items.size(), sample_names_.items.size()));
    }

    // -------------------------------------------------------------- songs

    bool is_pointer(u32 w) const { return w >= ROM_BASE && (u64)w < ROM_BASE + (u64)rom.size(); }

    size_t midi_size(size_t offset) const {
        if (offset + 14 > rom.size() || memcmp(&rom[offset], "MThd", 4)) return 0;
        size_t pos = offset + 8 + be32(&rom[offset + 4]);
        int count = be16(&rom[offset + 10]);
        for (int i = 0; i < count; i++) {
            if (pos + 8 > rom.size() || memcmp(&rom[pos], "MTrk", 4)) return 0;
            pos += 8 + be32(&rom[pos + 4]);
        }
        return pos - offset;
    }

    std::vector<std::unique_ptr<TengokuSong>> storage_;
    OrderedNames<TengokuSong> song_names_;

    TengokuSong* make_song(const std::string& name, u32 midi, long long header, int player, int bank, int volume,
                           int priority, int number, size_t size) {
        auto s = std::make_unique<TengokuSong>();
        s->name = name;
        s->header.name = name;
        size_t offset = midi - ROM_BASE;
        s->header.midi.assign(rom.begin() + offset, rom.begin() + std::min(rom.size(), offset + size));
        s->midi_address = midi;
        s->header_address = header;
        s->header.player = player;
        s->header.bank = bank;
        s->header.volume = volume;
        s->header.priority = priority;
        s->header.number = number;
        s->number = number;
        TengokuSong* raw = s.get();
        storage_.push_back(std::move(s));
        return raw;
    }

    void find_songs() {
        std::map<u32, size_t> sequences;
        for (size_t start = 0; start + 4 <= rom.size(); start += 4)
            if (rom[start] == 'M' && !memcmp(&rom[start], "MThd", 4)) {
                size_t size = midi_size(start);
                if (size) sequences[ROM_BASE + (u32)start] = size;
            }
        if (sequences.empty()) throw Error("no MIDI sequences in this file - is it a Rhythm Tengoku ROM?");
        auto last = std::prev(sequences.end());
        log.push_back(fmt("%zu sequences between 0x%08x and 0x%08x", sequences.size(), sequences.begin()->first,
                          (unsigned)(last->first + last->second)));
        struct Header {
            u32 address, midi;
            int player, bank, volume, priority, number;
        };
        std::vector<Header> headers;
        for (size_t index = 0; index < words.size(); index++) {
            if (!sequences.count(words[index])) continue;
            if (index + 4 >= words.size() || !(is_pointer(words[index + 3]) || words[index + 3] == 0)) continue;
            if (words[index + 4] >= 0x10000) continue;
            u32 bits = words[index + 1];
            headers.push_back({ROM_BASE + (u32)index * 4, words[index], (int)(bits & 0x1F), (int)((bits >> 5) & 0x3FF),
                               (int)((bits >> 15) & 0x7F), (int)((bits >> 22) & 0x3FF), (int)words[index + 4]});
        }
        if (headers.empty()) throw Error("found sequences but no song headers pointing at them");
        std::unordered_map<u32, size_t> by_address;
        for (size_t i = 0; i < headers.size(); i++) by_address[headers[i].address] = i;
        std::vector<std::pair<long long, int>> votes;
        std::unordered_map<long long, size_t> vote_index;
        for (size_t index = 0; index < words.size(); index++) {
            auto it = by_address.find(words[index]);
            if (it == by_address.end()) continue;
            long long base = (long long)index * 4 - (long long)headers[it->second].number * 8;
            if (base < 0) continue;
            auto v = vote_index.find(base);
            if (v == vote_index.end()) {
                vote_index[base] = votes.size();
                votes.push_back({base, 1});
            } else {
                votes[v->second].second++;
            }
        }
        long long table = -1;
        if (!votes.empty()) {
            auto best = votes.begin();
            for (auto it = votes.begin(); it != votes.end(); ++it)
                if (it->second > best->second) best = it;
            table = best->first;
            if (best->second >= (int)(headers.size() / 2)) {
                log.push_back(fmt("song table at 0x%08llx", (unsigned long long)(ROM_BASE + table)));
                for (auto& h : headers) {
                    size_t entry = (size_t)table + (size_t)h.number * 8;
                    if (entry + 8 <= rom.size() && le32(&rom[entry]) == h.address) h.player = le16(&rom[entry + 4]);
                }
            }
        }
        song_table_address = table < 0 ? -1 : ROM_BASE + table;
        int size = 0;
        for (auto& h : headers) size = std::max(size, h.number + 1);
        song_table.assign(size, nullptr);
        std::vector<Header> sorted = headers;
        std::stable_sort(sorted.begin(), sorted.end(), [](const Header& a, const Header& b) { return a.number < b.number; });
        OrderedNames<TengokuSong> found;
        for (auto& h : sorted) {
            std::string name = fmt("song_%04d", h.number);
            if (found.has(name)) name += fmt("_%08x", h.address);
            TengokuSong* s = make_song(name, h.midi, h.address, std::min(h.player, 12), h.bank, h.volume, h.priority,
                                       h.number, sequences[h.midi]);
            found.set(name, s);
            if (!song_table[h.number]) song_table[h.number] = s;
        }
        if (table >= 0)
            for (auto& [n, s] : found.items) {
                size_t entry = (size_t)table + (size_t)s->number * 8;
                if (entry + 8 <= rom.size() && le32(&rom[entry]) == (u32)s->header_address) song_table[s->number] = s;
            }
        std::unordered_set<u32> used;
        for (auto& h : headers) used.insert(h.midi);
        std::unordered_map<u32, TengokuSong*> by_sequence;
        for (auto& [n, s] : found.items)
            if (!by_sequence.count(s->midi_address)) by_sequence[s->midi_address] = s;
        TengokuSong* neighbour = nullptr;
        int orphans = 0;
        TengokuSong* first = found.items.front().second;
        for (auto& [midi, length] : sequences) {
            if (by_sequence.count(midi)) {
                neighbour = by_sequence[midi];
                continue;
            }
            if (used.count(midi)) continue;
            TengokuSong* base = neighbour ? neighbour : first;
            std::string name = fmt("unused_%08x", midi);
            TengokuSong* s = make_song(name, midi, -1, base->header.player, base->header.bank, base->header.volume,
                                       base->header.priority, -1, length);
            s->borrowed_from = base;
            found.set(name, s);
            orphans++;
        }
        if (orphans) log.push_back(fmt("%d sequences with no song header", orphans));
        song_names_ = found;
    }

    // -------------------------------------------------------------- banks

    bool looks_like_instrument(long long address) const {
        long long offset = address - ROM_BASE;
        return offset >= 0 && offset < (long long)rom.size() - 12 && offset % 4 == 0 && is_type(rom[offset]);
    }

    bool looks_like_bank(long long address) const {
        long long rel = address - ROM_BASE;
        if (rel % 4 != 0) return false;   // (also catches the negative ones that are not whole words)
        long long index = rel >= 0 ? rel / 4 : -((-rel + 3) / 4);
        if (!(index >= 0 && index < (long long)words.size() - 8)) return false;
        int found = 0;
        for (long long i = index; i < index + 16 && i < (long long)words.size(); i++) {
            u32 w = words[i];
            if (w == 0) continue;
            if (!looks_like_instrument(w)) return found >= 2;
            found++;
        }
        return found >= 1;
    }

    // words[index:index + n] with Python's slicing of negative indexes.
    std::pair<long long, long long> word_slice(long long index, long long n) const {
        long long len = (long long)words.size();
        auto fix = [&](long long i) {
            if (i < 0) i += len;
            return std::max(0LL, std::min(len, i));
        };
        return {fix(index), fix(index + n)};
    }

    std::vector<u32> bank_words(long long address, long long limit = -1) const {
        long long rel = address - ROM_BASE;
        long long index = rel >= 0 ? rel / 4 : -((-rel + 3) / 4);
        auto [from, to] = word_slice(index, MAX_BANK);
        std::vector<u32> out;
        for (long long i = from; i < to; i++) {
            u32 w = words[i];
            if (limit >= 0 && address + 4 * (long long)out.size() >= limit) break;
            if (w && !looks_like_instrument(w)) break;
            out.push_back(w);
        }
        return out;
    }

    std::set<u32> bank_starts_;
    std::vector<u32> bank_order_;
    std::map<long long, std::unique_ptr<Bank>> banks_;
    std::map<u32, Instrument*> instrument_at_;
    std::map<u32, Sample*> sample_at_;
    std::vector<std::unique_ptr<Instrument>> instruments_;
    std::vector<std::unique_ptr<Sample>> samples_;
    std::map<u32, std::unique_ptr<std::vector<int>>> wavetables_;
    OrderedNames<Instrument> instrument_names_;
    OrderedNames<Sample> sample_names_;

    void find_banks() {
        std::set<int> used_set;
        for (auto& s : storage_) used_set.insert(s->header.bank);
        std::vector<int> used(used_set.begin(), used_set.end());
        int span = used.back() + 1;
        long long table = -1;
        long long limit = (long long)words.size() - span;
        for (long long index = 0; index < limit; index++) {
            bool all = true;
            for (int b : used)
                if (!is_pointer(words[index + b])) {
                    all = false;
                    break;
                }
            if (!all) continue;
            bool banks = true;
            for (int b : used)
                if (!looks_like_bank(words[index + b])) {
                    banks = false;
                    break;
                }
            if (banks) {
                table = index;
                break;
            }
        }
        if (table < 0) throw Error("could not find the instrument bank table");
        bank_table_address = ROM_BASE + table * 4;
        log.push_back(fmt("instrument bank table at 0x%08llx", (unsigned long long)bank_table_address));
        int count = span;
        while (count < 256 && table + count < (long long)words.size() &&
               (words[table + count] == 0 || looks_like_bank(words[table + count])))
            count++;
        std::vector<u32> roots(words.begin() + table, words.begin() + table + count);
        for (u32 a : roots)
            if (a) bank_starts_.insert(a);
        std::vector<u32> todo(bank_starts_.begin(), bank_starts_.end());
        while (!todo.empty()) {
            u32 address = todo.back();
            todo.pop_back();
            for (u32 w : bank_words(address)) {
                if (w && looks_like_instrument(w)) {
                    size_t offset = w - ROM_BASE;
                    int kind = rom[offset];
                    if (kind == INSTRUMENT_SUB_RHYTHM || kind == INSTRUMENT_SUB_SPLIT) {
                        u32 sub = le32(&rom[offset + (kind == INSTRUMENT_SUB_RHYTHM ? 4 : 8)]);
                        if (!bank_starts_.count(sub) && looks_like_bank(sub)) {
                            bank_starts_.insert(sub);
                            todo.push_back(sub);
                        }
                    }
                }
            }
        }
        bank_order_.assign(bank_starts_.begin(), bank_starts_.end());
        for (u32 a : roots) game.banks.push_back(a ? bank(a) : nullptr);
    }

    Bank* bank(long long address) {
        auto it = banks_.find(address);
        if (it != banks_.end()) return it->second.get();
        auto later = std::upper_bound(bank_order_.begin(), bank_order_.end(), address,
                                      [](long long a, u32 b) { return a < (long long)b; });
        Bank* b = (banks_[address] = std::make_unique<Bank>()).get();
        for (u32 w : bank_words(address, later != bank_order_.end() ? (long long)*later : -1))
            b->push_back(w ? instrument(w) : nullptr);
        return b;
    }

    Instrument* instrument(u32 address) {
        auto it = instrument_at_.find(address);
        if (it != instrument_at_.end()) return it->second;
        size_t offset = address - ROM_BASE;
        int kind = rom[offset];
        auto owned = std::make_unique<Instrument>();
        Instrument* inst = owned.get();
        instruments_.push_back(std::move(owned));
        inst->name = fmt("instrument_%08x", address);
        inst->type = kind;
        inst->address = address;
        instrument_at_[address] = inst;
        auto u32_at = [&](size_t at) -> u32 { return at + 4 <= rom.size() ? le32(&rom[at]) : 0; };
        if (kind == INSTRUMENT_PCM_ALIGNED || kind == INSTRUMENT_PCM_FIXED || inst->is_psg()) {
            inst->panning = (s16)le16(&rom[offset + 2]);
            u32 pointer = u32_at(offset + 4);
            long long* fields[6] = {&inst->initial, &inst->sustain, &inst->attack, &inst->decay, &inst->fade, &inst->release};
            for (int i = 0; i < 6; i++) *fields[i] = (s32)u32_at(offset + 8 + 4 * i);
            if (!inst->is_psg()) {
                inst->key = rom[offset + 1] & 0x7F;
                inst->fast_read = rom[offset + 1] >> 7;
                inst->sample = sample(pointer);
                if (!inst->sample) {
                    instrument_at_[address] = nullptr;
                    return nullptr;
                }
            } else {
                inst->key = rom[offset + 1];
                u32 bits = u32_at(offset + 32);
                inst->channel = bits & 3;
                inst->length = (bits >> 2) & 0xFF;
                inst->sweep = (bits >> 10) & 0x7F;
                inst->duty_tone = (bits >> 17) & 3;
                inst->duty_noise = (bits >> 19) & 0x1FFF;
                if (pointer >= ROM_BASE && (u64)pointer < ROM_BASE + (u64)rom.size() - 16) {
                    auto& table = wavetables_[pointer];
                    if (!table) {
                        table = std::make_unique<std::vector<int>>();
                        for (size_t i = 0; i < 16; i++) {
                            int byte = rom[pointer - ROM_BASE + i];
                            table->push_back(byte >> 4);
                            table->push_back(byte & 0xF);
                        }
                    }
                    inst->wavetable = table.get();
                }
            }
        } else if (kind == INSTRUMENT_SUB_RHYTHM) {
            inst->base_key = (int)(u32_at(offset) >> 8);
            inst->sub_bank = bank(u32_at(offset + 4));
        } else {
            inst->base_key = (int)(u32_at(offset) >> 8);
            u32 split = u32_at(offset + 4), sub = u32_at(offset + 8);
            inst->has_key_split = true;
            long long from = (long long)split - ROM_BASE, n = std::max(0, MAX_BANK - inst->base_key);
            long long len = (long long)rom.size();
            auto fix = [&](long long i) {
                if (i < 0) i += len;
                return std::max(0LL, std::min(len, i));
            };
            for (long long i = fix(from); i < fix(from + n); i++) inst->key_split.push_back(rom[i]);
            inst->sub_bank = bank(sub);
        }
        instrument_names_.set(inst->name, inst);
        return inst;
    }

    Sample* sample(u32 address) {
        auto it = sample_at_.find(address);
        if (it != sample_at_.end()) return it->second;
        long long offset = (long long)address - ROM_BASE;
        Sample* result = nullptr;
        if (offset >= 0 && offset < (long long)rom.size() - 24) {
            u32 v[6];
            for (int i = 0; i < 6; i++) v[i] = le32(&rom[offset + 4 * i]);
            u32 length = v[0], rate = v[1], pitch = v[2], loop_start = v[3], loop_end = v[4], wave = v[5];
            long long start = (long long)wave - ROM_BASE;
            if (start >= 0 && start + length < (long long)rom.size() && 0 < rate && rate < 100000 && pitch < 128 &&
                length < (1u << 22)) {
                auto s = std::make_unique<Sample>();
                s->name = fmt("sample_%08x", address);
                s->address = address;
                s->wave_address = wave;
                s->pitch = (int)pitch;
                s->loop_start = loop_start;
                s->loop_end = loop_end;
                s->length = length;
                s->sample_rate = (int)rate;
                s->data.resize((size_t)length + 1 + 16, 0);
                for (size_t i = 0; i <= length; i++) s->data[i] = (s8)rom[start + i];
                result = s.get();
                sample_names_.set(s->name + "_data", result);
                samples_.push_back(std::move(s));
            }
        }
        sample_at_[address] = result;
        return result;
    }

    // -------------------------------------------------------------- names

    std::string sample_key(const Sample& s) const {
        Bytes pcm((size_t)s.length + 1);
        for (size_t i = 0; i < pcm.size(); i++) pcm[i] = (u8)(s8)s.data[i];
        return fmt("%d:", s.sample_rate) + md5_hex(pcm.data(), pcm.size());
    }

    std::string instrument_key(const Instrument& inst) const {
        auto n = [](long long v) { return std::to_string(v); };
        std::string sample = inst.sample ? json_string(inst.sample->name) : "null";
        bool psg = inst.is_psg();
        return "[" + n(inst.type) + ", " + n(inst.key) + ", " + n(inst.panning) + ", " + sample + ", " + n(inst.initial) +
               ", " + n(inst.sustain) + ", " + n(inst.attack) + ", " + n(inst.decay) + ", " + n(inst.fade) + ", " +
               n(inst.release) + ", " + (psg ? n(inst.channel) : "null") + ", " + (psg ? n(inst.sweep) : "null") +
               ", " + (psg ? n(inst.duty_tone) : "null") + "]";
    }

    void apply_names() {
        Json table;
        try {
            table = Json::parse(resource("rom_names.json"));
        } catch (...) {
            finish_songs();
            return;
        }
        for (auto& k : table["base_tempos"].keys()) base_tempos[k] = (int)table["base_tempos"][k].integer();
        if (table.has("script_tempos"))
            for (auto& k : table["script_tempos"].keys()) script_tempos[k] = (int)table["script_tempos"][k].integer();
        const Json& sequences = table["sequences"];
        const Json& by_number = table["songs"];
        const Json& midis = table["midis"];
        OrderedNames<TengokuSong> renamed;
        for (auto& [old, s] : song_names_.items) {
            std::string name;
            if (s->number >= 0) {
                std::string key = fmt("%d:%d:", s->number, s->header.bank) + md5_hex(s->header.midi.data(), s->header.midi.size());
                if (sequences.has(key)) name = sequences[key].str();
                if (name.empty() && s->number < (int)song_table.size() && song_table[s->number] == s) {
                    std::string n = std::to_string(s->number);
                    if (by_number.has(n)) name = by_number[n].str();
                }
            } else {
                std::string key = md5_hex(s->header.midi.data(), s->header.midi.size());
                if (midis.has(key) && !midis[key].str().empty()) name = "unused_" + midis[key].str();
            }
            if (!name.empty() && !renamed.has(name)) s->name = s->header.name = name;
            renamed.set(s->name, s);
        }
        song_names_ = renamed;
        const Json& sample_table = table["samples"];
        OrderedNames<Sample> samples;
        for (auto& [k, s] : sample_names_.items) {
            std::string key = sample_key(*s);
            std::string name = sample_table.has(key) ? sample_table[key].str() : "";
            if (!name.empty() && !samples.has(name + "_data")) s->name = name;
            samples.set(s->name + "_data", s);
        }
        sample_names_ = samples;
        const Json& inst_table = table["instruments"];
        OrderedNames<Instrument> instruments;
        for (auto& [k, inst] : instrument_names_.items) {
            if (!inst->sub_bank) {
                std::string key = instrument_key(*inst);
                std::string name = inst_table.has(key) ? inst_table[key].str() : "";
                if (!name.empty() && !instruments.has(name)) inst->name = name;
            }
            instruments.set(inst->name, inst);
        }
        instrument_names_ = instruments;
        finish_songs();
    }

    // The listed songs become the set's songs (in the order Python's dict kept them).
    void finish_songs() {
        std::unordered_set<TengokuSong*> listed;
        for (auto& [n, s] : song_names_.items) listed.insert(s);
        std::vector<std::unique_ptr<TengokuSong>> rest;
        std::unordered_map<TengokuSong*, std::unique_ptr<TengokuSong>> owned;
        for (auto& s : storage_) {
            TengokuSong* raw = s.get();
            if (listed.count(raw)) owned[raw] = std::move(s);
            else rest.push_back(std::move(s));
        }
        storage_ = std::move(rest);   // songs no name points at any more (the song table may)
        for (auto& [n, s] : song_names_.items) {
            auto it = owned.find(s);
            if (it == owned.end()) continue;
            auto& song = *s;
            MidiFacts f = midi_facts(song.header.midi);
            song.address = song.midi_address;
            song.size = (long long)song.header.midi.size();
            song.tracks = f.tracks;
            song.tempo = f.tempo;
            song.bank = std::to_string(song.header.bank);
            // The music players (1 to 3) also play some sounds: the game's own "s_f_" effects (on the
            // effect banks, 100 and up, and the drum bank 5), the count-in voices (bank 25: "one",
            // "two", "a", "come on"...) and the ghost stage's rain.
            song.is_music = song.header.player <= 2 && song.header.bank < 100 && song.header.bank != 25 &&
                            song.header.bank != 5 && song.name.rfind("s_f_", 0) != 0 && song.name != "s_ghost_rain";
            add(std::unique_ptr<Song>(it->second.release()));
            owned.erase(it);
        }
    }

    // -------------------------------------------------------------- the window's side

    std::string player_name(const Song& s) override {
        int p = static_cast<const TengokuSong&>(s).header.player;
        return p >= 0 && p < 13 ? PLAYERS[p] : "?";
    }

    static std::string describe_instrument(const Instrument* inst) {
        if (!inst) return "empty slot";
        std::string at = inst->address ? " at " + address_text(inst->address) : "";
        if (inst->sub_bank) {
            int count = 0;
            for (Instrument* m : *inst->sub_bank) count += m != nullptr;
            return std::string(inst->has_key_split ? "key split" : "drum kit") + at + fmt(", %d sounds, from key %d", count, inst->base_key);
        }
        if (inst->is_psg()) {
            static const char* names[4] = {"pulse 1", "pulse 2", "wave", "noise"};
            return std::string("chip sound, ") + names[inst->channel & 3] + " channel" + at;
        }
        const Sample& s = *inst->sample;
        std::string text = inst->name + at + " -> " + s.name;
        if (s.address) text += " at " + address_text(s.address);
        return text + fmt(" (%d Hz, ", s.sample_rate) + thousands(s.length + 1) + " samples" + (s.looped() ? ", looped)" : ")");
    }

    Lines describe(const Song& song) override {
        auto& s = static_cast<const TengokuSong&>(song);
        const Bytes& midi = s.header.midi;
        MidiFacts f = midi_facts(midi);
        Lines lines{s.name + (s.number < 0 ? "" : fmt("   (song number %d)", s.number)), ""};
        u64 where = s.midi_address;
        lines.push_back("Sequence (Standard MIDI File): " + address_text(where) + " to " + address_text(where + midi.size()) +
                        ", " + thousands((long long)midi.size()) + fmt(" bytes  -  file offset 0x%06llX", (unsigned long long)(where - ROM_BASE)));
        if (s.header_address < 0) {
            lines.push_back(std::string("Song header: none - no song header points at this sequence, so the game never plays it") +
                            (s.borrowed_from ? ". Bank and player borrowed from " + s.borrowed_from->name : ""));
        } else {
            lines.push_back("Song header: " + address_text((u64)s.header_address));
        }
        bool in_table = s.number >= 0 && s.number < (int)song_table.size() && song_table[s.number] == &s;
        if (song_table_address > 0 && in_table)
            lines.push_back("Song table entry: " + address_text(song_table_address + 8 * s.number) + " (table at " +
                            address_text(song_table_address) + ")");
        else if (s.number >= 0 && s.header_address >= 0)
            lines.push_back("Not in the song table: the game plays this header directly");
        lines.push_back(fmt("%d tracks, %d ticks per beat, ", f.tracks, f.division) +
                        (f.tempo ? fmt("%d BPM", f.tempo) : std::string("no tempo set")) + (f.loops ? ", loops" : ", plays once"));
        auto st = script_tempos.find(s.name);
        if (st != script_tempos.end() && st->second) {
            auto b = base_tempos.find(s.name);
            int base = b != base_tempos.end() ? b->second : 140;
            lines.push_back(fmt("Its stage script sets %d BPM against a base of %d (x%.3f); played here as written",
                                st->second, base, (double)st->second / base));
        }
        lines.push_back(fmt("Volume %d, priority %d, plays on ", s.header.volume, s.header.priority) +
                        (s.header.player < 13 ? PLAYERS[s.header.player] : "?"));
        Bank* bank = s.header.bank < (int)game.banks.size() ? game.banks[s.header.bank] : nullptr;
        lines.push_back("");
        lines.push_back(fmt("Instrument bank %d", s.header.bank) +
                        (bank_table_address > 0 ? ": pointer at " + address_text(bank_table_address + 4 * s.header.bank) +
                                                      " (bank table at " + address_text(bank_table_address) + ")"
                                                : ""));
        if (bank && !bank->empty())
            for (auto& [patch, keys] : notes_used(midi)) {
                const Instrument* inst = patch < (int)bank->size() ? (*bank)[patch] : nullptr;
                lines.push_back(fmt("  patch %3d, %zu notes: ", patch, keys.size()) + describe_instrument(inst));
            }
        return lines;
    }

    std::unique_ptr<Renderer> render(const Song& song, const Options& options) override;
    std::vector<std::string> parts(const Song& s) override { return numbered_parts("Track", s.tracks); }
    bool can_tempo(const Song&) override { return true; }
};

// render.py's blocks(): loops, then the game's own fade out; over once the engine is idle and quiet.
class TengokuRenderer : public Renderer {
public:
    TengokuRenderer(TengokuRom& data, const TengokuSong& song, const Options& options) : options_(options) {
        const GameData* game = &data.game;
        bool high = options.hq;
        player_ = std::make_unique<Player>(*game, high, options.reverb);
        rate = player_->rate;
        hq = high;
        // As written: the stage scripts' tempos made pieces such as s_uma_bgm1 play
        // far too slow or fast on their own.
        sound_ = &player_->play(song.header, std::nullopt);
        base_speed_ = (double)sound_->player_speed;
    }

    bool next(std::vector<float>& out) override {
        out.clear();
        if (done_ || elapsed_ >= options_.max_seconds) return false;
        Engine& engine = *player_->engine;
        engine.mute_mask = mute;
        double want = tempo;
        if (want != speed_tempo_) {
            speed_tempo_ = want;
            engine.midi_player_set_speed(*sound_, std::max(1LL, std::min(0xFFFFLL, (long long)std::llround(base_speed_ * want))));
        }
        std::vector<double> block;
        player_->frame(block);
        size_t frames = block.size() / 2;
        double seconds = (double)frames / rate;
        elapsed_ += seconds;
        double peak = 0;
        out.resize(block.size());
        for (size_t i = 0; i < block.size(); i++) {
            out[i] = (float)block[i];
            peak = std::max(peak, std::fabs(block[i]));
        }
        if (options_.loops && !fading_ && sound_->loop_count >= options_.loops) {
            fading_ = true;
            if (!options_.fade) {
                ramp_out(out, rate);
                done_ = true;
            } else {
                engine.midi_player_fade_out_to_stop(*sound_, (long long)(options_.fade_seconds * GBA_FPS));
            }
        }
        if (engine.is_idle()) {
            quiet_ = peak < 1.5 / 128 ? quiet_ + seconds : 0.0;
            tail_ -= seconds;
            if (quiet_ >= 0.25 || tail_ <= 0) done_ = true;
        }
        return true;
    }

private:
    Options options_;
    std::unique_ptr<Player> player_;
    Engine::SoundPlayer* sound_;
    double base_speed_ = 256, speed_tempo_ = 1.0;
    bool fading_ = false, done_ = false;
    double elapsed_ = 0, quiet_ = 0, tail_ = 4.0;
};

std::unique_ptr<Renderer> TengokuRom::render(const Song& song, const Options& options) {
    return std::make_unique<TengokuRenderer>(*this, static_cast<const TengokuSong&>(song), options);
}

}  // namespace

std::unique_ptr<SoundSet> open_tengoku(const std::string& path, const Progress& progress) {
    return std::make_unique<TengokuRom>(path, progress);
}

}  // namespace gba
