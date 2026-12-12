#pragma once

inline constexpr int kClipSoundCount = 5;

const wchar_t* GetClipSoundName(int preset);
void PlayClipChime(int preset = 0, int volumePct = 100);
void PlayErrorTone();
