// AAC (ADTS) streams, as Rhythm Heaven Megamix keeps them, decoded with Windows' own Media
// Foundation AAC decoder (ctr.py uses FFmpeg's through PyAV).
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <shlwapi.h>

#include <vector>

#include "../core/common.h"

namespace ctr {

namespace {

template <class T>
struct Com {
    T* p = nullptr;
    ~Com() {
        if (p) p->Release();
    }
    T** operator&() { return &p; }
    T* operator->() { return p; }
};

void check(HRESULT hr, const char* what) {
    if (FAILED(hr)) throw Error(fmt("could not decode the AAC stream (%s, error 0x%08lX)", what, (unsigned long)hr));
}

// MFCreateMFByteStreamOnStream is in mfplat.dll (Windows 7 on) but not in MinGW's headers.
HRESULT byte_stream_on(IStream* stream, IMFByteStream** out) {
    using Fn = HRESULT(WINAPI*)(IStream*, IMFByteStream**);
    static Fn fn = (Fn)(void*)GetProcAddress(GetModuleHandleW(L"mfplat.dll"), "MFCreateMFByteStreamOnStream");
    return fn ? fn(stream, out) : E_NOTIMPL;
}

}  // namespace

std::vector<std::vector<float>> decode_aac(const u8* data, size_t size, long long& rate) {
    HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    check(MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET), "MFStartup");
    std::vector<std::vector<float>> out;
    try {
        Com<IStream> stream;
        stream.p = SHCreateMemStream(data, (UINT)size);
        if (!stream.p) throw Error("could not decode the AAC stream (out of memory)");
        Com<IMFByteStream> bytes;
        check(byte_stream_on(stream.p, &bytes), "byte stream");
        Com<IMFAttributes> battr;
        if (SUCCEEDED(bytes->QueryInterface(IID_PPV_ARGS(&battr)))) battr->SetString(MF_BYTESTREAM_CONTENT_TYPE, L"audio/aac");
        Com<IMFSourceReader> reader;
        check(MFCreateSourceReaderFromByteStream(bytes.p, nullptr, &reader), "source reader");
        Com<IMFMediaType> want;
        check(MFCreateMediaType(&want), "media type");
        want->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        want->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_Float);
        check(reader->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr, want.p), "float output");
        Com<IMFMediaType> got;
        check(reader->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, &got), "output type");
        UINT32 channels = 0, hz = 0;
        got->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &channels);
        got->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &hz);
        if (!channels) throw Error("could not decode the AAC stream (no channels)");
        rate = hz ? hz : 32000;
        out.resize(channels);
        for (;;) {
            DWORD flags = 0;
            Com<IMFSample> sample;
            check(reader->ReadSample((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, nullptr, &flags, nullptr, &sample), "read");
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
            if (!sample.p) continue;
            Com<IMFMediaBuffer> buffer;
            check(sample->ConvertToContiguousBuffer(&buffer), "buffer");
            BYTE* p = nullptr;
            DWORD len = 0;
            check(buffer->Lock(&p, nullptr, &len), "lock");
            const float* f = (const float*)p;
            size_t frames = len / (4 * channels);
            for (size_t i = 0; i < frames; i++)
                for (UINT32 c = 0; c < channels; c++) out[c].push_back(f[i * channels + c]);
            buffer->Unlock();
        }
    } catch (...) {
        MFShutdown();
        if (SUCCEEDED(co)) CoUninitialize();
        throw;
    }
    MFShutdown();
    if (SUCCEEDED(co)) CoUninitialize();
    return out;
}

}  // namespace ctr
