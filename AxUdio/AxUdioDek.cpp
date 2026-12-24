#include "AxUdioCore.h"

// AxUdio Dek — передискретизация в 44100 Гц (стерео).
// Оконный sinc (окно Блэкмана) вместо линейной интерполяции: без звона и металлического призвука.
bool AxUdio_Dek::Process44100(const std::vector<float>& pcm, int currentRate) {
    resampledBuffer.clear();
    const size_t inFrames = pcm.size() / 2;
    if (inFrames == 0 || currentRate <= 0) return false;

    if (currentRate == targetRate) {
        resampledBuffer = pcm;
        return true;
    }

    constexpr double PI = 3.14159265358979323846;
    constexpr int PHASES = 512;
    const double ratio = static_cast<double>(currentRate) / targetRate;
    // При понижении частоты режем всё выше новой половины частоты (анти-алиасинг)
    const double cutoff = std::min(1.0, 1.0 / ratio) * 0.95;
    const int half = static_cast<int>(std::ceil(24.0 / cutoff));
    const int taps = half * 2;

    // Таблица фильтра
    std::vector<float> table(static_cast<size_t>(PHASES + 1) * taps);
    for (int p = 0; p <= PHASES; ++p) {
        float* row = &table[static_cast<size_t>(p) * taps];
        double sum = 0.0;
        for (int k = 0; k < taps; ++k) {
            const double x = (k - half + 1) - static_cast<double>(p) / PHASES;
            const double a = PI * cutoff * x;
            const double sinc = std::fabs(x) < 1e-9 ? 1.0 : std::sin(a) / a;
            const double w = 0.42 + 0.5 * std::cos(PI * x / half) + 0.08 * std::cos(2.0 * PI * x / half);
            row[k] = static_cast<float>(sinc * w);
            sum += row[k];
        }
        for (int k = 0; k < taps; ++k) row[k] = static_cast<float>(row[k] / sum);
    }

    const size_t outFrames = static_cast<size_t>(inFrames / ratio);
    resampledBuffer.resize(outFrames * 2);

    for (size_t i = 0; i < outFrames; ++i) {
        const double pos = i * ratio;
        const long long base = static_cast<long long>(pos);
        const double phase = (pos - static_cast<double>(base)) * PHASES;
        const int p = static_cast<int>(phase);
        const float mix = static_cast<float>(phase - p);
        const float* a = &table[static_cast<size_t>(p) * taps];
        const float* b = a + taps;

        float l = 0.0f, r = 0.0f;
        for (int k = 0; k < taps; ++k) {
            const long long n = base + k - half + 1;
            if (n < 0 || n >= static_cast<long long>(inFrames)) continue;
            const float c = a[k] + (b[k] - a[k]) * mix;
            l += pcm[n * 2] * c;
            r += pcm[n * 2 + 1] * c;
        }
        resampledBuffer[i * 2] = l;
        resampledBuffer[i * 2 + 1] = r;
    }
    return !resampledBuffer.empty();
}
