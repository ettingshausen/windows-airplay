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

    // TXT records with pk and pi - Mac may require these
    TXTRecordSetValue(&airplayTxt, "deviceid", strlen(config_.macAddress.c_str()), config_.macAddress.c_str());
    TXTRecordSetValue(&airplayTxt, "features", strlen("0x5A7FFFF7,0x1E"), "0x5A7FFFF7,0x1E");
    TXTRecordSetValue(&airplayTxt, "flags", strlen("0x4"), "0x4");
    TXTRecordSetValue(&airplayTxt, "manufacturer", strlen("AppleInc"), "AppleInc");
    TXTRecordSetValue(&airplayTxt, "model", strlen("AppleTV6,2"), "AppleTV6,2");
    TXTRecordSetValue(&airplayTxt, "pk", strlen("b07727d6f6cd6e08b58ede525ec3cdeaa252ad9f683feb212ef8a205246554e7"), "b07727d6f6cd6e08b58ede525ec3cdeaa252ad9f683feb212ef8a205246554e7");
    TXTRecordSetValue(&airplayTxt, "pi", strlen("2e388006-13ba-4041-9a67-25dd4a43d536"), "2e388006-13ba-4041-9a67-25dd4a43d536");
    TXTRecordSetValue(&airplayTxt, "serialNumber", strlen("C8QND1EGJC78"), "C8QND1EGJC78");
    TXTRecordSetValue(&airplayTxt, "srcvers", strlen("660.5.1"), "660.5.1");
    TXTRecordSetValue(&airplayTxt, "vv", strlen("2"), "2");

    // Port in network byte order
    uint16_t airplayPortNet = (config_.airplayPort >> 8) | (config_.airplayPort << 8);

    DNSServiceErrorType err = DNSServiceRegister(
        (DNSServiceRef*)&airplayRef_, 0, 0,
        config_.deviceName.c_str(),
        "_airplay._tcp",
        nullptr,  // local domain
        nullptr,  // Use system default hostname (generates proper SRV record)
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
    TXTRecordSetValue(&raopTxt, "cn", strlen("0,1,2,3"), "0,1,2,3");
    TXTRecordSetValue(&raopTxt, "da", strlen("true"), "true");
    TXTRecordSetValue(&raopTxt, "et", strlen("0,3,5,6"), "0,3,5,6");
    TXTRecordSetValue(&raopTxt, "ft", strlen("0x5A7FFFF7,0x1E"), "0x5A7FFFF7,0x1E");
    TXTRecordSetValue(&raopTxt, "md", strlen("0,1,2"), "0,1,2");
    TXTRecordSetValue(&raopTxt, "rhd", strlen("6.0.0.0"), "6.0.0.0");
    TXTRecordSetValue(&raopTxt, "rsf", strlen("0x4"), "0x4");
    TXTRecordSetValue(&raopTxt, "sf", strlen("0x4"), "0x4");
    TXTRecordSetValue(&raopTxt, "sr", strlen("44100"), "44100");
    TXTRecordSetValue(&raopTxt, "ss", strlen("16"), "16");
    TXTRecordSetValue(&raopTxt, "sv", strlen("false"), "false");
    TXTRecordSetValue(&raopTxt, "tp", strlen("UDP"), "UDP");
    TXTRecordSetValue(&raopTxt, "txtvers", strlen("1"), "1");
    TXTRecordSetValue(&raopTxt, "vf", strlen("p2000.1.1"), "p2000.1.1");
    TXTRecordSetValue(&raopTxt, "vn", strlen("65537"), "65537");
    TXTRecordSetValue(&raopTxt, "vs", strlen("660.5.1"), "660.5.1");
    TXTRecordSetValue(&raopTxt, "pk", strlen("b07727d6f6cd6e08b58ede525ec3cdeaa252ad9f683feb212ef8a205246554e7"), "b07727d6f6cd6e08b58ede525ec3cdeaa252ad9f683feb212ef8a205246554e7");

    std::string raopName = MacNoColons(config_.macAddress) + "@" + config_.deviceName;
    uint16_t raopPortNet = (config_.raopPort >> 8) | (config_.raopPort << 8);

    err = DNSServiceRegister(
        (DNSServiceRef*)&raopRef_, 0, 0,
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
