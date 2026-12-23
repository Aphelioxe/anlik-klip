#include "game_tracker.h"
#include "config.h" // EnsureDirectoryExists
#include "com_ptr.h" // Logger

#include <unordered_set>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <cwctype>

namespace {

std::string WideToUtf8(const std::wstring& ws) {
    if (ws.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
    std::string out(n > 0 ? static_cast<size_t>(n) : 0, '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), static_cast<int>(ws.size()), &out[0], n, nullptr, nullptr);
    return out;
}

std::wstring ToLowerWide(std::wstring s) {
    for (wchar_t& c : s) c = static_cast<wchar_t>(towlower(c));
    return s;
}

bool IsIgnoredNonGameExe(const wchar_t* exeName) {
    static constexpr const wchar_t* kIgnored[] = {
        L"explorer.exe", L"ShellExperienceHost.exe", L"SearchHost.exe", L"StartMenuExperienceHost.exe",
        L"LockApp.exe", L"ApplicationFrameHost.exe", L"SystemSettings.exe", L"Taskmgr.exe",
        L"AnlikKlip.exe", L"Discord.exe", L"DiscordPTB.exe", L"DiscordCanary.exe",
        L"chrome.exe", L"msedge.exe", L"firefox.exe", L"opera.exe", L"brave.exe", L"vivaldi.exe",
        L"Code.exe", L"Antigravity.exe", L"Cursor.exe", L"devenv.exe", L"WindowsTerminal.exe",
        L"cmd.exe", L"powershell.exe", L"pwsh.exe", L"notepad.exe",
        L"Spotify.exe", L"obs64.exe", L"obs32.exe", L"vlc.exe", L"mpv.exe",
        L"steam.exe", L"steamwebhelper.exe", L"EpicGamesLauncher.exe", L"EpicWebHelper.exe",
        L"RiotClientServices.exe", L"RiotClientUx.exe", L"RiotClientUxRender.exe",
        L"Battle.net.exe", L"EADesktop.exe", L"EABackgroundService.exe", L"upc.exe",
        L"GalaxyClient.exe", L"LeagueClientUxRender.exe"
    };
    for (const wchar_t* ig : kIgnored) {
        if (_wcsicmp(exeName, ig) == 0) return true;
    }
    return false;
}

std::wstring GetExeFullPathForHwnd(HWND hwnd) {
    if (!hwnd) return {};
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (!pid) return {};
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) return {};
    wchar_t path[MAX_PATH] = {};
    DWORD len = MAX_PATH;
    std::wstring full;
    if (QueryFullProcessImageNameW(hProc, 0, path, &len) && len > 0) {
        full.assign(path, len);
    }
    CloseHandle(hProc);
    return full;
}

bool HasIgnoredHelperSubstr(const std::wstring& lowerPath) {
    return lowerPath.find(L"crashreport") != std::wstring::npos ||
           lowerPath.find(L"crashhandler") != std::wstring::npos ||
           lowerPath.find(L"unitycrashhandler") != std::wstring::npos ||
           lowerPath.find(L"easyanticheat") != std::wstring::npos ||
           lowerPath.find(L"battleye") != std::wstring::npos ||
           lowerPath.find(L"cefsubprocess") != std::wstring::npos ||
           lowerPath.find(L"webhelper") != std::wstring::npos ||
           lowerPath.find(L"redist") != std::wstring::npos ||
           lowerPath.find(L"wallpaper_engine") != std::wstring::npos ||
           lowerPath.find(L"soundpad") != std::wstring::npos ||
           lowerPath.find(L"lossless scaling") != std::wstring::npos ||
           lowerPath.find(L"obs studio") != std::wstring::npos ||
           lowerPath.find(L"blender") != std::wstring::npos;
}

std::string DetectGameFromInstallPath(const std::wstring& fullPath) {
    if (fullPath.empty()) return {};
    std::wstring lower = ToLowerWide(fullPath);
    if (HasIgnoredHelperSubstr(lower)) return {};

    static constexpr const wchar_t* kMarkers[] = {
        L"\\steamapps\\common\\",
        L"\\epic games\\",
        L"\\riot games\\",
        L"\\xboxgames\\",
        L"\\gog galaxy\\games\\",
        L"\\ubisoft game launcher\\games\\",
        L"\\ea games\\"
    };

    for (const wchar_t* marker : kMarkers) {
        size_t pos = lower.find(marker);
        if (pos == std::wstring::npos) continue;
        size_t start = pos + wcslen(marker);
        size_t end = fullPath.find_first_of(L"\\/", start);
        if (end == std::wstring::npos || end <= start) continue;
        std::wstring folder = fullPath.substr(start, end - start);
        std::wstring fl = ToLowerWide(folder);
        if (fl == L"steamworks shared" || fl == L"riot client" || fl == L"launcher" ||
            fl == L"directxredist" || fl == L"wallpaper engine") {
            return {};
        }
        if (fl == L"garrysmod") return "Garry's Mod";
        if (fl == L"elden ring") return "Elden Ring";
        if (fl == L"league of legends") return "League of Legends";
        if (fl == L"valorant") return "Valorant";
        if (folder.size() > 36) folder.resize(36);
        return WideToUtf8(folder);
    }
    return {};
}

std::string KnownGameFromWindow(HWND hwnd, std::wstring* outExeName = nullptr) {
    std::wstring fullPath = GetExeFullPathForHwnd(hwnd);
    if (fullPath.empty()) return {};
    size_t sl = fullPath.find_last_of(L"\\/");
    std::wstring exeName = (sl != std::wstring::npos) ? fullPath.substr(sl + 1) : fullPath;
    if (outExeName) *outExeName = exeName;
    if (exeName.empty()) return {};

    auto eq = [&](const wchar_t* s) { return _wcsicmp(exeName.c_str(), s) == 0; };
    if (eq(L"ApplicationFrameHost.exe")) {
        wchar_t title[256] = {};
        if (GetWindowTextW(hwnd, title, 256) > 0 && wcscmp(title, L"Roblox") == 0) {
            return "Roblox";
        }
        return {};
    }
    if (IsIgnoredNonGameExe(exeName.c_str())) return {};

    // Well-known standalone / launcher games
    if (eq(L"RobloxPlayerBeta.exe") || eq(L"RobloxStudioBeta.exe") || eq(L"RobloxPlayerLauncher.exe")) return "Roblox";
    if (eq(L"VALORANT-Win64-Shipping.exe") || eq(L"VALORANT.exe")) return "Valorant";
    if (eq(L"League of Legends.exe") || eq(L"LeagueClientUx.exe")) return "League of Legends";
    if (eq(L"cs2.exe") || eq(L"csgo.exe")) return "Counter-Strike 2";
    if (eq(L"osu!.exe")) return "osu!";
    if (eq(L"javaw.exe") || eq(L"Minecraft.Windows.exe")) {
        wchar_t title[256] = {};
        if (GetWindowTextW(hwnd, title, 256) > 0) {
            std::wstring wt(title);
            if (wt.find(L"Minecraft") != std::wstring::npos || wt.find(L"Lunar") != std::wstring::npos ||
                wt.find(L"Badlion") != std::wstring::npos || wt.find(L"Feather") != std::wstring::npos) {
                return "Minecraft";
            }
        }
        return eq(L"Minecraft.Windows.exe") ? "Minecraft" : std::string{};
    }
    if (eq(L"FortniteClient-Win64-Shipping.exe")) return "Fortnite";
    if (eq(L"r5apex.exe") || eq(L"r5apex_dx12.exe")) return "Apex Legends";
    if (eq(L"GTA5.exe") || eq(L"GTA5_Enhanced.exe")) return "GTA V";
    if (_wcsnicmp(exeName.c_str(), L"FiveM", 5) == 0) return "FiveM";
    if (eq(L"RocketLeague.exe")) return "Rocket League";
    if (eq(L"Overwatch.exe")) return "Overwatch 2";
    if (eq(L"dota2.exe")) return "Dota 2";
    if (eq(L"TslGame.exe")) return "PUBG";
    if (eq(L"RainbowSix.exe") || eq(L"RainbowSix_BE.exe") || eq(L"RainbowSix_Vulkan.exe")) return "Rainbow Six Siege";
    if (eq(L"GenshinImpact.exe")) return "Genshin Impact";
    if (eq(L"StarRail.exe")) return "Honkai: Star Rail";
    if (eq(L"ZenlessZoneZero.exe")) return "Zenless Zone Zero";
    if (eq(L"Wow.exe") || eq(L"WowClassic.exe")) return "World of Warcraft";
    if (eq(L"Hearthstone.exe")) return "Hearthstone";
    if (eq(L"Diablo IV.exe")) return "Diablo IV";
    if (eq(L"FC24.exe") || eq(L"FC25.exe") || eq(L"FC26.exe")) return "EA Sports FC";
    if (eq(L"EscapeFromTarkov.exe")) return "Escape from Tarkov";
    if (eq(L"TS4_x64.exe") || eq(L"TS4.exe")) return "The Sims 4";

    // Automatically detect any Steam / Epic / Riot / Xbox / GOG / Ubisoft / EA game from install path
    return DetectGameFromInstallPath(fullPath);
}

} // namespace

std::string DetectActiveGameNameUtf8(bool allowFullscreenFallback) {
    HWND fg = GetForegroundWindow();
    std::wstring fgExe;
    if (fg) {
        std::string known = KnownGameFromWindow(fg, &fgExe);
        if (!known.empty()) return known;

        if (allowFullscreenFallback && !fgExe.empty() && !IsIgnoredNonGameExe(fgExe.c_str())) {
            LONG_PTR style = GetWindowLongPtrW(fg, GWL_STYLE);
            if ((style & WS_CAPTION) == 0) {
                RECT wr{}, mr{};
                HMONITOR hMon = MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST);
                MONITORINFO mi{};
                mi.cbSize = sizeof(mi);
                if (GetWindowRect(fg, &wr) && GetMonitorInfoW(hMon, &mi)) {
                    mr = mi.rcMonitor;
                    int ww = wr.right - wr.left;
                    int wh = wr.bottom - wr.top;
                    int mw = mr.right - mr.left;
                    int mh = mr.bottom - mr.top;
                    if (mw > 0 && mh > 0 && ww >= mw && wh >= mh) {
                        size_t dot = fgExe.find_last_of(L'.');
                        std::wstring stem = (dot != std::wstring::npos) ? fgExe.substr(0, dot) : fgExe;
                        if (stem.size() > 28) stem.resize(28);
                        return WideToUtf8(stem);
                    }
                }
            }
        }
    }

