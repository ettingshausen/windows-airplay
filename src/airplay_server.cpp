// airplay_server.cpp - AirPlay RTSP server implementation
#include "airplay_server.h"
#include "utils.h"

#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>

#include <openssl/evp.h>
#include <openssl/kdf.h>
#include <mstcpip.h>

#include <sstream>
#include <algorithm>
#include <cctype>
#include <chrono>

// Base64 decode helper
static std::vector<uint8_t> Base64Decode(const std::string& input) {
    static const std::string chars =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::vector<uint8_t> decoded;
    int val = 0, bits = -8;
    for (char c : input) {
        if (c == '=') break;
        size_t pos = chars.find(c);
        if (pos == std::string::npos) continue;
        val = (val << 6) + (int)pos;
        bits += 6;
        if (bits >= 0) {
            decoded.push_back((uint8_t)((val >> bits) & 0xFF));
            bits -= 8;
        }
    }
    return decoded;
}

// Trim whitespace
static std::string Trim(const std::string& s) {
    size_t start = s.find_first_not_of(" \t\r\n");
    size_t end = s.find_last_not_of(" \t\r\n");
    return (start == std::string::npos) ? "" : s.substr(start, end - start + 1);
}

// Hex preview for protocol debugging
static std::string HexPreview(const uint8_t* data, size_t len, size_t maxBytes = 128) {
    static const char* digits = "0123456789abcdef";
    std::string s;
    size_t n = std::min(len, maxBytes);
    s.reserve(n * 2 + 3);
    for (size_t i = 0; i < n; i++) {
        s.push_back(digits[data[i] >> 4]);
        s.push_back(digits[data[i] & 0x0F]);
    }
    if (len > n) s += "...";
    return s;
}

// Minimal binary plist (bplist00) writer for RTSP /info responses.
// Supports strings, data, integers, booleans and one dictionary (up to 255 objects).
class BPlistWriter {
public:
    int AddString(const std::string& s) {
        std::vector<uint8_t> b;
        if (s.size() < 15) {
            b.push_back((uint8_t)(0x50 + s.size()));
        } else {
            b.push_back(0x5F);
            AppendInt(b, s.size());
        }
        b.insert(b.end(), s.begin(), s.end());
        objs_.push_back(std::move(b));
        return (int)objs_.size() - 1;
    }
    int AddData(const std::vector<uint8_t>& d) {
        std::vector<uint8_t> b;
        if (d.size() < 15) {
            b.push_back((uint8_t)(0x40 + d.size()));
        } else {
            b.push_back(0x4F);
            AppendInt(b, d.size());
        }
        b.insert(b.end(), d.begin(), d.end());
        objs_.push_back(std::move(b));
        return (int)objs_.size() - 1;
    }
    int AddInt(uint64_t v) {
        std::vector<uint8_t> b;
        AppendInt(b, v);
        objs_.push_back(std::move(b));
        return (int)objs_.size() - 1;
    }
    int AddBool(bool v) {
        objs_.push_back({(uint8_t)(v ? 0x09 : 0x08)});
        return (int)objs_.size() - 1;
    }
    int AddReal(double v) {
        uint8_t b[9] = {0x23, 0,0,0,0,0,0,0,0};
        uint64_t bits = 0;
        memcpy(&bits, &v, 8);
        for (int i = 0; i < 8; i++) b[1 + i] = (uint8_t)(bits >> (8 * (7 - i)));
        objs_.emplace_back(b, b + 9);
        return (int)objs_.size() - 1;
    }
    int AddDict(const std::vector<std::pair<std::string, int>>& kv) {
        std::vector<uint8_t> b;
        size_t n = kv.size();
        if (n < 15) {
            b.push_back((uint8_t)(0xD0 + n));
        } else {
            b.push_back(0xDF);
            AppendInt(b, n);
        }
        std::vector<int> keyRefs;
        for (auto& [k, vref] : kv) keyRefs.push_back(AddString(k));
        if (objs_.size() >= 256) return -1; // objectRefSize is 1 byte
        for (int kr : keyRefs) b.push_back((uint8_t)kr);
        for (auto& [k, vr] : kv) b.push_back((uint8_t)vr);
        objs_.push_back(std::move(b));
        return (int)objs_.size() - 1;
    }
    int AddArray(const std::vector<int>& elems) {
        std::vector<uint8_t> b;
        size_t n = elems.size();
        if (n < 15) {
            b.push_back((uint8_t)(0xA0 + n));
        } else {
            b.push_back(0xAF);
            AppendInt(b, n);
        }
        for (int r : elems) {
            if (r < 0 || r >= 256) return -1;
            b.push_back((uint8_t)r);
        }
        objs_.push_back(std::move(b));
        return (int)objs_.size() - 1;
    }
    std::vector<uint8_t> Build(int topObject) {
        std::vector<uint8_t> out = {'b','p','l','i','s','t','0','0'};
        std::vector<uint32_t> offsets;
        for (auto& o : objs_) {
            offsets.push_back((uint32_t)out.size());
            out.insert(out.end(), o.begin(), o.end());
        }
        uint32_t offsetTableOffset = (uint32_t)out.size();
        uint8_t offsetSize = offsetTableOffset < 0x10000 ? 2 : 4;
        for (uint32_t off : offsets) {
            for (int i = (int)offsetSize - 1; i >= 0; i--) {
                out.push_back((uint8_t)((off >> (8 * i)) & 0xFF));
            }
        }
        // Trailer (32 bytes)
        for (int i = 0; i < 6; i++) out.push_back(0);
        out.push_back(offsetSize);
        out.push_back(1); // objectRefSize = 1 byte
        uint64_t numObjects = objs_.size();
        for (int i = 7; i >= 0; i--) out.push_back((uint8_t)((numObjects >> (8 * i)) & 0xFF));
        for (int i = 7; i >= 0; i--) out.push_back((uint8_t)(((uint64_t)topObject >> (8 * i)) & 0xFF));
        for (int i = 7; i >= 0; i--) out.push_back((uint8_t)(((uint64_t)offsetTableOffset >> (8 * i)) & 0xFF));
        return out;
    }
private:
    static void AppendInt(std::vector<uint8_t>& b, uint64_t v) {
        if (v <= 0xFF) {
            b.push_back(0x10); b.push_back((uint8_t)v);
        } else if (v <= 0xFFFF) {
            b.push_back(0x11); b.push_back((uint8_t)(v >> 8)); b.push_back((uint8_t)v);
        } else if (v <= 0xFFFFFFFFULL) {
            b.push_back(0x12);
            for (int i = 3; i >= 0; i--) b.push_back((uint8_t)(v >> (8 * i)));
        } else {
            b.push_back(0x13);
            for (int i = 7; i >= 0; i--) b.push_back((uint8_t)(v >> (8 * i)));
        }
    }
    std::vector<std::vector<uint8_t>> objs_;
};

// Minimal binary plist (bplist00) parser used for AirPlay 2 RTSP plist bodies.
struct BPlistValue {
    enum Type { Null, Bool, Int, String, Data, Array, Dict } type = Null;
    bool b = false;
    uint64_t i = 0;
    std::string str;
    std::vector<uint8_t> data;
    std::vector<BPlistValue> array;
    std::map<std::string, BPlistValue> dict;
    const BPlistValue* Get(const std::string& key) const {
        if (type != Dict) return nullptr;
        auto it = dict.find(key);
        return it == dict.end() ? nullptr : &it->second;
    }
};

class BPlistParser {
public:
    bool Parse(const uint8_t* data, size_t len, BPlistValue& out) {
        if (len < 40 || memcmp(data, "bplist00", 8) != 0) return false;
        d_ = data; len_ = len;
        const uint8_t* tr = data + len - 32;
        offsetIntSize_ = tr[6];
        refSize_ = tr[7];
        numObjects_ = ReadBE64(tr + 8);
        topObject_ = ReadBE64(tr + 16);
        offsetTableOffset_ = ReadBE64(tr + 24);
        if (offsetIntSize_ < 1 || offsetIntSize_ > 8 || refSize_ < 1 || refSize_ > 8) return false;
        if (numObjects_ == 0 || numObjects_ > 100000) return false;
        if (offsetTableOffset_ >= len_ || topObject_ >= numObjects_) return false;
        if (offsetTableOffset_ + numObjects_ * offsetIntSize_ > len_) return false;
        return ParseObject(topObject_, out, 0);
    }
private:
    static uint64_t ReadBE64(const uint8_t* p) {
        uint64_t v = 0;
        for (int i = 0; i < 8; i++) v = (v << 8) | p[i];
        return v;
    }
    uint64_t ReadBE(const uint8_t* p, size_t n) const {
        uint64_t v = 0;
        for (size_t i = 0; i < n; i++) v = (v << 8) | p[i];
        return v;
    }
    bool ReadInlineInt(const uint8_t* p, const uint8_t* end, uint64_t& val, const uint8_t*& next) const {
        if (p >= end || (p[0] >> 4) != 0x1) return false;
        size_t n = (size_t)1 << (p[0] & 0x0F);
        if (n > 8 || p + 1 + n > end) return false;
        val = ReadBE(p + 1, n);
        next = p + 1 + n;
        return true;
    }
    bool ParseObject(uint64_t idx, BPlistValue& out, int depth) {
        if (depth > 32 || idx >= numObjects_) return false;
        const uint8_t* ot = d_ + offsetTableOffset_ + idx * offsetIntSize_;
        uint64_t off = ReadBE(ot, offsetIntSize_);
        if (off >= offsetTableOffset_) return false;
        const uint8_t* obj = d_ + off;
        const uint8_t* end = d_ + offsetTableOffset_;
        if (obj >= end) return false;
        uint8_t marker = *obj++;
        uint8_t hi = marker >> 4, lo = marker & 0x0F;
        switch (hi) {
        case 0x0:
            if (marker == 0x08) { out.type = BPlistValue::Bool; out.b = false; }
            else if (marker == 0x09) { out.type = BPlistValue::Bool; out.b = true; }
            else out.type = BPlistValue::Null;
            return true;
        case 0x1: {
            size_t n = (size_t)1 << lo;
            if (n > 8 || obj + n > end) return false;
            out.type = BPlistValue::Int;
            out.i = ReadBE(obj, n);
            return true;
        }
        case 0x4:
        case 0x5: {
            uint64_t n = lo;
            if (lo == 0x0F) {
                const uint8_t* next = nullptr;
                if (!ReadInlineInt(obj, end, n, next)) return false;
                obj = next;
            }
            if (n > (uint64_t)(end - obj)) return false;
            if (hi == 0x4) {
                out.type = BPlistValue::Data;
                out.data.assign(obj, obj + n);
            } else {
                out.type = BPlistValue::String;
                out.str.assign((const char*)obj, (size_t)n);
            }
            return true;
        }
        case 0x6: { // UTF-16BE string
            uint64_t n = lo;
            if (lo == 0x0F) {
                const uint8_t* next = nullptr;
                if (!ReadInlineInt(obj, end, n, next)) return false;
                obj = next;
            }
            if (n * 2 > (uint64_t)(end - obj)) return false;
            out.type = BPlistValue::String;
            out.str.clear();
            for (uint64_t i = 0; i < n; i++) {
                uint16_t ch = (uint16_t)((obj[2 * i] << 8) | obj[2 * i + 1]);
                if (ch < 0x80) out.str.push_back((char)ch);
                else if (ch < 0x800) {
                    out.str.push_back((char)(0xC0 | (ch >> 6)));
                    out.str.push_back((char)(0x80 | (ch & 0x3F)));
                } else {
                    out.str.push_back((char)(0xE0 | (ch >> 12)));
                    out.str.push_back((char)(0x80 | ((ch >> 6) & 0x3F)));
                    out.str.push_back((char)(0x80 | (ch & 0x3F)));
                }
            }
            return true;
        }
        case 0xA:
        case 0xD: {
            uint64_t n = lo;
            if (lo == 0x0F) {
                const uint8_t* next = nullptr;
                if (!ReadInlineInt(obj, end, n, next)) return false;
                obj = next;
            }
            if (n > 10000) return false;
            if (hi == 0xA) {
                if ((uint64_t)(end - obj) < n * refSize_) return false;
                out.type = BPlistValue::Array;
                for (uint64_t i = 0; i < n; i++) {
                    uint64_t ref = ReadBE(obj + i * refSize_, refSize_);
                    BPlistValue child;
                    if (!ParseObject(ref, child, depth + 1)) return false;
                    out.array.push_back(std::move(child));
                }
            } else {
                if ((uint64_t)(end - obj) < n * 2 * refSize_) return false;
                out.type = BPlistValue::Dict;
                for (uint64_t i = 0; i < n; i++) {
                    uint64_t kref = ReadBE(obj + i * refSize_, refSize_);
                    uint64_t vref = ReadBE(obj + (n + i) * refSize_, refSize_);
                    BPlistValue k, v;
                    if (!ParseObject(kref, k, depth + 1) || k.type != BPlistValue::String) return false;
                    if (!ParseObject(vref, v, depth + 1)) return false;
                    out.dict[k.str] = std::move(v);
                }
            }
            return true;
        }
        default:
            return false;
        }
    }
    const uint8_t* d_ = nullptr;
    size_t len_ = 0;
    size_t offsetIntSize_ = 0, refSize_ = 0;
    uint64_t numObjects_ = 0, topObject_ = 0, offsetTableOffset_ = 0;
};

