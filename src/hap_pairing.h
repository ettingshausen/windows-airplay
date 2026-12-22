// hap_pairing.h - HomeKit Accessory Protocol pairing implementation
#pragma once

#include <openssl/evp.h>
#include <openssl/kdf.h>
#include <openssl/err.h>
#include <openssl/ec.h>
#include <openssl/rand.h>
#include <openssl/bn.h>
#include <openssl/pem.h>
#include <openssl/bio.h>
#include <stdint.h>
#include <vector>
#include <string>

// TLV8 types (per HAP specification)
#define kTLVType_Method 0x00
#define kTLVType_Identifier 0x01
#define kTLVType_Salt 0x02
#define kTLVType_PublicKey 0x03
#define kTLVType_Proof 0x04
#define kTLVType_EncryptedData 0x05
#define kTLVType_State 0x06
#define kTLVType_Error 0x07
#define kTLVType_Signature 0x0A
#define kTLVType_Flags 0x13

// Pairing flags
#define kPairingFlag_Transient 0x00000010

// TLV8 errors
#define kTLVError_Unknown 0x01
#define kTLVError_Authentication 0x02
#define kTLVError_Backoff 0x03
#define kTLVError_MaxPeers 0x04
#define kTLVError_MaxTries 0x05
#define kTLVError_Unavailable 0x06
#define kTLVError_Busy 0x07

// Pairing methods
#define kPairingMethod_PairSetup 0x00
#define kPairingMethod_PairSetupWithAuth 0x01
#define kPairingMethod_PairVerify 0x02
#define kPairingMethod_AddPairing 0x03
#define kPairingMethod_RemovePairing 0x04
#define kPairingMethod_ListPairings 0x05

class HAPPairing {
public:
    HAPPairing();
    ~HAPPairing();

    // Initialize pairing context
    bool Initialize(const std::string& accessoryId, const std::string& password);

    // Handle pair-setup M1 (SRP start request)
    std::vector<uint8_t> HandlePairSetupM1(const std::vector<uint8_t>& request);

    // Handle pair-setup M3 (SRP client proof)
    std::vector<uint8_t> HandlePairSetupM3(const std::vector<uint8_t>& request);

    // Handle pair-setup M5 (encrypted data)
    std::vector<uint8_t> HandlePairSetupM5(const std::vector<uint8_t>& request);

    // Handle pair-verify M1
    std::vector<uint8_t> HandlePairVerifyM1(const std::vector<uint8_t>& request);

    // Handle pair-verify M3
    std::vector<uint8_t> HandlePairVerifyM3(const std::vector<uint8_t>& request);

    // Encode TLV8 response
    static std::vector<uint8_t> EncodeTLV8(const std::vector<std::pair<uint8_t, std::vector<uint8_t>>>& tlvs);

    // Decode TLV8 request
    static std::vector<std::pair<uint8_t, std::vector<uint8_t>>> DecodeTLV8(const std::vector<uint8_t>& data);

    // Get the Ed25519 long-term public key (hex string for mDNS TXT record)
    std::string GetPublicKeyHex() const;

    // Get the raw Ed25519 long-term public key bytes
    std::vector<uint8_t> GetPublicKeyBytes() const;

    // Take the shared secret for a HAP-encrypted session, if one was just established
    // (after transient pair-setup M3/M4 or pair-verify M3/M4). Cleared after retrieval.
    bool TakeSessionKey(std::vector<uint8_t>& key);

private:
    std::string accessoryId_;
    std::string password_;

    // SRP context (manual implementation, no deprecated SRP API)
    BIGNUM* g_;   // Generator
    BIGNUM* N_;   // Prime (3072-bit)
    BIGNUM* b_;   // Our private key
    BIGNUM* B_;   // Our public key
    BIGNUM* v_;   // Verifier
    uint8_t salt_[16];
    uint8_t K_[64];  // Session key
    uint8_t clientProof_[64];
    uint8_t serverProof_[64];

    // Long-term keys
    EVP_PKEY* longTermKey_;  // Ed25519 key pair

    // Pair-verify ephemeral state
    EVP_PKEY* verifyCurveKey_;  // Ephemeral Curve25519 private key
    std::vector<uint8_t> verifySharedSecret_;  // Shared secret from pair-verify
    std::vector<uint8_t> verifyAccessoryX_;    // Our ephemeral Curve25519 public key (M2)
    std::vector<uint8_t> verifyClientX_;       // Controller's ephemeral Curve25519 public key (M1)

    // Pair-setup transient state / pending encrypted-session key
    bool pairSetupTransient_ = false;
    std::vector<uint8_t> pendingSessionKey_;

    // Helper functions
    BIGNUM* CalculateSRPPublicKey();
    void CalculateVerifier();
    void CalculateSessionKey(const BIGNUM* A);
    void CalculateProofs(const BIGNUM* A);

    // HKDF key derivation
    std::vector<uint8_t> DeriveKey(const uint8_t* key, size_t keyLen,
                                   const std::string& salt, const std::string& info);

    // ChaCha20-Poly1305 encryption/decryption
    std::vector<uint8_t> EncryptChaCha20Poly1305(const std::vector<uint8_t>& plaintext,
                                                  const uint8_t* key, const uint8_t nonce[12]);
    std::vector<uint8_t> DecryptChaCha20Poly1305(const std::vector<uint8_t>& ciphertext,
                                                  const uint8_t* key, const uint8_t nonce[12]);

    // Key persistence
    bool LoadOrCreateKey();
};
