// airplay_server.h - AirPlay RTSP server and protocol handler
#pragma once
#include <windows.h>
#include <winsock2.h>
#include <string>
#include <vector>
#include <map>
#include <functional>
#include <thread>
#include <atomic>
#include <mutex>
#include <memory>

#include "fairplay.h"
#include "crypto.h"
#include "h264_decoder.h"
#include "d3d_renderer.h"
#include "audio_output.h"

// Callbacks for video/audio data
using VideoFrameCallback = std::function<void(const uint8_t*, size_t, int, int, int64_t)>;
using AudioDataCallback = std::function<void(const uint8_t*, size_t, int64_t)>;

class AirplayServer {
public:
    AirplayServer() = default;
    ~AirplayServer() { Stop(); }

    // Start listening on the given port, optionally bound to a specific IP
    // Also starts RAOP service on port+1
    bool Start(uint16_t port = 7000, const std::string& bindIP = "");
    void Stop();

    // Set callbacks
    void SetVideoCallback(VideoFrameCallback cb) { videoCallback_ = cb; }
    void SetAudioCallback(AudioDataCallback cb) { audioCallback_ = cb; }

    // Access components
    H264Decoder* GetDecoder() { return &decoder_; }
    D3DRenderer* GetRenderer() { return &renderer_; }
    AudioOutput* GetAudioOutput() { return &audio_; }

    bool IsRunning() const { return running_; }
    uint16_t GetPort() const { return port_; }
    uint16_t GetRaopPort() const { return port_ + 1; }

private:
    void AcceptLoop();
    void RaopAcceptLoop();
    void HandleClient(SOCKET clientSock, bool isRaop = false);

    // RTSP handling
    std::string HandleRTSPRequest(const std::string& request, SOCKET sock);
    std::string HandleOptions(const std::map<std::string, std::string>& headers);
    std::string HandleAnnounce(const std::map<std::string, std::string>& headers,
                               const std::string& body);
    std::string HandleSetup(const std::map<std::string, std::string>& headers,
                            const std::string& body);
    std::string HandleRecord(const std::map<std::string, std::string>& headers,
                             int cseq, const std::string& session);
    std::string HandleSetParameter(const std::map<std::string, std::string>& headers,
                                   const std::string& body, int cseq, const std::string& session);
    std::string HandleGetParameter(const std::map<std::string, std::string>& headers,
                                   int cseq, const std::string& session);
    std::string HandleFlush(const std::map<std::string, std::string>& headers,
                            int cseq, const std::string& session);
    std::string HandleTeardown(const std::map<std::string, std::string>& headers,
                               int cseq, const std::string& session);
    std::string HandleFPSetup(const std::string& body, int cseq);
    std::string HandleHAPPairing(const std::string& uri, const std::string& body);

    // Generate /server-info response (binary plist)
    std::string GenerateServerInfoPlist();

    // Video stream processing
    void ProcessVideoStream(SOCKET sock);

    // Parse RTSP request
    struct RTSPRequest {
        std::string method;
        std::string uri;
        std::string version;
        std::map<std::string, std::string> headers;
        std::string body;
        int cseq = 0;
    };
    RTSPRequest ParseRTSPRequest(const std::string& raw);

    // Build RTSP response
    std::string BuildRTSPResponse(int statusCode, int cseq,
                                   const std::string& session = "",
                                   const std::map<std::string, std::string>& extraHeaders = {},
                                   const std::string& body = "");

    // State
    uint16_t port_ = 7000;
    SOCKET listenSock_ = INVALID_SOCKET;
    SOCKET raopListenSock_ = INVALID_SOCKET;
    std::atomic<bool> running_{false};
    std::thread acceptThread_;
    std::thread raopAcceptThread_;
    std::thread videoThread_;
    std::mutex clientMutex_;

    // Per-session state
    FairPlayContext fairplay_;
    AESCTR_Manual videoDecryptor_;
    uint8_t aesKey_[16] = {};
    uint8_t aesIV_[16] = {};
    bool streamStarted_ = false;

    // Components
    H264Decoder decoder_;
    D3DRenderer renderer_;
    AudioOutput audio_;

    // Callbacks
    VideoFrameCallback videoCallback_;
    AudioDataCallback audioCallback_;
};
