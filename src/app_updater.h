#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <atomic>
#include <mutex>
#include <string>
#include <thread>

// Lightweight read-only GitHub Releases update checker (zero persistent RAM when idle).
class AppUpdater {
public:
    ~AppUpdater();

    // Starts a one-shot background check against GitHub releases/latest.
    // Posts msgId(wParam=1 if update available else 0, lParam=0) to targetHwnd.
    void CheckAsync(HWND targetHwnd, UINT msgId);

    // Opens the GitHub Releases page in the user's default browser.
    void OpenReleasePage() const;

    void Stop();

    bool IsUpdateAvailable() const { return available_.load(); }
    std::wstring LatestTag() const;
    std::wstring ReleaseNotes() const;

private:
    std::atomic<bool> stop_{false};
    std::atomic<bool> checking_{false};
    std::atomic<bool> available_{false};

    mutable std::mutex mu_;
    std::wstring tagName_;
    std::wstring releaseNotes_;
    std::wstring releasePageUrl_ = L"https://github.com/Aphelioxe/anlik-klip/releases/latest";

    std::thread checkThread_;
};
