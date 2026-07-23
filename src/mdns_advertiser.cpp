// mdns_advertiser.cpp - mDNS service advertisement for AirPlay
// Implements minimal mDNS responder that advertises AirPlay services
// Sends unsolicited DNS-SD announcements via UDP multicast

#include "mdns_advertiser.h"
#include "utils.h"

#include <iphlpapi.h>
#pragma comment(lib, "iphlpapi.lib")

static const uint16_t kMDNSPort = 5353;
static const char* kMDNSAddr = "224.0.0.251";

// DNS record types
static const uint16_t kTypePTR = 12;
static const uint16_t kTypeTXT = 16;
static const uint16_t kTypeSRV = 33;
static const uint16_t kTypeA   = 1;
static const uint16_t kClassIN = 1;
static const uint16_t kCacheFlush = 0x8000;

// Build a DNS name into buffer, returns bytes written
static size_t DnsNameEncode(char* buf, size_t bufSize, const std::string& name) {
    size_t offset = 0;
    size_t pos = 0;
    while (pos < name.length()) {
        size_t dot = name.find('.', pos);
        if (dot == std::string::npos) dot = name.length();
        size_t labelLen = dot - pos;
        if (offset + 1 + labelLen >= bufSize) break;
        buf[offset++] = (char)labelLen;
        memcpy(buf + offset, name.c_str() + pos, labelLen);
        offset += labelLen;
        pos = dot + 1;
    }
    if (offset < bufSize) buf[offset++] = 0; // root
    return offset;
}

// Write big-endian uint16
static void WriteBE16(char* buf, uint16_t val) {
    buf[0] = (char)((val >> 8) & 0xFF);
    buf[1] = (char)(val & 0xFF);
}

// Write big-endian uint32
static void WriteBE32(char* buf, uint32_t val) {
    buf[0] = (char)((val >> 24) & 0xFF);
    buf[1] = (char)((val >> 16) & 0xFF);
    buf[2] = (char)((val >> 8) & 0xFF);
    buf[3] = (char)(val & 0xFF);
}

// Build a TXT record data block
static std::vector<char> BuildTXTData(const std::vector<std::pair<std::string, std::string>>& kvPairs) {
    std::vector<char> data;
    for (auto& [key, value] : kvPairs) {
        std::string entry = key + "=" + value;
        data.push_back((char)entry.length());
        data.insert(data.end(), entry.begin(), entry.end());
    }
    return data;
}

bool MDNSAdvertiser::Start(const MDNSConfig& config) {
    if (running_) return true;
    config_ = config;

    WSADATA wsaData;
    WSAStartup(MAKEWORD(2, 2), &wsaData);

    // Create UDP socket for mDNS
    SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == INVALID_SOCKET) {
        LOG_ERROR("Failed to create mDNS socket");
        return false;
    }

    int optval = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, (const char*)&optval, sizeof(optval));

    // Bind to mDNS port
    struct sockaddr_in bindAddr = {};
    bindAddr.sin_family = AF_INET;
    bindAddr.sin_port = htons(kMDNSPort);
    bindAddr.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind(sock, (struct sockaddr*)&bindAddr, sizeof(bindAddr)) < 0) {
        LOG_WARN("Failed to bind to port %d, trying ephemeral", kMDNSPort);
        bindAddr.sin_port = 0;
        if (bind(sock, (struct sockaddr*)&bindAddr, sizeof(bindAddr)) < 0) {
            LOG_ERROR("Failed to bind mDNS socket");
            closesocket(sock);
            return false;
        }
    }

    // Join multicast group
    struct ip_mreq mreq = {};
    mreq.imr_multiaddr.s_addr = inet_addr(kMDNSAddr);
    inet_pton(AF_INET, config_.localIP.c_str(), &mreq.imr_interface.s_addr);

    if (setsockopt(sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, (const char*)&mreq, sizeof(mreq)) < 0) {
        LOG_WARN("Failed to join multicast group (err %d)", WSAGetLastError());
    }

    // Set multicast interface
    struct in_addr ifAddr;
    inet_pton(AF_INET, config_.localIP.c_str(), &ifAddr);
    setsockopt(sock, IPPROTO_IP, IP_MULTICAST_IF, (const char*)&ifAddr, sizeof(ifAddr));

    int mcastTTL = 255;
    setsockopt(sock, IPPROTO_IP, IP_MULTICAST_TTL, (const char*)&mcastTTL, sizeof(mcastTTL));

    sockets_[0] = sock;
    running_ = true;
    thread_ = std::thread(&MDNSAdvertiser::RunLoop, this);

    LOG_INFO("mDNS: Advertising '%s' at %s (port %d/%d)",
             config_.deviceName.c_str(), config_.localIP.c_str(),
             config_.airplayPort, config_.raopPort);
    return true;
}

