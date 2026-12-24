// AxAudioxx — вывод звука: Android (AAudio), Linux (ALSA), Windows (WinMM)
//
// Как устроено:
//   приложение -> Write() -> кольцевой буфер -> Render() -> звуковая карта
// Render() работает в отдельном аудиопотоке без блокировок: плавная громкость,
// пауза без щелчков, мягкий лимитер. Внешние библиотеки не нужны.

#include "AxUdioCore.h"
#include <atomic>
#include <chrono>
#include <cstring>
#include <thread>

#if defined(__ANDROID__)
  #include <aaudio/AAudio.h>
#elif defined(__linux__)
  #include <dlfcn.h>
#elif defined(_WIN32)
  #ifndef NOMINMAX
  #define NOMINMAX
  #endif
  #include <windows.h>
  #include <mmsystem.h>
  #ifdef _MSC_VER
  #pragma comment(lib, "winmm.lib")
  #endif
#endif

namespace {
    constexpr int RATE = 44100;
    constexpr size_t RING_FRAMES = 8192;    // ~186 мс запаса (степень двойки)
    constexpr size_t PERIOD_FRAMES = 1024;  // порция для устройства
    constexpr float RAMP_STEP = 1.0f / 441.0f; // изменение громкости за ~10 мс

    // Мягкий лимитер: до 0.9 звук не меняется, выше плавно прижимается и не выходит за 1.0
    inline float ApplyProtection(float s) {
        const float t = 0.9f, room = 1.0f - t;
        const float a = std::fabs(s);
        if (a <= t) return s;
        const float over = a - t;
        return std::copysign(t + room * over / (over + room), s);
    }

    inline void SleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
}

struct AxUdio_AxAudioxx::Impl {
    float ring[RING_FRAMES * 2] = {};
    std::atomic<uint64_t> head{ 0 };    // сколько кадров записано
    std::atomic<uint64_t> tail{ 0 };    // сколько кадров проиграно
    std::atomic<uint64_t> flushTo{ 0 }; // всё, что раньше этой отметки, выбросить
    std::atomic<bool> paused{ false };
    std::atomic<float> volume{ 1.0f };
    std::atomic<float> rms{ 0.0f }, peak{ 0.0f };

    // только для аудиопотока
    float gain = 0.0f;
    float lastL = 0.0f, lastR = 0.0f;
    float fadeL = 0.0f, fadeR = 0.0f;
    bool starving = true;

    void Render(float* out, size_t frames) {
        uint64_t t = tail.load(std::memory_order_relaxed);
        const uint64_t h = head.load(std::memory_order_acquire);
        const uint64_t f = flushTo.load(std::memory_order_acquire);
        if (f > t) {
            t = f;
            fadeL = lastL; fadeR = lastR; // гасим хвост, чтобы не щёлкнуло
            gain = 0.0f;
        }

        const bool isPaused = paused.load(std::memory_order_relaxed);
        const float target = isPaused ? 0.0f : volume.load(std::memory_order_relaxed);
        float sum = 0.0f, top = 0.0f;

        for (size_t i = 0; i < frames; ++i) {
            if (gain < target) gain = std::min(target, gain + RAMP_STEP);
            else if (gain > target) gain = std::max(target, gain - RAMP_STEP);

            float l = 0.0f, r = 0.0f;
            const bool hold = isPaused && gain <= 0.0f; // на паузе данные не теряются
            if (!hold && t < h) {
                const size_t idx = static_cast<size_t>(t % RING_FRAMES) * 2;
                l = ring[idx] * gain;
                r = ring[idx + 1] * gain;
                ++t;
                starving = false;
            }
            else if (!hold) {
                if (!starving) { // данные кончились: плавно гасим последний сэмпл
                    starving = true;
                    fadeL = lastL; fadeR = lastR;
                }
                gain = 0.0f; // когда данные вернутся, звук нарастёт с нуля
            }

            l = ApplyProtection(l + fadeL);
            r = ApplyProtection(r + fadeR);
            fadeL *= 0.98f; fadeR *= 0.98f;
            if (std::fabs(fadeL) < 1e-5f) fadeL = 0.0f;
            if (std::fabs(fadeR) < 1e-5f) fadeR = 0.0f;

            out[i * 2] = lastL = l;
            out[i * 2 + 1] = lastR = r;
            sum += l * l + r * r;
            top = std::max(top, std::max(std::fabs(l), std::fabs(r)));
        }

        tail.store(t, std::memory_order_release);
        rms.store(std::sqrt(sum / static_cast<float>(frames * 2)), std::memory_order_relaxed);
        peak.store(top, std::memory_order_relaxed);
    }

    // =========================================================
    // 1. ANDROID (AAudio)
    // =========================================================
#if defined(__ANDROID__)
    AAudioStream* stream = nullptr;
    std::atomic<bool> dead{ false }; // например, выдернули наушники

