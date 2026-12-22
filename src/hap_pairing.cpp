// hap_pairing.cpp - HomeKit Accessory Protocol pairing implementation
// Uses manual SRP-6a (no deprecated OpenSSL SRP API)
#include "hap_pairing.h"
#include "utils.h"
#include <openssl/bn.h>
#include <openssl/evp.h>
#include <windows.h>
#include <cstring>
#include <algorithm>

// RFC 5054 3072-bit SRP prime (hex)
static const char* SRP_3072_PRIME_HEX =
    "FFFFFFFFFFFFFFFFC90FDAA22168C234C4C6628B80DC1CD1"
    "29024E088A67CC74020BBEA63B139B22514A08798E3404DD"
    "EF9519B3CD3A431B302B0A6DF25F14374FE1356D6D51C245"
    "E485B576625E7EC6F44C42E9A637ED6B0BFF5CB6F406B7ED"
    "EE386BFB5A899FA5AE9F24117C4B1FE649286651ECE45B3D"
    "C2007CB8A163BF0598DA48361C55D39A69163FA8FD24CF5F"
    "83655D23DCA3AD961C62F356208552BB9ED529077096966D"
    "670C354E4ABC9804F1746C08CA18217C32905E462E36CE3B"
    "E39E772C180E86039B2783A2EC07A28FB5C55DF06F4C52C9"
    "DE2BCBF6955817183995497CEA956AE515D2261898FA0510"
    "15728E5A8AAAC42DAD33170D04507A33A85521ABDF1CBA64"
    "ECFB850458DBEF0A8AEA71575D060C7DB3970F85A6E1E4C7"
    "ABF5AE8CDB0933D71E8C94E04A25619DCEE3D2261AD2EE6B"
    "F12FFA06D98A0864D87602733EC86A64521F2B18177B200C"
    "BBE117577A615D6C770988C0BAD946E208E24FA074E5AB31"
    "43DB5BFCE0FD108E4B82D120A93AD2CAFFFFFFFFFFFFFFFF";

// Helper: SHA-512 hash using EVP API (no deprecation warnings)
static bool SHA512Hash(const uint8_t* data, size_t len, uint8_t* out) {
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    if (!ctx) return false;
    if (EVP_DigestInit_ex(ctx, EVP_sha512(), nullptr) != 1 ||
        EVP_DigestUpdate(ctx, data, len) != 1 ||
        EVP_DigestFinal(ctx, out, nullptr) != 1) {
        EVP_MD_CTX_free(ctx);
        return false;
    }
    EVP_MD_CTX_free(ctx);
    return true;
}

// Helper: Multi-part SHA-512
static bool SHA512HashMulti(uint8_t* out, const void* d1, size_t l1,
                            const void* d2 = nullptr, size_t l2 = 0,
                            const void* d3 = nullptr, size_t l3 = 0,
                            const void* d4 = nullptr, size_t l4 = 0,
                            const void* d5 = nullptr, size_t l5 = 0,
                            const void* d6 = nullptr, size_t l6 = 0) {
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    if (!ctx) return false;
    bool ok = EVP_DigestInit_ex(ctx, EVP_sha512(), nullptr) == 1;
    if (ok && d1) ok = EVP_DigestUpdate(ctx, d1, l1) == 1;
    if (ok && d2) ok = EVP_DigestUpdate(ctx, d2, l2) == 1;
    if (ok && d3) ok = EVP_DigestUpdate(ctx, d3, l3) == 1;
    if (ok && d4) ok = EVP_DigestUpdate(ctx, d4, l4) == 1;
    if (ok && d5) ok = EVP_DigestUpdate(ctx, d5, l5) == 1;
    if (ok && d6) ok = EVP_DigestUpdate(ctx, d6, l6) == 1;
    if (ok) ok = EVP_DigestFinal(ctx, out, nullptr) == 1;
    EVP_MD_CTX_free(ctx);
    return ok;
}

// Helper: BIGNUM to zero-padded byte vector
static std::vector<uint8_t> BNToPaddedBytes(const BIGNUM* bn, int padLen) {
    std::vector<uint8_t> bytes(padLen, 0);
    int len = BN_num_bytes(bn);
    if (len > padLen) len = padLen;
    BN_bn2bin(bn, bytes.data() + (padLen - len));
    return bytes;
}

HAPPairing::HAPPairing()
    : g_(nullptr), N_(nullptr), b_(nullptr), B_(nullptr), v_(nullptr),
      longTermKey_(nullptr), verifyCurveKey_(nullptr) {
    memset(salt_, 0, sizeof(salt_));
    memset(K_, 0, sizeof(K_));
    memset(clientProof_, 0, sizeof(clientProof_));
    memset(serverProof_, 0, sizeof(serverProof_));
}

HAPPairing::~HAPPairing() {
    if (g_) BN_free(g_);
    if (N_) BN_free(N_);
    if (b_) BN_clear_free(b_);
    if (B_) BN_clear_free(B_);
    if (v_) BN_clear_free(v_);
    if (longTermKey_) EVP_PKEY_free(longTermKey_);
    if (verifyCurveKey_) EVP_PKEY_free(verifyCurveKey_);
}