void MDNSAdvertiser::Stop() {
    if (!running_) return;
    running_ = false;
    if (sockets_[0] != INVALID_SOCKET) { closesocket(sockets_[0]); sockets_[0] = INVALID_SOCKET; }
    if (thread_.joinable()) thread_.join();
    WSACleanup();
    LOG_INFO("mDNS advertiser stopped");
}

// Send a complete mDNS response for one service
static void SendServiceAnnouncement(SOCKET sock, const MDNSConfig& config,
                                     const char* serviceType, const std::string& instanceName,
                                     uint16_t port,
                                     const std::vector<std::pair<std::string, std::string>>& txtKVs) {
    char buf[4096];
    size_t offset = 0;

    std::string hostname = config.deviceName + ".local";
    std::string fullName = instanceName + "." + std::string(serviceType) + ".local";

    // DNS header
    WriteBE16(buf + offset, 0); offset += 2;      // ID
    WriteBE16(buf + offset, 0x8400); offset += 2;  // Flags: Response, Authoritative
    WriteBE16(buf + offset, 0); offset += 2;       // Questions
    WriteBE16(buf + offset, 4); offset += 2;       // Answer RRs (will be: PTR, SRV, TXT, A)
    WriteBE16(buf + offset, 0); offset += 2;       // Authority RRs
    WriteBE16(buf + offset, 0); offset += 2;       // Additional RRs

    // 1. PTR record: _airplay._tcp.local -> instance._airplay._tcp.local
    offset += DnsNameEncode(buf + offset, sizeof(buf) - offset, std::string(serviceType) + ".local");
    WriteBE16(buf + offset, kTypePTR); offset += 2;
    WriteBE16(buf + offset, kClassIN); offset += 2;
    WriteBE32(buf + offset, 120); offset += 4;  // TTL
    // RDLENGTH placeholder
    size_t ptrLenPos = offset;
    offset += 2;
    size_t ptrDataStart = offset;
    offset += DnsNameEncode(buf + offset, sizeof(buf) - offset, fullName);
    WriteBE16(buf + ptrLenPos, (uint16_t)(offset - ptrDataStart));

    // 2. SRV record: instance._airplay._tcp.local -> hostname.local:port
    offset += DnsNameEncode(buf + offset, sizeof(buf) - offset, fullName);
    WriteBE16(buf + offset, kTypeSRV); offset += 2;
    WriteBE16(buf + offset, kClassIN | kCacheFlush); offset += 2;
    WriteBE32(buf + offset, 120); offset += 4;
    size_t srvLenPos = offset;
    offset += 2;
    size_t srvDataStart = offset;
    WriteBE16(buf + offset, 0); offset += 2;  // Priority
    WriteBE16(buf + offset, 0); offset += 2;  // Weight
    WriteBE16(buf + offset, port); offset += 2;  // Port
    offset += DnsNameEncode(buf + offset, sizeof(buf) - offset, hostname);
    WriteBE16(buf + srvLenPos, (uint16_t)(offset - srvDataStart));

    // 3. TXT record
    auto txtData = BuildTXTData(txtKVs);
    offset += DnsNameEncode(buf + offset, sizeof(buf) - offset, fullName);
    WriteBE16(buf + offset, kTypeTXT); offset += 2;
    WriteBE16(buf + offset, kClassIN | kCacheFlush); offset += 2;
    WriteBE32(buf + offset, 4500); offset += 4;
    WriteBE16(buf + offset, (uint16_t)txtData.size()); offset += 2;
    memcpy(buf + offset, txtData.data(), txtData.size());
    offset += txtData.size();

    // 4. A record: hostname.local -> IP
    struct in_addr localAddr;
    inet_pton(AF_INET, config.localIP.c_str(), &localAddr);

    offset += DnsNameEncode(buf + offset, sizeof(buf) - offset, hostname);
    WriteBE16(buf + offset, kTypeA); offset += 2;
    WriteBE16(buf + offset, kClassIN | kCacheFlush); offset += 2;
    WriteBE32(buf + offset, 120); offset += 4;
    WriteBE16(buf + offset, 4); offset += 2;
    memcpy(buf + offset, &localAddr, 4);
    offset += 4;

    // Send to multicast address
    struct sockaddr_in mcastAddr = {};
    mcastAddr.sin_family = AF_INET;
    mcastAddr.sin_addr.s_addr = inet_addr(kMDNSAddr);
    mcastAddr.sin_port = htons(kMDNSPort);

    sendto(sock, buf, (int)offset, 0, (struct sockaddr*)&mcastAddr, sizeof(mcastAddr));
}

