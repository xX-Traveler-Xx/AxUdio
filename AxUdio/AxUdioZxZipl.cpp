// AxUdio ZxZipl — декодирование.
//   WAV — свой разбор, работает везде.
//   MP3 и другие сжатые — системный декодер: Windows (Media Foundation), Android (MediaCodec).
//   Выход всегда: float, стерео, настоящая частота файла в sampleRate.

#if defined(_WIN32)
  #ifndef NOMINMAX
  #define NOMINMAX
  #endif
  #include <windows.h>
  #include <mfapi.h>
  #include <mfidl.h>
  #include <mfreadwrite.h>
  #include <mferror.h>
  #include <shlwapi.h>
  #ifdef _MSC_VER
  #pragma comment(lib, "mfplat.lib")
  #pragma comment(lib, "mfreadwrite.lib")
  #pragma comment(lib, "mfuuid.lib")
  #pragma comment(lib, "shlwapi.lib")
  #pragma comment(lib, "ole32.lib")
  #endif
#elif defined(__ANDROID__)
  #include <media/NdkMediaCodec.h>
  #include <media/NdkMediaExtractor.h>
  #include <media/NdkMediaDataSource.h>
  #include <cstdio>
#endif

#include "AxUdioCore.h"
#include <cstring>

#if defined(__MINGW32__)
// В заголовках MinGW этого объявления нет, хотя в системной mfplat.dll функция есть
extern "C" HRESULT WINAPI MFCreateMFByteStreamOnStream(IStream*, IMFByteStream**);
#endif

namespace {
    uint32_t U16(const uint8_t* p) { return p[0] | (p[1] << 8); }
    uint32_t U32(const uint8_t* p) { return U16(p) | (U16(p + 2) << 16); }

    // Битый сэмпл не должен превращаться в треск
    float Clean(float v) { return std::isfinite(v) ? std::clamp(v, -4.0f, 4.0f) : 0.0f; }

    // Приводим любое число каналов к стерео
    void PushFrame(std::vector<float>& out, const float* s, int ch) {
        float l = s[0], r = ch > 1 ? s[1] : s[0];
        if (ch >= 6) { // 5.1: центр и тылы подмешиваем с запасом по уровню
            l = (s[0] + 0.707f * s[2] + 0.707f * s[4]) * 0.414f;
            r = (s[1] + 0.707f * s[2] + 0.707f * s[5]) * 0.414f;
        }
        out.push_back(Clean(l));
        out.push_back(Clean(r));
    }

    bool DecodeWav(const std::vector<uint8_t>& raw, std::vector<float>& out, int& rate) {
        const size_t size = raw.size();
        const uint8_t* d = raw.data();
        uint32_t format = 0, bits = 0, align = 0;
        int ch = 0;
        const uint8_t* data = nullptr;
        size_t dataSize = 0;

        for (size_t pos = 12; pos + 8 <= size;) {
            const uint8_t* c = d + pos;
            const size_t len = U32(c + 4);
            const size_t avail = std::min(len, size - pos - 8);
            if (std::memcmp(c, "fmt ", 4) == 0 && avail >= 16) {
                format = U16(c + 8);
                ch = static_cast<int>(U16(c + 10));
                rate = static_cast<int>(U32(c + 12));
                align = U16(c + 20);
                bits = U16(c + 22);
                if (format == 0xFFFE && avail >= 40) format = U16(c + 32); // EXTENSIBLE
            }
            else if (std::memcmp(c, "data", 4) == 0) {
                data = c + 8;
                dataSize = avail;
            }
            pos += 8 + avail + (avail & 1);
        }

        const uint32_t bytes = bits / 8;
        const bool pcm = format == 1 && (bits == 8 || bits == 16 || bits == 24 || bits == 32);
        const bool flt = format == 3 && (bits == 32 || bits == 64);
        if (!data || (!pcm && !flt) || ch < 1 || ch > 32 || rate < 4000 || rate > 768000 ||
            align < bytes * ch) return false;

        const size_t frames = dataSize / align;
        out.reserve(frames * 2);
        float frame[32];
        for (size_t i = 0; i < frames; ++i) {
            for (int k = 0; k < ch; ++k) {
                const uint8_t* p = data + i * align + k * bytes;
                float v = 0.0f;
                if (flt && bits == 32) std::memcpy(&v, p, 4);
                else if (flt) { double x; std::memcpy(&x, p, 8); v = static_cast<float>(x); }
                else if (bits == 8) v = (static_cast<int>(p[0]) - 128) / 128.0f;
                else {
                    uint32_t u = 0;
                    for (uint32_t b = 0; b < bytes; ++b) u |= static_cast<uint32_t>(p[b]) << (8 * b + 32 - bits);
                    v = static_cast<float>(static_cast<int32_t>(u) / 2147483648.0);
                }
                frame[k] = v;
            }
            PushFrame(out, frame, ch);
        }
        return !out.empty();
    }

#if defined(_WIN32)
    template <class T> void Release(T*& p) { if (p) { p->Release(); p = nullptr; } }