bool HAPPairing::Initialize(const std::string& accessoryId, const std::string& password) {
    accessoryId_ = accessoryId;
    password_ = password;

    // Load SRP 3072-bit group parameters
    N_ = BN_new();
    if (BN_hex2bn(&N_, SRP_3072_PRIME_HEX) == 0) {
        LOG_ERROR("HAP: Failed to load SRP prime");
        return false;
    }

    g_ = BN_new();
    BN_set_word(g_, 5);  // g = 5 for RFC 5054

    LOG_INFO("HAP: SRP group loaded (N=%d bits, g=5)", BN_num_bits(N_));

    // Generate random salt
    if (RAND_bytes(salt_, sizeof(salt_)) != 1) {
        LOG_ERROR("HAP: Failed to generate salt");
        return false;
    }

    // Load or create persistent Ed25519 long-term key pair
    if (!LoadOrCreateKey()) {
        LOG_ERROR("HAP: Failed to load or create Ed25519 key");
        return false;
    }

    // Calculate verifier v = g^x mod N
    CalculateVerifier();

    // Generate our private key b and public key B
    uint8_t bBytes[32];
    if (RAND_bytes(bBytes, sizeof(bBytes)) != 1) {
        LOG_ERROR("HAP: Failed to generate b");
        return false;
    }

    b_ = BN_bin2bn(bBytes, sizeof(bBytes), nullptr);
    B_ = CalculateSRPPublicKey();

    if (!b_ || !B_) {
        LOG_ERROR("HAP: Failed to compute SRP public key");
        return false;
    }

    LOG_INFO("HAP: Pairing initialized (B=%d bits)", BN_num_bits(B_));
    return true;
}

BIGNUM* HAPPairing::CalculateSRPPublicKey() {
    // B = g^b + k*v mod N
    // where k = H(N | PAD(g))
    int N_len = BN_num_bytes(N_);
    BN_CTX* ctx = BN_CTX_new();
    if (!ctx) return nullptr;

    // Calculate k = H(N | PAD(g))
    auto nBytes = BNToPaddedBytes(N_, N_len);
    auto gPadded = BNToPaddedBytes(g_, N_len);

    uint8_t kHash[64];
    SHA512HashMulti(kHash, nBytes.data(), nBytes.size(),
                    gPadded.data(), gPadded.size());
    BIGNUM* k = BN_bin2bn(kHash, 64, nullptr);

    // Calculate g^b mod N
    BIGNUM* t0 = BN_new();
    BN_mod_exp(t0, g_, b_, N_, ctx);

    // Calculate k*v mod N
    BIGNUM* t1 = BN_new();
    BN_mod_mul(t1, v_, k, N_, ctx);

    // B = (g^b + k*v) mod N
    BIGNUM* B = BN_new();
    BN_mod_add(B, t0, t1, N_, ctx);

    BN_CTX_free(ctx);
    BN_clear_free(t0);
    BN_clear_free(t1);
    BN_clear_free(k);

    return B;
}

void HAPPairing::CalculateVerifier() {
    // v = g^x mod N
    // x = H(salt | H("Pair-Setup:password"))
    int N_len = BN_num_bytes(N_);

    // H("Pair-Setup:password")
    std::string identity = "Pair-Setup:" + password_;
    uint8_t hash1[64];
    SHA512Hash((const uint8_t*)identity.c_str(), identity.size(), hash1);

    // x = H(salt | hash1)
    uint8_t hash2[64];
    SHA512HashMulti(hash2, salt_, sizeof(salt_), hash1, sizeof(hash1));

    BIGNUM* x = BN_bin2bn(hash2, 64, nullptr);
    BN_CTX* ctx = BN_CTX_new();

    v_ = BN_new();
    BN_mod_exp(v_, g_, x, N_, ctx);

    BN_CTX_free(ctx);
    BN_clear_free(x);
}

void HAPPairing::CalculateSessionKey(const BIGNUM* A) {
    // u = H(PAD(A) | PAD(B))
    int N_len = BN_num_bytes(N_);

    auto aPadded = BNToPaddedBytes(A, N_len);
    auto bPadded = BNToPaddedBytes(B_, N_len);

    uint8_t hash[64];
    SHA512HashMulti(hash, aPadded.data(), aPadded.size(),
                    bPadded.data(), bPadded.size());
    BIGNUM* u = BN_bin2bn(hash, 64, nullptr);

    // S = (A * v^u)^b mod N
    BN_CTX* ctx = BN_CTX_new();
    BIGNUM* t0 = BN_new();
    BN_mod_exp(t0, v_, u, N_, ctx);

    BIGNUM* t1 = BN_new();
    BN_mod_mul(t1, A, t0, N_, ctx);

    BIGNUM* S = BN_new();
    BN_mod_exp(S, t1, b_, N_, ctx);

    // K = H(PAD(S))
    auto sPadded = BNToPaddedBytes(S, N_len);
    SHA512Hash(sPadded.data(), sPadded.size(), K_);

    BN_CTX_free(ctx);
    BN_clear_free(t0);
    BN_clear_free(t1);
    BN_clear_free(S);
    BN_clear_free(u);
}

void HAPPairing::CalculateProofs(const BIGNUM* A) {
    // M_client = H(H(N) xor H(g) | H(username) | salt | PAD(A) | PAD(B) | K)
    int N_len = BN_num_bytes(N_);

    // H(N)
    auto nBytes = BNToPaddedBytes(N_, N_len);
    uint8_t hN[64];
    SHA512Hash(nBytes.data(), nBytes.size(), hN);

    // H(g): HAP hashes the big-endian minimal representation of g (0x05), NOT PAD(g).
    // (Matches fast-srp-hap getM1: hash(g.toBuffer(true))). This is what Apple's
    // HAP controller expects for the SRP client proof.
    uint8_t gMin[16] = {};
    int gLen = BN_bn2bin(g_, gMin);
    uint8_t hG[64];
    SHA512Hash(gMin, (size_t)gLen, hG);

    // H(N) xor H(g)
    uint8_t hNxorG[64];
    for (int i = 0; i < 64; i++) {
        hNxorG[i] = hN[i] ^ hG[i];
    }

    // H("Pair-Setup")
    uint8_t hUsername[64];
    SHA512Hash((const uint8_t*)"Pair-Setup", 10, hUsername);

    // PAD(A) and PAD(B)
    auto aPadded = BNToPaddedBytes(A, N_len);
    auto bPadded = BNToPaddedBytes(B_, N_len);

    // M_client = H(hNxorG | hUsername | salt | PAD(A) | PAD(B) | K)
    SHA512HashMulti(clientProof_,
                    hNxorG, 64,
                    hUsername, 64,
                    salt_, sizeof(salt_),
                    aPadded.data(), aPadded.size(),
                    bPadded.data(), bPadded.size(),
                    K_, sizeof(K_));

    // M_server = H(PAD(A) | M_client | K)
    SHA512HashMulti(serverProof_,
                    aPadded.data(), aPadded.size(),
                    clientProof_, sizeof(clientProof_),
                    K_, sizeof(K_));
}

