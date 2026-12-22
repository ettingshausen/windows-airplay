#pragma once
// Copyright (c) 2026 WinAirplay Project
// Common utilities and macros

#include <windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <stdint.h>
#include <stdio.h>
#include <string>
#include <vector>
#include <functional>
#include <memory>
#include <mutex>
#include <atomic>
#include <thread>
#include <cassert>

#pragma comment(lib, "ws2_32.lib")

// Shared AirPlay device identity/capabilities (mDNS TXT + /info plist must agree)
// Feature mask: HomeKit pairing (bit 46), transient pairing (bit 48),
// coreutils pairing+encryption (bit 38), screen mirroring (bit 7/8), plus the
// audio/pairing bits known to work with macOS AirPlay 2 senders.
inline constexpr uint64_t kAirPlayFeatures = 0x527FFEE6ULL; // UxPlay working macOS/iOS 27 feature profile
inline constexpr uint32_t kAirPlayStatusFlags = 0x4; // AudioLink
inline constexpr const char* kAirPlayModel = "AppleTV3,2";
inline constexpr const char* kAirPlaySourceVersion = "220.68";
inline constexpr const char* kAirPlayPi = "2e388006-13ba-4041-9a67-25dd4a43d536";
inline constexpr const char* kAirPlaySerial = "C8QND1EGJC78";
inline constexpr const char* kAirPlayGid = "5dccfd20-b166-49cc-a593-6abd5f724ddb";
inline constexpr const char* kAirPlayAccessoryMac = "8C:E9:EE:B4:15:53";

inline std::string FormatAirPlayFeatures(uint64_t features) {
    char buf[64];
    snprintf(buf, sizeof(buf), "0x%X,0x%X",
             (unsigned)(features & 0xFFFFFFFFULL),
             (unsigned)(features >> 32));
    return buf;
}

// Raw mDNS TXT record bytes (length-prefixed "key=value" entries) for _airplay._tcp
inline std::string BuildAirPlayTxtRecord(const std::string& deviceName,
                                         const std::string& macAddress,
                                         const std::string& publicKeyHex) {
    (void)deviceName;
    std::string pk = publicKeyHex.empty()
        ? std::string("b07727d6f6cd6e08b58ede525ec3cdeaa252ad9f683feb212ef8a205246554e7")
        : publicKeyHex;
    std::vector<std::pair<std::string, std::string>> kv = {
        {"deviceid", macAddress},
        {"features", FormatAirPlayFeatures(kAirPlayFeatures)},
        {"pw", "false"},
        {"flags", "0x4"},
        {"model", kAirPlayModel},
        {"pk", pk},
        {"pi", kAirPlayPi},
        {"srcvers", kAirPlaySourceVersion},
        {"vv", "2"},
    };
    std::string out;
    for (auto& [k, v] : kv) {
        std::string entry = k + "=" + v;
        if (entry.size() > 255) entry.resize(255);
        out.push_back((char)entry.size());
        out += entry;
    }
    return out;
}

// Raw mDNS TXT record bytes for _raop._tcp (the <MAC>@<name> service)
inline std::string BuildRaopTxtRecord(const std::string& macAddress,
                                     const std::string& deviceName,
                                     const std::string& publicKeyHex) {
    (void)deviceName;
    std::string pk = publicKeyHex.empty()
        ? std::string("b07727d6f6cd6e08b58ede525ec3cdeaa252ad9f683feb212ef8a205246554e7")
        : publicKeyHex;
    std::vector<std::pair<std::string, std::string>> kv = {
        {"ch", "2"},
        {"cn", "0,1,2"},
        {"da", "true"},
        {"et", "0,3,5"},
        {"vv", "2"},
        {"ft", FormatAirPlayFeatures(kAirPlayFeatures)},
        {"am", kAirPlayModel},
        {"md", "0,1,2"},
        {"rhd", "5.6.0.0"},
        {"pw", "false"},
        {"sf", "0x4"},
        {"sr", "44100"},
        {"ss", "16"},
        {"sv", "false"},
        {"tp", "UDP"},
        {"txtvers", "1"},
        {"vs", kAirPlaySourceVersion},
        {"vn", "65537"},
        {"pk", pk},
    };
    std::string out;
    for (auto& [k, v] : kv) {
        std::string entry = k + "=" + v;
        if (entry.size() > 255) entry.resize(255);
        out.push_back((char)entry.size());
        out += entry;
    }
    return out;
}