static bool ParseBinaryPlist(const uint8_t* data, size_t len, BPlistValue& out) {
    BPlistParser p;
    return p.Parse(data, len, out);
}

// --- HAP encrypted control channel (ChaCha20-Poly1305 framed transport) ---

// Derive session keys from the pair-verify / transient pair-setup shared secret.
// inKey  = controller -> accessory (Control-Write-Encryption-Key)
// outKey = accessory -> controller (Control-Read-Encryption-Key)
static bool DeriveHAPSessionKeys(const std::vector<uint8_t>& sharedKey,
                                 std::vector<uint8_t>& inKey,
                                 std::vector<uint8_t>& outKey) {
    auto derive = [&](const char* info, std::vector<uint8_t>& out) -> bool {
        EVP_PKEY_CTX* pctx = EVP_PKEY_CTX_new_id(EVP_PKEY_HKDF, nullptr);
        if (!pctx) return false;
        bool ok = EVP_PKEY_derive_init(pctx) == 1;
        if (ok) ok = EVP_PKEY_CTX_set_hkdf_md(pctx, EVP_sha512()) == 1;
        if (ok) ok = EVP_PKEY_CTX_set1_hkdf_salt(pctx, (const uint8_t*)"Control-Salt", 12) == 1;
        if (ok) ok = EVP_PKEY_CTX_set1_hkdf_key(pctx, sharedKey.data(), (int)sharedKey.size()) == 1;
        if (ok) ok = EVP_PKEY_CTX_add1_hkdf_info(pctx, (const uint8_t*)info, (int)strlen(info)) == 1;
        out.assign(32, 0);
        size_t outLen = out.size();
        if (ok) ok = EVP_PKEY_derive(pctx, out.data(), &outLen) == 1;
        EVP_PKEY_CTX_free(pctx);
        if (ok) out.resize(outLen);
        return ok;
    };
    return derive("Control-Write-Encryption-Key", inKey) &&
           derive("Control-Read-Encryption-Key", outKey);
}

static bool SendAllRaw(SOCKET sock, const char* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        int n = send(sock, data + sent, (int)(len - sent), 0);
        if (n > 0) {
            sent += (size_t)n;
            continue;
        }
        int err = WSAGetLastError();
        if (err == WSAEWOULDBLOCK) {
            Sleep(1);
            continue;
        }
        return false;
    }
    return true;
}

// Encrypt one frame: 2-byte LE plaintext length | ciphertext | 16-byte tag.
// AAD is the 2-byte length field; nonce is 4 zero bytes + 8-byte LE counter.
static bool EncryptHAPFrame(const std::string& plain, const std::vector<uint8_t>& key,
                            uint64_t& counter, std::string& out) {
    if (plain.size() > 1024) return false;
    uint8_t lenBytes[2] = { (uint8_t)(plain.size() & 0xFF), (uint8_t)((plain.size() >> 8) & 0xFF) };
    uint8_t nonce[12] = {};
    for (int i = 0; i < 8; i++) nonce[4 + i] = (uint8_t)((counter >> (8 * i)) & 0xFF);

    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return false;
    bool ok = EVP_EncryptInit_ex(ctx, EVP_chacha20_poly1305(), nullptr, nullptr, nullptr) == 1;
    if (ok) ok = EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_SET_IVLEN, 12, nullptr) == 1;
    if (ok) ok = EVP_EncryptInit_ex(ctx, nullptr, nullptr, key.data(), nonce) == 1;
    int outLen = 0;
    if (ok) ok = EVP_EncryptUpdate(ctx, nullptr, &outLen, lenBytes, 2) == 1;

    std::vector<uint8_t> ct(plain.size() + 16);
    int len1 = 0, len2 = 0;
    if (ok) ok = EVP_EncryptUpdate(ctx, ct.data(), &len1,
                                   (const uint8_t*)plain.data(), (int)plain.size()) == 1;
    if (ok) ok = EVP_EncryptFinal_ex(ctx, ct.data() + len1, &len2) == 1;
    if (ok) ok = EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_GET_TAG, 16, ct.data() + len1 + len2) == 1;
    EVP_CIPHER_CTX_free(ctx);
    if (!ok) return false;

    out.append((const char*)lenBytes, 2);
    out.append((const char*)ct.data(), (size_t)(len1 + len2 + 16));
    counter++;
    return true;
}

// Decrypt as many complete frames from `raw` as possible, appending plaintext to `out`.
static bool DecryptHAPFrames(std::string& raw, std::string& out,
                             const std::vector<uint8_t>& key, uint64_t& counter) {
    while (raw.size() >= 2) {
        size_t n = (uint8_t)raw[0] | ((size_t)(uint8_t)raw[1] << 8);
        if (n == 0 || n > 1024) return false;
        if (raw.size() < 2 + n + 16) break;

        uint8_t nonce[12] = {};
        for (int i = 0; i < 8; i++) nonce[4 + i] = (uint8_t)((counter >> (8 * i)) & 0xFF);

        EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
        if (!ctx) return false;
        bool ok = EVP_DecryptInit_ex(ctx, EVP_chacha20_poly1305(), nullptr, nullptr, nullptr) == 1;
        if (ok) ok = EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_SET_IVLEN, 12, nullptr) == 1;
        if (ok) ok = EVP_DecryptInit_ex(ctx, nullptr, nullptr, key.data(), nonce) == 1;
        int outLen = 0;
        if (ok) ok = EVP_DecryptUpdate(ctx, nullptr, &outLen, (const uint8_t*)raw.data(), 2) == 1;
        if (ok) ok = EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_SET_TAG, 16,
                                         (void*)(raw.data() + 2 + n)) == 1;

        std::vector<uint8_t> pt(n);
        int len1 = 0, len2 = 0;
        if (ok) ok = EVP_DecryptUpdate(ctx, pt.data(), &len1,
                                       (const uint8_t*)raw.data() + 2, (int)n) == 1;
        if (ok) ok = EVP_DecryptFinal_ex(ctx, pt.data() + len1, &len2) == 1;
        EVP_CIPHER_CTX_free(ctx);
        if (!ok) return false;

        out.append((const char*)pt.data(), (size_t)(len1 + len2));
        raw.erase(0, 2 + n + 16);
        counter++;
    }
    return true;
}

// Parse RTSP request
AirplayServer::RTSPRequest AirplayServer::ParseRTSPRequest(const std::string& raw) {
    RTSPRequest req;

    std::istringstream stream(raw);
    std::string line;

    // Request line
    if (std::getline(stream, line)) {
        line = Trim(line);
        size_t sp1 = line.find(' ');
        size_t sp2 = line.find(' ', sp1 + 1);
        if (sp1 != std::string::npos) {
            req.method = line.substr(0, sp1);
            if (sp2 != std::string::npos) {
                req.uri = line.substr(sp1 + 1, sp2 - sp1 - 1);
                req.version = line.substr(sp2 + 1);
            }
        }
    }

    // Headers
    while (std::getline(stream, line)) {
        line = Trim(line);
        if (line.empty()) break;
        size_t colon = line.find(':');
        if (colon != std::string::npos) {
            std::string key = Trim(line.substr(0, colon));
            std::string val = Trim(line.substr(colon + 1));
            // Lowercase the key for case-insensitive matching
            std::transform(key.begin(), key.end(), key.begin(), ::tolower);
            req.headers[key] = val;
        }
    }

    // CSeq
    auto it = req.headers.find("cseq");
    if (it != req.headers.end()) {
        req.cseq = std::stoi(it->second);
    }

    // Body (remaining content after headers)
    // IMPORTANT: Don't use getline for body - binary data may contain \n bytes
    // Find the header/body boundary in the raw request
    size_t bodyStart = raw.find("\r\n\r\n");
    if (bodyStart != std::string::npos) {
        req.body = raw.substr(bodyStart + 4);
    }
    return req;
}

std::string AirplayServer::BuildRTSPResponse(int statusCode, int cseq,
    const std::string& session,
    const std::map<std::string, std::string>& extraHeaders,
    const std::string& body) {

    std::string statusText;
    switch (statusCode) {
    case 200: statusText = "OK"; break;
    case 453: statusText = "Not Enough Bandwidth"; break;
    default: statusText = "Error"; break;
    }

    std::ostringstream resp;
    resp << "RTSP/1.0 " << statusCode << " " << statusText << "\r\n";
    resp << "CSeq: " << cseq << "\r\n";
    resp << "Server: AirTunes/" << kAirPlaySourceVersion << "\r\n";
    resp << "Date: Thu, 24 Jul 2026 00:00:00 GMT\r\n";

    if (!session.empty()) {
        resp << "Session: " << session << "\r\n";
    }

    for (auto& [key, val] : extraHeaders) {
        resp << key << ": " << val << "\r\n";
    }

    if (!body.empty()) {
        resp << "Content-Length: " << body.size() << "\r\n";
    }

    resp << "\r\n";
    if (!body.empty()) {
        resp << body;
    }

    return resp.str();
}

// Low-latency TCP options for accepted sockets: disable Nagle on outgoing
// data and force immediate ACKs (delayed ACK + sender Nagle can add ~100ms
// periodic stalls to small AirPlay mirror packets).
static void TuneSocketForLowLatency(SOCKET s) {
    BOOL nodelay = TRUE;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char*)&nodelay, sizeof(nodelay));
    TCP_ACK_FREQUENCY_PARAMETERS ack = {};
    ack.TcpDelayedAckFrequency = 1;
    DWORD bytes = 0;
    if (WSAIoctl(s, SIO_TCP_SET_ACK_FREQUENCY, &ack, sizeof(ack),
                 nullptr, 0, &bytes, nullptr, nullptr) != 0) {
        LOG_WARN("Socket: SIO_TCP_SET_ACK_FREQUENCY failed (%d)", WSAGetLastError());
    }
}

bool AirplayServer::Start(uint16_t port, const std::string& bindIP) {
    port_ = port;
    bindIP_ = bindIP;
    LOG_INFO("Starting AirPlay server on port %d, IP: %s", port, bindIP.empty() ? "all" : bindIP.c_str());

    WSADATA wsaData;
    if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) {
        LOG_ERROR("WSAStartup failed");
        return false;
    }

    listenSock_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listenSock_ == INVALID_SOCKET) {
        LOG_ERROR("Failed to create socket: %d", WSAGetLastError());
        return false;
    }

    SetReuseAddr(listenSock_);

    struct sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    // Bind to specific IP if provided, otherwise all interfaces
    if (!bindIP.empty()) {
        inet_pton(AF_INET, bindIP.c_str(), &addr.sin_addr);
        LOG_INFO("Binding to specific IP %s:%d", bindIP.c_str(), port);
    } else {
        addr.sin_addr.s_addr = INADDR_ANY;
        LOG_INFO("Binding to all interfaces (0.0.0.0:%d)", port);
    }
    addr.sin_port = htons(port);

    if (bind(listenSock_, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        LOG_ERROR("Failed to bind to port %d: %d", port, WSAGetLastError());
        closesocket(listenSock_);
        return false;
    }

    if (listen(listenSock_, 1) < 0) {
        LOG_ERROR("Failed to listen: %d", WSAGetLastError());
        closesocket(listenSock_);
        return false;
    }

    running_ = true;
    acceptThread_ = std::thread(&AirplayServer::AcceptLoop, this);

    LOG_INFO("AirPlay RTSP server listening on port %d", port);

    // Start RAOP server on port + 1
    uint16_t raopPort = port + 1;
    raopListenSock_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (raopListenSock_ != INVALID_SOCKET) {
        SetReuseAddr(raopListenSock_);
        addr.sin_port = htons(raopPort);

        if (bind(raopListenSock_, (struct sockaddr*)&addr, sizeof(addr)) == 0) {
            if (listen(raopListenSock_, 1) == 0) {
                raopAcceptThread_ = std::thread(&AirplayServer::RaopAcceptLoop, this);
                LOG_INFO("RAOP server listening on port %d", raopPort);
            } else {
                LOG_ERROR("Failed to listen on RAOP port %d: %d", raopPort, WSAGetLastError());
                closesocket(raopListenSock_);
                raopListenSock_ = INVALID_SOCKET;
            }
        } else {
            LOG_ERROR("Failed to bind to RAOP port %d: %d", raopPort, WSAGetLastError());
            closesocket(raopListenSock_);
            raopListenSock_ = INVALID_SOCKET;
        }
    }

    LOG_INFO("=== AirPlay server ready, waiting for Mac connections ===");

    // Initialize HAP pairing
    if (!hapInitialized_) {
        // Generate a random 4-digit PIN unless one was supplied via --pin=
        if (pairingPIN_.empty()) {
            srand((unsigned int)GetTickCount64());
            int pin = 1000 + (rand() % 9000);
            pairingPIN_ = std::to_string(pin);
        }

        // Use the PIN as the SRP password
        if (hapPairing_.Initialize("8C:E9:EE:B4:15:53", pairingPIN_)) {
            hapInitialized_ = true;
            LOG_INFO("HAP Pairing initialized successfully");
            LOG_INFO("========================================");
            LOG_INFO("  Pairing PIN: %s", pairingPIN_.c_str());
            LOG_INFO("========================================");
            printf("\n");
            printf("================================================\n");
            printf("  AirPlay Pairing PIN: %s\n", pairingPIN_.c_str());
            printf("  Enter this PIN on your iOS/Mac device when prompted\n");
            printf("================================================\n\n");
        } else {
            LOG_ERROR("Failed to initialize HAP Pairing");
        }
    }

    decoder_.SetFrameReadyCallback([this]() { NotifyDecodedFrame(); });
    StartPresentThread();
    return true;
}