    bool DecodeSystem(const std::vector<uint8_t>& raw, std::vector<float>& out, int& rate) {
        if (raw.size() > 0x7FFFFFFFu) return false;
        const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(MFStartup(MF_VERSION))) {
            if (SUCCEEDED(com)) CoUninitialize();
            return false;
        }

        IStream* mem = SHCreateMemStream(raw.data(), static_cast<UINT>(raw.size()));
        IMFByteStream* bytes = nullptr;
        IMFSourceReader* reader = nullptr;
        IMFMediaType* want = nullptr;
        const DWORD audio = static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM);
        UINT32 ch = 0, hz = 0;

        // Чистый тип «float»: без копирования параметров сжатого формата
        bool ok = mem &&
            SUCCEEDED(MFCreateMFByteStreamOnStream(mem, &bytes)) &&
            SUCCEEDED(MFCreateSourceReaderFromByteStream(bytes, nullptr, &reader)) &&
            SUCCEEDED(MFCreateMediaType(&want)) &&
            SUCCEEDED(want->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio)) &&
            SUCCEEDED(want->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_Float)) &&
            SUCCEEDED(reader->SetCurrentMediaType(audio, nullptr, want));

        auto readFormat = [&]() {
            IMFMediaType* real = nullptr;
            if (FAILED(reader->GetCurrentMediaType(audio, &real))) return false;
            const bool good = SUCCEEDED(real->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &ch)) &&
                              SUCCEEDED(real->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &hz));
            Release(real);
            return good && ch >= 1 && ch <= 32 && hz > 0;
        };
        ok = ok && readFormat();

        while (ok) {
            DWORD flags = 0;
            IMFSample* sample = nullptr;
            if (FAILED(reader->ReadSample(audio, 0, nullptr, &flags, nullptr, &sample))) break;
            if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) ok = readFormat();
            if (ok && sample) {
                IMFMediaBuffer* buf = nullptr;
                if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf))) {
                    BYTE* p = nullptr;
                    DWORD len = 0;
                    if (SUCCEEDED(buf->Lock(&p, nullptr, &len))) {
                        const float* f = reinterpret_cast<const float*>(p);
                        for (size_t i = 0; i + ch <= len / sizeof(float); i += ch) PushFrame(out, f + i, ch);
                        buf->Unlock();
                    }
                    Release(buf);
                }
            }
            Release(sample);
            if (flags & (MF_SOURCE_READERF_ENDOFSTREAM | MF_SOURCE_READERF_ERROR)) break;
        }

        Release(want);
        Release(reader);
        Release(bytes);
        Release(mem);
        MFShutdown();
        if (SUCCEEDED(com)) CoUninitialize();
        rate = static_cast<int>(hz);
        return ok && !out.empty();
    }