    static aaudio_data_callback_result_t OnData(AAudioStream*, void* user, void* data, int32_t frames) {
        static_cast<Impl*>(user)->Render(static_cast<float*>(data), static_cast<size_t>(frames));
        return AAUDIO_CALLBACK_RESULT_CONTINUE;
    }
    static void OnError(AAudioStream*, void* user, aaudio_result_t) {
        static_cast<Impl*>(user)->dead = true;
    }

    bool Open() {
        if (stream && !dead) return true;
        Close();
        dead = false;

        AAudioStreamBuilder* b = nullptr;
        if (AAudio_createStreamBuilder(&b) != AAUDIO_OK) return false;
        AAudioStreamBuilder_setSampleRate(b, RATE); // без этого телефон играл на 48000 и менял тон
        AAudioStreamBuilder_setChannelCount(b, 2);
        AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_FLOAT);
        AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_NONE);
        AAudioStreamBuilder_setDataCallback(b, OnData, this);
        AAudioStreamBuilder_setErrorCallback(b, OnError, this);
        const aaudio_result_t res = AAudioStreamBuilder_openStream(b, &stream);
        AAudioStreamBuilder_delete(b);

        if (res != AAUDIO_OK) { stream = nullptr; return false; }
        if (AAudioStream_requestStart(stream) != AAUDIO_OK) { Close(); return false; }
        return true;
    }

    void Close() {
        if (!stream) return;
        AAudioStream_requestStop(stream);
        AAudioStream_close(stream);
        stream = nullptr;
    }

    // =========================================================
    // 2. LINUX (ALSA). Грузится на ходу: dev-пакет и -lasound не нужны
    // =========================================================
#elif defined(__linux__)
    void* lib = nullptr;
    void* pcm = nullptr;
    std::thread worker;
    std::atomic<bool> run{ false };
    std::atomic<bool> dead{ false };

    int (*pcmOpen)(void**, const char*, int, int) = nullptr;
    int (*pcmParams)(void*, int, int, unsigned, unsigned, int, unsigned) = nullptr;
    long (*pcmWrite)(void*, const void*, unsigned long) = nullptr;
    int (*pcmRecover)(void*, int, int) = nullptr;
    int (*pcmClose)(void*) = nullptr;

    template <class T> bool Load(T& fn, const char* name) {
        fn = reinterpret_cast<T>(dlsym(lib, name));
        return fn != nullptr;
    }

    bool Open() {
        if (run && !dead) return true;
        Close();
        dead = false;

        if (!lib) lib = dlopen("libasound.so.2", RTLD_NOW);
        if (!lib) return false;
        if (!Load(pcmOpen, "snd_pcm_open") || !Load(pcmParams, "snd_pcm_set_params") ||
            !Load(pcmWrite, "snd_pcm_writei") || !Load(pcmRecover, "snd_pcm_recover") ||
            !Load(pcmClose, "snd_pcm_close")) return false;

        if (pcmOpen(&pcm, "default", 0 /*PLAYBACK*/, 0) < 0) { pcm = nullptr; return false; }
        // S16_LE = 2, RW_INTERLEAVED = 3, задержка 100 мс
        if (pcmParams(pcm, 2, 3, 2, RATE, 1, 100000) < 0) { pcmClose(pcm); pcm = nullptr; return false; }

        run = true;
        worker = std::thread(&Impl::Loop, this);
        return true;
    }

    void Loop() {
        float mix[PERIOD_FRAMES * 2];
        int16_t out[PERIOD_FRAMES * 2];
        uint32_t seed = 1;
        while (run) {
            Render(mix, PERIOD_FRAMES);
            ToInt16(mix, out, PERIOD_FRAMES * 2, seed);

            size_t done = 0;
            while (run && done < PERIOD_FRAMES) { // дописываем до конца, ничего не теряя
                const long n = pcmWrite(pcm, out + done * 2, PERIOD_FRAMES - done);
                if (n > 0) done += static_cast<size_t>(n);
                else if (n == 0) SleepMs(1);
                else if (pcmRecover(pcm, static_cast<int>(n), 1) < 0) { dead = true; return; }
            }
        }
    }

    void Close() {
        run = false;
        if (worker.joinable()) worker.join();
        if (pcm) { pcmClose(pcm); pcm = nullptr; }
    }

    // =========================================================
    // 3. WINDOWS (WinMM API)
    // =========================================================