void AirplayServer::Stop() {
    running_ = false;
    StopNtpProbe();
    StopMirrorListener();
    CleanupAuxSockets();
    if (listenSock_ != INVALID_SOCKET) {
        closesocket(listenSock_);
        listenSock_ = INVALID_SOCKET;
    }
    if (raopListenSock_ != INVALID_SOCKET) {
        closesocket(raopListenSock_);
        raopListenSock_ = INVALID_SOCKET;
    }
    if (acceptThread_.joinable()) acceptThread_.join();
    if (raopAcceptThread_.joinable()) raopAcceptThread_.join();
    if (videoThread_.joinable()) videoThread_.join();
    StopPresentThread();
    decoder_.Shutdown();
    WSACleanup();
}

void AirplayServer::AcceptLoop() {
    LOG_INFO("AirPlay AcceptLoop started, waiting for connections on port 7000...");
    int loopCount = 0;

    while (running_) {
        struct timeval timeout = {1, 0};
        fd_set readfds;
        FD_ZERO(&readfds);
        FD_SET(listenSock_, &readfds);

        int ret = select(0, &readfds, nullptr, nullptr, &timeout);

        // 每 10 秒输出一次心跳日志
        loopCount++;
        if (loopCount % 10 == 0) {
            LOG_INFO("[Heartbeat] AcceptLoop alive, waiting for connections...");
        }

        if (ret <= 0) continue;

        struct sockaddr_in clientAddr;
        int addrLen = sizeof(clientAddr);
        SOCKET clientSock = accept(listenSock_, (struct sockaddr*)&clientAddr, &addrLen);
        if (clientSock != INVALID_SOCKET) TuneSocketForLowLatency(clientSock);

        if (clientSock != INVALID_SOCKET) {
            char ip[INET_ADDRSTRLEN];
            inet_ntop(AF_INET, &clientAddr.sin_addr, ip, sizeof(ip));
            LOG_INFO(">>> INCOMING CONNECTION from %s:%d <<<", ip, ntohs(clientAddr.sin_port));

            // Handle each client in its own thread so a second RTSP connection
            // (e.g. AirPlay 2 stream SETUP / feedback) is not blocked behind the first.
            LOG_INFO("Spawning AirPlay handler thread for %s:%d", ip, ntohs(clientAddr.sin_port));
            std::thread([this, clientSock, port = ntohs(clientAddr.sin_port), ipStr = std::string(ip)]() {
                HandleClient(clientSock, false);
                LOG_INFO(">>> Connection from %s:%d closed <<<", ipStr.c_str(), port);
            }).detach();
        }
    }
    LOG_INFO("AirPlay AcceptLoop stopped");
}

void AirplayServer::RaopAcceptLoop() {
    LOG_INFO("RAOP AcceptLoop started, waiting for connections on port 7001...");
    int loopCount = 0;

    while (running_) {
        struct timeval timeout = {1, 0};
        fd_set readfds;
        FD_ZERO(&readfds);
        FD_SET(raopListenSock_, &readfds);

        int ret = select(0, &readfds, nullptr, nullptr, &timeout);

        // 每 10 秒输出一次心跳日志
        loopCount++;
        if (loopCount % 10 == 0) {
            LOG_INFO("[Heartbeat] RAOP AcceptLoop alive, waiting for connections...");
        }

        if (ret <= 0) continue;

        struct sockaddr_in clientAddr;
        int addrLen = sizeof(clientAddr);
        SOCKET clientSock = accept(raopListenSock_, (struct sockaddr*)&clientAddr, &addrLen);
        if (clientSock != INVALID_SOCKET) TuneSocketForLowLatency(clientSock);

        if (clientSock != INVALID_SOCKET) {
            char ip[INET_ADDRSTRLEN];
            inet_ntop(AF_INET, &clientAddr.sin_addr, ip, sizeof(ip));
            LOG_INFO(">>> INCOMING RAOP CONNECTION from %s:%d <<<", ip, ntohs(clientAddr.sin_port));

            // Handle each RAOP client in its own thread
            LOG_INFO("Spawning RAOP handler thread for %s:%d", ip, ntohs(clientAddr.sin_port));
            std::thread([this, clientSock, port = ntohs(clientAddr.sin_port), ipStr = std::string(ip)]() {
                HandleClient(clientSock, true);
                LOG_INFO(">>> RAOP Connection from %s:%d closed <<<", ipStr.c_str(), port);
            }).detach();
        }
    }
    LOG_INFO("RAOP AcceptLoop stopped");
}

