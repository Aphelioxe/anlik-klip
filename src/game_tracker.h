#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

// Shared game detection helper used by both Discord Rich Presence and GameTracker.
// When allowFullscreenFallback is false, only known games and Steam/Epic/Riot/Xbox/GOG/Ubisoft/EA
// games are matched (no generic fullscreen fallback, preventing non-game apps from being tracked).
std::string DetectActiveGameNameUtf8(bool allowFullscreenFallback = true);

struct GamePlayStat {
    std::string gameName;
    int64_t totalSeconds = 0;
    int64_t lastPlayedEpoch = 0;
    bool playingNow = false;
};

class GameTracker {
public:
    ~GameTracker();

    void Start(std::wstring dataFilePath, std::wstring legacyFilePath = L"");
    void Stop();

    std::vector<GamePlayStat> GetStatsSnapshot() const;
    std::string CurrentPlayingGame() const;
    int64_t CurrentSessionSeconds() const;

private:
    void ThreadMain();
    void LoadFromDisk();
    void LoadSingleFileLocked(const std::wstring& path);
    void SaveToDiskLocked();

    std::wstring dataPath_;
    std::wstring legacyPath_;
    std::thread thread_;
    std::atomic<bool> stop_{false};
    std::mutex wakeMutex_;
    std::condition_variable wakeCv_;

    mutable std::mutex dataMutex_;
    struct Entry {
        int64_t totalSeconds = 0;
        int64_t lastPlayedEpoch = 0;
    };
    std::unordered_map<std::string, Entry> stats_;
    std::string currentGame_;
    int64_t currentSessionSec_ = 0;
    bool dirty_ = false;
};