std::vector<uint8_t> HAPPairing::HandlePairSetupM1(const std::vector<uint8_t>& request) {
    // M1: SRP start request -> return salt and public key B (M2)
    auto tlvs = DecodeTLV8(request);

    // Detect transient pair-setup (PIN-only, stops after M4) and echo flags
    pairSetupTransient_ = false;
    pendingSessionKey_.clear();
    std::vector<uint8_t> flags;
    for (auto& [type, value] : tlvs) {
        if (type == kTLVType_Flags) flags = value;
    }
    uint32_t flagsVal = 0;
    for (uint8_t b : flags) flagsVal = (flagsVal << 8) | b;
    if (flagsVal & kPairingFlag_Transient) {
        pairSetupTransient_ = true;
        LOG_INFO("HAP: transient pair-setup requested (flags=0x%08X)", flagsVal);
    }

    std::vector<std::pair<uint8_t, std::vector<uint8_t>>> response;
    uint8_t state = 2;
    response.push_back({kTLVType_State, {state}});
    response.push_back({kTLVType_Salt, std::vector<uint8_t>(salt_, salt_ + sizeof(salt_))});

    // Public key B - zero-padded to N length
    int N_len = BN_num_bytes(N_);
    auto bBytes = BNToPaddedBytes(B_, N_len);
    response.push_back({kTLVType_PublicKey, bBytes});

    if (!flags.empty()) {
        response.push_back({kTLVType_Flags, flags});
    }

    LOG_INFO("HAP: M1 -> M2: B=%d bytes (padded to %d), salt=%zu bytes",
             BN_num_bytes(B_), N_len, sizeof(salt_));

    return EncodeTLV8(response);
}

std::vector<uint8_t> HAPPairing::HandlePairSetupM3(const std::vector<uint8_t>& request) {
    // M3: SRP client proof -> verify and return server proof (M4)
    auto tlvs = DecodeTLV8(request);

    std::vector<uint8_t> A_bytes, client_proof;
    for (auto& [type, value] : tlvs) {
        if (type == kTLVType_PublicKey) A_bytes = value;
        if (type == kTLVType_Proof) client_proof = value;
    }

    if (A_bytes.empty() || client_proof.empty()) {
        LOG_ERROR("HAP: M3 missing public key or proof");
        std::vector<std::pair<uint8_t, std::vector<uint8_t>>> response;
        uint8_t state = 4;
        uint8_t error = kTLVError_Authentication;
        response.push_back({kTLVType_State, {state}});
        response.push_back({kTLVType_Error, {error}});
        return EncodeTLV8(response);
    }

    BIGNUM* A = BN_bin2bn(A_bytes.data(), (int)A_bytes.size(), nullptr);
    if (!A) {
        LOG_ERROR("HAP: M3 invalid public key");
        std::vector<std::pair<uint8_t, std::vector<uint8_t>>> response;
        uint8_t state = 4;
        uint8_t error = kTLVError_Authentication;
        response.push_back({kTLVType_State, {state}});
        response.push_back({kTLVType_Error, {error}});
        return EncodeTLV8(response);
    }

    // Calculate session key and proofs
    CalculateSessionKey(A);
    CalculateProofs(A);

    LOG_INFO("HAP: M3: client_proof size=%zu, expected=%zu",
             client_proof.size(), sizeof(clientProof_));

    // Verify client proof
    if (client_proof.size() != sizeof(clientProof_) ||
        memcmp(client_proof.data(), clientProof_, sizeof(clientProof_)) != 0) {
        LOG_ERROR("HAP: M3 client proof verification FAILED");
        BN_clear_free(A);
        std::vector<std::pair<uint8_t, std::vector<uint8_t>>> response;
        uint8_t state = 4;
        uint8_t error = kTLVError_Authentication;
        response.push_back({kTLVType_State, {state}});
        response.push_back({kTLVType_Error, {error}});
        return EncodeTLV8(response);
    }

    LOG_INFO("HAP: M3 client proof verified OK");
    BN_clear_free(A);

    // For transient pair-setup the session is encrypted immediately after M4
    // using the SRP session key K (no M5/M6, no pair-verify).
    if (pairSetupTransient_) {
        pendingSessionKey_.assign(K_, K_ + sizeof(K_));
        LOG_INFO("HAP: transient pair-setup complete - session encryption pending");
    }

    // Return server proof (M4)
    std::vector<std::pair<uint8_t, std::vector<uint8_t>>> response;
    uint8_t state = 4;
    response.push_back({kTLVType_State, {state}});
    response.push_back({kTLVType_Proof, std::vector<uint8_t>(serverProof_, serverProof_ + sizeof(serverProof_))});

    return EncodeTLV8(response);
}

// --- Persisted controller pairing records (identifier + Ed25519 long-term public key) ---
static std::string GetControllerPairingPath() {
    char path[MAX_PATH] = {};
    GetEnvironmentVariableA("APPDATA", path, MAX_PATH);
    std::string dir = std::string(path) + "\\WinAirplay";
    CreateDirectoryA(dir.c_str(), nullptr);
    return dir + "\\hap_controller.txt";
}

static std::string BytesToHex(const std::vector<uint8_t>& v) {
    static const char* digits = "0123456789abcdef";
    std::string s;
    s.reserve(v.size() * 2);
    for (uint8_t b : v) {
        s.push_back(digits[b >> 4]);
        s.push_back(digits[b & 0x0F]);
    }
    return s;
}