void AirplayServer::HandleClient(SOCKET clientSock, bool isRaop) {
    std::string session = "CAFEBABE";
    std::string buffer;
    const char* serviceType = isRaop ? "RAOP" : "AirPlay";
    airplay2Mirroring_ = false;
    {
        struct sockaddr_in peer = {};
        int peerLen = sizeof(peer);
        if (getpeername(clientSock, (struct sockaddr*)&peer, &peerLen) == 0) {
            char ip[64] = {};
            inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof(ip));
            peerIP_ = ip;
        } else {
            peerIP_.clear();
        }
    }

    // HAP encrypted control channel state (active after pair-verify or transient pair-setup)
    bool encrypted = false;
    std::vector<uint8_t> inKey, outKey;
    uint64_t inCounter = 0, outCounter = 0;
    std::string cipherBuf;

    auto sendData = [&](const std::string& data) -> bool {
        if (data.empty()) return true;
        if (!encrypted) {
            return SendAllRaw(clientSock, data.data(), data.size());
        }
        std::string framed;
        size_t off = 0;
        while (off < data.size()) {
            size_t chunk = std::min<size_t>(1024, data.size() - off);
            if (!EncryptHAPFrame(data.substr(off, chunk), outKey, outCounter, framed)) {
                return false;
            }
            off += chunk;
        }
        return SendAllRaw(clientSock, framed.data(), framed.size());
    };

    LOG_INFO("[%s] Entering HandleClient for socket %llu", serviceType, (unsigned long long)clientSock);

    // Use non-blocking socket with select() for more reliable timeout handling
    SetNonBlocking(clientSock, true);

    LOG_INFO("[%s] Client connected, waiting for requests...", serviceType);

    while (running_) {
        try {
            // Wait for data with select()
            fd_set readfds;
            FD_ZERO(&readfds);
            FD_SET(clientSock, &readfds);
            struct timeval tv = {10, 0}; // 10 second timeout per request

            LOG_INFO("[%s] Calling select()...", serviceType);
            int selRet = select(0, &readfds, nullptr, nullptr, &tv);
            LOG_INFO("[%s] select() returned %d", serviceType, selRet);

            if (selRet <= 0) {
                if (selRet == 0) {
                    LOG_INFO("[%s] Request timeout (10s)", serviceType);
                } else {
                    LOG_WARN("[%s] Select error: %d", serviceType, WSAGetLastError());
                }
                break;
            }

            if (!FD_ISSET(clientSock, &readfds)) continue;

            // Read data
            LOG_INFO("[%s] Calling recv()...", serviceType);
            char buf[8192];
            int bytesRead = recv(clientSock, buf, sizeof(buf), 0);
            LOG_INFO("[%s] recv() returned %d", serviceType, bytesRead);

            if (bytesRead <= 0) {
                if (bytesRead == 0) {
                    LOG_INFO("[%s] Client disconnected (clean close)", serviceType);
                } else {
                    int err = WSAGetLastError();
                    if (err == WSAEWOULDBLOCK) continue;
                    LOG_WARN("[%s] Recv error: %d", serviceType, err);
                }
                break;
            }

            LOG_INFO("[%s] Received %d bytes", serviceType, bytesRead);

            if (encrypted) {
                cipherBuf.append(buf, bytesRead);
                if (!DecryptHAPFrames(cipherBuf, buffer, inKey, inCounter)) {
                    LOG_ERROR("[%s] HAP frame decryption failed (counter=%llu)",
                              serviceType, (unsigned long long)inCounter);
                    break;
                }
                LOG_INFO("[%s] Decrypted: %zu plaintext bytes available (cipher buf %zu)",
                         serviceType, buffer.size(), cipherBuf.size());
                if (buffer.empty()) continue;
            } else {
                // Log raw data received (first 100 bytes for debugging)
                char hexPreview[256] = {};
                int hexLen = 0;
                for (int i = 0; i < bytesRead && i < 32 && hexLen < 240; i++) {
                    hexLen += snprintf(hexPreview + hexLen, 256 - hexLen, "%02X ", (uint8_t)buf[i]);
                }

                // Safely extract text portion (up to first null or newline)
                char textPreview[81] = {};
                for (int i = 0; i < bytesRead && i < 80; i++) {
                    if (buf[i] == '\0' || buf[i] == '\r' || buf[i] == '\n') {
                        textPreview[i] = '\0';
                        break;
                    }
                    textPreview[i] = (buf[i] >= 32 && buf[i] < 127) ? buf[i] : '.';
                }

                LOG_INFO("[%s] Data hex: [%.200s]", serviceType, hexPreview);
                LOG_INFO("[%s] Data text: [%.80s]", serviceType, textPreview);

                // Detect TLS ClientHello (starts with 0x16 0x03 0x01/0x03)
                if (bytesRead >= 3 && (uint8_t)buf[0] == 0x16 &&
                    (uint8_t)buf[1] == 0x03 && ((uint8_t)buf[2] == 0x01 || (uint8_t)buf[2] == 0x03)) {
                    LOG_WARN("Detected TLS ClientHello! macOS expects TLS on port 7000.");
                    LOG_WARN("Responding with a minimal TLS alert to let macOS know we don't support TLS.");
                    // Send TLS Alert (handshake_failure)
                    uint8_t alert[] = {0x15, 0x03, 0x01, 0x00, 0x02, 0x02, 0x28};
                    send(clientSock, (char*)alert, sizeof(alert), 0);
                    continue;
                }
                buffer.append(buf, bytesRead);
            }

        // Check if we have a complete RTSP request
        // Try real CRLF first, then literal \r\n text, then LF-only
        size_t headerEnd = buffer.find("\r\n\r\n");
        size_t headerLen = 4;
        if (headerEnd == std::string::npos) {
            // Try literal \r\n text (from PowerShell/test clients)
            headerEnd = buffer.find("\\r\\n\\r\\n");
            headerLen = 8;
        }
        if (headerEnd == std::string::npos) {
            // Try LF-only
            headerEnd = buffer.find("\n\n");
            headerLen = 2;
        }
        if (headerEnd == std::string::npos) continue;

        // Extract the request
        std::string rawRequest = buffer.substr(0, headerEnd + headerLen);

        // Check for Content-Length
        std::string lowerReq = rawRequest;
        std::transform(lowerReq.begin(), lowerReq.end(), lowerReq.begin(), ::tolower);
        size_t clPos = lowerReq.find("content-length:");
        int contentLength = 0;
        if (clPos != std::string::npos) {
            size_t valStart = clPos + 15;
            size_t valEnd = lowerReq.find("\r\n", valStart);
            if (valEnd == std::string::npos) valEnd = lowerReq.find("\\r\\n", valStart);
            if (valEnd == std::string::npos) valEnd = lowerReq.find("\n", valStart);
            if (valEnd != std::string::npos) {
                contentLength = std::stoi(Trim(lowerReq.substr(valStart, valEnd - valStart)));
            }
        }

        size_t totalNeeded = headerEnd + headerLen + contentLength;
        if (buffer.size() < totalNeeded) continue; // Need more data

        std::string fullRequest = buffer.substr(0, totalNeeded);
        buffer = buffer.substr(totalNeeded);

        // Parse and handle
        auto req = ParseRTSPRequest(fullRequest);
        LOG_INFO("RTSP: %s %s (CSeq=%d, body=%zu bytes)",
                 req.method.c_str(), req.uri.c_str(), req.cseq, req.body.size());
        if ((req.method == "TEARDOWN" || req.method == "SET_PARAMETER" || req.method == "ANNOUNCE") && !req.body.empty()) {
            std::string printable;
            for (char c : req.body) printable.push_back((c >= 32 && c < 127) ? c : '.');
            LOG_INFO("RTSP body %s (%zu bytes) hex: %s", req.method.c_str(), req.body.size(),
                     HexPreview((const uint8_t*)req.body.data(), req.body.size(), 256).c_str());
            LOG_INFO("RTSP body %s text: %.200s", req.method.c_str(), printable.c_str());
        }

        // Check for fp-setup (binary data in POST body)
        if (req.method == "POST" && req.uri == "/fp-setup") {
            for (auto& [k, v] : req.headers) {
                LOG_INFO("FP REQ header: %s: %s", k.c_str(), v.c_str());
            }
            LOG_INFO("FP REQ body (%zu bytes): %s", req.body.size(),
                     HexPreview((const uint8_t*)req.body.data(), req.body.size(), 64).c_str());
            std::string response = HandleFPSetup(req.body, req.cseq);
            if (!response.empty() && !sendData(response)) {
                LOG_ERROR("Send failed: %d", WSAGetLastError());
                break;
            }
            continue;
        }

        // Check for HAP pairing endpoints (macOS uses these before RTSP)
        if (req.method == "POST" && (req.uri == "/pair-setup" || req.uri == "/pair-verify" || req.uri == "/pair-add" || req.uri == "/pair-remove")) {
            if (req.uri == "/pair-setup" || req.uri == "/pair-verify") {
                for (auto& [k, v] : req.headers) {
                    LOG_INFO("HAP REQ header: %s: %s", k.c_str(), v.c_str());
                }
                LOG_INFO("HAP REQ body (%zu bytes): %s",
                         req.body.size(),
                         HexPreview((const uint8_t*)req.body.data(), req.body.size()).c_str());
            }
            std::string reqContentType;
            auto ctIt = req.headers.find("content-type");
            if (ctIt != req.headers.end()) reqContentType = ctIt->second;
            std::string response = HandleHAPPairing(req.uri, req.body, req.cseq, reqContentType);
            std::vector<uint8_t> sessionKey;
            bool upgrade = hapPairing_.TakeSessionKey(sessionKey);
            if (!sendData(response)) {
                LOG_ERROR("Send failed: %d", WSAGetLastError());
                break;
            }
            LOG_INFO("HAP: Sent %s response", req.uri.c_str());
            if (req.uri == "/pair-setup" || req.uri == "/pair-verify") {
                size_t sep = response.find("\r\n\r\n");
                std::string rHdr = (sep == std::string::npos) ? response : response.substr(0, sep);
                std::string rBody = (sep == std::string::npos) ? "" : response.substr(sep + 4);
                LOG_INFO("HAP RESP header: %s", rHdr.c_str());
                LOG_INFO("HAP RESP body (%zu bytes): %s", rBody.size(),
                         HexPreview((const uint8_t*)rBody.data(), rBody.size()).c_str());
            }
            if (upgrade) {
                if (!DeriveHAPSessionKeys(sessionKey, inKey, outKey)) {
                    LOG_ERROR("HAP: Failed to derive session encryption keys");
                    break;
                }
                encrypted = true;
                inCounter = 0;
                outCounter = 0;
                cipherBuf.clear();
                LOG_INFO("HAP: Control channel upgraded to ChaCha20-Poly1305");
            }
            continue;
        }

        // Handle GET /info and /server-info (macOS queries device info/capabilities)
        if (req.method == "GET" && (req.uri == "/info" || req.uri == "/server-info")) {
            LOG_INFO("RTSP: %s request (%zu bytes body)", req.uri.c_str(), req.body.size());
            for (auto& [k, v] : req.headers) {
                LOG_INFO("  req header: %s: %s", k.c_str(), v.c_str());
            }
            if (!req.body.empty()) {
                LOG_INFO("  req body (%zu bytes): %s", req.body.size(),
                         HexPreview((const uint8_t*)req.body.data(), req.body.size()).c_str());
            }
            std::string plist;
            bool qualifierOnly = false;
            if (!req.body.empty()) {
                BPlistValue qroot;
                if (ParseBinaryPlist((const uint8_t*)req.body.data(), req.body.size(), qroot) &&
                    qroot.type == BPlistValue::Dict) {
                    const BPlistValue* qual = qroot.Get("qualifier");
                    if (qual && qual->type == BPlistValue::Array && !qual->array.empty()) {
                        bool wantAir = false, wantRaop = false;
                        for (auto& e : qual->array) {
                            if (e.type == BPlistValue::String) {
                                if (e.str == "txtAirPlay") wantAir = true;
                                else if (e.str == "txtRAOP") wantRaop = true;
                            }
                        }
                        if (wantAir || wantRaop) {
                            BPlistWriter w;
                            std::vector<std::pair<std::string, int>> kv;
                            std::string pkHex = hapPairing_.GetPublicKeyHex();
                            if (wantAir) {
                                std::string raw = BuildAirPlayTxtRecord("WinAirplay", kAirPlayAccessoryMac, pkHex);
                                std::vector<uint8_t> d(raw.begin(), raw.end());
                                kv.push_back({"txtAirPlay", w.AddData(d)});
                            }
                            if (wantRaop) {
                                std::string raw = BuildRaopTxtRecord(kAirPlayAccessoryMac, "WinAirplay", pkHex);
                                std::vector<uint8_t> d(raw.begin(), raw.end());
                                kv.push_back({"txtRAOP", w.AddData(d)});
                            }
                            int rootRef = w.AddDict(kv);
                            if (rootRef >= 0) {
                                auto bytes = w.Build(rootRef);
                                plist.assign(bytes.begin(), bytes.end());
                                qualifierOnly = true;
                                LOG_INFO("RTSP: /info qualifier response (%zu bytes, txtAirPlay=%d txtRAOP=%d)",
                                         plist.size(), wantAir ? 1 : 0, wantRaop ? 1 : 0);
                            }
                        }
                    }
                }
            }
            if (!qualifierOnly) plist = GenerateServerInfoPlist();
            std::map<std::string, std::string> extra;
            extra["Content-Type"] = "application/x-apple-binary-plist";
            extra["Audio-Jack-Status"] = "connected; type=digital";
            std::string resp = BuildRTSPResponse(200, req.cseq, "", extra, plist);
            if (!sendData(resp)) {
                LOG_ERROR("Send failed: %d", WSAGetLastError());
                break;
            }
            LOG_INFO("RTSP: Sent %s response (%zu bytes plist)", req.uri.c_str(), plist.size());
            continue;
        }

        // Handle RTSP methods
        std::string response;
        if (req.method == "OPTIONS") {
            response = HandleOptions(req.headers);
        } else if (req.method == "ANNOUNCE") {
            response = HandleAnnounce(req.headers, req.body);
        } else if (req.method == "SETUP") {
            response = HandleSetup(req.headers, req.body);
        } else if (req.method == "RECORD") {
            response = HandleRecord(req.headers, req.cseq, session);
        } else if (req.method == "SET_PARAMETER") {
            response = HandleSetParameter(req.headers, req.body, req.cseq, session);
        } else if (req.method == "GET_PARAMETER") {
            response = HandleGetParameter(req.headers, req.body, req.cseq, session);
        } else if (req.method == "FLUSH") {
            response = HandleFlush(req.headers, req.cseq, session);
        } else if (req.method == "TEARDOWN") {
            response = HandleTeardown(req.headers, req.body, req.cseq, session);
        } else if (req.method == "POST" && req.uri == "/feedback") {
            // Keep-alive
            response = BuildRTSPResponse(200, req.cseq, session);
        } else {
            LOG_WARN("Unknown RTSP method: %s %s", req.method.c_str(), req.uri.c_str());
            response = BuildRTSPResponse(200, req.cseq, session);
        }

        // Fix CSeq in response
        if (!response.empty()) {
            if (!sendData(response)) {
                LOG_ERROR("Send failed: %d", WSAGetLastError());
                break;
            }
            LOG_INFO("RTSP: Sent %zu bytes response to client%s", response.size(),
                     encrypted ? " (encrypted)" : "");
        }

        // After RECORD, switch to blocking mode for video stream (legacy AirPlay 1 only)
        if (req.method == "RECORD" && airplay2Mirroring_) {
            LOG_INFO("RECORD received (AirPlay 2 mirroring) - keeping RTSP control channel open");
            continue;
        }
        if (req.method == "RECORD") {
            LOG_INFO("RECORD received - switching to video stream mode");
            streamStarted_ = true;

            // Switch socket back to blocking mode for video streaming
            // This prevents Windows security software from detecting protocol mode change
            SetNonBlocking(clientSock, false);

            // Set a longer receive timeout for video streaming
            struct timeval videoTimeout = {60, 0}; // 60 second timeout
            setsockopt(clientSock, SOL_SOCKET, SO_RCVTIMEO, (const char*)&videoTimeout, sizeof(videoTimeout));

            // Brief delay to ensure client received RECORD response
            Sleep(100);

            LOG_INFO("Entering video stream mode (blocking socket)");
            ProcessVideoStream(clientSock);
            break;
        }

        // Handle stream started by other means
        if (streamStarted_) {
            ProcessVideoStream(clientSock);
            break;
        }
        } catch (const std::exception& e) {
            LOG_ERROR("[%s] Exception in HandleClient: %s", serviceType, e.what());
            break;
        } catch (...) {
            LOG_ERROR("[%s] Unknown exception in HandleClient", serviceType);
            break;
        }
    }

    StopNtpProbe();
    StopMirrorListener();
    CleanupAuxSockets();
    closesocket(clientSock);
    streamStarted_ = false;
    LOG_INFO("Client session ended");
}

std::string AirplayServer::HandleOptions(const std::map<std::string, std::string>& headers) {
    std::map<std::string, std::string> extra;
    extra["Public"] = "OPTIONS, ANNOUNCE, SETUP, RECORD, PAUSE, FLUSH, TEARDOWN, "
                      "SET_PARAMETER, GET_PARAMETER, POST, GET";
    extra["Audio-Jack-Status"] = "connected; type=digital";

    // Handle Apple-Challenge if present (macOS connectivity test)
    auto challengeIt = headers.find("apple-challenge");
    if (challengeIt != headers.end()) {
        // Respond with base64-encoded challenge echoed back
        // Real AirPlay would sign this with RSA key, but for discovery test this suffices
        extra["Apple-Response"] = challengeIt->second;
        LOG_INFO("OPTIONS: Apple-Challenge received, responding");
    }

    auto it = headers.find("cseq");
    int cseq = (it != headers.end()) ? std::stoi(it->second) : 0;

    return BuildRTSPResponse(200, cseq, "", extra);
}

std::string AirplayServer::HandleFPSetup(const std::string& body, int cseq) {
    LOG_INFO("FairPlay: fp-setup request (%zu bytes)", body.size());

    auto responseData = fairplay_.ProcessSetup(
        (const uint8_t*)body.data(), body.size());

    if (responseData.empty()) {
        LOG_ERROR("FairPlay: Failed to process fp-setup");
        return BuildRTSPResponse(500, cseq);
    }

    std::map<std::string, std::string> extra;
    extra["Content-Type"] = "application/octet-stream";

    LOG_INFO("FairPlay: setup response (%zu bytes): %s", responseData.size(),
             HexPreview(responseData.data(), responseData.size(), 64).c_str());
    std::ostringstream resp;
    resp << "RTSP/1.0 200 OK\r\n";
    resp << "CSeq: " << cseq << "\r\n";
    resp << "Server: AirTunes/" << kAirPlaySourceVersion << "\r\n";
    resp << "Content-Type: application/octet-stream\r\n";
    resp << "Audio-Jack-Status: connected; type=digital\r\n";
    resp << "Content-Length: " << responseData.size() << "\r\n";
    resp << "\r\n";

    std::string header = resp.str();
    std::string fullResponse = header;
    fullResponse.append((const char*)responseData.data(), responseData.size());

    return fullResponse;
}

