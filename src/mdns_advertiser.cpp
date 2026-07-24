// mdns_advertiser.cpp - mDNS service advertisement for AirPlay
// Hybrid approach: manual packet construction for announcements,
// mdns_socket_listen for query handling
#include "mdns_advertiser.h"
#include "utils.h"

#define MDNS_IMPLEMENTATION
#include "mdns.h"

#include <iphlpapi.h>
#pragma comment(lib, "iphlpapi.lib")

static const char* kAirPlayServiceType = "_airplay._tcp";
static const char* kRAOPServiceType = "_raop._tcp";

// DNS name encoding helper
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
    if (offset < bufSize) buf[offset++] = 0;
    return offset;
}

static void WriteBE16(char* buf, uint16_t val) {
    buf[0] = (char)((val >> 8) & 0xFF);
    buf[1] = (char)(val & 0xFF);
}

static void WriteBE32(char* buf, uint32_t val) {
    buf[0] = (char)((val >> 24) & 0xFF);
    buf[1] = (char)((val >> 16) & 0xFF);
    buf[2] = (char)((val >> 8) & 0xFF);
    buf[3] = (char)(val & 0xFF);
}

// Build a complete mDNS service announcement with PTR, SRV, TXT, A records
static void SendFullAnnouncement(int sock, const MDNSConfig& config,
                                  const std::string& hostname,
                                  const char* serviceType, const std::string& instanceName,
                                  uint16_t port) {
    char buf[4096];
    size_t offset = 0;
    std::string fullName = instanceName + "." + serviceType + ".local";

    // DNS header
    WriteBE16(buf + offset, 0); offset += 2;       // ID
    WriteBE16(buf + offset, 0x8400); offset += 2;   // Flags: Response, Authoritative
    WriteBE16(buf + offset, 0); offset += 2;        // Questions
    WriteBE16(buf + offset, 4); offset += 2;        // Answers: PTR + SRV + TXT + A
    WriteBE16(buf + offset, 0); offset += 2;        // Authority
    WriteBE16(buf + offset, 0); offset += 2;        // Additional

    // 1. PTR record
    offset += DnsNameEncode(buf + offset, sizeof(buf) - offset, std::string(serviceType) + ".local");
    WriteBE16(buf + offset, 12); offset += 2;  // PTR
    WriteBE16(buf + offset, 1); offset += 2;   // IN
    WriteBE32(buf + offset, 4500); offset += 4; // TTL
    size_t ptrLenPos = offset; offset += 2;
    size_t ptrStart = offset;
    offset += DnsNameEncode(buf + offset, sizeof(buf) - offset, fullName);
    WriteBE16(buf + ptrLenPos, (uint16_t)(offset - ptrStart));

    // 2. SRV record
    offset += DnsNameEncode(buf + offset, sizeof(buf) - offset, fullName);
    WriteBE16(buf + offset, 33); offset += 2;  // SRV
    WriteBE16(buf + offset, 0x8001); offset += 2; // IN + cache flush
    WriteBE32(buf + offset, 120); offset += 4;
    size_t srvLenPos = offset; offset += 2;
    size_t srvStart = offset;
    WriteBE16(buf + offset, 0); offset += 2;  // Priority
    WriteBE16(buf + offset, 0); offset += 2;  // Weight
    WriteBE16(buf + offset, port); offset += 2;
    offset += DnsNameEncode(buf + offset, sizeof(buf) - offset, hostname);
    WriteBE16(buf + srvLenPos, (uint16_t)(offset - srvStart));

    // 3. TXT record with AirPlay properties
    std::vector<std::pair<std::string, std::string>> txtKVs;
    if (strcmp(serviceType, "_airplay._tcp") == 0) {
        txtKVs = {{"deviceid", config.macAddress}, {"features", "0x77"},
                  {"model", "AppleTV3,2"}, {"srcvers", "220.68"}, {"vv", "2"}};
    } else {
        txtKVs = {{"txtvers", "1"}, {"ch", "2"}, {"cn", "0,1"},
                  {"da", "true"}, {"et", "0,1"}, {"sr", "44100"},
                  {"ss", "16"}, {"tp", "UDP"}, {"vn", "65537"}, {"pw", "false"}};
    }
    // Build TXT data
    std::vector<uint8_t> txtData;
    for (auto& [k, v] : txtKVs) {
        std::string entry = k + "=" + v;
        txtData.push_back((uint8_t)entry.length());
        txtData.insert(txtData.end(), entry.begin(), entry.end());
    }

    offset += DnsNameEncode(buf + offset, sizeof(buf) - offset, fullName);
    WriteBE16(buf + offset, 16); offset += 2;  // TXT
    WriteBE16(buf + offset, 0x8001); offset += 2;
    WriteBE32(buf + offset, 4500); offset += 4;
    WriteBE16(buf + offset, (uint16_t)txtData.size()); offset += 2;
    memcpy(buf + offset, txtData.data(), txtData.size());
    offset += txtData.size();

    // 4. A record
    offset += DnsNameEncode(buf + offset, sizeof(buf) - offset, hostname);
    WriteBE16(buf + offset, 1); offset += 2;  // A
    WriteBE16(buf + offset, 0x8001); offset += 2;
    WriteBE32(buf + offset, 120); offset += 4;
    WriteBE16(buf + offset, 4); offset += 2;
    struct in_addr addr;
    inet_pton(AF_INET, config.localIP.c_str(), &addr);
    memcpy(buf + offset, &addr, 4); offset += 4;

    // Send to multicast
    struct sockaddr_in mcastAddr = {};
    mcastAddr.sin_family = AF_INET;
    mcastAddr.sin_addr.s_addr = inet_addr("224.0.0.251");
    mcastAddr.sin_port = htons(5353);
    sendto(sock, buf, (int)offset, 0, (struct sockaddr*)&mcastAddr, sizeof(mcastAddr));
}

