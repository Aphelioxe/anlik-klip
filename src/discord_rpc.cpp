#include "discord_rpc.h"
#include "com_ptr.h" // Logger

#include <cstdio>
#include <ctime>
#include <vector>

namespace {

std::string WideToUtf8(const std::wstring& ws) {
    if (ws.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
    std::string out(n > 0 ? static_cast<size_t>(n) : 0, '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), static_cast<int>(ws.size()), &out[0], n, nullptr, nullptr);
    return out;
}

std::string JsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

bool IsIgnoredNonGameExe(const wchar_t* exeName) {
    static constexpr const wchar_t* kIgnored[] = {
        L"explorer.exe", L"ShellExperienceHost.exe", L"SearchHost.exe", L"StartMenuExperienceHost.exe",
        L"LockApp.exe", L"ApplicationFrameHost.exe", L"SystemSettings.exe", L"Taskmgr.exe",
        L"AnlikKlip.exe", L"Discord.exe", L"DiscordPTB.exe", L"DiscordCanary.exe",
        L"chrome.exe", L"msedge.exe", L"firefox.exe", L"opera.exe", L"brave.exe",
        L"Code.exe", L"Antigravity.exe", L"Cursor.exe", L"devenv.exe", L"WindowsTerminal.exe",
        L"cmd.exe", L"powershell.exe", L"pwsh.exe", L"notepad.exe", L"Taskmgr.exe",
        L"Spotify.exe", L"obs64.exe", L"vlc.exe", L"mpv.exe",
        L"steam.exe", L"steamwebhelper.exe", L"EpicGamesLauncher.exe",
        L"RiotClientServices.exe", L"RiotClientUx.exe"
    };
    for (const wchar_t* ig : kIgnored) {
        if (_wcsicmp(exeName, ig) == 0) return true;
    }
    return false;
}

std::wstring GetExeNameForHwnd(HWND hwnd) {
    if (!hwnd) return {};
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (!pid) return {};
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) return {};
    wchar_t path[MAX_PATH] = {};
    DWORD len = MAX_PATH;
    std::wstring exeName;
    if (QueryFullProcessImageNameW(hProc, 0, path, &len) && len > 0) {
        std::wstring full(path, len);
        size_t sl = full.find_last_of(L"\\/");
        exeName = (sl != std::wstring::npos) ? full.substr(sl + 1) : full;
    }
    CloseHandle(hProc);
    return exeName;
}

std::string KnownGameFromWindow(HWND hwnd, std::wstring* outExeName = nullptr) {
    std::wstring exeName = GetExeNameForHwnd(hwnd);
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

    if (eq(L"RobloxPlayerBeta.exe") || eq(L"RobloxStudioBeta.exe") || eq(L"RobloxPlayerLauncher.exe")) return "Roblox";
    if (eq(L"VALORANT-Win64-Shipping.exe") || eq(L"VALORANT.exe")) return "Valorant";
    if (eq(L"League of Legends.exe")) return "League of Legends";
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
    if (eq(L"GTA5.exe") || eq(L"FiveM.exe") || eq(L"FiveM_GTAProcess.exe")) return eq(L"GTA5.exe") ? "GTA V" : "FiveM";
    if (eq(L"RocketLeague.exe")) return "Rocket League";
    if (eq(L"Overwatch.exe")) return "Overwatch 2";
    if (eq(L"dota2.exe")) return "Dota 2";
    if (eq(L"TslGame.exe")) return "PUBG";
    if (eq(L"RainbowSix.exe") || eq(L"RainbowSix_BE.exe") || eq(L"RainbowSix_Vulkan.exe")) return "Rainbow Six Siege";
    return {};
}

std::string DetectActiveGameNameUtf8() {
    HWND fg = GetForegroundWindow();
    std::wstring fgExe;
    if (fg) {
        std::string known = KnownGameFromWindow(fg, &fgExe);
        if (!known.empty()) return known;

        // Fallback: only report unrecognized foreground executables if true fullscreen (no caption)
        if (!fgExe.empty() && !IsIgnoredNonGameExe(fgExe.c_str())) {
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

    // If foreground window is a non-game app (e.g. user Alt-Tabbed to Discord), still detect running visible games
    std::string bgGame;
    EnumWindows([](HWND hwnd, LPARAM lParam) -> BOOL {
        if (!IsWindowVisible(hwnd)) return TRUE;
        std::string g = KnownGameFromWindow(hwnd);
        if (!g.empty()) {
            *reinterpret_cast<std::string*>(lParam) = std::move(g);
            return FALSE;
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&bgGame));
    return bgGame;
}

const char* kAppIconUrl = "https://raw.githubusercontent.com/Aphelioxe/anlik-klip/main/assets/anlikklip.png";

const char* GameIconUrl(const std::string& gameName) {
    if (gameName == "Roblox") return "https://upload.wikimedia.org/wikipedia/commons/3/38/Roblox_2022_Logo.png";
    if (gameName == "Valorant") return "https://media.valorant-api.com/gamemodes/96bd3920-4f36-d026-2b28-c683eb0bcac5/displayicon.png";
    if (gameName == "League of Legends") return "https://ddragon.leagueoflegends.com/cdn/14.24.1/img/profileicon/29.png";
    if (gameName == "Counter-Strike 2") return "https://shared.fastly.steamstatic.com/store_item_assets/steam/apps/730/header.jpg";
    if (gameName == "Dota 2") return "https://shared.fastly.steamstatic.com/store_item_assets/steam/apps/570/header.jpg";
    if (gameName == "Apex Legends") return "https://shared.fastly.steamstatic.com/store_item_assets/steam/apps/1172470/header.jpg";
    if (gameName == "GTA V" || gameName == "FiveM") return "https://shared.fastly.steamstatic.com/store_item_assets/steam/apps/271590/header.jpg";
    if (gameName == "PUBG") return "https://shared.fastly.steamstatic.com/store_item_assets/steam/apps/578080/header.jpg";
    if (gameName == "Rainbow Six Siege") return "https://shared.fastly.steamstatic.com/store_item_assets/steam/apps/359550/header.jpg";
    if (gameName == "Overwatch 2") return "https://shared.fastly.steamstatic.com/store_item_assets/steam/apps/2357570/header.jpg";
    if (gameName == "Rocket League") return "https://shared.fastly.steamstatic.com/store_item_assets/steam/apps/252950/header.jpg";
    if (gameName == "Minecraft") return "https://upload.wikimedia.org/wikipedia/commons/8/84/Minecraft_Logo_%28higher_quality%29.png";
    if (gameName == "Fortnite") return "https://upload.wikimedia.org/wikipedia/commons/7/7c/Fortnite_F_lettermark_logo.png";
    if (gameName == "osu!") return "https://upload.wikimedia.org/wikipedia/commons/2/29/Osu%21_logo_2024.png";
    return kAppIconUrl;
}

} // namespace

DiscordRpc::~DiscordRpc() {
    Stop();
}

void DiscordRpc::Start(std::string clientId, StateProvider stateProvider) {
    Stop();
    if (clientId.empty()) return;
    clientId_ = std::move(clientId);
    stateProvider_ = std::move(stateProvider);
    stop_.store(false);
    {
        std::lock_guard<std::mutex> lk(wakeMutex_);
        wakeFlag_ = false;
    }
    thread_ = std::thread(&DiscordRpc::ThreadMain, this);
}

void DiscordRpc::Stop() {
    stop_.store(true);
    {
        std::lock_guard<std::mutex> lk(wakeMutex_);
        wakeFlag_ = true;
    }
    wakeCv_.notify_all();
    if (thread_.joinable()) {
        thread_.join();
    }
    Disconnect();
}

void DiscordRpc::NotifyStateChanged() {
    if (stop_.load()) return;
    {
        std::lock_guard<std::mutex> lk(wakeMutex_);
        wakeFlag_ = true;
    }
    wakeCv_.notify_one();
}

bool DiscordRpc::WriteFrame(uint32_t opcode, const std::string& json) {
    if (pipe_ == INVALID_HANDLE_VALUE) return false;
    uint32_t hdr[2] = { opcode, static_cast<uint32_t>(json.size()) };
    std::vector<uint8_t> pkt(8 + json.size());
    memcpy(pkt.data(), hdr, 8);
    if (!json.empty()) memcpy(pkt.data() + 8, json.data(), json.size());
    DWORD written = 0;
    if (!WriteFile(pipe_, pkt.data(), static_cast<DWORD>(pkt.size()), &written, nullptr) ||
        written != pkt.size()) {
        return false;
    }
    return true;
}

bool DiscordRpc::ReadFrame(uint32_t& outOpcode, std::string& outJson, DWORD timeoutMs) {
    outOpcode = 0;
    outJson.clear();
    if (pipe_ == INVALID_HANDLE_VALUE) return false;

    const ULONGLONG startMs = GetTickCount64();
    while (GetTickCount64() - startMs < timeoutMs) {
        if (stop_.load()) return false;
        DWORD avail = 0;
        if (!PeekNamedPipe(pipe_, nullptr, 0, nullptr, &avail, nullptr)) {
            return false;
        }
        if (avail >= 8) break;
        Sleep(15);
    }
    DWORD avail = 0;
    if (!PeekNamedPipe(pipe_, nullptr, 0, nullptr, &avail, nullptr) || avail < 8) {
        return false;
    }

    uint32_t hdr[2] = {};
    DWORD rd = 0;
    if (!ReadFile(pipe_, hdr, 8, &rd, nullptr) || rd != 8) return false;
    outOpcode = hdr[0];
    uint32_t len = hdr[1];
    if (len > 1024 * 1024) return false;
    if (len > 0) {
        outJson.resize(len);
        DWORD totalRead = 0;
        while (totalRead < len) {
            if (!ReadFile(pipe_, &outJson[totalRead], len - totalRead, &rd, nullptr) || rd == 0) {
                return false;
            }
            totalRead += rd;
        }
    }
    return true;
}

void DiscordRpc::DrainIncoming() {
    while (pipe_ != INVALID_HANDLE_VALUE) {
        DWORD avail = 0;
        if (!PeekNamedPipe(pipe_, nullptr, 0, nullptr, &avail, nullptr)) {
            Disconnect();
            return;
        }
        if (avail < 8) break;
        uint32_t op = 0;
        std::string body;
        if (!ReadFrame(op, body, 50)) {
            Disconnect();
            return;
        }
        if (op == 2) { // CLOSE
            Disconnect();
            return;
        }
    }
}

bool DiscordRpc::TryConnect() {
    Disconnect();
    for (int i = 0; i < 10; ++i) {
        if (stop_.load()) return false;
        wchar_t pipeName[64] = {};
        swprintf(pipeName, 64, L"\\\\.\\pipe\\discord-ipc-%d", i);
        HANDLE h = CreateFileW(pipeName, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) continue;

        pipe_ = h;
        std::string hs = "{\"v\":1,\"client_id\":\"" + JsonEscape(clientId_) + "\"}";
        if (!WriteFrame(0, hs)) {
            Disconnect();
            continue;
        }
        uint32_t op = 0;
        std::string resp;
        if (!ReadFrame(op, resp, 1500) || op != 1 || resp.find("\"READY\"") == std::string::npos) {
            Disconnect();
            continue;
        }
        connected_.store(true);
        Logger::Log("DiscordRpc: connected on pipe discord-ipc-%d", i);
        return true;
    }
    return false;
}

void DiscordRpc::Disconnect() {
    if (pipe_ != INVALID_HANDLE_VALUE) {
        CloseHandle(pipe_);
        pipe_ = INVALID_HANDLE_VALUE;
    }
    connected_.store(false);
}

void DiscordRpc::ThreadMain() {
    const int64_t sessionStartEpoch = static_cast<int64_t>(std::time(nullptr));
    std::string lastPayloadKey;
    uint64_t nonceCounter = 1;

    while (!stop_.load()) {
        if (!connected_.load()) {
            lastPayloadKey.clear();
            if (!TryConnect()) {
                std::unique_lock<std::mutex> lk(wakeMutex_);
                wakeCv_.wait_for(lk, std::chrono::seconds(8), [this] { return stop_.load() || wakeFlag_; });
                wakeFlag_ = false;
                continue;
            }
        }

        DrainIncoming();
        if (!connected_.load()) continue;

        DiscordActivityState st{};
        if (stateProvider_) st = stateProvider_();
        (void)st;

        std::string gameName = DetectActiveGameNameUtf8();
        const std::string curKey = !gameName.empty() ? ("G:" + gameName) : "IDLE";
        if (curKey != lastPayloadKey) {
            char body[1536] = {};
            if (!gameName.empty()) {
                std::string details = "Clipping " + gameName;
                const char* largeImg = GameIconUrl(gameName);
                if (strcmp(largeImg, kAppIconUrl) != 0) {
                    snprintf(body, sizeof(body),
                        "{\"cmd\":\"SET_ACTIVITY\",\"args\":{\"pid\":%lu,\"activity\":{"
                        "\"details\":\"%s\","
                        "\"state\":\"with Anlık Klip\","
                        "\"timestamps\":{\"start\":%lld},"
                        "\"assets\":{\"large_image\":\"%s\",\"large_text\":\"%s\","
                        "\"small_image\":\"%s\",\"small_text\":\"Anlık Klip\"},"
                        "\"instance\":false}},"
                        "\"nonce\":\"%llu\"}",
                        static_cast<unsigned long>(GetCurrentProcessId()),
                        JsonEscape(details).c_str(),
                        static_cast<long long>(sessionStartEpoch),
                        largeImg,
                        JsonEscape(gameName).c_str(),
                        kAppIconUrl,
                        static_cast<unsigned long long>(nonceCounter++));
                } else {
                    snprintf(body, sizeof(body),
                        "{\"cmd\":\"SET_ACTIVITY\",\"args\":{\"pid\":%lu,\"activity\":{"
                        "\"details\":\"%s\","
                        "\"state\":\"with Anlık Klip\","
                        "\"timestamps\":{\"start\":%lld},"
                        "\"assets\":{\"large_image\":\"%s\",\"large_text\":\"Anlık Klip\"},"
                        "\"instance\":false}},"
                        "\"nonce\":\"%llu\"}",
                        static_cast<unsigned long>(GetCurrentProcessId()),
                        JsonEscape(details).c_str(),
                        static_cast<long long>(sessionStartEpoch),
                        kAppIconUrl,
                        static_cast<unsigned long long>(nonceCounter++));
                }
            } else {
                snprintf(body, sizeof(body),
                    "{\"cmd\":\"SET_ACTIVITY\",\"args\":{\"pid\":%lu,\"activity\":{"
                    "\"timestamps\":{\"start\":%lld},"
                    "\"assets\":{\"large_image\":\"%s\",\"large_text\":\"Anlık Klip\"},"
                    "\"instance\":false}},"
                    "\"nonce\":\"%llu\"}",
                    static_cast<unsigned long>(GetCurrentProcessId()),
                    static_cast<long long>(sessionStartEpoch),
                    kAppIconUrl,
                    static_cast<unsigned long long>(nonceCounter++));
            }

            if (!WriteFrame(1, body)) {
                Logger::Log("DiscordRpc: WriteFrame failed, reconnecting");
                Disconnect();
                continue;
            }
            lastPayloadKey = curKey;
            DrainIncoming();
        }

        std::unique_lock<std::mutex> lk(wakeMutex_);
        wakeCv_.wait_for(lk, std::chrono::seconds(4), [this] { return stop_.load() || wakeFlag_; });
        wakeFlag_ = false;
    }

    if (connected_.load() && pipe_ != INVALID_HANDLE_VALUE) {
        char clr[256] = {};
        snprintf(clr, sizeof(clr),
            "{\"cmd\":\"SET_ACTIVITY\",\"args\":{\"pid\":%lu},\"nonce\":\"%llu\"}",
            static_cast<unsigned long>(GetCurrentProcessId()),
            static_cast<unsigned long long>(nonceCounter++));
        WriteFrame(1, clr);
    }
    Disconnect();
}
