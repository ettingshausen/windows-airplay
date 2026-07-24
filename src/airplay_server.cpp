// airplay_server.cpp - AirPlay RTSP server implementation
#include "airplay_server.h"
#include "utils.h"

#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>

#include <sstream>
#include <algorithm>
#include <cctype>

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

bool AirplayServer::Start(uint16_t port, const std::string& bindIP) {
    port_ = port;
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
    return true;
}

void AirplayServer::Stop() {
    running_ = false;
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

        if (clientSock != INVALID_SOCKET) {
            char ip[INET_ADDRSTRLEN];
            inet_ntop(AF_INET, &clientAddr.sin_addr, ip, sizeof(ip));
            LOG_INFO(">>> INCOMING CONNECTION from %s:%d <<<", ip, ntohs(clientAddr.sin_port));

            // Handle client in this thread (single client for now)
            HandleClient(clientSock, false);
            LOG_INFO(">>> Connection from %s:%d closed <<<", ip, ntohs(clientAddr.sin_port));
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

        if (clientSock != INVALID_SOCKET) {
            char ip[INET_ADDRSTRLEN];
            inet_ntop(AF_INET, &clientAddr.sin_addr, ip, sizeof(ip));
            LOG_INFO(">>> INCOMING RAOP CONNECTION from %s:%d <<<", ip, ntohs(clientAddr.sin_port));

            // Handle RAOP client
            HandleClient(clientSock, true);
            LOG_INFO(">>> RAOP Connection from %s:%d closed <<<", ip, ntohs(clientAddr.sin_port));
        }
    }
    LOG_INFO("RAOP AcceptLoop stopped");
}

void AirplayServer::HandleClient(SOCKET clientSock, bool isRaop) {
    std::string session = "CAFEBABE";
    std::string buffer;
    const char* serviceType = isRaop ? "RAOP" : "AirPlay";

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

        // Log raw data received (first 100 bytes for debugging)
        if (bytesRead > 0) {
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
        }
        buffer.append(buf, bytesRead);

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

        // Check for fp-setup (binary data in POST body)
        if (req.method == "POST" && req.uri == "/fp-setup") {
            std::string response = HandleFPSetup(req.body, req.cseq);
            if (!response.empty()) {
                send(clientSock, response.c_str(), (int)response.size(), 0);
            }
            continue;
        }

        // Check for HAP pairing endpoints (macOS uses these before RTSP)
        if (req.method == "POST" && (req.uri == "/pair-setup" || req.uri == "/pair-verify" || req.uri == "/pair-add" || req.uri == "/pair-remove")) {
            std::string response = HandleHAPPairing(req.uri, req.body);
            send(clientSock, response.c_str(), (int)response.size(), 0);
            LOG_INFO("HAP: Sent %s response", req.uri.c_str());
            continue;
        }

        // Handle GET /info (macOS queries device info)
        if (req.method == "GET" && req.uri == "/info") {
            std::string plist = GenerateServerInfoPlist();
            std::map<std::string, std::string> extra;
            extra["Content-Type"] = "application/octet-stream";
            std::string resp = BuildRTSPResponse(200, req.cseq, session, extra, plist);
            send(clientSock, resp.c_str(), (int)resp.size(), 0);
            LOG_INFO("RTSP: Sent /info response");
            continue;
        }

        // Handle GET /server-info (macOS queries capabilities first)
        if (req.method == "GET" && req.uri == "/server-info") {
            std::string plist = GenerateServerInfoPlist();
            std::map<std::string, std::string> extra;
            extra["Content-Type"] = "application/octet-stream";
            std::string resp = BuildRTSPResponse(200, req.cseq, session, extra, plist);
            send(clientSock, resp.c_str(), (int)resp.size(), 0);
            LOG_INFO("RTSP: Sent /server-info response");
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
            response = HandleGetParameter(req.headers, req.cseq, session);
        } else if (req.method == "FLUSH") {
            response = HandleFlush(req.headers, req.cseq, session);
        } else if (req.method == "TEARDOWN") {
            response = HandleTeardown(req.headers, req.cseq, session);
        } else if (req.method == "POST" && req.uri == "/feedback") {
            // Keep-alive
            response = BuildRTSPResponse(200, req.cseq, session);
        } else {
            LOG_WARN("Unknown RTSP method: %s %s", req.method.c_str(), req.uri.c_str());
            response = BuildRTSPResponse(200, req.cseq, session);
        }

        // Fix CSeq in response
        if (!response.empty()) {
            int sent = send(clientSock, response.c_str(), (int)response.size(), 0);
            if (sent < 0) {
                LOG_ERROR("Send failed: %d", WSAGetLastError());
                break;
            }
            LOG_INFO("RTSP: Sent %d bytes response to client", sent);
        }

        // After RECORD, switch to blocking mode for video stream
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

    closesocket(clientSock);
    streamStarted_ = false;
    LOG_INFO("Client session ended");
}

