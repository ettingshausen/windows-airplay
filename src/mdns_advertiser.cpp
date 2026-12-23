// mdns_advertiser.cpp - mDNS service advertisement using Bonjour (dnssd.dll)
#include "mdns_advertiser.h"
#include "utils.h"

#include <iphlpapi.h>
#pragma comment(lib, "iphlpapi.lib")

// Bonjour dnssd.dll declarations
typedef struct _DNSServiceRef_t* DNSServiceRef;
// Bonjour's TXTRecordRef is a 16-byte value type, not a pointer.
typedef struct _TXTRecordRef_t { char PrivateData[16]; } TXTRecordRef;
typedef uint32_t DNSServiceFlags;
typedef int32_t DNSServiceErrorType;

extern "C" {
    DNSServiceErrorType __cdecl DNSServiceRegister(
        DNSServiceRef* sdRef, DNSServiceFlags flags, uint32_t interfaceIndex,
        const char* name, const char* regtype, const char* domain,
        const char* host, uint16_t port, uint16_t txtLen,
        const void* txtRecord, void* callBack, void* context);

    void __cdecl DNSServiceRefDeallocate(DNSServiceRef sdRef);

    DNSServiceErrorType __cdecl TXTRecordCreate(
        TXTRecordRef* ref, uint16_t bufLen, void* buffer);
    void __cdecl TXTRecordDeallocate(TXTRecordRef* ref);
    DNSServiceErrorType __cdecl TXTRecordSetValue(
        TXTRecordRef* ref, const char* key, uint8_t valueSize, const void* value);
    uint16_t __cdecl TXTRecordGetLength(const TXTRecordRef* ref);
    const void* __cdecl TXTRecordGetBytesPtr(const TXTRecordRef* ref);
}

// Find the IPv4 interface index that owns the given local IP address.
// Registers the Bonjour services on the exact interface the server is bound to
// (Wi-Fi, Wi-Fi Direct hotspot, Ethernet, ...) instead of a hardcoded index.
static uint32_t FindInterfaceIndexForIP(const std::string& ip) {
    ULONG bufLen = sizeof(IP_ADAPTER_INFO);
    std::vector<uint8_t> buf(bufLen);
    PIP_ADAPTER_INFO pInfo = (PIP_ADAPTER_INFO)buf.data();
    DWORD ret = GetAdaptersInfo(pInfo, &bufLen);
    if (ret == ERROR_BUFFER_OVERFLOW) {
        buf.resize(bufLen);
        pInfo = (PIP_ADAPTER_INFO)buf.data();
        ret = GetAdaptersInfo(pInfo, &bufLen);
    }
    if (ret != NO_ERROR) return 0;

    for (PIP_ADAPTER_INFO p = pInfo; p; p = p->Next) {
        for (IP_ADDR_STRING* a = &p->IpAddressList; a; a = a->Next) {
            if (ip == a->IpAddress.String) return p->Index;
        }
    }
    return 0;
}

bool MDNSAdvertiser::Start(const MDNSConfig& config) {
    if (running_) return true;
    config_ = config;

    running_ = true;
    thread_ = std::thread(&MDNSAdvertiser::RunLoop, this);

    LOG_INFO("mDNS: Registering '%s' at %s via Bonjour SDK",
             config_.deviceName.c_str(), config_.localIP.c_str());
    return true;
}

void MDNSAdvertiser::Stop() {
    if (!running_) return;
    running_ = false;
    if (thread_.joinable()) thread_.join();

    if (airplayRef_) { DNSServiceRefDeallocate((DNSServiceRef)airplayRef_); airplayRef_ = nullptr; }
    if (raopRef_) { DNSServiceRefDeallocate((DNSServiceRef)raopRef_); raopRef_ = nullptr; }
    LOG_INFO("mDNS advertiser stopped");
}