std::string AirplayServer::HandleHAPPairing(const std::string& uri, const std::string& body, int cseq,
                                            const std::string& contentType) {
    LOG_INFO("HAP Pairing: %s request (%zu bytes body)", uri.c_str(), body.size());
    const std::string respContentType = contentType.empty() ? "application/pairing+tlv8" : contentType;

    if (!hapInitialized_) {
        LOG_ERROR("HAP: Not initialized, returning error");
        // Return error response
        std::vector<uint8_t> tlvResponse;
        uint8_t state = 0;
        uint8_t error = kTLVError_Unavailable;
        tlvResponse.push_back(0x06); // State type
        tlvResponse.push_back(0x01);
        tlvResponse.push_back(state);
        tlvResponse.push_back(0x07); // Error type
        tlvResponse.push_back(0x01);
        tlvResponse.push_back(error);

        std::map<std::string, std::string> extra;
        std::ostringstream resp;
        resp << "RTSP/1.0 500 Internal Server Error\r\n";
        resp << "CSeq: " << cseq << "\r\n";
        resp << "Content-Type: " << respContentType << "\r\n";
        resp << "Content-Length: " << tlvResponse.size() << "\r\n";
        resp << "\r\n";
        std::string header = resp.str();
        std::string fullResponse = header;
        fullResponse.append((const char*)tlvResponse.data(), tlvResponse.size());
        return fullResponse;
    }

    // Convert body to vector<uint8_t>
    std::vector<uint8_t> bodyData(body.begin(), body.end());
    std::vector<uint8_t> tlvResponse;

    if (uri == "/pair-setup") {
        // Determine which step based on the state in the request
        auto tlvs = HAPPairing::DecodeTLV8(bodyData);
        uint8_t clientState = 0;
        for (auto& [type, value] : tlvs) {
            if (type == kTLVType_State && !value.empty()) {
                clientState = value[0];
                break;
            }
        }

        LOG_INFO("HAP: pair-setup state M%d", clientState);

        if (clientState == 0 || clientState == 1) {
            // M0/M1: SRP start - return salt and public key B
            tlvResponse = hapPairing_.HandlePairSetupM1(bodyData);
            LOG_INFO("HAP: Returning M2 response (%zu bytes)", tlvResponse.size());
        } else if (clientState == 3) {
            // M3: SRP client proof - verify and return server proof
            tlvResponse = hapPairing_.HandlePairSetupM3(bodyData);
            LOG_INFO("HAP: Returning M4 response (%zu bytes)", tlvResponse.size());
        } else if (clientState == 5) {
            // M5: Encrypted iOS device info - verify and return accessory info
            tlvResponse = hapPairing_.HandlePairSetupM5(bodyData);
            LOG_INFO("HAP: Returning M6 response (%zu bytes)", tlvResponse.size());
        } else {
            LOG_WARN("HAP: Unknown pair-setup state %d", clientState);
            // Return error
            tlvResponse.push_back(0x06); // State
            tlvResponse.push_back(0x01);
            tlvResponse.push_back((uint8_t)(clientState + 1));
            tlvResponse.push_back(0x07); // Error
            tlvResponse.push_back(0x01);
            tlvResponse.push_back(kTLVError_Unknown);
        }
    } else if (uri == "/pair-verify") {
        auto tlvs = HAPPairing::DecodeTLV8(bodyData);
        uint8_t clientState = 0;
        for (auto& [type, value] : tlvs) {
            if (type == kTLVType_State && !value.empty()) {
                clientState = value[0];
                break;
            }
        }

        LOG_INFO("HAP: pair-verify state M%d", clientState);

        if (clientState == 0 || clientState == 1) {
            // M0/M1: Return our Curve25519 public key + encrypted signature
            tlvResponse = hapPairing_.HandlePairVerifyM1(bodyData);
            LOG_INFO("HAP: Returning M2 response (%zu bytes)", tlvResponse.size());
        } else if (clientState == 3) {
            // M3: Verify iOS signature, return success
            tlvResponse = hapPairing_.HandlePairVerifyM3(bodyData);
            LOG_INFO("HAP: Returning M4 response (%zu bytes)", tlvResponse.size());
        } else {
            LOG_WARN("HAP: Unknown pair-verify state %d", clientState);
            tlvResponse.push_back(0x06);
            tlvResponse.push_back(0x01);
            tlvResponse.push_back((uint8_t)(clientState + 1));
            tlvResponse.push_back(0x07);
            tlvResponse.push_back(0x01);
            tlvResponse.push_back(kTLVError_Unknown);
        }
    } else {
        LOG_WARN("HAP: Unknown endpoint %s", uri.c_str());
        tlvResponse.push_back(0x06);
        tlvResponse.push_back(0x01);
        tlvResponse.push_back(0x00);
        tlvResponse.push_back(0x07);
        tlvResponse.push_back(0x01);
        tlvResponse.push_back(kTLVError_Unknown);
    }

    std::map<std::string, std::string> extra;
    extra["Content-Type"] = respContentType;

    std::ostringstream resp;
    resp << "RTSP/1.0 200 OK\r\n";
    resp << "CSeq: " << cseq << "\r\n";
    resp << "Date: " << "Thu, 25 Jul 2026 00:00:00 GMT" << "\r\n";
    resp << "Content-Type: " << respContentType << "\r\n";
    resp << "Content-Length: " << tlvResponse.size() << "\r\n";
    resp << "\r\n";

    std::string header = resp.str();
    std::string fullResponse = header;
    fullResponse.append((const char*)tlvResponse.data(), tlvResponse.size());

    return fullResponse;
}

// --- AirPlay 2 mirroring data stream (type 110) ---
static void Sha512Parts(const void* a, size_t al, const void* b, size_t bl, uint8_t out[64]) {
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    EVP_DigestInit_ex(ctx, EVP_sha512(), nullptr);
    if (a && al) EVP_DigestUpdate(ctx, a, al);
    if (b && bl) EVP_DigestUpdate(ctx, b, bl);
    unsigned int len = 0;
    EVP_DigestFinal_ex(ctx, out, &len);
    EVP_MD_CTX_free(ctx);
}

namespace {
class MirrorCtr {
public:
    bool Init(uint64_t connId, const uint8_t audioKey[16]) {
        std::string kprefix = "AirPlayStreamKey" + std::to_string(connId);
        std::string iprefix = "AirPlayStreamIV" + std::to_string(connId);
        uint8_t hk[64], hi[64];
        Sha512Parts(kprefix.data(), kprefix.size(), audioKey, 16, hk);
        Sha512Parts(iprefix.data(), iprefix.size(), audioKey, 16, hi);
        ctx_ = EVP_CIPHER_CTX_new();
        if (!ctx_) return false;
        if (EVP_DecryptInit_ex(ctx_, EVP_aes_128_ctr(), nullptr, hk, hi) != 1) return false;
        EVP_CIPHER_CTX_set_padding(ctx_, 0);
        return true;
    }
    ~MirrorCtr() { if (ctx_) EVP_CIPHER_CTX_free(ctx_); }
    bool Decrypt(const uint8_t* in, uint8_t* out, size_t len) {
        if (!ctx_) return false;
        int outLen = 0;
        if (EVP_DecryptUpdate(ctx_, out, &outLen, in, (int)len) != 1) return false;
        return (size_t)outLen == len;
    }
private:
    EVP_CIPHER_CTX* ctx_ = nullptr;
};
}

void AirplayServer::StopNtpProbe() {
    ntpRunning_ = false;
    if (ntpThread_.joinable()) ntpThread_.join();
}

void AirplayServer::StartNtpProbe(const std::string& clientIP, uint16_t clientTimingPort) {
    StopNtpProbe();
    if (timingSock_ == INVALID_SOCKET || clientTimingPort == 0 || clientIP.empty()) {
        LOG_WARN("NTP: probe not started (sock=%lld port=%u ip=%s)",
                 (long long)timingSock_, clientTimingPort, clientIP.c_str());
        return;
    }
    memset(&ntpRemote_, 0, sizeof(ntpRemote_));
    ntpRemote_.sin_family = AF_INET;
    ntpRemote_.sin_port = htons(clientTimingPort);
    inet_pton(AF_INET, clientIP.c_str(), &ntpRemote_.sin_addr);
    ntpRunning_ = true;
    ntpThread_ = std::thread(&AirplayServer::NtpProbeLoop, this);
    LOG_INFO("NTP: probing client %s:%u", clientIP.c_str(), clientTimingPort);
}

void AirplayServer::NtpProbeLoop() {
    uint8_t req[32] = {0x80, 0xd2, 0x00, 0x07, 0,0,0,0, 0,0,0,0, 0,0,0,0,
                       0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0};
    DWORD timeoutMs = 400;
    setsockopt(timingSock_, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeoutMs, sizeof(timeoutMs));
    int sent = 0, replies = 0;
    while (ntpRunning_) {
        uint64_t ns = (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        uint32_t sec = (uint32_t)(ns / 1000000000ULL + 2208988800ULL);
        uint32_t frac = (uint32_t)(((ns % 1000000000ULL) << 32) / 1000000000ULL);
        req[24] = (uint8_t)(sec >> 24); req[25] = (uint8_t)(sec >> 16);
        req[26] = (uint8_t)(sec >> 8);  req[27] = (uint8_t)sec;
        req[28] = (uint8_t)(frac >> 24); req[29] = (uint8_t)(frac >> 16);
        req[30] = (uint8_t)(frac >> 8);  req[31] = (uint8_t)frac;
        int sn = sendto(timingSock_, (const char*)req, sizeof(req), 0,
                        (const struct sockaddr*)&ntpRemote_, sizeof(ntpRemote_));
        if (sn == (int)sizeof(req)) sent++;
        uint8_t resp[128];
        struct sockaddr_in from = {};
        int flen = sizeof(from);
        int rn = recvfrom(timingSock_, (char*)resp, sizeof(resp), 0,
                          (struct sockaddr*)&from, &flen);
        if (rn >= 32) {
            replies++;
            if (replies <= 3 || replies % 25 == 0)
                LOG_INFO("NTP: probe reply #%d (%d bytes) after %d sent", replies, rn, sent);
        } else {
            if (sent <= 2 || sent % 20 == 0)
                LOG_INFO("NTP: no reply yet (sent=%d, recv=%d)", sent, rn);
        }
        Sleep(80);
    }
    LOG_INFO("NTP: probe loop stopped (sent=%d replies=%d)", sent, replies);
}

uint16_t AirplayServer::AllocateUdpPort() {
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return 0;
    sockaddr_in a = {};
    a.sin_family = AF_INET;
    if (!bindIP_.empty()) inet_pton(AF_INET, bindIP_.c_str(), &a.sin_addr);
    else a.sin_addr.s_addr = INADDR_ANY;
    a.sin_port = 0;
    if (bind(s, (sockaddr*)&a, sizeof(a)) != 0) { closesocket(s); return 0; }
    sockaddr_in bound; int bl = sizeof(bound);
    getsockname(s, (sockaddr*)&bound, &bl);
    uint16_t port = ntohs(bound.sin_port);
    auxUdpSocks_.push_back(s);
    return port;
}

void AirplayServer::CleanupAuxSockets() {
    for (SOCKET s : auxUdpSocks_) if (s != INVALID_SOCKET) closesocket(s);
    auxUdpSocks_.clear();
    if (timingSock_ != INVALID_SOCKET) { closesocket(timingSock_); timingSock_ = INVALID_SOCKET; }
    timingPort_ = 0;
}

void AirplayServer::StartPresentThread() {
    if (presentRunning_) return;
    frameReady_ = false;
    presentRunning_ = true;
    presentThread_ = std::thread(&AirplayServer::PresentLoop, this);
}

void AirplayServer::StopPresentThread() {
    if (!presentRunning_ && !presentThread_.joinable()) return;
    presentRunning_ = false;
    {
        std::lock_guard<std::mutex> lock(presentMutex_);
        frameReady_ = true; // wake
    }
    presentCv_.notify_all();
    if (presentThread_.joinable()) presentThread_.join();
    frameReady_ = false;
    decoder_.Flush();
}

void AirplayServer::NotifyDecodedFrame() {
    {
        std::lock_guard<std::mutex> lock(presentMutex_);
        frameReady_ = true;
    }
    presentCv_.notify_one();
}

void AirplayServer::PresentLoop() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    LOG_INFO("Renderer: dedicated present thread started");
    LARGE_INTEGER freq = {};
    QueryPerformanceFrequency(&freq);
    LARGE_INTEGER prevQpc = {};
    double sumIntervalMs = 0, maxIntervalMs = 0;
    int intervals = 0, gaps22 = 0, gaps30 = 0, presented = 0;
    double sumPresentMs = 0, maxPresentMs = 0;
    double sumAgeMs = 0, maxAgeMs = 0;
    ULONGLONG statsStart = GetTickCount64();
    while (presentRunning_) {
        {
            std::unique_lock<std::mutex> lock(presentMutex_);
            presentCv_.wait(lock, [this]() { return !presentRunning_ || frameReady_; });
            if (!presentRunning_) break;
            frameReady_ = false;
        }
        // Low-latency mailbox: always show the newest decoded frame and discard
        // stale queued frames instead of building a multi-frame delay.
        DecodedFrame* f = decoder_.GetLatestFrame();
        if (f) {
            bool validFrame = (f->isHardware && f->texture) || (f->data != nullptr);
            if (validFrame && f->width > 0 && f->height > 0) {
                LARGE_INTEGER t0, t2;
                QueryPerformanceCounter(&t0);
                double ageMs = f->timestamp > 0
                    ? (double)(t0.QuadPart - (LONGLONG)f->timestamp) * 1000.0 / freq.QuadPart
                    : 0.0;
                if (f->isHardware && f->texture) {
                    renderer_.SetSourceColorSpace(f->fullRange, f->bt709);
                    renderer_.PresentTexture(f->texture, (UINT)f->textureIndex, f->width, f->height);
                } else if (f->data) {
                    renderer_.SetSourceColorSpace(f->fullRange, f->bt709);
                    renderer_.PresentFrame(f->data, f->width, f->height);
                }
                QueryPerformanceCounter(&t2);
                double presentMs = (t2.QuadPart - t0.QuadPart) * 1000.0 / freq.QuadPart;
                sumPresentMs += presentMs;
                if (presentMs > maxPresentMs) maxPresentMs = presentMs;
                sumAgeMs += ageMs;
                if (ageMs > maxAgeMs) maxAgeMs = ageMs;
                if (prevQpc.QuadPart != 0) {
                    double dtMs = (t0.QuadPart - prevQpc.QuadPart) * 1000.0 / freq.QuadPart;
                    sumIntervalMs += dtMs;
                    intervals++;
                    if (dtMs > maxIntervalMs) maxIntervalMs = dtMs;
                    if (dtMs > 22.0) gaps22++;
                    if (dtMs > 30.0) gaps30++;
                }
                prevQpc = t0;
                presented++;
            }
            delete f;
        }
        ULONGLONG now = GetTickCount64();
        if (now - statsStart >= 2000) {
            PerfWindow snap;
            snap.valid = true;
            snap.frames = presented;
            snap.avgMs = intervals ? sumIntervalMs / intervals : 0.0;
            snap.maxMs = maxIntervalMs;
            snap.gaps22 = gaps22;
            snap.gaps30 = gaps30;
            snap.presentAvgMs = presented ? sumPresentMs / presented : 0.0;
            snap.presentMaxMs = maxPresentMs;
            snap.ageAvgMs = presented ? sumAgeMs / presented : 0.0;
            snap.ageMaxMs = maxAgeMs;
            {
                std::lock_guard<std::mutex> plock(perfMutex_);
                presentPerf_ = snap;
            }
            statsStart = now; presented = intervals = gaps22 = gaps30 = 0;
            sumIntervalMs = maxIntervalMs = sumPresentMs = maxPresentMs = 0;
            sumAgeMs = maxAgeMs = 0; prevQpc = {};
        }
    }
    LOG_INFO("Renderer: dedicated present thread stopped");
}