std::string AirplayServer::HandleOptions(const std::map<std::string, std::string>& headers) {
    std::map<std::string, std::string> extra;
    extra["Public"] = "OPTIONS, ANNOUNCE, SETUP, RECORD, PAUSE, FLUSH, TEARDOWN, "
                      "SET_PARAMETER, GET_PARAMETER, POST, GET";
    extra["Apple-Jack-Status"] = "connected; type=digital";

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

    std::ostringstream resp;
    resp << "RTSP/1.0 200 OK\r\n";
    resp << "CSeq: " << cseq << "\r\n";
    resp << "Date: Thu, 24 Jul 2026 00:00:00 GMT\r\n";
    resp << "Content-Type: application/octet-stream\r\n";
    resp << "Content-Length: " << responseData.size() << "\r\n";
    resp << "\r\n";

    std::string header = resp.str();
    std::string fullResponse = header;
    fullResponse.append((const char*)responseData.data(), responseData.size());

    return fullResponse;
}

std::string AirplayServer::HandleHAPPairing(const std::string& uri, const std::string& body) {
    LOG_INFO("HAP Pairing: %s request (%zu bytes body)", uri.c_str(), body.size());

    // HAP pairing uses TLV8 encoding (Type-Length-Value, 8-bit types)
    // For now, return a minimal valid TLV8 response that allows pairing to proceed
    // In a full implementation, this would handle proper SRP/X25519/Ed25519 exchanges

    std::vector<uint8_t> tlvResponse;

    if (uri == "/pair-setup") {
        // Return M2 response with public key and salt
        // TLV8 format: [Type][Length][Value...]
        // Type 0x02 = PublicKey, Type 0x03 = Salt

        // Generate random bytes for public key (32 bytes)
        std::vector<uint8_t> publicKey(32);
        for (int i = 0; i < 32; i++) {
            publicKey[i] = (uint8_t)(rand() % 256);
        }

        // Generate random bytes for salt (16 bytes)
        std::vector<uint8_t> salt(16);
        for (int i = 0; i < 16; i++) {
            salt[i] = (uint8_t)(rand() % 256);
        }

        // Add public key (Type 0x02)
        tlvResponse.push_back(0x02); // PublicKey type
        tlvResponse.push_back(0x20); // Length (32)
        tlvResponse.insert(tlvResponse.end(), publicKey.begin(), publicKey.end());

        // Add salt (Type 0x03)
        tlvResponse.push_back(0x03); // Salt type
        tlvResponse.push_back(0x10); // Length (16)
        tlvResponse.insert(tlvResponse.end(), salt.begin(), salt.end());

        LOG_INFO("HAP: Returning M2 response with random keys");
    } else if (uri == "/pair-verify") {
        // Return M4 response
        // For now, just return success (no error)
        tlvResponse.push_back(0x06); // Error type
        tlvResponse.push_back(0x01); // Length
        tlvResponse.push_back(0x00); // No error

        LOG_INFO("HAP: Returning M4 success response");
    } else {
        // Default response for other endpoints
        tlvResponse.push_back(0x06); // Error type
        tlvResponse.push_back(0x01); // Length
        tlvResponse.push_back(0x00); // No error
    }

    std::map<std::string, std::string> extra;
    extra["Content-Type"] = "application/octet-stream";

    std::ostringstream resp;
    resp << "RTSP/1.0 200 OK\r\n";
    resp << "CSeq: 1\r\n";
    resp << "Date: Thu, 25 Jul 2026 00:00:00 GMT\r\n";
    resp << "Content-Type: application/octet-stream\r\n";
    resp << "Content-Length: " << tlvResponse.size() << "\r\n";
    resp << "\r\n";

    std::string header = resp.str();
    std::string fullResponse = header;
    fullResponse.append((const char*)tlvResponse.data(), tlvResponse.size());

    return fullResponse;
}

