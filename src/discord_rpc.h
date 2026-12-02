#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

struct DiscordActivityState {
    bool recording = true;
    int clipSeconds = 60;
    int height = 1080;
    int fps = 60;
};

class DiscordRpc {
public:
    using StateProvider = std::function<DiscordActivityState()>;

    DiscordRpc() = default;
    ~DiscordRpc();

    void Start(std::string clientId, StateProvider stateProvider);
    void Stop();
    void NotifyStateChanged();
    bool IsConnected() const { return connected_.load(); }

private:
    void ThreadMain();
    bool TryConnect();
    void Disconnect();
    bool WriteFrame(uint32_t opcode, const std::string& json);
    bool ReadFrame(uint32_t& outOpcode, std::string& outJson, DWORD timeoutMs);
    void DrainIncoming();

    std::string clientId_;
    StateProvider stateProvider_;

    HANDLE pipe_ = INVALID_HANDLE_VALUE;
    std::atomic<bool> stop_{true};
    std::atomic<bool> connected_{false};
    std::mutex wakeMutex_;
    std::condition_variable wakeCv_;
    bool wakeFlag_ = false;
    std::thread thread_;
};