static std::vector<uint8_t> HexToBytes(const std::string& s) {
    auto hexVal = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::vector<uint8_t> out;
    if (s.size() % 2) return out;
    out.reserve(s.size() / 2);
    for (size_t i = 0; i + 1 < s.size(); i += 2) {
        int hi = hexVal(s[i]), lo = hexVal(s[i + 1]);
        if (hi < 0 || lo < 0) return {};
        out.push_back((uint8_t)((hi << 4) | lo));
    }
    return out;
}

static bool LoadControllerLTPK(const std::vector<uint8_t>& identifier, std::vector<uint8_t>& ltpk) {
    std::string want = BytesToHex(identifier);
    FILE* f = nullptr;
    fopen_s(&f, GetControllerPairingPath().c_str(), "rb");
    if (!f) return false;
    char line[2048];
    bool found = false;
    while (fgets(line, sizeof(line), f)) {
        std::string entry(line);
        while (!entry.empty() && (entry.back() == '\n' || entry.back() == '\r')) entry.pop_back();
        size_t sp = entry.find(' ');
        if (sp == std::string::npos || entry.substr(0, sp) != want) continue;
        ltpk = HexToBytes(entry.substr(sp + 1));
        found = ltpk.size() == 32;
        break;
    }
    fclose(f);
    return found;
}

static bool SaveControllerPairing(const std::vector<uint8_t>& identifier, const std::vector<uint8_t>& ltpk) {
    std::string want = BytesToHex(identifier);
    std::string path = GetControllerPairingPath();
    std::vector<std::string> lines;
    FILE* f = nullptr;
    fopen_s(&f, path.c_str(), "rb");
    if (f) {
        char line[2048];
        while (fgets(line, sizeof(line), f)) {
            std::string entry(line);
            while (!entry.empty() && (entry.back() == '\n' || entry.back() == '\r')) entry.pop_back();
            if (entry.empty()) continue;
            size_t sp = entry.find(' ');
            if (sp != std::string::npos && entry.substr(0, sp) == want) continue;
            lines.push_back(entry);
        }
        fclose(f);
    }
    lines.push_back(want + " " + BytesToHex(ltpk));
    fopen_s(&f, path.c_str(), "wb");
    if (!f) return false;
    for (auto& l : lines) {
        fwrite(l.data(), 1, l.size(), f);
        fputc('\n', f);
    }
    fclose(f);
    return true;
}