std::string AirplayServer::HandleSetup(const std::map<std::string, std::string>& headers,
                                        const std::string& body) {
    auto it = headers.find("cseq");
    int cseq = (it != headers.end()) ? std::stoi(it->second) : 0;

    LOG_INFO("SETUP request (%zu bytes body)", body.size());

    // Parse body for AES keys
    // macOS sends a binary plist or raw binary containing:
    //   - ekey: 72 bytes of encrypted AES key (FairPlay encrypted)
    //   - eiv: 16 bytes AES initialization vector
    // For screen mirroring, the body may contain these as raw binary data
    if (body.size() >= 88) {
        // Try to find ekey (72 bytes) and eiv (16 bytes) in the body
        // In binary plist, look for the key strings
        size_t ekeyPos = body.find("ekey");
        size_t eivPos = body.find("eiv");

        if (ekeyPos != std::string::npos && eivPos != std::string::npos) {
            LOG_INFO("SETUP: Found ekey at %zu, eiv at %zu", ekeyPos, eivPos);
            // Extract from binary plist (simplified)
            // The actual key data follows the key string in the plist
            // For now, use FairPlay decrypt if available
            if (fairplay_.IsComplete() && body.size() >= ekeyPos + 4 + 72) {
                uint8_t decryptedKey[16] = {};
                if (fairplay_.DecryptAESKey(
                        (const uint8_t*)body.data() + ekeyPos + 4,
                        decryptedKey)) {
                    memcpy(aesKey_, decryptedKey, 16);
                    LOG_INFO("SETUP: AES key decrypted via FairPlay");
                }
            }
            // Extract IV
            if (body.size() >= eivPos + 4 + 16) {
                memcpy(aesIV_, body.data() + eivPos + 4, 16);
                LOG_INFO("SETUP: AES IV extracted");
            }
        } else {
            // Raw binary body - first 72 bytes = ekey, next 16 = eiv
            LOG_INFO("SETUP: Raw binary body, extracting keys directly");
            if (fairplay_.IsComplete()) {
                uint8_t decryptedKey[16] = {};
                if (fairplay_.DecryptAESKey((const uint8_t*)body.data(), decryptedKey)) {
                    memcpy(aesKey_, decryptedKey, 16);
                    LOG_INFO("SETUP: AES key decrypted via FairPlay");
                }
            }
            if (body.size() >= 88) {
                memcpy(aesIV_, body.data() + 72, 16);
            }
        }

        // Initialize video decryptor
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

    std::map<std::string, std::string> extra;
    extra["Audio-Latency"] = "0";
    extra["Audio-Jack-Status"] = "connected; type=digital";

    return BuildRTSPResponse(200, cseq, session, extra);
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
                                               int cseq, const std::string& session) {
    return BuildRTSPResponse(200, cseq, session);
}

std::string AirplayServer::HandleFlush(const std::map<std::string, std::string>& headers,
                                        int cseq, const std::string& session) {
    LOG_INFO("FLUSH");
    decoder_.Flush();
    return BuildRTSPResponse(200, cseq, session);
}

std::string AirplayServer::HandleTeardown(const std::map<std::string, std::string>& headers,
                                           int cseq, const std::string& session) {
    LOG_INFO("TEARDOWN");
    streamStarted_ = false;
    return BuildRTSPResponse(200, cseq, session);
}

void AirplayServer::ProcessVideoStream(SOCKET sock) {
    LOG_INFO("Processing video stream (blocking mode)...");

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
            LOG_INFO("Video: Wrote %zu bytes to temp H.264 file", written);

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
}

// Generate /server-info response as binary plist
// This is what macOS queries first to learn about the receiver's capabilities
std::string AirplayServer::GenerateServerInfoPlist() {
    // Binary plist format for server-info response
    // Based on Apple TV's actual server-info response
    static const uint8_t bplist[] = {
        // Magic: "bplist00"
        0x62, 0x70, 0x6c, 0x69, 0x73, 0x74, 0x30, 0x30,
        // Objects (simplified minimal plist)
        0xd3, // Dict with 14 entries
        0x00, 0x01, 0x00, 0x02, 0x00, 0x03, 0x00, 0x04,
        0x00, 0x05, 0x00, 0x06, 0x00, 0x07, 0x00, 0x08,
        0x00, 0x09, 0x00, 0x0a, 0x00, 0x0b, 0x00, 0x0c,
        0x00, 0x0d, 0x00, 0x0e,
        // String objects (offsets relative to start of object table)
        // Key-value pairs will be encoded as string objects
        0x5c, 0x0f, // model
        0x41, 0x70, 0x70, 0x6c, 0x65, 0x54, 0x56, 0x33, 0x2c, 0x32, // "AppleTV3,2"
        0x5c, 0x19, // sourceVersion
        0x32, 0x32, 0x30, 0x2e, 0x36, 0x38, // "220.68"
        0x5c, 0x23, // deviceID
        0x38, 0x43, 0x3a, 0x45, 0x39, 0x3a, 0x45, 0x45, 0x3a, 0x42,
        0x34, 0x3a, 0x31, 0x35, 0x3a, 0x35, 0x33, // MAC address
        0x5c, 0x34, // features
        0x00, 0x5a, 0x7f, 0xff, 0xf7, // 0x5A7FFFF7 (int64)
        0x5c, 0x39, // name
        0x57, 0x69, 0x6e, 0x41, 0x69, 0x72, 0x70, 0x6c, 0x61, 0x79, // "WinAirplay"
        0x5c, 0x43, // statusFlags
        0x04, // 4
        0x5c, 0x44, // pi (UUID)
        0x32, 0x65, 0x33, 0x38, 0x38, 0x30, 0x30, 0x36,
        0x2d, 0x31, 0x33, 0x62, 0x61, 0x2d, 0x34, 0x30,
        0x34, 0x31, 0x2d, 0x39, 0x61, 0x36, 0x37, 0x2d,
        0x32, 0x35, 0x64, 0x64, 0x34, 0x61, 0x34, 0x33,
        0x64, 0x35, 0x33, 0x36, // "2e388006-13ba-4041-9a67-25dd4a43d536"
        0x5c, 0x65, // vv
        0x02, // 2
    };

    // Use a simpler XML plist approach for compatibility
    // Most AirPlay implementations accept XML plist
    std::string plist;
    plist += "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
    plist += "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" ";
    plist += "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n";
    plist += "<plist version=\"1.0\">\n<dict>\n";

    auto addStr = [&](const char* key, const std::string& val) {
        plist += "  <key>";
        plist += key;
        plist += "</key>\n  <string>";
        plist += val;
        plist += "</string>\n";
    };
    auto addInt = [&](const char* key, int val) {
        plist += "  <key>";
        plist += key;
        plist += "</key>\n  <integer>";
        plist += std::to_string(val);
        plist += "</integer>\n";
    };

    // Get our MAC address (remove colons for some fields)
    std::string mac = "8C:E9:EE:B4:15:53"; // Will be set dynamically

    addStr("model", "AppleTV3,2");
    addStr("sourceVersion", "220.68");
    addStr("deviceID", mac);
    addStr("name", "WinAirplay");
    addStr("pi", "2e388006-13ba-4041-9a67-25dd4a43d536");
    addStr("psi", "2e388006-13ba-4041-9a67-25dd4a43d536");
    addInt("features", 0x5A7FFFF7);
    addInt("statusFlags", 0x4);
    addInt("vv", 2);

    plist += "</dict>\n</plist>\n";
    return plist;
}
