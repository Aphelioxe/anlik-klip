#include "sound_fx.h"
#include "config.h"
#include "com_ptr.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <mmsystem.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <shlobj.h>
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
    writeU32(16, 16);
    writeU16(20, 1);
    writeU16(22, 1);
    writeU32(24, sampleRate);
    writeU32(28, sampleRate * 2);
    writeU16(32, 2);
    writeU16(34, 16);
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
        case 2: { // Pop / Tık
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
        case 4: // Kısa Bip
            addNote(0.00, 880.00, 0.34, 22.0, 0.06, 0.0);
            break;
        case 0:
        default: // Klasik Çıng
            addNote(0.00, 1046.50, 0.34, 14.0);
            addNote(0.075, 1567.98, 0.42, 10.5);
            break;
    }
    return pcm;
}

bool LoadWavPcm16Mono44k(const std::wstring& path, std::vector<int16_t>& outPcm, uint32_t& outSr) {
    outPcm.clear();
    outSr = 44100;
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD sz = GetFileSize(h, nullptr);
    if (sz < 44 || sz > 8 * 1024 * 1024) { CloseHandle(h); return false; }
    std::vector<uint8_t> data(sz);
    DWORD rd = 0;
    bool ok = ReadFile(h, data.data(), sz, &rd, nullptr) && rd == sz;
    CloseHandle(h);
    if (!ok || memcmp(data.data(), "RIFF", 4) != 0 || memcmp(data.data() + 8, "WAVE", 4) != 0) return false;

    uint16_t ch = 1, bps = 16, fmt = 1;
    uint32_t sr = 44100;
    size_t pos = 12;
    size_t pcmOff = 0, pcmSz = 0;
    while (pos + 8 <= data.size()) {
        uint32_t csz = 0;
        memcpy(&csz, data.data() + pos + 4, 4);
        if (pos + 8 + csz > data.size()) break;
        if (memcmp(data.data() + pos, "fmt ", 4) == 0 && csz >= 16) {
            memcpy(&fmt, data.data() + pos + 8, 2);
            memcpy(&ch, data.data() + pos + 10, 2);
            memcpy(&sr, data.data() + pos + 12, 4);
            memcpy(&bps, data.data() + pos + 22, 2);
        } else if (memcmp(data.data() + pos, "data", 4) == 0) {
            pcmOff = pos + 8;
            pcmSz = csz;
            break;
        }
        pos += 8 + csz + (csz & 1);
    }
    if (fmt != 1 || bps != 16 || ch == 0 || pcmOff == 0 || pcmSz < 2) return false;
    outSr = sr;
    size_t frames = pcmSz / (sizeof(int16_t) * ch);
    outPcm.resize(frames);
    const int16_t* src = reinterpret_cast<const int16_t*>(data.data() + pcmOff);
    for (size_t i = 0; i < frames; ++i) {
        int32_t sum = 0;
        for (uint16_t c = 0; c < ch; ++c) sum += src[i * ch + c];
        outPcm[i] = static_cast<int16_t>(sum / ch);
    }
    return !outPcm.empty();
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

std::wstring GetCustomSoundsDir() {
    PWSTR localApp = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &localApp)) && localApp) {
        std::wstring dir = std::wstring(localApp) + L"\\AnlikKlip\\sesler";
        CoTaskMemFree(localApp);
        return dir;
    }
    return GetExeDirectory() + L"\\sesler";
}