std::vector<uint8_t> HAPPairing::HandlePairSetupM5(const std::vector<uint8_t>& request) {
    // M5: Encrypted data with iOS device info -> verify and return M6
    auto tlvs = DecodeTLV8(request);

    std::vector<uint8_t> encrypted;
    for (auto& [type, value] : tlvs) {
        if (type == kTLVType_EncryptedData) encrypted = value;
    }

    if (encrypted.empty()) {
        std::vector<std::pair<uint8_t, std::vector<uint8_t>>> response;
        uint8_t state = 6;
        uint8_t error = kTLVError_Authentication;
        response.push_back({kTLVType_State, {state}});
        response.push_back({kTLVType_Error, {error}});
        return EncodeTLV8(response);
    }

    // Derive encryption key
    auto key = DeriveKey(K_, sizeof(K_), "Pair-Setup-Encrypt-Salt", "Pair-Setup-Encrypt-Info");

    // Decrypt: nonce = 4 zero bytes + "PS-Msg05" = 12 bytes
    uint8_t nonce[12] = {0, 0, 0, 0, 'P', 'S', '-', 'M', 's', 'g', '0', '5'};
    auto decrypted = DecryptChaCha20Poly1305(encrypted, key.data(), nonce);

    if (decrypted.empty()) {
        LOG_ERROR("HAP: M5 decryption failed");
        std::vector<std::pair<uint8_t, std::vector<uint8_t>>> response;
        uint8_t state = 6;
        uint8_t error = kTLVError_Authentication;
        response.push_back({kTLVType_State, {state}});
        response.push_back({kTLVType_Error, {error}});
        return EncodeTLV8(response);
    }

    // Parse sub-TLVs
    auto subTlvs = DecodeTLV8(decrypted);
    std::vector<uint8_t> identifier, iosPublicKey, signature;
    for (auto& [type, value] : subTlvs) {
        if (type == kTLVType_Identifier) identifier = value;
        if (type == kTLVType_PublicKey) iosPublicKey = value;
        if (type == kTLVType_Signature) signature = value;
    }

    if (identifier.empty() || iosPublicKey.empty() || signature.empty()) {
        LOG_ERROR("HAP: M5 missing sub-TLV fields");
        std::vector<std::pair<uint8_t, std::vector<uint8_t>>> response;
        uint8_t state = 6;
        uint8_t error = kTLVError_Authentication;
        response.push_back({kTLVType_State, {state}});
        response.push_back({kTLVType_Error, {error}});
        return EncodeTLV8(response);
    }

    // Verify iOS signature
    auto iosInfoKey = DeriveKey(K_, sizeof(K_), "Pair-Setup-Controller-Sign-Salt",
                                "Pair-Setup-Controller-Sign-Info");

    // iOSDeviceInfo = iOSInfoKey + iOSIdentifier + iOSXPubKey
    std::vector<uint8_t> iosDeviceInfo;
    iosDeviceInfo.insert(iosDeviceInfo.end(), iosInfoKey.begin(), iosInfoKey.end());
    iosDeviceInfo.insert(iosDeviceInfo.end(), identifier.begin(), identifier.end());
    iosDeviceInfo.insert(iosDeviceInfo.end(), iosPublicKey.begin(), iosPublicKey.end());

    EVP_PKEY* iosKey = EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, nullptr,
                                                     iosPublicKey.data(), iosPublicKey.size());
    if (!iosKey) {
        LOG_ERROR("HAP: M5 invalid iOS public key");
        std::vector<std::pair<uint8_t, std::vector<uint8_t>>> response;
        uint8_t state = 6;
        uint8_t error = kTLVError_Authentication;
        response.push_back({kTLVType_State, {state}});
        response.push_back({kTLVType_Error, {error}});
        return EncodeTLV8(response);
    }

    EVP_MD_CTX* mdCtx = EVP_MD_CTX_new();
    EVP_DigestVerifyInit(mdCtx, nullptr, nullptr, nullptr, iosKey);
    int result = EVP_DigestVerify(mdCtx, signature.data(), signature.size(),
                                   iosDeviceInfo.data(), iosDeviceInfo.size());
    EVP_MD_CTX_free(mdCtx);
    EVP_PKEY_free(iosKey);

    if (result != 1) {
        LOG_ERROR("HAP: M5 iOS signature verification FAILED");
        std::vector<std::pair<uint8_t, std::vector<uint8_t>>> response;
        uint8_t state = 6;
        uint8_t error = kTLVError_Authentication;
        response.push_back({kTLVType_State, {state}});
        response.push_back({kTLVType_Error, {error}});
        return EncodeTLV8(response);
    }

    LOG_INFO("HAP: M5 iOS signature verified OK, id=%s",
             std::string(identifier.begin(), identifier.end()).c_str());

    // Remember the controller's long-term key so pair-verify M3 can verify its signature
    if (!SaveControllerPairing(identifier, iosPublicKey)) {
        LOG_WARN("HAP: Failed to persist controller pairing");
    }

    // Generate M6 response
    auto accessoryInfoKey = DeriveKey(K_, sizeof(K_), "Pair-Setup-Accessory-Sign-Salt",
                                      "Pair-Setup-Accessory-Sign-Info");

    // Get accessory public key
    auto accessoryPubKey = GetPublicKeyBytes();

    // AccessoryInfo = AccessoryInfoKey + AccessoryID + AccessoryXPubKey
    std::vector<uint8_t> accessoryInfo;
    accessoryInfo.insert(accessoryInfo.end(), accessoryInfoKey.begin(), accessoryInfoKey.end());
    accessoryInfo.insert(accessoryInfo.end(), accessoryId_.begin(), accessoryId_.end());
    accessoryInfo.insert(accessoryInfo.end(), accessoryPubKey.begin(), accessoryPubKey.end());

    // Sign with Ed25519
    size_t signatureLen = 64;
    std::vector<uint8_t> accessorySignature(signatureLen);
    mdCtx = EVP_MD_CTX_new();
    EVP_DigestSignInit(mdCtx, nullptr, nullptr, nullptr, longTermKey_);
    EVP_DigestSign(mdCtx, accessorySignature.data(), &signatureLen,
                   accessoryInfo.data(), accessoryInfo.size());
    accessorySignature.resize(signatureLen);
    EVP_MD_CTX_free(mdCtx);

    // Construct sub-TLVs
    std::vector<std::pair<uint8_t, std::vector<uint8_t>>> subResponse;
    subResponse.push_back({kTLVType_Identifier,
                           std::vector<uint8_t>(accessoryId_.begin(), accessoryId_.end())});
    subResponse.push_back({kTLVType_PublicKey, accessoryPubKey});
    subResponse.push_back({kTLVType_Signature, accessorySignature});

    auto subEncoded = EncodeTLV8(subResponse);

    // Encrypt M6 with the Pair-Setup-Encrypt key (same key as M5), nonce "PS-Msg06"
    uint8_t nonce2[12] = {0, 0, 0, 0, 'P', 'S', '-', 'M', 's', 'g', '0', '6'};
    auto encrypted2 = EncryptChaCha20Poly1305(subEncoded, key.data(), nonce2);

    std::vector<std::pair<uint8_t, std::vector<uint8_t>>> response;
    uint8_t state = 6;
    response.push_back({kTLVType_State, {state}});
    response.push_back({kTLVType_EncryptedData, encrypted2});

    LOG_INFO("HAP: M6 response generated (%zu bytes encrypted)", encrypted2.size());
    return EncodeTLV8(response);
}