// Global log file for capturing all output
inline FILE*& GetLogFile() {
    static FILE* logFile = nullptr;
    return logFile;
}

inline void SetLogFile(FILE* f) { GetLogFile() = f; }

// Flush the buffered log file (called periodically from the main loop).
inline void FlushLogFile() {
    if (FILE* f = GetLogFile()) fflush(f);
}

// Logging macros - once a log file is installed, log only to the buffered file.
// Real-time threads must not block on console output / per-line disk flush.
#define LOG_IMPL(level, fmt, ...) do { if (FILE* _logf = GetLogFile()) { fprintf(_logf, "[" level "] " fmt "\n", ##__VA_ARGS__); } else { printf("[" level "] " fmt "\n", ##__VA_ARGS__); } } while(0)
#define LOG_INFO(fmt, ...)  LOG_IMPL("INFO",  fmt, ##__VA_ARGS__)
#define LOG_WARN(fmt, ...)  LOG_IMPL("WARN",  fmt, ##__VA_ARGS__)
#define LOG_ERROR(fmt, ...) LOG_IMPL("ERROR", fmt, ##__VA_ARGS__)
#define LOG_DEBUG(fmt, ...) LOG_IMPL("DEBUG", fmt, ##__VA_ARGS__)

// HRESULT checking
#define HR_CHECK(hr, msg) do { \
    HRESULT _hr = (hr); \
    if (FAILED(_hr)) { \
        LOG_ERROR("%s: HRESULT 0x%08X at %s:%d", msg, (unsigned)_hr, __FILE__, __LINE__); \
        return _hr; \
    } \
} while(0)

#define HR_CHECK_VOID(hr, msg) do { \
    HRESULT _hr = (hr); \
    if (FAILED(_hr)) { \
        LOG_ERROR("%s: HRESULT 0x%08X at %s:%d", msg, (unsigned)_hr, __FILE__, __LINE__); \
        return; \
    } \
} while(0)

// Network helpers
inline bool SetNonBlocking(SOCKET sock, bool nonBlocking) {
    u_long mode = nonBlocking ? 1 : 0;
    return ioctlsocket(sock, FIONBIO, &mode) == 0;
}

inline bool SetReuseAddr(SOCKET sock) {
    BOOL optval = TRUE;
    return setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, (const char*)&optval, sizeof(optval)) == 0;
}

// Get local IP address of the WiFi/default adapter
inline std::string GetLocalIPAddress() {
    char hostname[256] = {};
    gethostname(hostname, sizeof(hostname));

    struct addrinfo hints = {};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo* result = nullptr;
    if (getaddrinfo(hostname, nullptr, &hints, &result) == 0 && result) {
        char ip[INET_ADDRSTRLEN] = {};
        struct sockaddr_in* addr = (struct sockaddr_in*)result->ai_addr;
        inet_ntop(AF_INET, &addr->sin_addr, ip, sizeof(ip));
        freeaddrinfo(result);
        std::string ipStr(ip);
        // Skip loopback
        if (ipStr != "127.0.0.1") return ipStr;
    }

    // Fallback: enumerate interfaces
    SOCKET sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock != INVALID_SOCKET) {
        struct sockaddr_in addr;
        addr.sin_family = AF_INET;
        inet_pton(AF_INET, "8.8.8.8", &addr.sin_addr);
        connect(sock, (struct sockaddr*)&addr, sizeof(addr));

        struct sockaddr_in localAddr;
        int len = sizeof(localAddr);
        getsockname(sock, (struct sockaddr*)&localAddr, &len);
        closesocket(sock);

        char ip[INET_ADDRSTRLEN] = {};
        inet_ntop(AF_INET, &localAddr.sin_addr, ip, sizeof(ip));
        return std::string(ip);
    }

    return "0.0.0.0";
}

