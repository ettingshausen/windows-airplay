// mdns_advertiser.h - mDNS service advertisement for AirPlay
#pragma once
#include <windows.h>
#include <string>
#include <atomic>
#include <thread>
#include <stdint.h>

struct MDNSConfig {
    std::string deviceName;
    std::string macAddress;
    std::string localIP;
    std::string publicKeyHex;  // Ed25519 public key in hex for mDNS TXT record
    uint16_t    airplayPort;
    uint16_t    raopPort;
};

class MDNSAdvertiser {
public:
    MDNSAdvertiser() = default;
    ~MDNSAdvertiser() { Stop(); }

    bool Start(const MDNSConfig& config);
    void Stop();
    bool IsRunning() const { return running_; }

private:
    void RunLoop();

    std::atomic<bool> running_{false};
    std::thread thread_;
    MDNSConfig config_;
    void* airplayRef_ = nullptr;  // DNSServiceRef
    void* raopRef_ = nullptr;     // DNSServiceRef
};