#elif defined(__ANDROID__)
    ssize_t ReadAt(void* user, off64_t off, void* dst, size_t n) {
        const auto& v = *static_cast<const std::vector<uint8_t>*>(user);
        if (off < 0 || static_cast<size_t>(off) >= v.size()) return -1;
        n = std::min(n, v.size() - static_cast<size_t>(off));
        std::memcpy(dst, v.data() + off, n);
        return static_cast<ssize_t>(n);
    }
    ssize_t GetSize(void* user) { return static_cast<ssize_t>(static_cast<const std::vector<uint8_t>*>(user)->size()); }
    void CloseSource(void*) {}

    bool DecodeSystem(const std::vector<uint8_t>& raw, std::vector<float>& out, int& rate) {
        AMediaDataSource* src = AMediaDataSource_new();
        AMediaDataSource_setUserdata(src, const_cast<std::vector<uint8_t>*>(&raw));
        AMediaDataSource_setReadAt(src, ReadAt);
        AMediaDataSource_setGetSize(src, GetSize);
        AMediaDataSource_setClose(src, CloseSource);

        AMediaExtractor* ex = AMediaExtractor_new();
        AMediaCodec* codec = nullptr;
        int32_t ch = 0, hz = 0, encoding = 2; // 2 = PCM 16 бит, 4 = float

        if (AMediaExtractor_setDataSourceCustom(ex, src) == AMEDIA_OK) {
            const size_t tracks = AMediaExtractor_getTrackCount(ex);
            for (size_t i = 0; i < tracks && !codec; ++i) {
                AMediaFormat* fmt = AMediaExtractor_getTrackFormat(ex, i);
                const char* mime = nullptr;
                if (AMediaFormat_getString(fmt, AMEDIAFORMAT_KEY_MIME, &mime) && std::strncmp(mime, "audio/", 6) == 0) {
                    AMediaExtractor_selectTrack(ex, i);
                    AMediaFormat_getInt32(fmt, AMEDIAFORMAT_KEY_CHANNEL_COUNT, &ch);
                    AMediaFormat_getInt32(fmt, AMEDIAFORMAT_KEY_SAMPLE_RATE, &hz);
                    codec = AMediaCodec_createDecoderByType(mime);
                    if (codec && (AMediaCodec_configure(codec, fmt, nullptr, nullptr, 0) != AMEDIA_OK ||
                                  AMediaCodec_start(codec) != AMEDIA_OK)) {
                        AMediaCodec_delete(codec);
                        codec = nullptr;
                    }
                }
                AMediaFormat_delete(fmt);
            }
        }

        bool inputDone = false, outputDone = false;
        int idle = 0;
        while (codec && !outputDone && idle < 500) { // защита от вечного цикла
            if (!inputDone) {
                const ssize_t in = AMediaCodec_dequeueInputBuffer(codec, 5000);
                if (in >= 0) {
                    size_t cap = 0;
                    uint8_t* buf = AMediaCodec_getInputBuffer(codec, in, &cap);
                    const ssize_t n = AMediaExtractor_readSampleData(ex, buf, cap);
                    inputDone = n < 0;
                    AMediaCodec_queueInputBuffer(codec, in, 0, inputDone ? 0 : n,
                        inputDone ? 0 : AMediaExtractor_getSampleTime(ex),
                        inputDone ? AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM : 0);
                    if (!inputDone) AMediaExtractor_advance(ex);
                }
            }

            AMediaCodecBufferInfo info;
            const ssize_t o = AMediaCodec_dequeueOutputBuffer(codec, &info, 5000);
            if (o >= 0) {
                idle = 0;
                size_t cap = 0;
                const uint8_t* buf = AMediaCodec_getOutputBuffer(codec, o, &cap);
                if (buf && info.size > 0 && ch >= 1 && ch <= 32) {
                    const size_t bytes = encoding == 4 ? 4 : 2;
                    const size_t frames = info.size / (bytes * ch);
                    float frame[32];
                    for (size_t i = 0; i < frames; ++i) {
                        for (int k = 0; k < ch; ++k) {
                            const uint8_t* p = buf + info.offset + (i * ch + k) * bytes;
                            if (bytes == 4) std::memcpy(&frame[k], p, 4);
                            else { int16_t s; std::memcpy(&s, p, 2); frame[k] = s / 32768.0f; }
                        }
                        PushFrame(out, frame, ch);
                    }
                }
                outputDone = (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0;
                AMediaCodec_releaseOutputBuffer(codec, o, false);
            }
            else if (o == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
                AMediaFormat* f = AMediaCodec_getOutputFormat(codec);
                AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_CHANNEL_COUNT, &ch);
                AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_SAMPLE_RATE, &hz);
                AMediaFormat_getInt32(f, "pcm-encoding", &encoding);
                AMediaFormat_delete(f);
            }
            else if (inputDone) ++idle;
        }

        if (codec) { AMediaCodec_stop(codec); AMediaCodec_delete(codec); }
        AMediaExtractor_delete(ex);
        AMediaDataSource_delete(src);
        rate = hz;
        return outputDone && !out.empty();
    }
#else
    // Linux: системного MP3-декодера нет
    bool DecodeSystem(const std::vector<uint8_t>&, std::vector<float>&, int&) { return false; }
#endif
}

bool AxUdio_ZxZipl::DecompressStream(const std::vector<uint8_t>& rawBuffer) {
    pcmBuffer.clear();
    sampleRate = 0;
    if (rawBuffer.size() < 12) return false;

    const bool wav = std::memcmp(rawBuffer.data(), "RIFF", 4) == 0 &&
                     std::memcmp(rawBuffer.data() + 8, "WAVE", 4) == 0;
    if (wav && DecodeWav(rawBuffer, pcmBuffer, sampleRate)) return true;

    pcmBuffer.clear();
    return DecodeSystem(rawBuffer, pcmBuffer, sampleRate);
}
