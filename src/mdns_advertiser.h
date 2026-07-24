// mdns_advertiser.h - mDNS service advertisement for AirPlay
#pragma once
#include <windows.h>
#include <winsock2.h>
#include <string>
#include <atomic>
#include <thread>
#include <stdint.h>

struct MDNSConfig {
    std::string deviceName;     // Display name (e.g. "Windows AirPlay")
    std::string macAddress;     // MAC address (e.g. "AA:BB:CC:DD:EE:FF")
    std::string localIP;        // Local IP address
    uint16_t    airplayPort;    // Port for _airplay._tcp (default 7000)
    uint16_t    raopPort;       // Port for _raop._tcp (default 7001)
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
    SOCKET sockets_[2] = {INVALID_SOCKET, INVALID_SOCKET}; // mDNS sockets
    std::string hostname_; // IP-based hostname for A records
};
