#include "sound_fx.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <mmsystem.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace {

std::vector<uint8_t> BuildWavPcm16(const std::vector<int16_t>& samples, uint32_t sampleRate) {
    uint32_t dataBytes = static_cast<uint32_t>(samples.size() * sizeof(int16_t));
    uint32_t fileSize = 36 + dataBytes;
    std::vector<uint8_t> wav(44 + dataBytes);

    auto writeU32 = [&](size_t off, uint32_t v) { memcpy(wav.data() + off, &v, 4); };
    auto writeU16 = [&](size_t off, uint16_t v) { memcpy(wav.data() + off, &v, 2); };

    memcpy(wav.data() + 0, "RIFF", 4);
    writeU32(4, fileSize);
    memcpy(wav.data() + 8, "WAVE", 4);
    memcpy(wav.data() + 12, "fmt ", 4);
    writeU32(16, 16);            // PCM fmt chunk size
    writeU16(20, 1);             // PCM format
    writeU16(22, 1);             // mono
    writeU32(24, sampleRate);
    writeU32(28, sampleRate * 2);
    writeU16(32, 2);             // block align
    writeU16(34, 16);            // bits per sample
    memcpy(wav.data() + 36, "data", 4);
    writeU32(40, dataBytes);
    if (dataBytes > 0) {
        memcpy(wav.data() + 44, samples.data(), dataBytes);
    }
    return wav;
}

std::vector<int16_t> SynthPresetPcm(int preset) {
    constexpr uint32_t sr = 44100;
    constexpr double kPi = 3.14159265358979323846;

    double durSec = 0.34;
    if (preset == 1) durSec = 0.50;
    else if (preset == 2) durSec = 0.18;
    else if (preset == 3) durSec = 0.42;
    else if (preset == 4) durSec = 0.14;

    const size_t n = static_cast<size_t>(sr * durSec);
    std::vector<int16_t> pcm(n, 0);

    auto addNote = [&](double startSec, double freqHz, double amp, double decayRate, double h2 = 0.16, double h3 = 0.04) {
        size_t startIdx = static_cast<size_t>(startSec * sr);
        for (size_t i = startIdx; i < n; ++i) {
            double t = static_cast<double>(i - startIdx) / sr;
            double attack = (t < 0.004) ? (t / 0.004) : 1.0;
            double env = attack * std::exp(-decayRate * t);
            double s = std::sin(2.0 * kPi * freqHz * t) * (1.0 - h2 - h3) +
                       std::sin(2.0 * kPi * (freqHz * 2.0) * t) * h2 +
                       std::sin(2.0 * kPi * (freqHz * 3.0) * t) * h3;
            double cur = static_cast<double>(pcm[i]) + s * env * amp * 32767.0;
            if (cur > 32767.0) cur = 32767.0;
            if (cur < -32768.0) cur = -32768.0;
            pcm[i] = static_cast<int16_t>(cur);
        }
    };

    switch (preset) {
        case 1: // Yumuşak Zil (E5 -> B5 -> E6)
            addNote(0.00, 659.25, 0.28, 7.5, 0.10, 0.02);
            addNote(0.07, 987.77, 0.26, 6.8, 0.08, 0.02);
            addNote(0.14, 1318.51, 0.30, 5.8, 0.06, 0.01);
            break;
        case 2: { // Pop / Tık (short pitch-up bubble pop + sparkle)
            for (size_t i = 0; i < n; ++i) {
                double t = static_cast<double>(i) / sr;
                double attack = (t < 0.003) ? (t / 0.003) : 1.0;
                double env = attack * std::exp(-24.0 * t);
                double f = 480.0 + 900.0 * std::min(1.0, t / 0.05);
                double s = std::sin(2.0 * kPi * f * t);
                double v = s * env * 0.45 * 32767.0;
                pcm[i] = static_cast<int16_t>(std::max(-32768.0, std::min(32767.0, v)));
            }
            addNote(0.045, 1760.0, 0.18, 22.0, 0.05, 0.0);
            break;
        }
        case 3: // Oyun Başarı (C5 -> E5 -> G5 -> C6)
            addNote(0.00, 523.25, 0.24, 16.0, 0.18, 0.05);
            addNote(0.065, 659.25, 0.24, 16.0, 0.18, 0.05);
            addNote(0.130, 783.99, 0.26, 15.0, 0.18, 0.05);
            addNote(0.195, 1046.50, 0.36, 9.5, 0.14, 0.04);
            break;
        case 4: // Kısa Bip (minimalist soft ping A5)
            addNote(0.00, 880.00, 0.34, 22.0, 0.06, 0.0);
            break;
        case 0:
        default: // Klasik Çıng (C6 -> G6)
            addNote(0.00, 1046.50, 0.34, 14.0);
            addNote(0.075, 1567.98, 0.42, 10.5);
            break;
    }
    return pcm;
}

const std::vector<uint8_t>& GetErrorWav() {
    static const std::vector<uint8_t> wav = []() {
        constexpr uint32_t sr = 44100;
        constexpr double durSec = 0.24;
        const size_t n = static_cast<size_t>(sr * durSec);
        std::vector<int16_t> pcm(n, 0);
        constexpr double kPi = 3.14159265358979323846;

        auto addTone = [&](double startSec, double endSec, double freqHz) {
            size_t s0 = static_cast<size_t>(startSec * sr);
            size_t s1 = std::min(n, static_cast<size_t>(endSec * sr));
            for (size_t i = s0; i < s1; ++i) {
                double t = static_cast<double>(i - s0) / sr;
                double env = std::exp(-12.0 * t);
                double v = std::sin(2.0 * kPi * freqHz * t) * env * 0.30 * 32767.0;
                pcm[i] = static_cast<int16_t>(v);
            }
        };
        addTone(0.00, 0.10, 330.0);
        addTone(0.11, 0.23, 247.0);
        return BuildWavPcm16(pcm, sr);
    }();
    return wav;
}

std::vector<uint8_t> g_lastChimeWav;

} // namespace

const wchar_t* GetClipSoundName(int preset) {
    switch (preset) {
        case 1: return L"Yumuşak Zil";
        case 2: return L"Pop / Tık";
        case 3: return L"Oyun Başarı";
        case 4: return L"Kısa Bip";
        case 0:
        default: return L"Klasik Çıng";
    }
}

void PlayClipChime(int preset, int volumePct) {
    if (volumePct <= 0) return;
    int p = std::max(0, std::min(kClipSoundCount - 1, preset));
    double gain = static_cast<double>(std::max(0, std::min(200, volumePct))) / 100.0;

    std::vector<int16_t> pcm = SynthPresetPcm(p);
    if (std::abs(gain - 1.0) > 0.001) {
        for (int16_t& s : pcm) {
            double v = static_cast<double>(s) * gain;
            if (v > 32767.0) v = 32767.0;
            if (v < -32768.0) v = -32768.0;
            s = static_cast<int16_t>(v);
        }
    }

    PlaySoundW(nullptr, nullptr, 0);
    g_lastChimeWav = BuildWavPcm16(pcm, 44100);
    PlaySoundW(reinterpret_cast<LPCWSTR>(g_lastChimeWav.data()), nullptr, SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
}

void PlayErrorTone() {
    const auto& wav = GetErrorWav();
    PlaySoundW(reinterpret_cast<LPCWSTR>(wav.data()), nullptr, SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
}
