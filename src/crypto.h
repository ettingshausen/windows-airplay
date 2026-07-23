// crypto.h - AES-128-CTR encryption/decryption using Windows CNG (BCrypt)
#pragma once
#include <windows.h>
#include <bcrypt.h>
#include <vector>
#include <stdint.h>

#pragma comment(lib, "bcrypt.lib")

// BCRYPT_CHAIN_MODE_CTR may not be defined on all SDKs
#ifndef BCRYPT_CHAIN_MODE_CTR
#define BCRYPT_CHAIN_MODE_CTR L"ChainingModeCTR"
#endif

class AESCTR {
public:
    AESCTR() = default;
    ~AESCTR() { Cleanup(); }

    // Initialize with 16-byte key and 16-byte IV
    bool Init(const uint8_t key[16], const uint8_t iv[16]) {
        Cleanup();

        NTSTATUS status = BCryptOpenAlgorithmProvider(&hAlg_, BCRYPT_AES_ALGORITHM, nullptr, 0);
        if (!BCRYPT_SUCCESS(status)) return false;

        status = BCryptSetProperty(hAlg_, BCRYPT_CHAINING_MODE,
            (PBYTE)BCRYPT_CHAIN_MODE_CTR, sizeof(BCRYPT_CHAIN_MODE_CTR), 0);
        if (!BCRYPT_SUCCESS(status)) return false;

        status = BCryptGenerateSymmetricKey(hAlg_, &hKey_, nullptr, 0,
            (PUCHAR)key, 16, 0);
        if (!BCRYPT_SUCCESS(status)) return false;

        memcpy(iv_, iv, 16);
        // CTR mode uses the IV as a counter that gets incremented
        memcpy(counter_, iv, 16);
        initialized_ = true;
        return true;
    }

    // Decrypt data in-place
    bool Decrypt(uint8_t* data, size_t len) {
        if (!initialized_) return false;

        // BCrypt in CTR mode: encrypt the counter, XOR with data
        // For CTR mode, decryption is the same as encryption (XOR with keystream)
        ULONG resultLen = 0;

        // Set the IV (counter value)
        BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO authInfo;
        BCRYPT_INIT_AUTH_MODE_INFO(authInfo);

        // For CTR mode, we use the IV directly
        NTSTATUS status = BCryptEncrypt(hKey_, data, (ULONG)len, nullptr,
            counter_, 16, data, (ULONG)len, &resultLen, 0);

        return BCRYPT_SUCCESS(status);
    }

    // Decrypt data to output buffer
    bool Decrypt(const uint8_t* input, size_t len, uint8_t* output) {
        memcpy(output, input, len);
        return Decrypt(output, len);
    }

    bool IsInitialized() const { return initialized_; }

    void Cleanup() {
        if (hKey_) { BCryptDestroyKey(hKey_); hKey_ = nullptr; }
        if (hAlg_) { BCryptCloseAlgorithmProvider(hAlg_, 0); hAlg_ = nullptr; }
        initialized_ = false;
    }

private:
    BCRYPT_ALG_HANDLE hAlg_ = nullptr;
    BCRYPT_KEY_HANDLE hKey_ = nullptr;
    uint8_t iv_[16] = {};
    uint8_t counter_[16] = {};
    bool initialized_ = false;
};

// Simple AES-128-CTR implementation for cases where BCrypt CTR mode
// has issues (some Windows versions). Manual CTR implementation.
class AESCTR_Manual {
public:
    AESCTR_Manual() = default;
    ~AESCTR_Manual() { Cleanup(); }

    bool Init(const uint8_t key[16], const uint8_t iv[16]) {
        Cleanup();

        NTSTATUS status = BCryptOpenAlgorithmProvider(&hAlg_, BCRYPT_AES_ALGORITHM, nullptr, 0);
        if (!BCRYPT_SUCCESS(status)) return false;

        // Use ECB mode for manual CTR
        status = BCryptSetProperty(hAlg_, BCRYPT_CHAINING_MODE,
            (PBYTE)BCRYPT_CHAIN_MODE_ECB, sizeof(BCRYPT_CHAIN_MODE_ECB), 0);
        if (!BCRYPT_SUCCESS(status)) return false;

        status = BCryptGenerateSymmetricKey(hAlg_, &hKey_, nullptr, 0,
            (PUCHAR)key, 16, 0);
        if (!BCRYPT_SUCCESS(status)) return false;

        memcpy(counter_, iv, 16);
        initialized_ = true;
        return true;
    }

    // Encrypt the counter block with AES-ECB
    bool EncryptBlock(const uint8_t input[16], uint8_t output[16]) {
        ULONG resultLen = 0;
        NTSTATUS status = BCryptEncrypt(hKey_,
            (PUCHAR)input, 16, nullptr,
            nullptr, 0,
            output, 16, &resultLen, 0);
        return BCRYPT_SUCCESS(status);
    }

    // Decrypt data using manual CTR mode
    bool Decrypt(uint8_t* data, size_t len) {
        if (!initialized_) return false;

        uint8_t keystream[16];
        size_t offset = 0;

        while (offset < len) {
            // Encrypt counter to get keystream block
            if (!EncryptBlock(counter_, keystream)) return false;

            // XOR keystream with data
            size_t blockLen = std::min((size_t)16, len - offset);
            for (size_t i = 0; i < blockLen; i++) {
                data[offset + i] ^= keystream[i];
            }

            // Increment counter (big-endian)
            IncrementCounter();
            offset += blockLen;
        }

        return true;
    }

    bool Decrypt(const uint8_t* input, size_t len, uint8_t* output) {
        memcpy(output, input, len);
        return Decrypt(output, len);
    }

    bool IsInitialized() const { return initialized_; }

    void Cleanup() {
        if (hKey_) { BCryptDestroyKey(hKey_); hKey_ = nullptr; }
        if (hAlg_) { BCryptCloseAlgorithmProvider(hAlg_, 0); hAlg_ = nullptr; }
        initialized_ = false;
    }

private:
    void IncrementCounter() {
        // Big-endian increment of 128-bit counter
        for (int i = 15; i >= 0; i--) {
            if (++counter_[i] != 0) break;
        }
    }

    BCRYPT_ALG_HANDLE hAlg_ = nullptr;
    BCRYPT_KEY_HANDLE hKey_ = nullptr;
    uint8_t counter_[16] = {};
    bool initialized_ = false;
};

// RSA helpers for FairPlay
bool RSADecryptOAEP(const uint8_t* ciphertext, size_t ctLen,
                    const uint8_t* privateKey, size_t keyLen,
                    uint8_t* plaintext, size_t* ptLen);