void AirplayServer::SetDisplayGeometry(int width, int height, int pixelWidth, int pixelHeight,
                                       int physicalWidth, int physicalHeight) {
    if (width <= 0 || height <= 0) return;
    if (pixelWidth <= 0) pixelWidth = width;
    if (pixelHeight <= 0) pixelHeight = height;
    {
        std::lock_guard<std::mutex> dlock(displayMutex_);
        displayW_ = width;
        displayH_ = height;
        displayPixelW_ = pixelWidth;
        displayPixelH_ = pixelHeight;
        displayPhysicalW_ = physicalWidth;
        displayPhysicalH_ = physicalHeight;
    }
    LOG_INFO("Display: advertising %dx%d pixels (%dx%d mm, %.0f PPI)",
             pixelWidth, pixelHeight, physicalWidth, physicalHeight,
             physicalWidth > 0 ? (double)pixelWidth * 25.4 / (double)physicalWidth : 0.0);
}

void AirplayServer::LogPerformance() {
    PerfWindow recv, present;
    {
        std::lock_guard<std::mutex> plock(perfMutex_);
        recv = recvPerf_; recvPerf_.valid = false;
        present = presentPerf_; presentPerf_.valid = false;
    }
    DecoderPerfSnapshot dec = decoder_.TakePerfSnapshot();
    if (recv.valid) {
        LOG_INFO("Perf recv: %d frames, interval avg=%.1fms max=%.1fms gaps>22ms=%d gaps>30ms=%d",
                 recv.frames, recv.avgMs, recv.maxMs, recv.gaps22, recv.gaps30);
    }
    if (dec.valid) {
        LOG_INFO("Perf decode: %d frames, interval avg=%.1fms max=%.1fms gaps>22ms=%d gaps>30ms=%d, queued=%zu dropped=%llu",
                 dec.frames, dec.avgMs, dec.maxMs, dec.gaps22, dec.gaps30,
                 dec.queued, (unsigned long long)dec.dropped);
    }
    if (present.valid) {
        LOG_INFO("Perf present: %d frames, interval avg=%.1fms max=%.1fms gaps>22ms=%d gaps>30ms=%d, present avg=%.1fms max=%.1fms, queueAge avg=%.1fms max=%.1fms, dropped=%llu queued=%zu",
                 present.frames, present.avgMs, present.maxMs, present.gaps22, present.gaps30,
                 present.presentAvgMs, present.presentMaxMs, present.ageAvgMs, present.ageMaxMs,
                 (unsigned long long)decoder_.GetDroppedFrames(), decoder_.GetQueuedFrames());
    }
}

void AirplayServer::StopMirrorListener() {
    std::lock_guard<std::mutex> lk(mirrorLifecycleMutex_);
    StopMirrorListenerLocked(false);
}

void AirplayServer::StopMirrorListenerLocked(bool preserveVideo) {
    mirrorPreserveVideo_.store(preserveVideo);
    mirrorRunning_ = false;
    {
        std::lock_guard<std::mutex> slk(mirrorSocketMutex_);
        if (mirrorClientSock_ != INVALID_SOCKET) {
            // Wake the receive thread; it owns closesocket() for this socket.
            shutdown(mirrorClientSock_, SD_BOTH);
        }
    }
    // MirrorReceiveLoop polls the listen socket with a 200 ms select timeout.
    if (mirrorThread_.joinable()) mirrorThread_.join();
    if (mirrorListenSock_ != INVALID_SOCKET) {
        closesocket(mirrorListenSock_);
        mirrorListenSock_ = INVALID_SOCKET;
    }
    {
        std::lock_guard<std::mutex> slk(mirrorSocketMutex_);
        mirrorClientSock_ = INVALID_SOCKET;
    }
    mirrorPreserveVideo_.store(false);
    mirrorDataPort_ = 0;
    mirrorStreamConnId_ = 0;
}

void AirplayServer::StartMirrorListener(uint64_t connId, const uint8_t aesKey[16]) {
    std::lock_guard<std::mutex> lk(mirrorLifecycleMutex_);
    // A new SETUP can replace an old mirror stream (e.g. changing Mac display
    // mode). Keep the last frame visible until the new stream produces one.
    StopMirrorListenerLocked(true);
    mirrorStreamConnId_ = connId;
    memcpy(mirrorAudioKey_, aesKey, 16);
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) { LOG_ERROR("Mirror: socket failed %d", WSAGetLastError()); return; }
    int reuse = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char*)&reuse, sizeof(reuse));
    sockaddr_in a = {};
    a.sin_family = AF_INET;
    if (!bindIP_.empty()) inet_pton(AF_INET, bindIP_.c_str(), &a.sin_addr);
    else a.sin_addr.s_addr = INADDR_ANY;
    a.sin_port = 0;
    if (bind(s, (struct sockaddr*)&a, sizeof(a)) != 0 || listen(s, 1) != 0) {
        LOG_ERROR("Mirror: bind/listen failed %d", WSAGetLastError());
        closesocket(s);
        return;
    }
    sockaddr_in bound; int bl = sizeof(bound);
    getsockname(s, (struct sockaddr*)&bound, &bl);
    mirrorDataPort_ = ntohs(bound.sin_port);
    mirrorListenSock_ = s;
    {
        std::lock_guard<std::mutex> slk(mirrorSocketMutex_);
        mirrorClientSock_ = INVALID_SOCKET;
    }
    mirrorRunning_ = true;
    mirrorThread_ = std::thread(&AirplayServer::MirrorReceiveLoop, this);
    LOG_INFO("Mirror: TCP data listener on %s:%u (streamConnectionID=%llu)",
             bindIP_.c_str(), mirrorDataPort_, (unsigned long long)connId);
}

void AirplayServer::MirrorReceiveLoop() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    LOG_INFO("Mirror: receive thread started");
    SOCKET client = INVALID_SOCKET;
    while (mirrorRunning_) {
        fd_set rfds; FD_ZERO(&rfds); FD_SET(mirrorListenSock_, &rfds);
        timeval tv = {0, 200000};
        int r = select(0, &rfds, nullptr, nullptr, &tv);
        if (r > 0 && FD_ISSET(mirrorListenSock_, &rfds)) {
            client = accept(mirrorListenSock_, nullptr, nullptr);
            if (client != INVALID_SOCKET) break;
        }
    }
    if (client == INVALID_SOCKET) {
        LOG_INFO("Mirror: stopped before client connected");
        if (!mirrorPreserveVideo_.load()) {
            decoder_.EndStream();
            renderer_.EndVideoStream();
        }
        return;
    }
    {
        bool cleanupVideo = false;
        bool stored = false;
        {
            std::lock_guard<std::mutex> slk(mirrorSocketMutex_);
            if (!mirrorRunning_) {
                cleanupVideo = !mirrorPreserveVideo_.load();
            } else {
                mirrorClientSock_ = client;
                stored = true;
            }
        }
        if (!stored) {
            closesocket(client);
            if (cleanupVideo) {
                decoder_.EndStream();
                renderer_.EndVideoStream();
            }
            return;
        }
    }
    LOG_INFO("Mirror: client connected");
    TuneSocketForLowLatency(client);
    renderer_.BeginVideoStream();
    renderer_.ClearDecoderTextureCache();
    decoder_.PrepareForNewStream();
    DWORD timeoutMs = 1000;
    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeoutMs, sizeof(timeoutMs));

    MirrorCtr ctr;
    if (!ctr.Init(mirrorStreamConnId_, mirrorAudioKey_)) {
        LOG_ERROR("Mirror: failed to init AES-CTR");
        {
            std::lock_guard<std::mutex> slk(mirrorSocketMutex_);
            if (mirrorClientSock_ == client) mirrorClientSock_ = INVALID_SOCKET;
        }
        decoder_.EndStream();
        renderer_.EndVideoStream();
        closesocket(client);
        return;
    }

    auto recvFull = [&](uint8_t* buf, size_t len) -> int {
        size_t got = 0;
        while (got < len && mirrorRunning_) {
            int n = recv(client, (char*)buf + got, (int)(len - got), 0);
            if (n > 0) { got += (size_t)n; continue; }
            if (n == 0) return got == 0 ? 0 : -2;
            int e = WSAGetLastError();
            if (e == WSAETIMEDOUT || e == WSAEWOULDBLOCK) continue;
            return -1;
        }
        return (int)got == (int)len ? (int)got : -2;
    };

    std::vector<uint8_t> spsPps;
    std::vector<uint8_t> rawPayload;
    uint8_t hdr[128];
    uint64_t packetCount = 0, videoPackets = 0, invalidNals = 0;
    FILE* dump = nullptr;
    size_t dumped = 0;

    LARGE_INTEGER qfreq = {};
    QueryPerformanceFrequency(&qfreq);
    LARGE_INTEGER prevArrival = {};
    ULONGLONG recvStatsStart = GetTickCount64();
    int recvCount = 0, recvIntervals = 0, recvGaps22 = 0, recvGaps30 = 0;
    double recvSumMs = 0, recvMaxMs = 0;

    while (mirrorRunning_) {
        memset(hdr, 0, sizeof(hdr));
        int r = recvFull(hdr, 128);
        if (r == 0) { LOG_INFO("Mirror: client closed"); break; }
        if (r < 0 && r != -2) { LOG_WARN("Mirror: header recv error %d", WSAGetLastError()); break; }
        if (r != 128) { if (!mirrorRunning_) break; continue; }
        uint32_t payloadSize = (uint32_t)hdr[0] | ((uint32_t)hdr[1] << 8) | ((uint32_t)hdr[2] << 16) | ((uint32_t)hdr[3] << 24);
        if (payloadSize > 8u * 1024u * 1024u) { LOG_WARN("Mirror: invalid payload size %u", payloadSize); break; }
        rawPayload.resize(payloadSize);
        if (payloadSize) {
            r = recvFull(rawPayload.data(), payloadSize);
            if (r != (int)payloadSize) { LOG_INFO("Mirror: connection closed while reading payload"); break; }
        }
        packetCount++;
        uint8_t type = hdr[4], option = hdr[6];
        if (type == 0x00) {
            LARGE_INTEGER arrQpc = {};
            QueryPerformanceCounter(&arrQpc);
            if (prevArrival.QuadPart != 0) {
                double dtMs = (arrQpc.QuadPart - prevArrival.QuadPart) * 1000.0 / qfreq.QuadPart;
                recvSumMs += dtMs;
                recvIntervals++;
                if (dtMs > recvMaxMs) recvMaxMs = dtMs;
                if (dtMs > 22.0) recvGaps22++;
                if (dtMs > 30.0) recvGaps30++;
            }
            prevArrival = arrQpc;
            recvCount++;
            videoPackets++;
            std::vector<uint8_t> plain(payloadSize);
            if (payloadSize && !ctr.Decrypt(rawPayload.data(), plain.data(), payloadSize)) {
                LOG_WARN("Mirror: AES-CTR decrypt failed");
                continue;
            }
            std::vector<uint8_t> annex;
            size_t pos = 0; bool valid = true;
            while (pos + 4 <= plain.size()) {
                uint32_t nalLen = ((uint32_t)plain[pos] << 24) | ((uint32_t)plain[pos+1] << 16) | ((uint32_t)plain[pos+2] << 8) | plain[pos+3];
                if (nalLen == 0 || pos + 4 + nalLen > plain.size()) { valid = false; break; }
                annex.push_back(0); annex.push_back(0); annex.push_back(0); annex.push_back(1);
                annex.insert(annex.end(), plain.begin() + pos + 4, plain.begin() + pos + 4 + nalLen);
                pos += 4 + nalLen;
            }
            if (!valid || pos != plain.size()) {
                invalidNals++;
                if (invalidNals <= 5 || invalidNals % 100 == 0)
                    LOG_WARN("Mirror: invalid NAL payload (%zu bytes), invalid count=%llu", plain.size(), (unsigned long long)invalidNals);
            } else {
                std::vector<uint8_t> full;
                if (!spsPps.empty()) full.insert(full.end(), spsPps.begin(), spsPps.end());
                full.insert(full.end(), annex.begin(), annex.end());
                spsPps.clear();
                if (decoder_.IsInitialized()) {
                    bool fed = decoder_.FeedData(full.data(), full.size(), (int64_t)videoPackets);
                    (void)fed;
                }
                ULONGLONG nowMs = GetTickCount64();
                if (nowMs - recvStatsStart >= 2000) {
                    PerfWindow snap;
                    snap.valid = true;
                    snap.frames = recvCount;
                    snap.avgMs = recvIntervals ? recvSumMs / recvIntervals : 0.0;
                    snap.maxMs = recvMaxMs;
                    snap.gaps22 = recvGaps22;
                    snap.gaps30 = recvGaps30;
                    {
                        std::lock_guard<std::mutex> plock(perfMutex_);
                        recvPerf_ = snap;
                    }
                    recvStatsStart = nowMs;
                    recvCount = recvIntervals = recvGaps22 = recvGaps30 = 0;
                    recvSumMs = recvMaxMs = 0;
                }
            }
        } else if (type == 0x01) {
            LOG_INFO("Mirror: SPS/PPS packet size=%u, option=0x%02x", payloadSize, option);
            if (payloadSize > 11) {
                uint16_t spsSize = (uint16_t)((rawPayload[6] << 8) | rawPayload[7]);
                if ((size_t)8 + spsSize + 3 <= rawPayload.size()) {
                    uint16_t ppsSize = (uint16_t)((rawPayload[8 + spsSize + 1] << 8) | rawPayload[8 + spsSize + 2]);
                    if ((size_t)8 + spsSize + 3 + ppsSize <= rawPayload.size()) {
                        spsPps = {0,0,0,1};
                        spsPps.insert(spsPps.end(), rawPayload.begin() + 8, rawPayload.begin() + 8 + spsSize);
                        spsPps.insert(spsPps.end(), {0,0,0,1});
                        spsPps.insert(spsPps.end(), rawPayload.begin() + 8 + spsSize + 3, rawPayload.begin() + 8 + spsSize + 3 + ppsSize);
                        LOG_INFO("Mirror: SPS %u bytes, PPS %u bytes", spsSize, ppsSize);
                    }
                }
            }
        } else if (type == 0x05) {
            // streaming stats report
        } else {
            if (packetCount <= 20)
                LOG_INFO("Mirror: packet type 0x%02x size=%u", type, payloadSize);
        }
    }
    if (dump) fclose(dump);
    LOG_INFO("Mirror: stream ended: %llu packets, %llu video packets, %llu invalid NAL payloads, %zu bytes dumped",
             (unsigned long long)packetCount, (unsigned long long)videoPackets,
             (unsigned long long)invalidNals, dumped);
    {
        std::lock_guard<std::mutex> slk(mirrorSocketMutex_);
        if (mirrorClientSock_ == client) mirrorClientSock_ = INVALID_SOCKET;
    }
    decoder_.EndStream();
    if (!mirrorPreserveVideo_.load()) {
        renderer_.EndVideoStream();
    }
    closesocket(client);
    LOG_INFO("Mirror: receive thread exiting");
}

