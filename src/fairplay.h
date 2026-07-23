// fairplay.h - FairPlay handshake implementation
// Based on UxPlay's fairplay_playfair.c
#pragma once
#include <windows.h>
#include <stdint.h>
#include <vector>

enum class FPPhase {
    None,
    Phase1,     // Mode query / setup
    Phase2,     // Key exchange
    Phase3,     // Key confirmation
    Complete
};

class FairPlayContext {
public:
    FairPlayContext() = default;

    // Process a FairPlay setup request, returns response data
    std::vector<uint8_t> ProcessSetup(const uint8_t* data, size_t len);

    bool IsComplete() const { return phase_ == FPPhase::Complete; }
    FPPhase GetPhase() const { return phase_; }

    // Get the stored key message (164 bytes from phase 3 handshake)
    const uint8_t* GetKeyMessage() const { return keyMsg_; }
    uint32_t GetKeyMessageLen() const { return keyMsgLen_; }

    // Decrypt the AES key from the SETUP body
    // input: 72 bytes of encrypted key data from RTSP SETUP
    // output: 16 bytes AES key
    bool DecryptAESKey(const uint8_t input[72], uint8_t output[16]);

private:
    FPPhase phase_ = FPPhase::None;
    uint8_t keyMsg_[164] = {};
    uint32_t keyMsgLen_ = 0;
    int phaseCount_ = 0;
};