// Get MAC address of the default adapter
inline std::string GetMacAddress() {
    // Use a UDP socket to find the default interface, then get its MAC
    // Simplified: generate a stable pseudo-MAC based on hostname
    char hostname[256] = {};
    gethostname(hostname, sizeof(hostname));

    // Try IP Helper API
    ULONG bufLen = sizeof(IP_ADAPTER_INFO);
    std::vector<uint8_t> buf(bufLen);
    PIP_ADAPTER_INFO pAdapterInfo = (PIP_ADAPTER_INFO)buf.data();

    if (GetAdaptersInfo(pAdapterInfo, &bufLen) == ERROR_BUFFER_OVERFLOW) {
        buf.resize(bufLen);
        pAdapterInfo = (PIP_ADAPTER_INFO)buf.data();
    }

    if (GetAdaptersInfo(pAdapterInfo, &bufLen) == NO_ERROR) {
        PIP_ADAPTER_INFO pAdapter = pAdapterInfo;
        while (pAdapter) {
            // Skip loopback and non-ethernet/wifi adapters
            if (pAdapter->Type == MIB_IF_TYPE_ETHERNET ||
                pAdapter->Type == IF_TYPE_IEEE80211) {
                char mac[18];
                snprintf(mac, sizeof(mac), "%02X:%02X:%02X:%02X:%02X:%02X",
                    pAdapter->Address[0], pAdapter->Address[1],
                    pAdapter->Address[2], pAdapter->Address[3],
                    pAdapter->Address[4], pAdapter->Address[5]);
                return std::string(mac);
            }
            pAdapter = pAdapter->Next;
        }
    }

    // Fallback: generate a pseudo-MAC
    DWORD hash = 0;
    for (const char* p = hostname; *p; p++)
        hash = hash * 31 + *p;

    char mac[18];
    snprintf(mac, sizeof(mac), "02:%02X:%02X:%02X:%02X:%02X",
        (hash >> 24) & 0xFF, (hash >> 16) & 0xFF,
        (hash >> 8) & 0xFF, hash & 0xFF, 0xAA);
    return std::string(mac);
}

// MAC address without colons (for RAOP service name)
inline std::string MacNoColons(const std::string& mac) {
    std::string result;
    for (char c : mac) {
        if (c != ':') result += c;
    }
    return result;
}

// Read exact N bytes from socket
inline int RecvExact(SOCKET sock, uint8_t* buf, int len) {
    int received = 0;
    while (received < len) {
        int n = recv(sock, (char*)buf + received, len - received, 0);
        if (n <= 0) return n;
        received += n;
    }
    return received;
}

// Read a line from socket (for HTTP/RTSP)
inline std::string ReadLine(SOCKET sock) {
    std::string line;
    char c;
    while (true) {
        int n = recv(sock, &c, 1, 0);
        if (n <= 0) break;
        if (c == '\n') {
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            break;
        }
        line += c;
    }
    return line;
}

// Binary plist helpers (simplified)
// Apple Binary Plist magic: "bplist00"
inline bool IsBinaryPlist(const uint8_t* data, size_t len) {
    return len >= 8 && memcmp(data, "bplist", 6) == 0;
}

// Simple binary plist parser for specific keys
// Returns the value for a string key in a binary plist
inline std::vector<uint8_t> BinaryPlistGetBytes(const uint8_t* data, size_t len, const std::string& key) {
    // Simplified: scan for key string in the plist data
    // Binary plist format: objects at end, offsets in offset table, root at trailer
    // For a proper implementation we'd need a full parser
    // For now, search for the key as ASCII in the data
    size_t keyLen = key.length();
    for (size_t i = 8; i < len - keyLen; i++) {
        if (memcmp(data + i, key.c_str(), keyLen) == 0) {
            // Found key, the value object follows
            // This is a simplified heuristic - works for known structures
            size_t valueStart = i + keyLen;
            // Skip to next object (simplified)
            if (valueStart < len) {
                // Return remaining data as a hint
                return std::vector<uint8_t>(data + valueStart, data + std::min(valueStart + 32, len));
            }
        }
    }
    return {};
}