std::string AirplayServer::HandleSetup(const std::map<std::string, std::string>& headers,
                                        const std::string& body) {
    auto it = headers.find("cseq");
    int cseq = (it != headers.end()) ? std::stoi(it->second) : 0;
    LOG_INFO("SETUP request (%zu bytes body)", body.size());

    std::string contentType;
    auto ctIt = headers.find("content-type");
    if (ctIt != headers.end()) contentType = ctIt->second;
    bool isPlist = contentType.find("binary-plist") != std::string::npos ||
                   (body.size() >= 8 && memcmp(body.data(), "bplist00", 8) == 0);

    if (isPlist) {
        LOG_INFO("SETUP: binary plist body (%zu bytes): %s", body.size(),
                 HexPreview((const uint8_t*)body.data(), body.size(), 1024).c_str());
        BPlistValue root;
        if (!ParseBinaryPlist((const uint8_t*)body.data(), body.size(), root) ||
            root.type != BPlistValue::Dict) {
            LOG_ERROR("SETUP: failed to parse binary plist");
            return BuildRTSPResponse(200, cseq, "CAFEBABE");
        }
        for (auto& [k, v] : root.dict) {
            LOG_INFO("SETUP plist key: %s (type=%d)", k.c_str(), (int)v.type);
        }
        const BPlistValue* ekey = root.Get("ekey");
        const BPlistValue* eiv = root.Get("eiv");
        bool hasKeys = (ekey && eiv && ekey->type == BPlistValue::Data && eiv->type == BPlistValue::Data &&
                        ekey->data.size() >= 72 && eiv->data.size() >= 16);
        if (hasKeys) {
            uint8_t dec[16] = {};
            if (fairplay_.DecryptAESKey(ekey->data.data(), dec)) {
                memcpy(aesKey_, dec, 16);
                memcpy(aesIV_, eiv->data.data(), 16);
                LOG_INFO("SETUP: ekey decrypted via FairPlay, eiv stored (%zu bytes)", eiv->data.size());
            } else {
                LOG_ERROR("SETUP: FairPlay DecryptAESKey failed");
            }
        } else {
            LOG_WARN("SETUP: no ekey/eiv in plist");
        }
        videoDecryptor_.Init(aesKey_, aesIV_);

        // Any binary plist SETUP is AirPlay 2 style: never fall back to the legacy
        // AirPlay 1 post-RECORD streaming path for it.
        airplay2Mirroring_ = true;
        const BPlistValue* sm = root.Get("isScreenMirroringSession");
        if (sm && sm->type == BPlistValue::Bool) {
            LOG_INFO("SETUP: isScreenMirroringSession=%d", sm->b ? 1 : 0);
            if (!sm->b) airplay2Mirroring_ = false;
        }

        BPlistWriter w;
        std::vector<int> streamRefs;
        const BPlistValue* streams = root.Get("streams");
        bool hasStreams = false;
        if (streams && streams->type == BPlistValue::Array) {
            hasStreams = !streams->array.empty();
            for (auto& sv : streams->array) {
                if (sv.type != BPlistValue::Dict) continue;
                const BPlistValue* tv = sv.Get("type");
                uint64_t stype = (tv && tv->type == BPlistValue::Int) ? tv->i : 0;
                if (stype == 110) {
                    const BPlistValue* cidv = sv.Get("streamConnectionID");
                    uint64_t connId = (cidv && cidv->type == BPlistValue::Int) ? cidv->i : 0;
                    LOG_INFO("SETUP: mirroring stream type=110 streamConnectionID=%llu",
                             (unsigned long long)connId);
                    StartMirrorListener(connId, aesKey_);
                    int dp = w.AddInt(mirrorDataPort_);
                    int tp = w.AddInt(110);
                    int d = w.AddDict({{"dataPort", dp}, {"type", tp}});
                    streamRefs.push_back(d);
                } else if (stype == 96) {
                    uint16_t dp = AllocateUdpPort();
                    uint16_t cp = AllocateUdpPort();
                    LOG_INFO("SETUP: audio stream type=96 -> dataPort=%u controlPort=%u", dp, cp);
                    int dpo = w.AddInt(dp), cpo = w.AddInt(cp), tpo = w.AddInt(96);
                    int d = w.AddDict({{"dataPort", dpo}, {"controlPort", cpo}, {"type", tpo}});
                    streamRefs.push_back(d);
                } else {
                    LOG_WARN("SETUP: unsupported stream type=%llu", (unsigned long long)stype);
                    int dpo = w.AddInt(0), tpo = w.AddInt(stype);
                    int d = w.AddDict({{"dataPort", dpo}, {"type", tpo}});
                    streamRefs.push_back(d);
                }
            }
        } else {
            LOG_INFO("SETUP: plist has no streams array (session setup)");
        }

        // Always announce our timing/event ports so the client can proceed to
        // the stream SETUP step (matches UxPlay's timingPort/eventPort reply).
        if (timingPort_ == 0) {
            timingPort_ = AllocateUdpPort();
            if (!auxUdpSocks_.empty()) {
                timingSock_ = auxUdpSocks_.back();
                auxUdpSocks_.pop_back();
            }
        }
        std::vector<std::pair<std::string, int>> rootKv;
        rootKv.push_back({"timingPort", w.AddInt(timingPort_)});
        rootKv.push_back({"eventPort", w.AddInt(0)});
        if (hasStreams) {
            rootKv.push_back({"streams", w.AddArray(streamRefs)});
        }
        int rootRef = w.AddDict(rootKv);
        if (rootRef < 0) {
            LOG_ERROR("SETUP: plist writer object limit exceeded");
            return BuildRTSPResponse(200, cseq, "CAFEBABE");
        }
        auto bytes = w.Build(rootRef);
        std::string respBody(bytes.begin(), bytes.end());
        uint16_t clientTimingPort = 0;
        const BPlistValue* tpVal = root.Get("timingPort");
        if (tpVal && tpVal->type == BPlistValue::Int) clientTimingPort = (uint16_t)tpVal->i;
        StartNtpProbe(peerIP_, clientTimingPort);

        std::map<std::string, std::string> extra;
        extra["Content-Type"] = "application/x-apple-binary-plist";
        extra["Audio-Jack-Status"] = "connected; type=digital";
        LOG_INFO("SETUP: sending binary plist response (%zu bytes, keys=%d, streams=%zu)",
                 respBody.size(), hasKeys ? 1 : 0, streamRefs.size());
        return BuildRTSPResponse(200, cseq, "", extra, respBody);
    }

    // Legacy non-plist SETUP (AirPlay 1 style)
    if (body.size() >= 88) {
        LOG_INFO("SETUP: Raw binary body, extracting keys directly");
        if (fairplay_.IsComplete()) {
            uint8_t decryptedKey[16] = {};
            if (fairplay_.DecryptAESKey((const uint8_t*)body.data(), decryptedKey)) {
                memcpy(aesKey_, decryptedKey, 16);
                LOG_INFO("SETUP: AES key decrypted via FairPlay");
            }
        }
        if (body.size() >= 88) memcpy(aesIV_, body.data() + 72, 16);
        videoDecryptor_.Init(aesKey_, aesIV_);
        LOG_INFO("SETUP: Video decryptor initialized");
    } else if (!body.empty()) {
        LOG_WARN("SETUP: Body too small for keys (%zu bytes), using zero keys", body.size());
        memset(aesKey_, 0, 16);
        memset(aesIV_, 0, 16);
        videoDecryptor_.Init(aesKey_, aesIV_);
    }

    std::map<std::string, std::string> extra;
    extra["Audio-Jack-Status"] = "connected; type=digital";
    return BuildRTSPResponse(200, cseq, "CAFEBABE", extra);
}

std::string AirplayServer::HandleAnnounce(const std::map<std::string, std::string>& headers,
                                           const std::string& body) {
    auto it = headers.find("cseq");
    int cseq = (it != headers.end()) ? std::stoi(it->second) : 0;

    LOG_INFO("ANNOUNCE request (%zu bytes body)", body.size());

    // ANNOUNCE contains SDP describing the stream
    // For screen mirroring, the body contains stream configuration
    if (!body.empty()) {
        LOG_DEBUG("ANNOUNCE body: %.200s", body.c_str());
    }

    return BuildRTSPResponse(200, cseq);
}

std::string AirplayServer::HandleRecord(const std::map<std::string, std::string>& headers,
                                         int cseq, const std::string& session) {
    LOG_INFO("RECORD - preparing to start stream");
    (void)session;

    std::map<std::string, std::string> extra;
    extra["Audio-Latency"] = "11025";
    extra["Audio-Jack-Status"] = "connected; type=analog";

    return BuildRTSPResponse(200, cseq, "", extra);
}

std::string AirplayServer::HandleSetParameter(const std::map<std::string, std::string>& headers,
                                               const std::string& body, int cseq,
                                               const std::string& session) {
    // Handle volume, progress, metadata changes
    if (body.find("volume") != std::string::npos) {
        LOG_DEBUG("Volume change: %s", body.c_str());
    }

    return BuildRTSPResponse(200, cseq, session);
}

std::string AirplayServer::HandleGetParameter(const std::map<std::string, std::string>& headers,
                                               const std::string& body, int cseq, const std::string& session) {
    LOG_INFO("GET_PARAMETER body (%zu bytes): %.200s", body.size(), body.c_str());
    std::string respBody;
    std::istringstream ss(body);
    std::string line;
    while (std::getline(ss, line)) {
        line = Trim(line);
        if (line.empty()) continue;
        if (line == "volume") respBody += "volume: 0\r\n";
        else LOG_INFO("GET_PARAMETER: unhandled param '%s'", line.c_str());
    }
    if (respBody.empty()) respBody = "volume: 0\r\n";
    (void)session;
    std::map<std::string, std::string> extra;
    extra["Content-Type"] = "text/parameters";
    return BuildRTSPResponse(200, cseq, "", extra, respBody);
}

