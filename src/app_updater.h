#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <atomic>
#include <mutex>
#include <string>
#include <thread>

// Lightweight GitHub Releases updater (zero persistent RAM when idle).
class AppUpdater {
public:
    ~AppUpdater();

    // Starts a one-shot background check against GitHub releases/latest.
    // Posts msgId(wParam=1 if update available else 0, lParam=0) to targetHwnd.
    void CheckAsync(HWND targetHwnd, UINT msgId);

    // Downloads the new AnlikKlip.exe, verifies SHA-256, spawns hidden updater,
    // and posts msgId(wParam=3 readyToQuit, or wParam=4 error) to targetHwnd.
    // Progress updates are posted as msgId(wParam=2, lParam=percent 0..100).
    void StartInstallAndRestart(HWND targetHwnd, UINT msgId);

    void Stop();

    bool IsUpdateAvailable() const { return available_.load(); }
    bool IsDownloading() const { return downloading_.load(); }
    std::wstring LatestTag() const;
    std::wstring LastError() const;

private:
    std::atomic<bool> stop_{false};
    std::atomic<bool> checking_{false};
    std::atomic<bool> available_{false};
    std::atomic<bool> downloading_{false};

    mutable std::mutex mu_;
    std::wstring tagName_;
    std::wstring downloadUrl_;
    std::string expectedSha256_;
    std::wstring lastError_;

    std::thread checkThread_;
    std::thread installThread_;
};
