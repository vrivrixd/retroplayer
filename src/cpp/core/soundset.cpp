#include "soundset.h"

#include <windows.h>

#include <cmath>
#include <mutex>

Song* SoundSet::add(std::unique_ptr<Song> song) {
    std::string name = song->name;
    int n = 1;
    while (by_name.count(song->name)) {
        n++;
        song->name = fmt("%s (%d)", name.c_str(), n);
    }
    Song* raw = song.get();
    by_name[raw->name] = raw;
    songs.push_back(std::move(song));
    return raw;
}

std::string user_file(const std::string& name) { return path_join(exe_folder(), name); }

std::string& switch_keys_path() {
    static std::string path;
    return path;
}

// ------------------------------------------------------------------ resources

static std::mutex resource_lock;

// "snes_profiles.json" -> SNES_PROFILES_JSON, as data/resources.rc names it
static std::string resource_id(const std::string& name) {
    std::string id = upper(name);
    for (char& c : id)
        if (c == '.') c = '_';
    return id;
}

const std::string& resource(const std::string& name) {
    static std::map<std::string, std::string> loaded;
    std::lock_guard<std::mutex> hold(resource_lock);
    auto it = loaded.find(name);
    if (it != loaded.end()) return it->second;
    std::string text;
    // Built in as RCDATA named like the file (upper case, as resource names are).
    HRSRC found = FindResourceW(nullptr, widen(resource_id(name)).c_str(), (LPCWSTR)RT_RCDATA);
    if (found) {
        HGLOBAL h = LoadResource(nullptr, found);
        DWORD n = SizeofResource(nullptr, found);
        const char* p = (const char*)LockResource(h);
        if (p) text.assign(p, n);
    } else {
        // Next to the program (while developing).
        std::string beside = path_join(path_join(exe_folder(), "data"), name);
        if (file_exists(beside)) text = read_text(beside);
    }
    return loaded[name] = text;
}

const Json& resource_json(const std::string& name) {
    static std::map<std::string, Json> parsed;
    static std::mutex lock;
    const std::string& text = resource(name);
    std::lock_guard<std::mutex> hold(lock);
    auto it = parsed.find(name);
    if (it != parsed.end()) return it->second;
    Json j;
    try {
        if (!text.empty()) j = Json::parse(text);
    } catch (...) {
    }
    return parsed[name] = j;
}

// ---------------------------------------------------------------------- cache

static std::mutex cache_lock;

Json cache_get(const std::string& key) {
    std::lock_guard<std::mutex> hold(cache_lock);
    Json all = Json::load(user_file("retro_player_cache.json"));
    return all[key];
}

bool cache_lookup(const std::string& key, Json& value) {
    std::lock_guard<std::mutex> hold(cache_lock);
    Json all = Json::load(user_file("retro_player_cache.json"));
    if (!all.has(key)) return false;
    value = all[key];
    return true;
}

void cache_put(const std::string& key, const Json& value) {
    std::lock_guard<std::mutex> hold(cache_lock);
    std::string path = user_file("retro_player_cache.json");
    Json all = Json::load(path);
    if (!all.is_object()) all = Json::object();
    all.set(key, value);
    std::string text = all.dump();
    write_file(path, text.data(), text.size());
}

// ---------------------------------------------------------------------- audio

void apply_channels(const Renderer& r, std::vector<float>& block, const std::string& channels) {
    if (channels != "mono" || r.native_channels) return;
    for (size_t i = 0; i + 1 < block.size(); i += 2) {
        float m = (block[i] + block[i + 1]) * 0.5f;
        block[i] = block[i + 1] = m;
    }
}

std::vector<float> render_all(Renderer& r, const std::string& channels) {
    std::vector<float> all, block;
    bool more = true;
    while (more) {
        more = r.next(block);
        apply_channels(r, block, channels);
        all.insert(all.end(), block.begin(), block.end());
    }
    return all;
}

bool write_wav(const std::string& path, const std::vector<float>& audio, int rate, bool normalize) {
    float peak = 0;
    for (float v : audio) peak = std::max(peak, std::fabs(v));
    double gain = normalize && peak > 1.0f ? 1.0 / peak : 1.0;
    size_t frames = audio.size() / 2;
    std::vector<u8> out(44 + frames * 4);
    u8* h = out.data();
    auto w32 = [&](int at, u32 v) { memcpy(h + at, &v, 4); };
    auto w16 = [&](int at, u16 v) { memcpy(h + at, &v, 2); };
    memcpy(h, "RIFF", 4);
    w32(4, u32(36 + frames * 4));
    memcpy(h + 8, "WAVEfmt ", 8);
    w32(16, 16);
    w16(20, 1);
    w16(22, 2);
    w32(24, (u32)rate);
    w32(28, (u32)rate * 4);
    w16(32, 4);
    w16(34, 16);
    memcpy(h + 36, "data", 4);
    w32(40, u32(frames * 4));
    s16* pcm = (s16*)(h + 44);
    for (size_t i = 0; i < frames * 2; i++) {
        double v = audio[i] * gain * 32767.0;
        v = v < -32768 ? -32768 : v > 32767 ? 32767 : v;
        pcm[i] = (s16)v;   // truncation toward zero, as numpy's astype does
    }
    return write_file(path, out.data(), out.size());
}

std::unique_ptr<Renderer> make_renderer(SoundSet& set, const Song& song, const Options& options) {
    auto r = set.render(song, options);
    r->mute = options.mute;
    r->tempo = options.tempo;
    return r;
}

void ramp_out(std::vector<float>& block, int rate) {
    size_t frames = block.size() / 2, n = std::min(frames, (size_t)std::max(1, rate / 100));
    for (size_t i = 0; i < n; i++) {
        float g = (float)(n - 1 - i) / (float)n;
        size_t f = frames - n + i;
        block[2 * f] *= g;
        block[2 * f + 1] *= g;
    }
}

bool fade_block(std::vector<double>& block, int rate, double t0, double length) {
    size_t n = block.size() / 2;
    double t = t0;
    for (size_t i = 0; i < n; i++) {
        t = t0 + (double)i / rate;
        double g = std::min(1.0, std::max(0.0, 1.0 - t / length));
        block[2 * i] *= g;
        block[2 * i + 1] *= g;
    }
    return n && t >= length;
}

std::vector<std::string> numbered_parts(const std::string& word, int count) {
    std::vector<std::string> out;
    for (int i = 0; i < std::min(count, 32); i++) out.push_back(word + fmt(" %d", i + 1));
    return out;
}