void MDNSAdvertiser::RunLoop() {
    // Register _airplay._tcp service
    TXTRecordRef airplayTxt;
    TXTRecordCreate(&airplayTxt, 0, nullptr);

    // TXT records (match UxPlay proven AirPlay 27 profile)
    std::string featuresTxt = FormatAirPlayFeatures(kAirPlayFeatures);
    TXTRecordSetValue(&airplayTxt, "deviceid", (uint8_t)strlen(kAirPlayAccessoryMac), kAirPlayAccessoryMac);
    TXTRecordSetValue(&airplayTxt, "features", (uint8_t)featuresTxt.size(), featuresTxt.c_str());
    TXTRecordSetValue(&airplayTxt, "pw", strlen("false"), "false");
    TXTRecordSetValue(&airplayTxt, "flags", strlen("0x4"), "0x4");
    TXTRecordSetValue(&airplayTxt, "model", strlen(kAirPlayModel), kAirPlayModel);
    const char* pkValue = config_.publicKeyHex.empty()
        ? "b07727d6f6cd6e08b58ede525ec3cdeaa252ad9f683feb212ef8a205246554e7"
        : config_.publicKeyHex.c_str();
    TXTRecordSetValue(&airplayTxt, "pk", (uint8_t)strlen(pkValue), pkValue);
    TXTRecordSetValue(&airplayTxt, "pi", strlen(kAirPlayPi), kAirPlayPi);
    TXTRecordSetValue(&airplayTxt, "srcvers", strlen(kAirPlaySourceVersion), kAirPlaySourceVersion);
    TXTRecordSetValue(&airplayTxt, "vv", strlen("2"), "2");

    // Port in network byte order
    uint16_t airplayPortNet = (config_.airplayPort >> 8) | (config_.airplayPort << 8);

    // Register on the interface owning config_.localIP (Wi-Fi, hotspot, Ethernet, ...).
    // Using 0 registers on ALL interfaces including Hyper-V virtual adapters,
    // which causes hostname resolution to return unreachable IPs
    uint32_t wifiInterface = FindInterfaceIndexForIP(config_.localIP);
    if (wifiInterface == 0) {
        LOG_WARN("mDNS: No interface found for IP %s, registering on all interfaces",
                 config_.localIP.c_str());
        wifiInterface = 0;
    } else {
        LOG_INFO("mDNS: Using interface index %u for %s",
                 wifiInterface, config_.localIP.c_str());
    }

    DNSServiceErrorType err = DNSServiceRegister(
        (DNSServiceRef*)&airplayRef_, 0, wifiInterface,
        config_.deviceName.c_str(),
        "_airplay._tcp",
        nullptr,  // local domain
        nullptr,  // Use system default hostname
        airplayPortNet,
        TXTRecordGetLength(&airplayTxt),
        TXTRecordGetBytesPtr(&airplayTxt),
        nullptr, nullptr);

    if (err == 0) {
        LOG_INFO("Bonjour: Registered _airplay._tcp '%s' port %d",
                 config_.deviceName.c_str(), config_.airplayPort);
    } else {
        LOG_ERROR("Bonjour: Failed to register _airplay._tcp (error %d)", err);
    }
    TXTRecordDeallocate(&airplayTxt);

    // Register _raop._tcp service - match real device format
    TXTRecordRef raopTxt;
    TXTRecordCreate(&raopTxt, 0, nullptr);

    TXTRecordSetValue(&raopTxt, "ch", strlen("2"), "2");
    TXTRecordSetValue(&raopTxt, "cn", strlen("0,1,2"), "0,1,2");
    TXTRecordSetValue(&raopTxt, "da", strlen("true"), "true");
    TXTRecordSetValue(&raopTxt, "et", strlen("0,3,5"), "0,3,5");
    TXTRecordSetValue(&raopTxt, "vv", strlen("2"), "2");
    TXTRecordSetValue(&raopTxt, "ft", (uint8_t)featuresTxt.size(), featuresTxt.c_str());
    TXTRecordSetValue(&raopTxt, "am", strlen(kAirPlayModel), kAirPlayModel);
    TXTRecordSetValue(&raopTxt, "md", strlen("0,1,2"), "0,1,2");
    TXTRecordSetValue(&raopTxt, "rhd", strlen("5.6.0.0"), "5.6.0.0");
    TXTRecordSetValue(&raopTxt, "pw", strlen("false"), "false");
    TXTRecordSetValue(&raopTxt, "sf", strlen("0x4"), "0x4");
    TXTRecordSetValue(&raopTxt, "sr", strlen("44100"), "44100");
    TXTRecordSetValue(&raopTxt, "ss", strlen("16"), "16");
    TXTRecordSetValue(&raopTxt, "sv", strlen("false"), "false");
    TXTRecordSetValue(&raopTxt, "tp", strlen("UDP"), "UDP");
    TXTRecordSetValue(&raopTxt, "txtvers", strlen("1"), "1");
    TXTRecordSetValue(&raopTxt, "vs", strlen(kAirPlaySourceVersion), kAirPlaySourceVersion);
    TXTRecordSetValue(&raopTxt, "vn", strlen("65537"), "65537");
    TXTRecordSetValue(&raopTxt, "pk", (uint8_t)strlen(pkValue), pkValue);

    std::string raopName = MacNoColons(config_.macAddress) + "@" + config_.deviceName;
    uint16_t raopPortNet = airplayPortNet; // UxPlay announces both services on the same port

    err = DNSServiceRegister(
        (DNSServiceRef*)&raopRef_, 0, wifiInterface,
        raopName.c_str(),
        "_raop._tcp",
        nullptr,
        nullptr,  // Use system default hostname
        raopPortNet,
        TXTRecordGetLength(&raopTxt),
        TXTRecordGetBytesPtr(&raopTxt),
        nullptr, nullptr);

    if (err == 0) {
        LOG_INFO("Bonjour: Registered _raop._tcp '%s' port %d",
                 raopName.c_str(), config_.raopPort);
    } else {
        LOG_ERROR("Bonjour: Failed to register _raop._tcp (error %d)", err);
    }
    TXTRecordDeallocate(&raopTxt);

    // Keep thread alive while services are registered
    while (running_) {
        Sleep(1000);
    }
}
