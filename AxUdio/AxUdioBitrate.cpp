#include "AxUdioCore.h"

AnalysisData AxUdio_bxxitAnalysis::Analyze(const float* pcm, size_t samples,
                                           size_t fileSize, size_t totalFrames) {
    AnalysisData data{};
    if (!pcm || samples == 0) return data;

    // 1. Пиковая амплитуда (Peak) и RMS
    float maxVal = 0.0f;
    double sumSquare = 0.0;
    for (size_t i = 0; i < samples; ++i) {
        maxVal = std::max(maxVal, std::fabs(pcm[i]));
        sumSquare += static_cast<double>(pcm[i]) * pcm[i];
    }
    data.peakVolume = maxVal;
    data.rmsVolume = static_cast<float>(std::sqrt(sumSquare / samples));

    // 2. Настоящий средний битрейт файла: размер в битах / длительность
    const double seconds = static_cast<double>(totalFrames) / 44100.0;
    data.bitrateKbps = seconds > 0.0 ? static_cast<int>(std::lround(fileSize * 8.0 / seconds / 1000.0)) : 0;

    data.isPlaying = 1;
    return data;
}
