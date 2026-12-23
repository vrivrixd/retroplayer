#include "playback.h"

#define INITGUID
#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>

#include <cmath>
#include <deque>
#include <mutex>

// The GUIDs, so that no import library is needed for them.
static const CLSID CLSID_Enumerator = {0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
static const IID IID_Enumerator = {0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
static const IID IID_Client = {0x1CB9AD4C, 0xDBFA, 0x4C32, {0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2}};
static const IID IID_RenderClient = {0xF294ACFC, 0x3146, 0x4483, {0xA7, 0xBF, 0xAD, 0xDC, 0xA7, 0xC2, 0x60, 0xE2}};
static const GUID FLOAT_FORMAT = {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};

#ifndef AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
#define AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM 0x80000000
#endif
#ifndef AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY
#define AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY 0x08000000
#endif

// Only one stream is open at a time: the next song's waits until the last one has closed.
static std::mutex audio_lock;

static const double AHEAD = 0.35;          // seconds rendered ahead of the sound card
static const REFERENCE_TIME LATENCY = 800000;   // 80 ms device buffer (100 ns units)

Playback::Playback(Make make, std::string channels, Events events)
    : make_(std::move(make)), channels_(std::move(channels)), events_(std::move(events)) {}

Playback::~Playback() {
    halt();
    if (thread_.joinable()) thread_.join();
}

void Playback::start() { thread_ = std::thread([this] { run(); }); }

void Playback::halt() { stopping_ = true; }

bool Playback::wait(int ms) {
    for (int waited = 0; !finished_ && waited < ms; waited += 5) Sleep(5);
    return finished_;
}

void Playback::run() {
    std::string error;
    try {
        std::unique_ptr<Renderer> r = make_();
        if (!stopping_) {
            if (events_.started) events_.started(*r);
            error = play(*r);
        }
    } catch (const std::exception& e) {
        error = e.what();
    }
    if (stopping_) error.clear();
    finished_ = true;
    if (events_.ended) events_.ended(error);
}

template <class T>
struct Com {
    T* p = nullptr;
    ~Com() { if (p) p->Release(); }
    T** put() { return &p; }
    T* operator->() { return p; }
};

std::string Playback::play(Renderer& r) {
    std::lock_guard<std::mutex> hold(audio_lock);
    if (stopping_) return "";
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    struct Uninit { ~Uninit() { CoUninitialize(); } } uninit;
    Com<IMMDeviceEnumerator> enumerator;
    Com<IMMDevice> device;
    Com<IAudioClient> client;
    Com<IAudioRenderClient> render;
    if (FAILED(CoCreateInstance(CLSID_Enumerator, nullptr, CLSCTX_ALL, IID_Enumerator, (void**)enumerator.put())) ||
        FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, device.put())) ||
        FAILED(device->Activate(IID_Client, CLSCTX_ALL, nullptr, (void**)client.put())))
        return "No sound card to play on.";
    WAVEFORMATEXTENSIBLE wf = {};
    wf.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    wf.Format.nChannels = 2;
    wf.Format.nSamplesPerSec = (DWORD)r.rate;
    wf.Format.wBitsPerSample = 32;
    wf.Format.nBlockAlign = 8;
    wf.Format.nAvgBytesPerSec = (DWORD)r.rate * 8;
    wf.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    wf.Samples.wValidBitsPerSample = 32;
    wf.dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
    wf.SubFormat = FLOAT_FORMAT;
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    struct Close { HANDLE h; ~Close() { CloseHandle(h); } } close_event{event};
    DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                  AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
    if (FAILED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, LATENCY, 0, (WAVEFORMATEX*)&wf, nullptr)))
        return fmt("The sound card would not play at %d Hz.", r.rate);
    client->SetEventHandle(event);
    UINT32 device_frames = 0;
    client->GetBufferSize(&device_frames);
    if (FAILED(client->GetService(IID_RenderClient, (void**)render.put()))) return "The sound card would not start.";

    std::deque<float> queue;              // interleaved samples, oldest first
    std::vector<float> block;
    bool rendered_all = false, running = false;
    float limit = 1.0f;
    const size_t ahead = (size_t)(r.rate * AHEAD) * 2;
    const int fade_len = std::max(1, (int)(r.rate * 0.01));
    int fade = -1;                         // frames of fade left once stopping
    long long played = 0;
    double last_tick = 0;
    auto fill_queue = [&]() {
        while (!rendered_all && queue.size() < ahead && !stopping_) {
            r.mute = parts_muted.load();
            r.tempo = tempo.load();
            bool more = r.next(block);
            apply_channels(r, block, channels_);
            float top = 0;
            for (float v : block) top = std::max(top, std::fabs(v));
            // At 100 % the samples are the ones Export WAV writes; where they would clip, playback
            // lowers itself the first time and stays at that level.
            if (top * limit > 1.0f) limit = 1.0f / top;
            for (float v : block) queue.push_back(std::min(1.0f, std::max(-1.0f, v * limit)));
            if (!more) rendered_all = true;
        }
    };
    for (;;) {
        fill_queue();
        if (stopping_ && fade < 0) fade = running ? fade_len : 0;
        if (!running && fade == 0) return "";
        UINT32 padding = 0;
        client->GetCurrentPadding(&padding);
        UINT32 room = device_frames - padding;
        bool ending = (rendered_all && queue.empty()) || fade == 0;
        if (room) {
            BYTE* data = nullptr;
            if (SUCCEEDED(render->GetBuffer(room, &data))) {
                float* out = (float*)data;
                float gain = mute ? 0.0f : volume.load();
                for (UINT32 i = 0; i < room; i++) {
                    float l = 0, rr = 0;
                    if (!queue.empty() && fade != 0) {
                        l = queue.front();
                        queue.pop_front();
                        rr = queue.front();
                        queue.pop_front();
                        played++;
                        if (capture) {
                            capture->push_back(l);
                            capture->push_back(rr);
                        }
                        float g = gain;
                        if (fade > 0) {
                            g *= (float)fade / fade_len;
                            fade--;
                        }
                        l *= g;
                        rr *= g;
                    }
                    out[2 * i] = l;
                    out[2 * i + 1] = rr;
                }
                render->ReleaseBuffer(room, 0);
            }
        }
        if (!running) {               // the device's buffer is primed: start it
            client->Start();
            running = true;
        }
        seconds_ = (double)played / r.rate;
        if (seconds_ - last_tick >= 0.5) {
            last_tick = seconds_;
            if (events_.tick) events_.tick(seconds_);
        }
        if (ending) {
            // Let what is in the device's buffer play out, then stop.
            for (int i = 0; i < 40; i++) {
                client->GetCurrentPadding(&padding);
                if (!padding) break;
                Sleep(5);
            }
            client->Stop();
            return "";
        }
        WaitForSingleObject(event, 20);
    }
}
