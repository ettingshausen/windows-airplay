// airplay_server.cpp - AirPlay RTSP server implementation
#include "airplay_server.h"
#include "utils.h"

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
    std::string remaining;
    while (std::getline(stream, line)) {
        remaining += line + "\n";
    }
    req.body = remaining;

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

bool AirplayServer::Start(uint16_t port) {
    port_ = port;

    WSADATA wsaData;
    if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) return false;

    listenSock_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listenSock_ == INVALID_SOCKET) return false;

    SetReuseAddr(listenSock_);

    struct sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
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
    return true;
}

void AirplayServer::Stop() {
    running_ = false;
    if (listenSock_ != INVALID_SOCKET) {
        closesocket(listenSock_);
        listenSock_ = INVALID_SOCKET;
    }
    if (acceptThread_.joinable()) acceptThread_.join();
    if (videoThread_.joinable()) videoThread_.join();
    WSACleanup();
}

void AirplayServer::AcceptLoop() {
    while (running_) {
        struct timeval timeout = {1, 0};
        fd_set readfds;
        FD_ZERO(&readfds);
        FD_SET(listenSock_, &readfds);

        int ret = select(0, &readfds, nullptr, nullptr, &timeout);
        if (ret <= 0) continue;

        struct sockaddr_in clientAddr;
        int addrLen = sizeof(clientAddr);
        SOCKET clientSock = accept(listenSock_, (struct sockaddr*)&clientAddr, &addrLen);

        if (clientSock != INVALID_SOCKET) {
            char ip[INET_ADDRSTRLEN];
            inet_ntop(AF_INET, &clientAddr.sin_addr, ip, sizeof(ip));
            LOG_INFO("Incoming connection from %s:%d", ip, ntohs(clientAddr.sin_port));

            // Handle client in this thread (single client for now)
            HandleClient(clientSock);
        }
    }
}

void AirplayServer::HandleClient(SOCKET clientSock) {
    std::string session = "CAFEBABE";
    std::string buffer;

    // Set receive timeout (longer for initial handshake)
    struct timeval tv = {30, 0};
    setsockopt(clientSock, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof(tv));

    while (running_) {
        // Read data
        char buf[8192];
        int bytesRead = recv(clientSock, buf, sizeof(buf), 0);
        if (bytesRead <= 0) {
            if (bytesRead == 0) {
                LOG_INFO("Client disconnected");
            }
            break;
        }

        buffer.append(buf, bytesRead);

        // Check if we have a complete RTSP request
        size_t headerEnd = buffer.find("\r\n\r\n");
        if (headerEnd == std::string::npos) continue;

        // Extract the request
        std::string rawRequest = buffer.substr(0, headerEnd + 4);

        // Check for Content-Length
        std::string lowerReq = rawRequest;
        std::transform(lowerReq.begin(), lowerReq.end(), lowerReq.begin(), ::tolower);
        size_t clPos = lowerReq.find("content-length:");
        int contentLength = 0;
        if (clPos != std::string::npos) {
            size_t valStart = clPos + 15;
            size_t valEnd = lowerReq.find("\r\n", valStart);
            contentLength = std::stoi(Trim(lowerReq.substr(valStart, valEnd - valStart)));
        }

        size_t totalNeeded = headerEnd + 4 + contentLength;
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
            send(clientSock, response.c_str(), (int)response.size(), 0);
        }

        // After SETUP + RECORD, the video stream starts on the same connection
        if (req.method == "RECORD" || streamStarted_) {
            // Video data starts flowing after RECORD
            // Read video frames from the connection
            ProcessVideoStream(clientSock);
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

std::string AirplayServer::HandleSetup(const std::map<std::string, std::string>& headers,
                                        const std::string& body) {
    auto it = headers.find("cseq");
    int cseq = (it != headers.end()) ? std::stoi(it->second) : 0;

    LOG_INFO("SETUP request");

    // Parse body for AES keys (binary plist)
    if (body.size() > 0) {
        // Look for 'ekey' and 'eiv' in the binary plist body
        // The body is a binary plist containing:
        // - ekey: AES key (RSA encrypted)
        // - eiv: AES initialization vector

        // Simplified: scan for known patterns
        // In a real implementation, we'd parse the binary plist properly
        if (body.size() >= 32) {
            // Try to extract AES key and IV from the binary data
            // For the MVP, we use the keys from the RTSP body
            memcpy(aesKey_, body.data(), std::min((size_t)16, body.size()));
            if (body.size() >= 32) {
                memcpy(aesIV_, body.data() + 16, 16);
            }

            LOG_INFO("SETUP: Extracted AES key and IV");

            // Initialize video decryptor
            videoDecryptor_.Init(aesKey_, aesIV_);
        }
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
    LOG_INFO("RECORD - stream starting");
    streamStarted_ = true;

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
    LOG_INFO("Processing video stream...");

    uint8_t headerBuf[2];
    int frameCount = 0;

    while (running_ && streamStarted_) {
        // Read 2-byte length prefix (big-endian)
        int n = RecvExact(sock, headerBuf, 2);
        if (n <= 0) break;

        uint16_t frameLen = (headerBuf[0] << 8) | headerBuf[1];
        if (frameLen == 0 || frameLen > 1024 * 1024) {
            LOG_WARN("Invalid frame length: %d", frameLen);
            break;
        }

        // Read frame data
        std::vector<uint8_t> frameData(frameLen);
        n = RecvExact(sock, frameData.data(), frameLen);
        if (n <= 0) break;

        frameCount++;
        if (frameCount % 100 == 0) {
            LOG_DEBUG("Video frames received: %d", frameCount);
        }

        // Decrypt if needed
        if (videoDecryptor_.IsInitialized()) {
            videoDecryptor_.Decrypt(frameData.data(), frameData.size());
        }

        // Parse as H.264 NAL unit
        // The frame might contain:
        // 1. SPS/PPS (NAL type 7/8)
        // 2. IDR frame (NAL type 5)
        // 3. Non-IDR frame (NAL type 1)

        // Feed to decoder
        decoder_.FeedData(frameData.data(), frameData.size(), frameCount);

        // Get decoded frame and render
        auto* decoded = decoder_.GetFrame();
        if (decoded && decoded->data) {
            if (videoCallback_) {
                videoCallback_(decoded->data, decoded->width * decoded->height * 3 / 2,
                              decoded->width, decoded->height, decoded->timestamp);
            }

            // Render to screen
            renderer_.PresentFrame(decoded->data, decoded->width, decoded->height);

            delete decoded;
        }
    }

    LOG_INFO("Video stream ended after %d frames", frameCount);
}
