// fairplay.h - FairPlay handshake implementation (stub using pre-recorded responses)
#pragma once
#include <windows.h>
#include <stdint.h>
#include <vector>

// FairPlay handshake phase
enum class FPPhase {
    None,
    Phase1,     // Mode query
    Phase2,     // Key exchange
    Phase3,     // Key confirmation
    Complete
};

// FairPlay context for handling fp-setup requests
class FairPlayContext {
public:
    FairPlayContext() = default;

    // Process a FairPlay setup request, returns response data
    // Returns empty vector on error
    std::vector<uint8_t> ProcessSetup(const uint8_t* data, size_t len);

    // Is handshake complete?
    bool IsComplete() const { return phase_ == FPPhase::Complete; }

    // Get the session key after handshake (for AES key decryption)
    const uint8_t* GetSessionKey() const { return sessionKey_; }

    FPPhase GetPhase() const { return phase_; }

private:
    FPPhase phase_ = FPPhase::None;
    uint8_t sessionKey_[16] = {};
    int phaseCount_ = 0;
};
