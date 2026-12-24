#include "AxUdioCore.h"
#include <chrono>
#include <cstdio>
#include <mutex>
#include <new>
#include <thread>

struct AxUdioContext {
    AxUdio_SO so;
    AxUdio_ZxZipl zipl;
    AxUdio_Dek dek;
    AxUdio_audioxcard audioCard;

    std::vector<float> finalPcm;
    size_t cursor = 0;   // в сэмплах
    size_t fileSize = 0;
    AnalysisData currentAnalysis = { 0, 0.0f, 0.0f, 0 };
};

// Список живых движков — для команд с Дашборда
static std::mutex g_listMutex;
static std::vector<AxUdioContext*> g_list;

void AxUdio_WebCommand(const std::string& command, float value) {
    std::lock_guard<std::mutex> lock(g_listMutex);
    for (auto* ctx : g_list) {
        auto& d = ctx->audioCard.driver;
        if (command == "pause") { if (d.IsPaused()) d.Play(); else d.Pause(); }
        else if (command == "flush") d.Flush();
        else if (command == "set_volume") d.SetVolume(value);
    }
}

std::string AxUdio_WebStatsJson() {
    AxUdioOutputStats s;
    {
        std::lock_guard<std::mutex> lock(g_listMutex);
        if (!g_list.empty()) s = g_list.back()->audioCard.driver.Stats();
    }
#if defined(__ANDROID__)
    const char* driver = "AAudio";
#elif defined(_WIN32)
    const char* driver = "WinMM";
#else
    const char* driver = "ALSA";
#endif
    // Целые числа, чтобы запятая из локали не ломала JSON
    const int rms = static_cast<int>(s.rms * 1000.0f), peak = static_cast<int>(s.peak * 1000.0f);
    char json[192];
    std::snprintf(json, sizeof(json),
        "{\"rms\":%d.%03d,\"peak\":%d.%03d,\"bufferSize\":%zu,\"sampleRate\":44100,\"driver\":\"%s\"}",
        rms / 1000, rms % 1000, peak / 1000, peak % 1000, s.bufferedFrames, driver);
    return json;
}

extern "C" {

    // 1. Создание контекста движка и запуск HTTP-сервера с дашбордом
    AXUDIO_API void* AxUdio_Create() {
        AxUdioContext* ctx = new (std::nothrow) AxUdioContext();
        if (!ctx) return nullptr;
        {
            std::lock_guard<std::mutex> lock(g_listMutex);
            g_list.push_back(ctx);
        }
        StartAxUdioDashboard(8080); // повторный вызов ничего не делает
        return ctx;
    }

    // 2. Уничтожение контекста и очистка памяти
    AXUDIO_API void AxUdio_Destroy(void* instance) {
        if (!instance) return;
        auto ctx = static_cast<AxUdioContext*>(instance);
        bool last = false;
        {
            std::lock_guard<std::mutex> lock(g_listMutex);
            g_list.erase(std::remove(g_list.begin(), g_list.end(), ctx), g_list.end());
            last = g_list.empty();
        }
        if (last) StopAxUdioDashboard();
        delete ctx;
    }

    // 3. Получение текущих метрик анализа
    AXUDIO_API AnalysisData AxUdio_GetAnalysis(void* instance) {
        if (!instance) return AnalysisData{ 0, 0.0f, 0.0f, 0 };
        auto ctx = static_cast<AxUdioContext*>(instance);
        AnalysisData data = ctx->currentAnalysis;
        if (ctx->audioCard.driver.IsPaused()) data.isPlaying = 0;
        return data;
    }

    // 4. Открытие аудиопотока
    AXUDIO_API bool AxUdio_OpenStream(void* instance, const unsigned char* fileBytes, size_t size) {
        if (!instance || !fileBytes || size == 0) return false;
        auto ctx = static_cast<AxUdioContext*>(instance);

        ctx->audioCard.driver.Flush(); // хвост прошлого трека не нужен
        ctx->finalPcm.clear();
        ctx->cursor = 0;
        ctx->currentAnalysis = { 0, 0.0f, 0.0f, 0 };

        try {
            // 1. RAM Загрузка
            if (!ctx->so.LoadToRAM(fileBytes, size)) return false;
            // 2. Распаковка
            if (!ctx->zipl.DecompressStream(ctx->so.ramBuffer)) return false;
            // 3. Дискретизация 44100 Hz — из НАСТОЯЩЕЙ частоты файла
            if (!ctx->dek.Process44100(ctx->zipl.pcmBuffer, ctx->zipl.sampleRate)) return false;
        }
        catch (const std::bad_alloc&) {
            return false;
        }

        ctx->finalPcm = std::move(ctx->dek.resampledBuffer);
        ctx->fileSize = size;
        std::vector<float>().swap(ctx->zipl.pcmBuffer); // не держим вторую копию в памяти
        std::vector<uint8_t>().swap(ctx->so.ramBuffer);

        ctx->currentAnalysis.isPlaying = 1;
        return true;
    }

    AXUDIO_API bool AxUdio_ReadNextChunk(void* instance) {
        if (!instance) return false;
        auto ctx = static_cast<AxUdioContext*>(instance);
        auto& driver = ctx->audioCard.driver;

        if (ctx->finalPcm.empty()) {
            ctx->currentAnalysis.isPlaying = 0;
            return false;
        }

        // Всё отдано — ждём, пока доиграет хвост, чтобы Stop() его не отрезал
        if (ctx->cursor >= ctx->finalPcm.size()) {
            if (!driver.Drained()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(120)); // буфер самой карты
            ctx->currentAnalysis.isPlaying = 0;
            return false;
        }

        const size_t frames = std::min<size_t>(1024, (ctx->finalPcm.size() - ctx->cursor) / 2);
        const float* chunk = ctx->finalPcm.data() + ctx->cursor;

        // Вывод на аудиокарту: курсор двигается только на то, что реально принято
        const int accepted = ctx->audioCard.SendToAxAudioxx(chunk, frames);
        if (accepted < 0) {
            ctx->currentAnalysis.isPlaying = 0;
            return false;
        }
        if (accepted > 0) {
            ctx->currentAnalysis = AxUdio_bxxitAnalysis::Analyze(
                chunk, static_cast<size_t>(accepted) * 2, ctx->fileSize, ctx->finalPcm.size() / 2);
            ctx->cursor += static_cast<size_t>(accepted) * 2;
        }
        return true;
    }

    AXUDIO_API void AxUdio_Play(void* instance) {
        if (!instance) return;
        auto ctx = static_cast<AxUdioContext*>(instance);
        ctx->audioCard.driver.Play();
        ctx->currentAnalysis.isPlaying = ctx->finalPcm.empty() ? 0 : 1;
    }

    AXUDIO_API void AxUdio_Pause(void* instance) {
        if (!instance) return;
        static_cast<AxUdioContext*>(instance)->audioCard.driver.Pause();
    }

    AXUDIO_API void AxUdio_Stop(void* instance) {
        if (!instance) return;
        auto ctx = static_cast<AxUdioContext*>(instance);
        ctx->audioCard.driver.Stop();
        ctx->cursor = 0;
        ctx->currentAnalysis.isPlaying = 0;
    }

    AXUDIO_API void AxUdio_SetVolume(void* instance, float volume) {
        if (!instance) return;
        static_cast<AxUdioContext*>(instance)->audioCard.driver.SetVolume(volume);
    }
}