std::string AirplayServer::HandleFlush(const std::map<std::string, std::string>& headers,
                                        int cseq, const std::string& session) {
    LOG_INFO("FLUSH");
    decoder_.Flush();
    return BuildRTSPResponse(200, cseq, session);
}

std::string AirplayServer::HandleTeardown(const std::map<std::string, std::string>& headers,
                                           const std::string& body, int cseq,
                                           const std::string& session) {
    (void)headers;
    LOG_INFO("TEARDOWN (%zu bytes body)", body.size());

    // AirPlay 2 streams carry a binary plist naming the torn-down stream
    // types. A type 96-only teardown leaves an active mirror stream alone;
    // a type 110 (mirroring) teardown or an empty/legacy body ends video.
    bool stopMirror = body.empty();
    if (!body.empty()) {
        BPlistValue root;
        if (ParseBinaryPlist((const uint8_t*)body.data(), body.size(), root) &&
            root.type == BPlistValue::Dict) {
            const BPlistValue* streams = root.Get("streams");
            if (streams && streams->type == BPlistValue::Array) {
                bool hasAny = false, hasMirror = false;
                for (auto& sv : streams->array) {
                    if (sv.type != BPlistValue::Dict) continue;
                    const BPlistValue* tv = sv.Get("type");
                    if (tv && tv->type == BPlistValue::Int) {
                        hasAny = true;
                        if (tv->i == 110) hasMirror = true;
                    }
                }
                stopMirror = hasMirror || !hasAny;
            } else {
                stopMirror = true;
            }
        } else {
            stopMirror = true;
        }
    }

    if (stopMirror) {
        LOG_INFO("TEARDOWN: ending screen mirroring stream");
        StopMirrorListener();
    } else {
        LOG_INFO("TEARDOWN: non-mirroring stream only, video stays active");
    }
    streamStarted_ = false;
    return BuildRTSPResponse(200, cseq, session);
}

void AirplayServer::ProcessVideoStream(SOCKET sock) {
    LOG_INFO("Processing video stream (blocking mode)...");
    renderer_.BeginVideoStream();

    uint8_t headerBuf[128];
    int frameCount = 0;
    int spsPpsSent = 0;
    int framesDecoded = 0;

    // Accumulation buffer for H.264 data across frames
    std::vector<uint8_t> h264Accum;

    // Blocking mode: use recv() directly with SO_RCVTIMEO timeout
    while (running_ && streamStarted_) {
        // Read 2-byte length prefix (big-endian) - blocking call
        int n = RecvExact(sock, headerBuf, 2);
        if (n <= 0) {
            if (n == 0) {
                LOG_INFO("Video: Client closed connection");
            } else {
                int err = WSAGetLastError();
                if (err == WSAETIMEDOUT) {
                    LOG_INFO("Video: Receive timeout - no more frames");
                } else {
                    LOG_WARN("Video: Recv error %d", err);
                }
            }
            break;
        }

        uint16_t payloadLen = (headerBuf[0] << 8) | headerBuf[1];
        if (payloadLen == 0 || payloadLen > 4 * 1024 * 1024) {
            LOG_WARN("Video: Invalid payload length: %d", payloadLen);
            break;
        }

        // Read payload data - blocking
        std::vector<uint8_t> payloadData(payloadLen);
        n = RecvExact(sock, payloadData.data(), payloadLen);
        if (n <= 0) {
            LOG_INFO("Video: Connection closed during payload");
            break;
        }

        frameCount++;

        // Accumulate all data - we'll process the full stream
        h264Accum.insert(h264Accum.end(), payloadData.begin(), payloadData.end());

        if (frameCount % 10 == 0) {
            LOG_INFO("Video: Received %d chunks (%zu bytes accumulated)", frameCount, h264Accum.size());
        }
    }

    // After all data is received, decode the complete H.264 stream
    if (!h264Accum.empty()) {
        LOG_INFO("Video: Decoding %zu bytes of accumulated H.264 data", h264Accum.size());

        // Write H.264 data to temp file and use IMFSourceReader to decode
        // IMFSourceReader handles NAL parsing, SPS detection, and format negotiation automatically
        wchar_t tempH264[MAX_PATH] = {};
        wchar_t tempMP4[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tempH264);
        wcscat_s(tempH264, L"winairplay_temp.264");
        wcscpy_s(tempMP4, tempH264);
        // Replace .264 with .mp4
        size_t len = wcslen(tempMP4);
        tempMP4[len-4] = '.'; tempMP4[len-3] = 'm'; tempMP4[len-2] = 'p'; tempMP4[len-1] = '4';

        HANDLE hFile = CreateFileW(tempH264, GENERIC_WRITE, 0, nullptr,
                                   CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hFile != INVALID_HANDLE_VALUE) {
            DWORD written = 0;
            WriteFile(hFile, h264Accum.data(), (DWORD)h264Accum.size(), &written, nullptr);
            CloseHandle(hFile);
            LOG_INFO("Video: Wrote %lu bytes to temp H.264 file", (unsigned long)written);

            // Convert to MP4 using FFmpeg
            char cmd[1024];
            char h264Path[MAX_PATH], mp4Path[MAX_PATH];
            WideCharToMultiByte(CP_ACP, 0, tempH264, -1, h264Path, MAX_PATH, nullptr, nullptr);
            WideCharToMultiByte(CP_ACP, 0, tempMP4, -1, mp4Path, MAX_PATH, nullptr, nullptr);
            snprintf(cmd, sizeof(cmd), "ffmpeg -y -i \"%s\" -c copy -movflags +faststart \"%s\" 2>nul", h264Path, mp4Path);
            int ret = system(cmd);
            if (ret == 0) {
                LOG_INFO("Video: Converted to MP4 with FFmpeg");

                // Use IMFSourceReader to decode the MP4
                IMFSourceReader* reader = nullptr;
                HRESULT hr = MFCreateSourceReaderFromURL(tempMP4, nullptr, &reader);
                if (SUCCEEDED(hr)) {
                    reader->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);

                    IMFMediaType* nv12Type = nullptr;
                    MFCreateMediaType(&nv12Type);
                    nv12Type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
                    nv12Type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
                    reader->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, nv12Type);
                    nv12Type->Release();

                    IMFMediaType* outType = nullptr;
                    reader->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &outType);
                    UINT32 outW = 0, outH = 0;
                    if (outType) {
                        MFGetAttributeSize(outType, MF_MT_FRAME_SIZE, &outW, &outH);
                        outType->Release();
                    }
                    LOG_INFO("Video: Decode output: %ux%u", outW, outH);

                    for (int i = 0; i < 200; i++) {
                        DWORD streamFlags = 0;
                        LONGLONG ts = 0;
                        IMFSample* sample = nullptr;
                        hr = reader->ReadSample((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM,
                                                0, nullptr, &streamFlags, &ts, &sample);
                        if (FAILED(hr) || (streamFlags & MF_SOURCE_READERF_ENDOFSTREAM)) break;
                        if (sample) {
                            framesDecoded++;
                            IMFMediaBuffer* buf = nullptr;
                            sample->GetBufferByIndex(0, &buf);
                            if (buf) {
                                BYTE* pData = nullptr;
                                DWORD maxLen = 0, curLen = 0;
                                buf->Lock(&pData, &maxLen, &curLen);
                                if (framesDecoded <= 5) {
                                    LOG_INFO("Video: Frame %d: %u bytes, %ux%u",
                                             framesDecoded, curLen, outW, outH);
                                }
                                if (outW > 0 && outH > 0) {
                                    renderer_.PresentFrame(pData, outW, outH);
                                }
                                buf->Unlock();
                                buf->Release();
                            }
                            sample->Release();
                        }
                    }
                    reader->Release();
                } else {
                    LOG_WARN("Video: SourceReader failed: 0x%08X", hr);
                }
            } else {
                LOG_WARN("Video: FFmpeg conversion failed (ret=%d)", ret);
            }
            DeleteFileW(tempH264);
            DeleteFileW(tempMP4);
        }
    }

    LOG_INFO("Video stream complete: %d chunks, %zu bytes, %d frames decoded",
             frameCount, h264Accum.size(), framesDecoded);
    renderer_.EndVideoStream();
}

// Generate /info (and /server-info) response as a binary plist.
// The response includes 64-bit AirPlay 2 features, pk, txtAirPlay and the
// pairing-related fields macOS uses to choose the HomeKit pairing flow.
std::string AirplayServer::GenerateServerInfoPlist() {
    // Match the field set/types of UxPlay's proven GET /info response
    BPlistWriter w;
    std::vector<uint8_t> pk = hapPairing_.GetPublicKeyBytes();

    int rDeviceId = w.AddString(kAirPlayAccessoryMac);
    int rMacAddr = w.AddString(kAirPlayAccessoryMac);
    int rPk = w.AddData(pk);
    int rFeatures = w.AddInt(kAirPlayFeatures);
    int rName = w.AddString("WinAirplay");
    int rPi = w.AddString(kAirPlayPi);
    int rVv = w.AddInt(2);
    int rStatusFlags = w.AddInt(68);
    int rKeepLow = w.AddBool(true);
    int rSrcVer = w.AddString(kAirPlaySourceVersion);
    int rKeepStats = w.AddBool(true);
    int rModel = w.AddString(kAirPlayModel);
    int rInitialVolume = w.AddReal(0.0);

    std::vector<int> latRefs;
    for (int t : {100, 101}) {
        int lt = w.AddInt(t);
        int inLat = w.AddInt(0);
        int atype = w.AddString("default");
        int outLat = w.AddBool(false);
        int d = w.AddDict({{"type", lt}, {"inputLatencyMicros", inLat},
                           {"audioType", atype}, {"outputLatencyMicros", outLat}});
        latRefs.push_back(d);
    }
    int rAudioLatencies = w.AddArray(latRefs);

    std::vector<int> fmtRefs;
    for (int t : {100, 101}) {
        int outFmt = w.AddInt(0x3fffffc);
        int tt = w.AddInt(t);
        int inFmt = w.AddInt(0x3fffffc);
        int d = w.AddDict({{"audioOutputFormats", outFmt}, {"type", tt}, {"audioInputFormats", inFmt}});
        fmtRefs.push_back(d);
    }
    int rAudioFormats = w.AddArray(fmtRefs);

    int dispW = 1920, dispH = 1080, dispWPx = 1920, dispHPx = 1080;
    int dispWPhys = 0, dispHPhys = 0;
    {
        std::lock_guard<std::mutex> dlock(displayMutex_);
        dispW = displayW_;
        dispH = displayH_;
        dispWPx = displayPixelW_;
        dispHPx = displayPixelH_;
        dispWPhys = displayPhysicalW_;
        dispHPhys = displayPhysicalH_;
    }
    int rDispUuid = w.AddString("e0ff8a27-6738-3d56-8a16-cc53aacee925");
    int rDispWPhys = w.AddInt(dispWPhys);
    int rDispHPhys = w.AddInt(dispHPhys);
    int rDispW = w.AddInt(dispW);
    int rDispH = w.AddInt(dispH);
    int rDispWPx = w.AddInt(dispWPx);
    int rDispHPx = w.AddInt(dispHPx);
    int rDispRot = w.AddBool(false);
    int rDispRefresh = w.AddReal(1.0 / 60.0);
    int rDispMaxFps = w.AddInt(60);
    int rDispOverscan = w.AddBool(false);
    int rDispFeatures = w.AddInt(14);
    int rDisplay = w.AddDict({
        {"uuid", rDispUuid}, {"widthPhysical", rDispWPhys}, {"heightPhysical", rDispHPhys},
        {"width", rDispW}, {"height", rDispH}, {"widthPixels", rDispWPx},
        {"heightPixels", rDispHPx}, {"rotation", rDispRot}, {"refreshRate", rDispRefresh},
        {"maxFPS", rDispMaxFps}, {"overscanned", rDispOverscan}, {"features", rDispFeatures},
    });
    int rDisplays = w.AddArray({rDisplay});

    int dict = w.AddDict({
        {"deviceID", rDeviceId},
        {"macAddress", rMacAddr},
        {"pk", rPk},
        {"features", rFeatures},
        {"name", rName},
        {"pi", rPi},
        {"vv", rVv},
        {"statusFlags", rStatusFlags},
        {"keepAliveLowPower", rKeepLow},
        {"sourceVersion", rSrcVer},
        {"keepAliveSendStatsAsBody", rKeepStats},
        {"model", rModel},
        {"initialVolume", rInitialVolume},
        {"audioLatencies", rAudioLatencies},
        {"audioFormats", rAudioFormats},
        {"displays", rDisplays},
    });
    if (dict < 0) {
        LOG_ERROR("GenerateServerInfoPlist: too many plist objects");
        return "";
    }
    auto bytes = w.Build(dict);
    return std::string(bytes.begin(), bytes.end());
}