std::vector<uint8_t> HAPPairing::HandlePairVerifyM1(const std::vector<uint8_t>& request) {
    // M1: Verify start -> generate Curve25519 key, compute shared secret, return M2
    if (verifyCurveKey_) {
        EVP_PKEY_free(verifyCurveKey_);
        verifyCurveKey_ = nullptr;
    }
    verifySharedSecret_.clear();
    verifyAccessoryX_.clear();
    verifyClientX_.clear();
    pendingSessionKey_.clear();

    // Generate Curve25519 key pair
    EVP_PKEY_CTX* pctx = EVP_PKEY_CTX_new_id(EVP_PKEY_X25519, nullptr);
    EVP_PKEY_keygen_init(pctx);
    EVP_PKEY* curveKey = nullptr;
    EVP_PKEY_keygen(pctx, &curveKey);
    EVP_PKEY_CTX_free(pctx);
    verifyCurveKey_ = curveKey;

    // Get our public key
    size_t pubKeyLen = 0;
    EVP_PKEY_get_raw_public_key(curveKey, nullptr, &pubKeyLen);
    std::vector<uint8_t> ourPubKey(pubKeyLen);
    EVP_PKEY_get_raw_public_key(curveKey, ourPubKey.data(), &pubKeyLen);

    // Parse iOS public key from request
    auto tlvs = DecodeTLV8(request);
    std::vector<uint8_t> iosPubKey;
    for (auto& [type, value] : tlvs) {
        if (type == kTLVType_PublicKey) iosPubKey = value;
    }

    if (iosPubKey.size() != 32) {
        LOG_ERROR("HAP: pair-verify M1 missing/invalid iOS public key");
        std::vector<std::pair<uint8_t, std::vector<uint8_t>>> response;
        uint8_t state = 2;
        uint8_t error = kTLVError_Authentication;
        response.push_back({kTLVType_State, {state}});
        response.push_back({kTLVType_Error, {error}});
        return EncodeTLV8(response);
    }

    // Calculate shared secret
    EVP_PKEY_CTX* deriveCtx = EVP_PKEY_CTX_new(curveKey, nullptr);
    EVP_PKEY_derive_init(deriveCtx);
    EVP_PKEY* iosCurveKey = EVP_PKEY_new_raw_public_key(EVP_PKEY_X25519, nullptr,
                                                          iosPubKey.data(), iosPubKey.size());
    EVP_PKEY_derive_set_peer(deriveCtx, iosCurveKey);

    size_t sharedSecretLen = 0;
    EVP_PKEY_derive(deriveCtx, nullptr, &sharedSecretLen);
    verifySharedSecret_.resize(sharedSecretLen);
    EVP_PKEY_derive(deriveCtx, verifySharedSecret_.data(), &sharedSecretLen);

    EVP_PKEY_CTX_free(deriveCtx);
    EVP_PKEY_free(iosCurveKey);

    // Derive encryption key
    auto encKey = DeriveKey(verifySharedSecret_.data(), verifySharedSecret_.size(),
                            "Pair-Verify-Encrypt-Salt", "Pair-Verify-Encrypt-Info");

    // AccessoryInfo = AccessoryX + AccessoryID + ControllerX
    // (HAP pair-verify M2 binds both ephemeral Curve25519 public keys)
    verifyAccessoryX_ = ourPubKey;
    verifyClientX_ = iosPubKey;
    std::vector<uint8_t> accessoryInfo;
    accessoryInfo.insert(accessoryInfo.end(), ourPubKey.begin(), ourPubKey.end());
    accessoryInfo.insert(accessoryInfo.end(), accessoryId_.begin(), accessoryId_.end());
    accessoryInfo.insert(accessoryInfo.end(), iosPubKey.begin(), iosPubKey.end());

    // Sign with Ed25519
    size_t signatureLen = 64;
    std::vector<uint8_t> accessorySignature(signatureLen);
    EVP_MD_CTX* mdCtx = EVP_MD_CTX_new();
    EVP_DigestSignInit(mdCtx, nullptr, nullptr, nullptr, longTermKey_);
    EVP_DigestSign(mdCtx, accessorySignature.data(), &signatureLen,
                   accessoryInfo.data(), accessoryInfo.size());
    accessorySignature.resize(signatureLen);
    EVP_MD_CTX_free(mdCtx);

    // Sub-TLVs: identifier + signature
    std::vector<std::pair<uint8_t, std::vector<uint8_t>>> subTlvs;
    subTlvs.push_back({kTLVType_Identifier,
                       std::vector<uint8_t>(accessoryId_.begin(), accessoryId_.end())});
    subTlvs.push_back({kTLVType_Signature, accessorySignature});
    auto subEncoded = EncodeTLV8(subTlvs);

    // Encrypt: nonce = 4 zero bytes + "PV-Msg02" = 12 bytes
    uint8_t nonce[12] = {0, 0, 0, 0, 'P', 'V', '-', 'M', 's', 'g', '0', '2'};
    auto encrypted = EncryptChaCha20Poly1305(subEncoded, encKey.data(), nonce);

    std::vector<std::pair<uint8_t, std::vector<uint8_t>>> response;
    uint8_t state = 2;
    response.push_back({kTLVType_State, {state}});
    response.push_back({kTLVType_PublicKey, ourPubKey});
    response.push_back({kTLVType_EncryptedData, encrypted});

    LOG_INFO("HAP: pair-verify M1 -> M2 (%zu bytes)", encrypted.size());
    return EncodeTLV8(response);
}