std::vector<std::wstring> ListCustomSoundFiles() {
    std::vector<std::wstring> list;
    std::wstring pat = GetCustomSoundsDir() + L"\\*.wav";
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(pat.c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
                list.emplace_back(fd.cFileName);
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    std::sort(list.begin(), list.end(), [](const std::wstring& a, const std::wstring& b) {
        return _wcsicmp(a.c_str(), b.c_str()) < 0;
    });
    return list;
}

std::wstring FormatCustomSoundLabel(const std::wstring& fileName) {
    std::wstring stem = fileName;
    size_t dot = stem.find_last_of(L'.');
    if (dot != std::wstring::npos) stem.resize(dot);
    if (stem.size() > 16) stem = stem.substr(0, 15) + L"…";
    return stem;
}

bool ImportCustomSoundToWav(const std::wstring& srcPath, std::wstring& outFileName, std::wstring& outErr) {
    outFileName.clear();
    outErr.clear();

    std::wstring dir = GetCustomSoundsDir();
    if (!EnsureDirectoryExists(dir)) {
        outErr = L"Sesler klasörü oluşturulamadı.";
        return false;
    }

    size_t sl = srcPath.find_last_of(L"\\/");
    std::wstring base = (sl != std::wstring::npos) ? srcPath.substr(sl + 1) : srcPath;
    size_t dot = base.find_last_of(L'.');
    std::wstring stem = (dot != std::wstring::npos) ? base.substr(0, dot) : base;
    if (stem.empty()) stem = L"ozel_ses";
    for (wchar_t& c : stem) {
        if (c == L'\\' || c == L'/' || c == L':' || c == L'*' || c == L'?' || c == L'"' || c == L'<' || c == L'>' || c == L'|') {
            c = L'_';
        }
    }

    ComPtr<IMFSourceReader> sr;
    HRESULT hr = MFCreateSourceReaderFromURL(srcPath.c_str(), nullptr, sr.Put());
    if (FAILED(hr) || !sr) {
        outErr = L"Ses dosyası açılamadı.";
        return false;
    }

    sr->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
    hr = sr->SetStreamSelection(MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE);
    if (FAILED(hr)) {
        outErr = L"Dosyada ses akışı bulunamadı.";
        return false;
    }

    ComPtr<IMFMediaType> outMt;
    MFCreateMediaType(outMt.Put());
    outMt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    outMt->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
    outMt->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 1);
    outMt->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 44100);
    outMt->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    hr = sr->SetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr, outMt.Get());
    if (FAILED(hr)) {
        outErr = L"Ses formatı dönüştürülemedi.";
        return false;
    }

    constexpr size_t kMaxSamples = 44100 * 4; // up to 4 seconds
    std::vector<int16_t> pcm;
    pcm.reserve(44100);

    while (pcm.size() < kMaxSamples) {
        DWORD streamIdx = 0, flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> sample;
        hr = sr->ReadSample(MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, &streamIdx, &flags, &ts, sample.Put());
        if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) break;
        if (!sample) continue;
        ComPtr<IMFMediaBuffer> buf;
        if (SUCCEEDED(sample->ConvertToContiguousBuffer(buf.Put())) && buf) {
            BYTE* ptr = nullptr;
            DWORD len = 0;
            if (SUCCEEDED(buf->Lock(&ptr, nullptr, &len)) && ptr && len >= 2) {
                size_t cnt = len / sizeof(int16_t);
                size_t take = std::min(cnt, kMaxSamples - pcm.size());
                const int16_t* s = reinterpret_cast<const int16_t*>(ptr);
                pcm.insert(pcm.end(), s, s + take);
                buf->Unlock();
            }
        }
    }

    if (pcm.size() < 400) {
        outErr = L"Ses dosyası çok kısa veya boş.";
        return false;
    }

    std::vector<uint8_t> wav = BuildWavPcm16(pcm, 44100);
    std::wstring dstName = stem + L".wav";
    std::wstring dstPath = dir + L"\\" + dstName;
    HANDLE hFile = CreateFileW(dstPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        outErr = L"Ses dosyası kaydedilemedi.";
        return false;
    }
    DWORD wr = 0;
    bool ok = WriteFile(hFile, wav.data(), static_cast<DWORD>(wav.size()), &wr, nullptr) && wr == wav.size();
    CloseHandle(hFile);
    if (!ok) {
        DeleteFileW(dstPath.c_str());
        outErr = L"Diske yazma hatası.";
        return false;
    }

    outFileName = dstName;
    return true;
}

void PlayClipChime(int preset, int volumePct, const std::wstring& customFileName) {
    if (volumePct <= 0) return;
    double gain = static_cast<double>(std::max(0, std::min(200, volumePct))) / 100.0;

    std::vector<int16_t> pcm;
    uint32_t sr = 44100;
    bool loadedCustom = false;
    if (!customFileName.empty()) {
        std::wstring path = GetCustomSoundsDir() + L"\\" + customFileName;
        loadedCustom = LoadWavPcm16Mono44k(path, pcm, sr);
    }
    if (!loadedCustom) {
        int p = std::max(0, std::min(kClipSoundCount - 1, preset));
        pcm = SynthPresetPcm(p);
        sr = 44100;
    }

    if (std::abs(gain - 1.0) > 0.001) {
        for (int16_t& s : pcm) {
            double v = static_cast<double>(s) * gain;
            if (v > 32767.0) v = 32767.0;
            if (v < -32768.0) v = -32768.0;
            s = static_cast<int16_t>(v);
        }
    }

    PlaySoundW(nullptr, nullptr, 0);
    g_lastChimeWav = BuildWavPcm16(pcm, sr);
    PlaySoundW(reinterpret_cast<LPCWSTR>(g_lastChimeWav.data()), nullptr, SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
}

void PlayErrorTone() {
    const auto& wav = GetErrorWav();
    PlaySoundW(reinterpret_cast<LPCWSTR>(wav.data()), nullptr, SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
}