// Send an A record response to a specific unicast address
static void SendARecordResponse(int sock, const struct sockaddr* to, int toLen,
                                 const std::string& hostname, const std::string& ip, uint16_t queryId) {
    char buf[512];
    size_t offset = 0;

    WriteBE16(buf + offset, queryId); offset += 2;      // ID
    WriteBE16(buf + offset, 0x8400); offset += 2;        // Flags
    WriteBE16(buf + offset, 0); offset += 2;             // Questions
    WriteBE16(buf + offset, 1); offset += 2;             // Answers
    WriteBE16(buf + offset, 0); offset += 2;             // Authority
    WriteBE16(buf + offset, 0); offset += 2;             // Additional

    offset += DnsNameEncode(buf + offset, sizeof(buf) - offset, hostname);
    WriteBE16(buf + offset, 1); offset += 2;     // A
    WriteBE16(buf + offset, 0x8001); offset += 2; // IN + cache flush
    WriteBE32(buf + offset, 120); offset += 4;    // TTL
    WriteBE16(buf + offset, 4); offset += 2;      // RDLENGTH
    struct in_addr addr;
    inet_pton(AF_INET, ip.c_str(), &addr);
    memcpy(buf + offset, &addr, 4); offset += 4;

    sendto(sock, buf, (int)offset, 0, to, toLen);
}

bool MDNSAdvertiser::Start(const MDNSConfig& config) {
    if (running_) return true;
    config_ = config;

    WSADATA wsaData;
    WSAStartup(MAKEWORD(2, 2), &wsaData);

    struct sockaddr_in saddr = {};
    saddr.sin_family = AF_INET;
    saddr.sin_port = htons(5353);
    inet_pton(AF_INET, config_.localIP.c_str(), &saddr.sin_addr);

    int sock = mdns_socket_open_ipv4(&saddr);
    if (sock < 0) {
        saddr.sin_addr.s_addr = htonl(INADDR_ANY);
        saddr.sin_port = 0;
        sock = mdns_socket_open_ipv4(&saddr);
        if (sock < 0) { LOG_ERROR("Failed to open mDNS socket"); return false; }
    }

    sockets_[0] = (SOCKET)sock;
    running_ = true;
    thread_ = std::thread(&MDNSAdvertiser::RunLoop, this);

    LOG_INFO("mDNS: Advertising '%s' at %s", config_.deviceName.c_str(), config_.localIP.c_str());
    return true;
}

void MDNSAdvertiser::Stop() {
    if (!running_) return;
    running_ = false;
    if (sockets_[0] != INVALID_SOCKET) {
        mdns_socket_close((int)sockets_[0]);
        sockets_[0] = INVALID_SOCKET;
    }
    if (thread_.joinable()) thread_.join();
    WSACleanup();
}

