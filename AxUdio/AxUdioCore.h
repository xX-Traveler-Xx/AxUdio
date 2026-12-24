#pragma once

#include <vector>
#include <string>
#include <cstdint>
#include <cstddef>
#include <cmath>
#include <cstdlib>
#include <algorithm> // Обязательно для std::clamp и std::min/std::max

#if defined(_WIN32)
  #ifdef AXUDIO_EXPORTS
    #define AXUDIO_API __declspec(dllexport)
  #else
    #define AXUDIO_API __declspec(dllimport)
  #endif
#else
  #define AXUDIO_API __attribute__((visibility("default")))
#endif

// Структура для обмена данными с C#
struct AnalysisData {
    int bitrateKbps;
    float peakVolume;
    float rmsVolume;
    int isPlaying; // 1 — играет, 0 — конец трека или пауза
};

// Метрики реального выхода (для Дашборда)
struct AxUdioOutputStats {
    float rms = 0.0f;
    float peak = 0.0f;
    size_t bufferedFrames = 0;
};

// Объявления классов подсистем

// Вывод звука. Формат всегда один: float, стерео, 44100 Гц
class AxUdio_AxAudioxx {
public:
    struct Impl;

    AxUdio_AxAudioxx();
    ~AxUdio_AxAudioxx();
    AxUdio_AxAudioxx(const AxUdio_AxAudioxx&) = delete;
    AxUdio_AxAudioxx& operator=(const AxUdio_AxAudioxx&) = delete;

    // Возвращает, сколько кадров принято (ждёт не дольше ~20 мс), -1 — нет звукового устройства
    int Write(const float* stereo, size_t frames);
    bool Drained() const;   // всё ли доиграно
    void Flush();           // выбросить буфер
    void Play();
    void Pause();
    void Stop();
    bool IsPaused() const;
    void SetVolume(float volume);
    AxUdioOutputStats Stats() const;

private:
    Impl* impl;
};

class AxUdio_audioxcard {
public:
    AxUdio_AxAudioxx driver;
    int SendToAxAudioxx(const float* stereo, size_t frames);
};

class AxUdio_bxxitAnalysis {
public:
    static AnalysisData Analyze(const float* pcm, size_t samples, size_t fileSize, size_t totalFrames);
};

class AxUdio_Dek {
public:
    static constexpr int targetRate = 44100;
    std::vector<float> resampledBuffer;
    bool Process44100(const std::vector<float>& pcm, int currentRate);
};

class AxUdio_SO {
public:
    std::vector<uint8_t> ramBuffer;
    bool LoadToRAM(const uint8_t* fileData, size_t size);
};

class AxUdio_ZxZipl {
public:
    std::vector<float> pcmBuffer; // всегда стерео
    int sampleRate = 0;           // настоящая частота файла
    bool DecompressStream(const std::vector<uint8_t>& rawBuffer);
};

// Связь Дашборда с движком
void AxUdio_WebCommand(const std::string& command, float value);
std::string AxUdio_WebStatsJson();
void StartAxUdioDashboard(int port = 8080);
void StopAxUdioDashboard();

// C-обертка для экспорта в C# / сторонние клиенты
extern "C" {
    AXUDIO_API void* AxUdio_Create();
    AXUDIO_API void AxUdio_Destroy(void* instance);

    AXUDIO_API bool AxUdio_OpenStream(void* instance, const unsigned char* fileBytes, size_t size);
    AXUDIO_API bool AxUdio_ReadNextChunk(void* instance);
    AXUDIO_API AnalysisData AxUdio_GetAnalysis(void* instance);

    // Функции управления воспроизведением
    AXUDIO_API void AxUdio_Play(void* instance);
    AXUDIO_API void AxUdio_Pause(void* instance);
    AXUDIO_API void AxUdio_Stop(void* instance);
    AXUDIO_API void AxUdio_SetVolume(void* instance, float volume);
}
