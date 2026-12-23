#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <list>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

class MobileSyncServer {
public:
    MobileSyncServer() = default;
    ~MobileSyncServer();

    bool Start(const std::wstring& clipsDir, uint16_t httpPort, const std::wstring& pin);
    void Stop();

    void UpdateConfig(const std::wstring& clipsDir, uint16_t httpPort, const std::wstring& pin);
    bool IsRunning() const { return running_.load(); }
    uint16_t Port() const { return port_.load(); }
    std::wstring LanIp() const;
    std::wstring PairUrl() const;
    std::wstring LastError() const;

    static std::wstring GenerateRandomPin();
    static std::wstring DetectPrimaryLanIpv4();

private:
    void HttpAcceptLoop();
    void UdpDiscoveryLoop();
    void ServeClient(uintptr_t sockVal, uint32_t peerIp);
    void HandleHttpClient(uintptr_t sockVal, uint32_t peerIp);
    void ResetAuthState();
    int CheckPin(uint32_t peerIp, const std::string& gotPin, const std::wstring& expectedPin); // 0, 401 or 429

    bool ExtractJpegThumb(const std::wstring& fullPath, std::vector<uint8_t>& outJpeg);

    std::atomic<bool> stop_{true};
    std::atomic<bool> running_{false};
    std::atomic<uint16_t> port_{47820};

    mutable std::mutex cfgMutex_;
    std::wstring clipsDir_;
    std::wstring pin_;
    std::wstring lanIp_;
    std::wstring lastError_;

    uintptr_t listenSock_ = ~uintptr_t(0);
    uintptr_t udpSock_ = ~uintptr_t(0);
    std::thread httpThread_;
    std::thread udpThread_;

    struct PeerAuth {
        int failures = 0;
        ULONGLONG lockedUntil = 0;
        bool paired = false;
        std::string lastBadPin;
    };
    std::mutex authMutex_;
    std::unordered_map<uint32_t, PeerAuth> peers_;
    int globalFailures_ = 0;
    ULONGLONG globalWindowStart_ = 0;

    std::mutex clientsMutex_;
    std::condition_variable clientsCv_;
    std::vector<std::pair<uintptr_t, uint32_t>> clients_; // socket, peer IPv4

    std::mutex thumbMutex_;
    // LRU: en son kullanılan başta. Anahtar: yol + boyut + yazılma zamanı.
    using ThumbEntry = std::pair<std::wstring, std::vector<uint8_t>>;
    std::list<ThumbEntry> thumbLru_;
    std::unordered_map<std::wstring, std::list<ThumbEntry>::iterator> thumbCache_;

    bool LookupThumb(const std::wstring& key, std::vector<uint8_t>& outJpeg);
};
