// crypto.cpp - Windows CNG based cryptography implementation
#include "crypto.h"
#include <vector>

bool RSADecryptOAEP(const uint8_t* ciphertext, size_t ctLen,
                    const uint8_t* privateKey, size_t keyLen,
                    uint8_t* plaintext, size_t* ptLen) {
    BCRYPT_KEY_HANDLE hKey = nullptr;
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    bool success = false;

    NTSTATUS status = BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_RSA_ALGORITHM, nullptr, 0);
    if (!BCRYPT_SUCCESS(status)) return false;

    // Import the private key
    // For AirPlay, we use the well-known AirPort Express private key
    status = BCryptImportKeyPair(hAlg, nullptr, BCRYPT_RSAFULLPRIVATE_BLOB,
        &hKey, (PUCHAR)privateKey, (ULONG)keyLen, 0);

    if (BCRYPT_SUCCESS(status)) {
        ULONG resultLen = 0;
        // Use PKCS1 padding for AirPlay compatibility
        status = BCryptDecrypt(hKey, (PUCHAR)ciphertext, (ULONG)ctLen,
            nullptr, nullptr, 0,
            plaintext, (ULONG)*ptLen, &resultLen, BCRYPT_PAD_PKCS1);

        if (BCRYPT_SUCCESS(status)) {
            *ptLen = resultLen;
            success = true;
        }

        BCryptDestroyKey(hKey);
    }

    BCryptCloseAlgorithmProvider(hAlg, 0);
    return success;
}