void MDNSAdvertiser::RunLoop() {
    SOCKET sock = sockets_[0];

    // Build TXT records for AirPlay service
    std::vector<std::pair<std::string, std::string>> airplayTXT = {
        {"deviceid", config_.macAddress},
        {"features", "0x5A7FFFF7,0x1E"},
        {"flags", "0x4"},
        {"model", "AppleTV3,2"},
        {"protovers", "1.1"},
        {"srcvers", "220.68"},
        {"vv", "2"},
        {"pk", "b07727d6f6cd6e08b58ede525ec3cdeaa252ad9f683feb212ef8a205246554e7"},
        {"pi", "2e388006-13ba-4041-9a67-25dd4a43d536"},
        {"psi", "2e388006-13ba-4041-9a67-25dd4a43d536"},
        {"acl", "0"},
        {"btaddr", "00:00:00:00:00:00"},
    };

    std::vector<std::pair<std::string, std::string>> raopTXT = {
        {"txtvers", "1"},
        {"ch", "2"},
        {"cn", "0,1,2,3"},
        {"da", "true"},
        {"et", "0,3,5"},
        {"ft", "0x5A7FFFF7,0x1E"},
        {"md", "0,1,2"},
        {"rhd", "5.6.0.0"},
        {"sf", "0x4"},
        {"sv", "false"},
        {"sr", "44100"},
        {"ss", "16"},
        {"tp", "UDP"},
        {"vn", "65537"},
        {"vs", "220.68"},
        {"am", "AppleTV3,2"},
        {"vv", "2"},
        {"pk", "b07727d6f6cd6e08b58ede525ec3cdeaa252ad9f683feb212ef8a205246554e7"},
    };

    std::string airplayInstance = config_.deviceName;
    std::string raopInstance = MacNoColons(config_.macAddress) + "@" + config_.deviceName;

    int counter = 0;
    while (running_) {
        // Send announcements only on first iteration and every 60 seconds
        if (counter == 0 || counter >= 60) {
            SendServiceAnnouncement(sock, config_, "_airplay._tcp", airplayInstance,
                                    config_.airplayPort, airplayTXT);
            SendServiceAnnouncement(sock, config_, "_raop._tcp", raopInstance,
                                    config_.raopPort, raopTXT);

            if (counter == 0) {
                LOG_INFO("mDNS: Sent initial announcements for '%s'", config_.deviceName.c_str());
            }
            counter = 1;
        }

        // Wait 1 second, consuming any incoming mDNS traffic
        struct timeval timeout = {1, 0};
        fd_set readfds;
        FD_ZERO(&readfds);
        FD_SET(sock, &readfds);
        select(0, &readfds, nullptr, nullptr, &timeout);

        // Drain any pending mDNS packets (avoid buffering)
        while (FD_ISSET(sock, &readfds)) {
            char queryBuf[2048];
            struct sockaddr_in from;
            int fromLen = sizeof(from);
            int n = recvfrom(sock, queryBuf, sizeof(queryBuf), 0,
                            (struct sockaddr*)&from, &fromLen);
            if (n <= 0) break;

            // Check if it's a query (QR bit = 0) for our services
            if (n > 12) {
                uint16_t flags = ((uint8_t)queryBuf[2] << 8) | (uint8_t)queryBuf[3];
                if ((flags & 0x8000) == 0) {
                    // It's a query - check if it asks for our service types
                    bool needsResponse = false;
                    const char* body = queryBuf + 12;
                    int bodyLen = n - 12;
                    for (int i = 0; i < bodyLen - 12; i++) {
                        if (memcmp(body + i, "_airplay._tcp", 13) == 0 ||
                            memcmp(body + i, "_raop._tcp", 10) == 0) {
                            needsResponse = true;
                            break;
                        }
                    }

                    if (needsResponse && from.sin_addr.s_addr != inet_addr(config_.localIP.c_str())) {
                        // Only respond to queries NOT from ourselves
                        SendServiceAnnouncement(sock, config_, "_airplay._tcp", airplayInstance,
                                                config_.airplayPort, airplayTXT);
                        SendServiceAnnouncement(sock, config_, "_raop._tcp", raopInstance,
                                                config_.raopPort, raopTXT);
                        LOG_DEBUG("mDNS: Responded to query from %s", inet_ntoa(from.sin_addr));
                        counter = 0; // Reset periodic timer
                        break; // Don't process more after responding
                    }
                }
            }

            // Re-check select for more packets
            timeout.tv_sec = 0;
            timeout.tv_usec = 0;
            FD_ZERO(&readfds);
            FD_SET(sock, &readfds);
            if (select(0, &readfds, nullptr, nullptr, &timeout) <= 0) break;
        }

        counter++;
        // Also re-announce every 60 seconds
        if (counter >= 60) counter = 0;
    }
}