std::vector<uint8_t> HAPPairing::HandlePairVerifyM3(const std::vector<uint8_t>& request) {
    // M3: Decrypt, verify iOS signature, return M4 success
    auto tlvs = DecodeTLV8(request);

    std::vector<uint8_t> encrypted;
    for (auto& [type, value] : tlvs) {
        if (type == kTLVType_EncryptedData) encrypted = value;
    }

    if (encrypted.empty() || verifySharedSecret_.empty()) {
        LOG_ERROR("HAP: pair-verify M3 missing data");
        std::vector<std::pair<uint8_t, std::vector<uint8_t>>> response;
        uint8_t state = 4;
        uint8_t error = kTLVError_Authentication;
        response.push_back({kTLVType_State, {state}});
        response.push_back({kTLVType_Error, {error}});
        return EncodeTLV8(response);
    }

    auto encKey = DeriveKey(verifySharedSecret_.data(), verifySharedSecret_.size(),
                            "Pair-Verify-Encrypt-Salt", "Pair-Verify-Encrypt-Info");

    // Decrypt: nonce = 4 zero bytes + "PV-Msg03" = 12 bytes
    uint8_t nonce[12] = {0, 0, 0, 0, 'P', 'V', '-', 'M', 's', 'g', '0', '3'};
    auto decrypted = DecryptChaCha20Poly1305(encrypted, encKey.data(), nonce);

    if (decrypted.empty()) {
        LOG_ERROR("HAP: pair-verify M3 decryption failed");
        std::vector<std::pair<uint8_t, std::vector<uint8_t>>> response;
        uint8_t state = 4;
        uint8_t error = kTLVError_Authentication;
        response.push_back({kTLVType_State, {state}});
        response.push_back({kTLVType_Error, {error}});
        return EncodeTLV8(response);
    }

    // Parse sub-TLVs
    auto subTlvs = DecodeTLV8(decrypted);
    std::vector<uint8_t> identifier, signature;
    for (auto& [type, value] : subTlvs) {
        if (type == kTLVType_Identifier) identifier = value;
        if (type == kTLVType_Signature) signature = value;
    }

    LOG_INFO("HAP: pair-verify M3 decrypted OK, id=%s",
             identifier.empty() ? "?" : std::string(identifier.begin(), identifier.end()).c_str());

    auto failAuth = [&]() {
        if (verifyCurveKey_) {
            EVP_PKEY_free(verifyCurveKey_);
            verifyCurveKey_ = nullptr;
        }
        verifySharedSecret_.clear();
        verifyAccessoryX_.clear();
        verifyClientX_.clear();
        std::vector<std::pair<uint8_t, std::vector<uint8_t>>> response;
        uint8_t state = 4;
        uint8_t error = kTLVError_Authentication;
        response.push_back({kTLVType_State, {state}});
        response.push_back({kTLVType_Error, {error}});
        return EncodeTLV8(response);
    };

    if (identifier.empty() || signature.size() != 64) {
        LOG_ERROR("HAP: pair-verify M3 missing identifier or signature");
        return failAuth();
    }

    std::vector<uint8_t> controllerLTPK;
    if (!LoadControllerLTPK(identifier, controllerLTPK) ||
        verifyClientX_.size() != 32 || verifyAccessoryX_.size() != 32) {
        LOG_ERROR("HAP: pair-verify M3 unknown controller or missing session state");
        return failAuth();
    }

    // ControllerInfo = ControllerX + ControllerID + AccessoryX
    std::vector<uint8_t> clientInfo;
    clientInfo.insert(clientInfo.end(), verifyClientX_.begin(), verifyClientX_.end());
    clientInfo.insert(clientInfo.end(), identifier.begin(), identifier.end());
    clientInfo.insert(clientInfo.end(), verifyAccessoryX_.begin(), verifyAccessoryX_.end());

    EVP_PKEY* iosKey = EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, nullptr,
                                                     controllerLTPK.data(), controllerLTPK.size());
    if (!iosKey) {
        LOG_ERROR("HAP: pair-verify M3 invalid stored controller key");
        return failAuth();
    }
    EVP_MD_CTX* mdCtx = EVP_MD_CTX_new();
    EVP_DigestVerifyInit(mdCtx, nullptr, nullptr, nullptr, iosKey);
    int verified = EVP_DigestVerify(mdCtx, signature.data(), signature.size(),
                                    clientInfo.data(), clientInfo.size());
    EVP_MD_CTX_free(mdCtx);
    EVP_PKEY_free(iosKey);
    if (verified != 1) {
        LOG_ERROR("HAP: pair-verify M3 controller signature verification FAILED");
        return failAuth();
    }
    LOG_INFO("HAP: pair-verify M3 controller signature verified OK");

    // Hand the Curve25519 shared secret to the transport for session encryption
    pendingSessionKey_ = verifySharedSecret_;
    LOG_INFO("HAP: pair-verify M4 success - session encryption pending");

    // Clean up verify state
    if (verifyCurveKey_) {
        EVP_PKEY_free(verifyCurveKey_);
        verifyCurveKey_ = nullptr;
    }
    verifySharedSecret_.clear();
    verifyAccessoryX_.clear();
    verifyClientX_.clear();

    // Return success (M4)
    std::vector<std::pair<uint8_t, std::vector<uint8_t>>> response;
    uint8_t state = 4;
    response.push_back({kTLVType_State, {state}});

    LOG_INFO("HAP: pair-verify M4 success");
    return EncodeTLV8(response);
}

std::vector<uint8_t> HAPPairing::EncodeTLV8(
    const std::vector<std::pair<uint8_t, std::vector<uint8_t>>>& tlvs) {
    std::vector<uint8_t> encoded;
    for (auto& [type, value] : tlvs) {
        size_t remaining = value.size();
        size_t pos = 0;
        while (remaining > 0) {
            size_t chunkSize = std::min(remaining, (size_t)255);
            encoded.push_back(type);
            encoded.push_back((uint8_t)chunkSize);
            encoded.insert(encoded.end(), value.begin() + pos,
                          value.begin() + pos + chunkSize);
            pos += chunkSize;
            remaining -= chunkSize;
        }
    }
    return encoded;
}

std::vector<std::pair<uint8_t, std::vector<uint8_t>>> HAPPairing::DecodeTLV8(
    const std::vector<uint8_t>& encoded) {
    std::vector<std::pair<uint8_t, std::vector<uint8_t>>> tlvs;
    size_t pos = 0;
    while (pos < encoded.size()) {
        if (pos + 2 > encoded.size()) break;
        uint8_t type = encoded[pos++];
        uint8_t length = encoded[pos++];
        if (pos + length > encoded.size()) break;

        bool found = false;
        for (auto& [t, v] : tlvs) {
            if (t == type) {
                v.insert(v.end(), encoded.begin() + pos, encoded.begin() + pos + length);
                found = true;
                break;
            }
        }
        if (!found) {
            tlvs.push_back({type, std::vector<uint8_t>(encoded.begin() + pos,
                                                       encoded.begin() + pos + length)});
        }
        pos += length;
    }
    return tlvs;
}

std::vector<uint8_t> HAPPairing::DeriveKey(const uint8_t* key, size_t keyLen,
                                            const std::string& salt,
                                            const std::string& info) {
    EVP_PKEY_CTX* pctx = EVP_PKEY_CTX_new_id(EVP_PKEY_HKDF, nullptr);
    EVP_PKEY_derive_init(pctx);
    EVP_PKEY_CTX_set_hkdf_md(pctx, EVP_sha512());
    EVP_PKEY_CTX_set1_hkdf_salt(pctx, (const uint8_t*)salt.c_str(), (int)salt.length());
    EVP_PKEY_CTX_set1_hkdf_key(pctx, key, (int)keyLen);
    EVP_PKEY_CTX_add1_hkdf_info(pctx, (const uint8_t*)info.c_str(), (int)info.length());

    std::vector<uint8_t> derived(32);
    size_t derivedLen = derived.size();
    EVP_PKEY_derive(pctx, derived.data(), &derivedLen);
    derived.resize(derivedLen);
    EVP_PKEY_CTX_free(pctx);
    return derived;
}

