// mdns_advertiser.cpp - mDNS service advertisement using Bonjour (dnssd.dll)
#include "mdns_advertiser.h"
#include "utils.h"

#include <iphlpapi.h>
#pragma comment(lib, "iphlpapi.lib")

// Bonjour dnssd.dll declarations
typedef struct _DNSServiceRef_t* DNSServiceRef;
typedef struct _TXTRecordRef_t* TXTRecordRef;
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
    TXTRecordSetValue(&airplayTxt, "deviceid", (uint8_t)config_.macAddress.size(), config_.macAddress.c_str());
    TXTRecordSetValue(&airplayTxt, "features", 8, "0x5A7FFFF7");
    TXTRecordSetValue(&airplayTxt, "flags", 3, "0x4");
    TXTRecordSetValue(&airplayTxt, "model", 10, "AppleTV3,2");
    TXTRecordSetValue(&airplayTxt, "srcvers", 6, "220.68");
    TXTRecordSetValue(&airplayTxt, "vv", 1, "2");
    TXTRecordSetValue(&airplayTxt, "pk", 64, "b07727d6f6cd6e08b58ede525ec3cdeaa252ad9f683feb212ef8a205246554e7");
    TXTRecordSetValue(&airplayTxt, "pi", 36, "2e388006-13ba-4041-9a67-25dd4a43d536");

    // Port in network byte order
    uint16_t airplayPortNet = (config_.airplayPort >> 8) | (config_.airplayPort << 8);

    DNSServiceErrorType err = DNSServiceRegister(
        (DNSServiceRef*)&airplayRef_, 0, 0,
        config_.deviceName.c_str(),
        "_airplay._tcp",
        nullptr,  // local domain
        config_.localIP.c_str(),  // bind to specific IP (not computer name)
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

    // Register _raop._tcp service
    TXTRecordRef raopTxt;
    TXTRecordCreate(&raopTxt, 0, nullptr);
    TXTRecordSetValue(&raopTxt, "txtvers", 1, "1");
    TXTRecordSetValue(&raopTxt, "ch", 1, "2");
    TXTRecordSetValue(&raopTxt, "cn", 7, "0,1,2,3");
    TXTRecordSetValue(&raopTxt, "da", 4, "true");
    TXTRecordSetValue(&raopTxt, "et", 5, "0,1,3,5");
    TXTRecordSetValue(&raopTxt, "sr", 5, "44100");
    TXTRecordSetValue(&raopTxt, "ss", 2, "16");
    TXTRecordSetValue(&raopTxt, "tp", 3, "UDP");
    TXTRecordSetValue(&raopTxt, "vn", 5, "65537");
    TXTRecordSetValue(&raopTxt, "vs", 6, "220.68");
    TXTRecordSetValue(&raopTxt, "pk", 64, "b07727d6f6cd6e08b58ede525ec3cdeaa252ad9f683feb212ef8a205246554e7");

    std::string raopName = MacNoColons(config_.macAddress) + "@" + config_.deviceName;
    uint16_t raopPortNet = (config_.raopPort >> 8) | (config_.raopPort << 8);

    err = DNSServiceRegister(
        (DNSServiceRef*)&raopRef_, 0, 0,
        raopName.c_str(),
        "_raop._tcp",
        nullptr,
        config_.localIP.c_str(),  // bind to specific IP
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