void MDNSAdvertiser::RunLoop() {
    int sock = (int)sockets_[0];

    // Build hostname from IP
    hostname_.clear();
    for (char c : config_.localIP) {
        hostname_ += (c == '.') ? '-' : c;
    }
    hostname_ += ".local";

    std::string airplayInst = config_.deviceName;
    std::string raopInst = MacNoColons(config_.macAddress) + "@" + config_.deviceName;

    // Send initial announcements
    SendFullAnnouncement(sock, config_, hostname_, kAirPlayServiceType, airplayInst, config_.airplayPort);
    SendFullAnnouncement(sock, config_, hostname_, kRAOPServiceType, raopInst, config_.raopPort);
    LOG_INFO("mDNS: Sent initial announcements for '%s'", config_.deviceName.c_str());

    // Main loop - listen for queries using mdns_socket_listen
    char listenBuf[2048];
    int reannounceCounter = 0;

    while (running_) {
        // Use non-blocking approach: set socket to non-blocking, check with select
        fd_set readfds;
        FD_ZERO(&readfds);
        FD_SET(sock, &readfds);
        struct timeval tv = {1, 0}; // 1 second timeout
        int selRet = select(0, &readfds, nullptr, nullptr, &tv);

        if (selRet > 0 && FD_ISSET(sock, &readfds)) {
            struct sockaddr_in from;
            int fromLen = sizeof(from);
            char queryBuf[2048];
            int n = recvfrom(sock, queryBuf, sizeof(queryBuf), 0,
                            (struct sockaddr*)&from, &fromLen);

            if (n > 12) {
                uint16_t flags = ((uint8_t)queryBuf[2] << 8) | (uint8_t)queryBuf[3];
                uint16_t queryId = ((uint8_t)queryBuf[0] << 8) | (uint8_t)queryBuf[1];

                if ((flags & 0x8000) == 0) { // It's a query
                    // Parse query name (skip DNS header 12 bytes)
                    char nameStr[256] = {};
                    size_t qOff = 12;
                    // Simple DNS name decode
                    size_t nOff = 0;
                    while (qOff < (size_t)n && queryBuf[qOff] != 0 && nOff < 250) {
                        uint8_t labelLen = (uint8_t)queryBuf[qOff++];
                        if (labelLen > 63 || qOff + labelLen > (size_t)n) break;
                        if (nOff > 0) nameStr[nOff++] = '.';
                        memcpy(nameStr + nOff, queryBuf + qOff, labelLen);
                        nOff += labelLen;
                        qOff += labelLen;
                    }
                    nameStr[nOff] = '\0';

                    // Extract query type (after the name)
                    size_t typeOff = qOff + 1; // skip null terminator
                    uint16_t qtype = 0;
                    if (typeOff + 2 <= (size_t)n) {
                        qtype = ((uint8_t)queryBuf[typeOff] << 8) | (uint8_t)queryBuf[typeOff + 1];
                    }

                    LOG_DEBUG("mDNS query: '%s' type=%d from %s", nameStr, qtype, inet_ntoa(from.sin_addr));

                    // Respond to A record queries
                    if ((qtype == 1 || qtype == 255) && strstr(nameStr, hostname_.c_str())) {
                        SendARecordResponse(sock, (struct sockaddr*)&from, fromLen,
                                          hostname_, config_.localIP, queryId);
                        LOG_INFO("mDNS: Sent A record: %s -> %s", hostname_.c_str(), config_.localIP.c_str());
                    }

                    // Respond to PTR queries for our services
                    if ((qtype == 12 || qtype == 255) &&
                        (strstr(nameStr, "_airplay._tcp") || strstr(nameStr, "_raop._tcp"))) {
                        SendFullAnnouncement(sock, config_, hostname_, kAirPlayServiceType, airplayInst, config_.airplayPort);
                        SendFullAnnouncement(sock, config_, hostname_, kRAOPServiceType, raopInst, config_.raopPort);
                        LOG_DEBUG("mDNS: Sent service response");
                    }

                    // Respond to SRV queries for our instances
                    if (qtype == 33) {
                        if (strstr(nameStr, airplayInst.c_str()) || strstr(nameStr, raopInst.c_str())) {
                            SendFullAnnouncement(sock, config_, hostname_, kAirPlayServiceType, airplayInst, config_.airplayPort);
                            SendFullAnnouncement(sock, config_, hostname_, kRAOPServiceType, raopInst, config_.raopPort);
                            // Also send A record
                            SendARecordResponse(sock, (struct sockaddr*)&from, fromLen,
                                              hostname_, config_.localIP, queryId);
                        }
                    }
                }
            }
        }

        // Periodic re-announce (every 60 seconds)
        reannounceCounter++;
        if (reannounceCounter >= 60) {
            reannounceCounter = 0;
            SendFullAnnouncement(sock, config_, hostname_, kAirPlayServiceType, airplayInst, config_.airplayPort);
            SendFullAnnouncement(sock, config_, hostname_, kRAOPServiceType, raopInst, config_.raopPort);
        }
    }
}