    // Check visible top-level windows too (so Alt-Tabbing to Discord/browser still detects the running game)
    struct EnumState {
        std::string game;
        std::unordered_set<DWORD> rejected; // bu taramada oyun olmadığı anlaşılan süreçler
    } st;
    EnumWindows([](HWND hwnd, LPARAM lParam) -> BOOL {
        if (!IsWindowVisible(hwnd)) return TRUE;
        auto& state = *reinterpret_cast<EnumState*>(lParam);
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (state.rejected.count(pid)) return TRUE;
        std::wstring exe;
        std::string g = KnownGameFromWindow(hwnd, &exe);
        if (!g.empty()) {
            state.game = std::move(g);
            return FALSE;
        }
        // Sonucu pencere başlığına bağlı süreçlerde her pencereye ayrı bakılır
        if (_wcsicmp(exe.c_str(), L"ApplicationFrameHost.exe") != 0 && _wcsicmp(exe.c_str(), L"javaw.exe") != 0 &&
            _wcsicmp(exe.c_str(), L"Minecraft.Windows.exe") != 0) {
            state.rejected.insert(pid);
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&st));
    return st.game;
}

GameTracker::~GameTracker() {
    Stop();
}

void GameTracker::Start(std::wstring dataFilePath, std::wstring legacyFilePath) {
    Stop();
    dataPath_ = std::move(dataFilePath);
    legacyPath_ = std::move(legacyFilePath);
    if (!dataPath_.empty()) {
        size_t sl = dataPath_.find_last_of(L"\\/");
        if (sl != std::wstring::npos) {
            EnsureDirectoryExists(dataPath_.substr(0, sl));
        }
    }
    LoadFromDisk();
    stop_.store(false);
    thread_ = std::thread(&GameTracker::ThreadMain, this);
}

void GameTracker::Stop() {
    stop_.store(true);
    wakeCv_.notify_all();
    if (thread_.joinable()) {
        thread_.join();
    }
    std::lock_guard<std::mutex> lk(dataMutex_);
    if (dirty_) {
        SaveToDiskLocked();
        dirty_ = false;
    }
}

void GameTracker::LoadSingleFileLocked(const std::wstring& path) {
    if (path.empty()) return;
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD sz = GetFileSize(h, nullptr);
    std::string raw;
    if (sz > 0 && sz < 4 * 1024 * 1024) {
        raw.resize(sz);
        DWORD rd = 0;
        if (!ReadFile(h, &raw[0], sz, &rd, nullptr)) raw.clear();
        else raw.resize(rd);
    }
    CloseHandle(h);

    size_t pos = 0;
    while (pos < raw.size()) {
        size_t eol = raw.find('\n', pos);
        if (eol == std::string::npos) eol = raw.size();
        std::string line = raw.substr(pos, eol - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        pos = eol + 1;

        size_t t1 = line.find('\t');
        size_t t2 = (t1 != std::string::npos) ? line.find('\t', t1 + 1) : std::string::npos;
        if (t1 == std::string::npos || t2 == std::string::npos) continue;
        std::string name = line.substr(0, t1);
        if (name.empty()) continue;
        long long sec = _atoi64(line.substr(t1 + 1, t2 - t1 - 1).c_str());
        long long last = _atoi64(line.substr(t2 + 1).c_str());
        if (sec > 0) {
            auto& e = stats_[name];
            e.totalSeconds = std::max<int64_t>(e.totalSeconds, sec);
            e.lastPlayedEpoch = std::max<int64_t>(e.lastPlayedEpoch, last);
        }
    }
}

void GameTracker::LoadFromDisk() {
    std::lock_guard<std::mutex> lk(dataMutex_);
    stats_.clear();
    if (!legacyPath_.empty() && _wcsicmp(legacyPath_.c_str(), dataPath_.c_str()) != 0) {
        LoadSingleFileLocked(legacyPath_);
    }
    if (!dataPath_.empty()) {
        LoadSingleFileLocked(dataPath_ + L".bak");
        LoadSingleFileLocked(dataPath_);
    }
    // If legacy file had entries not yet in AppData primary file, persist immediately
    if (!stats_.empty() && !dataPath_.empty() &&
        GetFileAttributesW(dataPath_.c_str()) == INVALID_FILE_ATTRIBUTES) {
        SaveToDiskLocked();
    }
}

void GameTracker::SaveToDiskLocked() {
    if (dataPath_.empty()) return;
    std::string buf;
    buf.reserve(stats_.size() * 48);
    for (const auto& kv : stats_) {
        if (kv.second.totalSeconds <= 0) continue;
        char num[64] = {};
        snprintf(num, sizeof(num), "\t%lld\t%lld\n",
            static_cast<long long>(kv.second.totalSeconds),
            static_cast<long long>(kv.second.lastPlayedEpoch));
        buf += kv.first;
        buf += num;
    }

    if (GetFileAttributesW(dataPath_.c_str()) != INVALID_FILE_ATTRIBUTES) {
        CopyFileW(dataPath_.c_str(), (dataPath_ + L".bak").c_str(), FALSE);
    }
    std::wstring tmp = dataPath_ + L".tmp";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD wr = 0;
    bool ok = buf.empty() || (WriteFile(h, buf.data(), static_cast<DWORD>(buf.size()), &wr, nullptr) && wr == buf.size());
    CloseHandle(h);
    if (ok) {
        MoveFileExW(tmp.c_str(), dataPath_.c_str(), MOVEFILE_REPLACE_EXISTING);
    } else {
        DeleteFileW(tmp.c_str());
    }
}

void GameTracker::ThreadMain() {
    auto lastTick = std::chrono::steady_clock::now();
    auto lastSave = lastTick;

    while (!stop_.load()) {
        {
            std::unique_lock<std::mutex> lk(wakeMutex_);
            wakeCv_.wait_for(lk, std::chrono::seconds(5), [this] { return stop_.load(); });
        }
        if (stop_.load()) break;

        auto now = std::chrono::steady_clock::now();
        int64_t elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - lastTick).count();
        lastTick = now;
        if (elapsed <= 0 || elapsed > 20) elapsed = 5;

        // Strict game-only detection (no generic fullscreen fallback)
        std::string game = DetectActiveGameNameUtf8(false);
        const int64_t epoch = static_cast<int64_t>(std::time(nullptr));

        std::lock_guard<std::mutex> lk(dataMutex_);
        const bool gameChanged = (game != currentGame_);
        if (gameChanged) {
            currentGame_ = game;
            currentSessionSec_ = 0;
            if (dirty_) {
                SaveToDiskLocked();
                dirty_ = false;
                lastSave = now;
            }
        }
        if (!game.empty()) {
            auto& e = stats_[game];
            e.totalSeconds += elapsed;
            e.lastPlayedEpoch = epoch;
            currentSessionSec_ += elapsed;
            dirty_ = true;
        }
        if (dirty_ && std::chrono::duration_cast<std::chrono::seconds>(now - lastSave).count() >= 60) {
            SaveToDiskLocked();
            dirty_ = false;
            lastSave = now;
        }
    }
}

std::vector<GamePlayStat> GameTracker::GetStatsSnapshot() const {
    std::lock_guard<std::mutex> lk(dataMutex_);
    std::vector<GamePlayStat> out;
    out.reserve(stats_.size());
    for (const auto& kv : stats_) {
        if (kv.second.totalSeconds <= 0) continue;
        GamePlayStat st;
        st.gameName = kv.first;
        st.totalSeconds = kv.second.totalSeconds;
        st.lastPlayedEpoch = kv.second.lastPlayedEpoch;
        st.playingNow = (!currentGame_.empty() && kv.first == currentGame_);
        out.push_back(std::move(st));
    }
    std::sort(out.begin(), out.end(), [](const GamePlayStat& a, const GamePlayStat& b) {
        if (a.playingNow != b.playingNow) return a.playingNow > b.playingNow;
        if (a.totalSeconds != b.totalSeconds) return a.totalSeconds > b.totalSeconds;
        return a.gameName < b.gameName;
    });
    return out;
}

std::string GameTracker::CurrentPlayingGame() const {
    std::lock_guard<std::mutex> lk(dataMutex_);
    return currentGame_;
}

int64_t GameTracker::CurrentSessionSeconds() const {
    std::lock_guard<std::mutex> lk(dataMutex_);
    return currentSessionSec_;
}
