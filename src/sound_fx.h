#pragma once

#include <string>
#include <vector>

inline constexpr int kClipSoundCount = 5;

const wchar_t* GetClipSoundName(int preset);
std::wstring GetCustomSoundsDir();
std::vector<std::wstring> ListCustomSoundFiles();
std::wstring FormatCustomSoundLabel(const std::wstring& fileName);
bool ImportCustomSoundToWav(const std::wstring& srcPath, std::wstring& outFileName, std::wstring& outErr);
void PlayClipChime(int preset = 0, int volumePct = 100, const std::wstring& customFileName = L"");
void PlayErrorTone();