#elif defined(_WIN32)
    static constexpr int NUM_BUFFERS = 4;
    HWAVEOUT device = nullptr;
    HANDLE wake = nullptr;
    WAVEHDR headers[NUM_BUFFERS] = {};
    int16_t blocks[NUM_BUFFERS][PERIOD_FRAMES * 2] = {};
    std::thread worker;
    std::atomic<bool> run{ false };
    std::atomic<bool> dead{ false };

    bool Open() {
        if (run && !dead) return true;
        Close();
        dead = false;

        wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!wake) return false;
        WAVEFORMATEX wfx = { WAVE_FORMAT_PCM, 2, RATE, RATE * 4, 4, 16, 0 };
        if (waveOutOpen(&device, WAVE_MAPPER, &wfx, reinterpret_cast<DWORD_PTR>(wake), 0,
                        CALLBACK_EVENT) != MMSYSERR_NOERROR) {
            device = nullptr;
            Close();
            return false;
        }
        for (int i = 0; i < NUM_BUFFERS; ++i) {
            headers[i] = {};
            headers[i].lpData = reinterpret_cast<LPSTR>(blocks[i]);
            headers[i].dwBufferLength = sizeof(blocks[i]);
            if (waveOutPrepareHeader(device, &headers[i], sizeof(WAVEHDR)) != MMSYSERR_NOERROR) {
                Close();
                return false;
            }
            headers[i].dwFlags |= WHDR_DONE; // свободен
        }
        run = true;
        worker = std::thread(&Impl::Loop, this);
        return true;
    }

    void Loop() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        float mix[PERIOD_FRAMES * 2];
        uint32_t seed = 1;
        int next = 0;
        while (run) {
            if (!(headers[next].dwFlags & WHDR_DONE)) {
                WaitForSingleObject(wake, 50);
                continue;
            }
            Render(mix, PERIOD_FRAMES);
            ToInt16(mix, blocks[next], PERIOD_FRAMES * 2, seed);
            headers[next].dwFlags &= ~WHDR_DONE;
            if (waveOutWrite(device, &headers[next], sizeof(WAVEHDR)) != MMSYSERR_NOERROR) {
                dead = true;
                return;
            }
            next = (next + 1) % NUM_BUFFERS;
        }
    }

    void Close() {
        run = false;
        if (wake) SetEvent(wake);
        if (worker.joinable()) worker.join();
        if (device) {
            waveOutReset(device);
            for (auto& h : headers)
                if (h.dwFlags & WHDR_PREPARED) waveOutUnprepareHeader(device, &h, sizeof(WAVEHDR));
            waveOutClose(device);
            device = nullptr;
        }
        if (wake) { CloseHandle(wake); wake = nullptr; }
    }
#else
    bool Open() { return false; }
    void Close() {}
#endif

    // float -> 16 бит с дизерингом (убирает «песок» на тихих местах)
    static void ToInt16(const float* in, int16_t* out, size_t n, uint32_t& seed) {
        auto rnd = [&seed]() {
            seed = seed * 1664525u + 1013904223u;
            return static_cast<float>(seed >> 8) * (1.0f / 16777216.0f);
        };
        for (size_t i = 0; i < n; ++i) {
            float v = in[i] * 32767.0f;
            if (in[i] != 0.0f) v += rnd() - rnd(); // в полной тишине остаётся тишина
            out[i] = static_cast<int16_t>(std::lrint(std::clamp(v, -32768.0f, 32767.0f)));
        }
    }
};

AxUdio_AxAudioxx::AxUdio_AxAudioxx() : impl(new Impl()) {}

AxUdio_AxAudioxx::~AxUdio_AxAudioxx() {
    impl->Close();
#if defined(__linux__) && !defined(__ANDROID__)
    if (impl->lib) dlclose(impl->lib);
#endif
    delete impl;
}

int AxUdio_AxAudioxx::Write(const float* stereo, size_t frames) {
    if (!impl->Open()) return -1;

    const uint64_t h = impl->head.load(std::memory_order_relaxed);
    size_t space = 0;
    for (int wait = 0; wait < 10; ++wait) {
        const uint64_t used = h - impl->tail.load(std::memory_order_acquire);
        space = RING_FRAMES - static_cast<size_t>(used);
        if (space > 0) break;
        SleepMs(2);
    }

    const size_t count = std::min(space, frames);
    for (size_t i = 0; i < count; ++i) {
        const size_t idx = static_cast<size_t>((h + i) % RING_FRAMES) * 2;
        impl->ring[idx] = stereo[i * 2];
        impl->ring[idx + 1] = stereo[i * 2 + 1];
    }
    impl->head.store(h + count, std::memory_order_release);
    return static_cast<int>(count);
}

bool AxUdio_AxAudioxx::Drained() const {
    return impl->tail.load() >= impl->head.load();
}

void AxUdio_AxAudioxx::Flush() { impl->flushTo.store(impl->head.load()); }
void AxUdio_AxAudioxx::Play() { impl->paused = false; }
void AxUdio_AxAudioxx::Pause() { impl->paused = true; }
void AxUdio_AxAudioxx::Stop() { impl->paused = true; Flush(); }
bool AxUdio_AxAudioxx::IsPaused() const { return impl->paused; }

void AxUdio_AxAudioxx::SetVolume(float volume) {
    if (volume >= 0.0f) impl->volume = std::min(volume, 1.0f); // NaN сюда не пройдёт
}

AxUdioOutputStats AxUdio_AxAudioxx::Stats() const {
    AxUdioOutputStats s;
    s.rms = impl->rms;
    s.peak = impl->peak;
    const uint64_t t = std::max(impl->tail.load(), impl->flushTo.load());
    const uint64_t h = impl->head.load();
    s.bufferedFrames = h > t ? static_cast<size_t>(h - t) : 0;
    return s;
}

int AxUdio_audioxcard::SendToAxAudioxx(const float* stereo, size_t frames) {
    return driver.Write(stereo, frames);
}
