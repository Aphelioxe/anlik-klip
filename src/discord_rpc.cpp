#include "discord_rpc.h"

#include <algorithm>
#include "game_tracker.h"
#include "com_ptr.h" // Logger

#include <cstdio>
#include <ctime>
#include <vector>

namespace {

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

const char* kAppIconUrl = "https://raw.githubusercontent.com/Aphelioxe/anlik-klip/main/assets/anlikklip.png";

const char* GameIconUrl(const std::string& gameName) {
    if (gameName == "Roblox") return "https://cdn.discordapp.com/app-icons/363445589247131668/f2b60e350a2097289b3b0b877495e55f.png?size=256";
    if (gameName == "Valorant") return "https://cdn.discordapp.com/app-icons/700136079562375258/11f81959f4fdd76ca6c39c59eac256c1.png?size=256";
    if (gameName == "League of Legends") return "https://cdn.discordapp.com/app-icons/1402418696126992445/7c99428541032ac02ec6981d88b78fb7.png?size=256";
    if (gameName == "Counter-Strike 2") return "https://cdn.discordapp.com/app-icons/1158877933042143272/558f5a26ecb3b17c3dea3d15c1df537a.png?size=256";
    if (gameName == "Minecraft") return "https://cdn.discordapp.com/app-icons/1402418491272986635/166fbad351ecdd02d11a3b464748f66b.png?size=256";
    if (gameName == "Fortnite") return "https://cdn.discordapp.com/app-icons/1402418703554842694/c1864b38910c209afd5bf6423b672022.png?size=256";
    if (gameName == "osu!") return "https://cdn.discordapp.com/app-icons/1402418239342120960/ea86f6c52576847a7cb81f1c1faa18a3.png?size=256";
    if (gameName == "Apex Legends") return "https://cdn.discordapp.com/app-icons/542075586886107149/91fac0600c5b6527c1aea95a93c6a8e0.png?size=256";
    if (gameName == "GTA V" || gameName == "FiveM") return "https://cdn.discordapp.com/app-icons/1402418714716143646/b77111108195cd5e4dd2011dd39bf67d.png?size=256";
    if (gameName == "Rocket League") return "https://cdn.discordapp.com/app-icons/356877880938070016/a74899a5190c48a3e6ce9f8d2eaff348.png?size=256";
    if (gameName == "Overwatch 2") return "https://cdn.discordapp.com/app-icons/356875221078245376/a60bb76ba4d4acafbd4cb9aad6e61739.png?size=256";
    if (gameName == "Dota 2") return "https://cdn.discordapp.com/app-icons/356875988589740042/6b4b3fa4c83555d3008de69d33a60588.png?size=256";
    if (gameName == "PUBG") return "https://cdn.discordapp.com/app-icons/1402418717781921935/9d616d0c960ff87c3bc6beb9475362f5.png?size=256";
    if (gameName == "Rainbow Six Siege") return "https://cdn.discordapp.com/app-icons/356876590342340608/01125e693db476e6f83f7d9769080fd0.png?size=256";
    if (gameName == "Stardew Valley") return "https://cdn.discordapp.com/app-icons/359509387670192128/1e84012079d438b46bbb3c3bf2a409bb.png?size=256";
    if (gameName == "Terraria") return "https://cdn.discordapp.com/app-icons/1402418344912752671/4c3c185abc0dfb4cb1ec5612de4d7366.png?size=256";
    if (gameName == "Rust") return "https://cdn.discordapp.com/app-icons/1402418594532298837/9ab7e18473429b016307b867e6c924a4.png?size=256";
    if (gameName == "Phasmophobia") return "https://cdn.discordapp.com/app-icons/1402418103702524046/5264f0edf1f23be2f7e85b213e24a60e.png?size=256";
    if (gameName == "Lethal Company") return "https://cdn.discordapp.com/app-icons/1167674267748540516/4f1ee29121b9a0f4dfcc4ce6bb9bd5af.png?size=256";
    if (gameName == "Euro Truck Simulator 2") return "https://cdn.discordapp.com/app-icons/1402418075726254102/46bfdfc58e4eacbfde29b2461e118e78.png?size=256";
    if (gameName == "Elden Ring") return "https://cdn.discordapp.com/app-icons/1402418436809953330/28c674e1de18e7a100a44559d64a55b8.png?size=256";
    if (gameName == "Cyberpunk 2077") return "https://cdn.discordapp.com/app-icons/787443973538971748/023b9ec72cd60e31e25bca878c77984a.png?size=256";
    if (gameName == "Dead by Daylight") return "https://cdn.discordapp.com/app-icons/357607133254254632/10e00dd3d2a7677eed99edb506d21c15.png?size=256";
    if (gameName == "Left 4 Dead 2") return "https://cdn.discordapp.com/app-icons/356954277803065354/0a542ebb0544c5427f24deb3c67fcc99.png?size=256";
    if (gameName == "Hollow Knight") return "https://cdn.discordapp.com/app-icons/363431029484027904/b7f2b032a4f5f84e9520dff2f3fe27bb.png?size=256";
    if (gameName == "Palworld") return "https://cdn.discordapp.com/app-icons/1197827812623650866/f2039761488809de552d44ebc6739ffe.png?size=256";
    if (gameName == "Garry's Mod") return "https://cdn.discordapp.com/app-icons/356879032584896512/ade1008d735a1a134693b15ce02d79a8.png?size=256";
    if (gameName == "The Forest") return "https://cdn.discordapp.com/app-icons/363409179668512788/d757f03369c68943d76d6252f47a4813.png?size=256";
    if (gameName == "Subnautica") return "https://cdn.discordapp.com/app-icons/1402418337052622949/a6af0d56d783dbb61028759bdcaf3886.png?size=256";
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
            // Never block in ReadFile: a stalled server would hang Stop() and app exit.
            DWORD ready = 0;
            if (stop_.load() || !PeekNamedPipe(pipe_, nullptr, 0, nullptr, &ready, nullptr)) return false;
            if (ready == 0) {
                if (GetTickCount64() - startMs >= timeoutMs) return false;
                Sleep(15);
                continue;
            }
            if (!ReadFile(pipe_, &outJson[totalRead], std::min<DWORD>(ready, len - totalRead), &rd, nullptr) || rd == 0) {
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
        HANDLE h = CreateFileW(pipeName, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
            // A pipe squatter may only identify this process, not impersonate it.
            SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
        if (h == INVALID_HANDLE_VALUE) continue;

        // Non-blocking handle: a server that never reads must not hang WriteFile (and so Stop()).
        // A write that does not fit returns short and WriteFrame reports failure.
        DWORD pipeMode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
        SetNamedPipeHandleState(h, &pipeMode, nullptr, nullptr);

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

        std::string gameName = DetectActiveGameNameUtf8(true);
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