std::vector<uint8_t> HAPPairing::EncryptChaCha20Poly1305(
    const std::vector<uint8_t>& plaintext,
    const uint8_t* key, const uint8_t nonce[12]) {
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    EVP_EncryptInit_ex(ctx, EVP_chacha20_poly1305(), nullptr, nullptr, nullptr);
    EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_SET_IVLEN, 12, nullptr);
    EVP_EncryptInit_ex(ctx, nullptr, nullptr, key, nonce);

    std::vector<uint8_t> ciphertext(plaintext.size() + 16);
    int outLen = 0;
    EVP_EncryptUpdate(ctx, ciphertext.data(), &outLen, plaintext.data(), (int)plaintext.size());

    int finalLen = 0;
    EVP_EncryptFinal_ex(ctx, ciphertext.data() + outLen, &finalLen);

    EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_GET_TAG, 16,
                        ciphertext.data() + plaintext.size());
    EVP_CIPHER_CTX_free(ctx);

    ciphertext.resize(plaintext.size() + 16);
    return ciphertext;
}

std::vector<uint8_t> HAPPairing::DecryptChaCha20Poly1305(
    const std::vector<uint8_t>& ciphertext,
    const uint8_t* key, const uint8_t nonce[12]) {
    if (ciphertext.size() < 16) return {};

    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    EVP_DecryptInit_ex(ctx, EVP_chacha20_poly1305(), nullptr, nullptr, nullptr);
    EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_SET_IVLEN, 12, nullptr);
    EVP_DecryptInit_ex(ctx, nullptr, nullptr, key, nonce);

    EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_SET_TAG, 16,
                        (void*)(ciphertext.data() + ciphertext.size() - 16));

    std::vector<uint8_t> plaintext(ciphertext.size() - 16);
    int outLen = 0;
    if (EVP_DecryptUpdate(ctx, plaintext.data(), &outLen,
                          ciphertext.data(), (int)(ciphertext.size() - 16)) != 1) {
        EVP_CIPHER_CTX_free(ctx);
        return {};
    }

    int finalLen = 0;
    if (EVP_DecryptFinal_ex(ctx, plaintext.data() + outLen, &finalLen) != 1) {
        EVP_CIPHER_CTX_free(ctx);
        return {};
    }

    EVP_CIPHER_CTX_free(ctx);
    plaintext.resize(outLen + finalLen);
    return plaintext;
}

bool HAPPairing::TakeSessionKey(std::vector<uint8_t>& key) {
    if (pendingSessionKey_.empty()) return false;
    key = pendingSessionKey_;
    pendingSessionKey_.clear();
    return true;
}

// Public key accessors
std::vector<uint8_t> HAPPairing::GetPublicKeyBytes() const {
    if (!longTermKey_) return {};
    size_t pubKeyLen = 0;
    EVP_PKEY_get_raw_public_key(longTermKey_, nullptr, &pubKeyLen);
    std::vector<uint8_t> pubKey(pubKeyLen);
    EVP_PKEY_get_raw_public_key(longTermKey_, pubKey.data(), &pubKeyLen);
    return pubKey;
}

std::string HAPPairing::GetPublicKeyHex() const {
    auto bytes = GetPublicKeyBytes();
    std::string hex;
    hex.reserve(bytes.size() * 2);
    for (uint8_t b : bytes) {
        char buf[3];
        snprintf(buf, sizeof(buf), "%02x", b);
        hex += buf;
    }
    return hex;
}

// Key persistence
static std::string GetKeyFilePath() {
    char path[MAX_PATH];
    GetEnvironmentVariableA("APPDATA", path, MAX_PATH);
    std::string dir = std::string(path) + "\\WinAirplay";
    CreateDirectoryA(dir.c_str(), nullptr);
    return dir + "\\hap_key.pem";
}

bool HAPPairing::LoadOrCreateKey() {
    std::string keyFile = GetKeyFilePath();

    // Try to load existing key
    FILE* f = nullptr;
    fopen_s(&f, keyFile.c_str(), "rb");
    if (f) {
        fseek(f, 0, SEEK_END);
        long size = ftell(f);
        fseek(f, 0, SEEK_SET);

        if (size > 0 && size < 10000) {
            std::vector<char> pem(size + 1);
            size_t read = fread(pem.data(), 1, size, f);
            pem[read] = '\0';
            fclose(f);

            BIO* bio = BIO_new_mem_buf(pem.data(), (int)read);
            if (bio) {
                longTermKey_ = PEM_read_bio_PrivateKey(bio, nullptr, nullptr, nullptr);
                BIO_free(bio);
                if (longTermKey_) {
                    LOG_INFO("HAP: Loaded existing Ed25519 key from %s", keyFile.c_str());
                    return true;
                }
            }
        }
        fclose(f);
        LOG_WARN("HAP: Failed to load key, generating new one");
    }

    // Generate new key
    EVP_PKEY_CTX* pctx = EVP_PKEY_CTX_new_id(EVP_PKEY_ED25519, nullptr);
    if (!pctx) return false;
    if (EVP_PKEY_keygen_init(pctx) <= 0) {
        EVP_PKEY_CTX_free(pctx);
        return false;
    }
    if (EVP_PKEY_keygen(pctx, &longTermKey_) <= 0) {
        EVP_PKEY_CTX_free(pctx);
        return false;
    }
    EVP_PKEY_CTX_free(pctx);

    // Save to file
    fopen_s(&f, keyFile.c_str(), "wb");
    if (f) {
        BIO* bio = BIO_new(BIO_s_mem());
        if (bio) {
            PEM_write_bio_PrivateKey(bio, longTermKey_, nullptr, nullptr, 0, nullptr, nullptr);
            const uint8_t* data = nullptr;
            size_t dataLen = BIO_get_mem_data(bio, &data);
            fwrite(data, 1, dataLen, f);
            BIO_free(bio);
        }
        fclose(f);
        LOG_INFO("HAP: Generated and saved new Ed25519 key to %s", keyFile.c_str());
    }

    return true;
}
