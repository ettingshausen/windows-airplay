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
#include <condition_variable>
#include <memory>

#include "fairplay.h"
#include "crypto.h"
#include "h264_decoder.h"
#include "d3d_renderer.h"
#include "audio_output.h"
#include "hap_pairing.h"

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

    // Log the latest pipeline cadence windows (call from the UI/main thread).
    void LogPerformance();

    // Advertised AirPlay display geometry (used for Retina/HiDPI panel emulation).
    void SetDisplayGeometry(int width, int height, int pixelWidth, int pixelHeight,
                            int physicalWidth, int physicalHeight);
    void SetAudioCallback(AudioDataCallback cb) { audioCallback_ = cb; }

    // Access components
    H264Decoder* GetDecoder() { return &decoder_; }
    D3DRenderer* GetRenderer() { return &renderer_; }
    AudioOutput* GetAudioOutput() { return &audio_; }

    bool IsRunning() const { return running_; }
    uint16_t GetPort() const { return port_; }
    uint16_t GetRaopPort() const { return port_ + 1; }

    // Get the HAP Ed25519 public key hex string (for mDNS)
    std::string GetHAPPublicKeyHex() const {
        return const_cast<HAPPairing&>(hapPairing_).GetPublicKeyHex();
    }

    // Get the current pairing PIN
    std::string GetPairingPIN() const { return pairingPIN_; }
    // Override the pairing PIN (call before Start; empty = generate random PIN)
    void SetPairingPIN(const std::string& pin) { pairingPIN_ = pin; }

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
                                   const std::string& body,
                                   int cseq, const std::string& session);
    std::string HandleFlush(const std::map<std::string, std::string>& headers,
                            int cseq, const std::string& session);
    std::string HandleTeardown(const std::map<std::string, std::string>& headers,
                               const std::string& body, int cseq, const std::string& session);
    std::string HandleFPSetup(const std::string& body, int cseq);
    std::string HandleHAPPairing(const std::string& uri, const std::string& body, int cseq,
                                 const std::string& contentType = "");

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

    // Advertised display geometry (protected by displayMutex_)
    std::mutex displayMutex_;
    int displayW_ = 1920;
    int displayH_ = 1080;
    int displayPixelW_ = 1920;
    int displayPixelH_ = 1080;
    int displayPhysicalW_ = 0;
    int displayPhysicalH_ = 0;

    // State
    uint16_t port_ = 7000;
    std::string bindIP_;
    SOCKET listenSock_ = INVALID_SOCKET;
    SOCKET raopListenSock_ = INVALID_SOCKET;
    std::atomic<bool> running_{false};
    std::thread acceptThread_;
    std::thread raopAcceptThread_;
    std::thread videoThread_;
    std::mutex clientMutex_;

    // AirPlay 2 mirroring (separate TCP data stream, type 110)
    bool airplay2Mirroring_ = false;
    SOCKET mirrorListenSock_ = INVALID_SOCKET;
    SOCKET mirrorClientSock_ = INVALID_SOCKET;
    std::mutex mirrorSocketMutex_;
    std::mutex mirrorLifecycleMutex_;
    std::thread mirrorThread_;
    std::atomic<bool> mirrorRunning_{false};
    std::atomic<bool> mirrorPreserveVideo_{false};
    std::thread presentThread_;
    std::atomic<bool> presentRunning_{false};
    std::mutex presentMutex_;
    std::condition_variable presentCv_;
    bool frameReady_ = false;
    struct PerfWindow {
        bool valid = false;
        int frames = 0;
        double avgMs = 0;
        double maxMs = 0;
        int gaps22 = 0;
        int gaps30 = 0;
        double presentAvgMs = 0;
        double presentMaxMs = 0;
        double ageAvgMs = 0;
        double ageMaxMs = 0;
    };
    std::mutex perfMutex_;
    PerfWindow recvPerf_;
    PerfWindow presentPerf_;
    uint16_t mirrorDataPort_ = 0;
    uint64_t mirrorStreamConnId_ = 0;
    uint8_t mirrorAudioKey_[16] = {};
    SOCKET timingSock_ = INVALID_SOCKET;
    uint16_t timingPort_ = 0;
    std::vector<SOCKET> auxUdpSocks_;
    std::string peerIP_;
    std::thread ntpThread_;
    std::atomic<bool> ntpRunning_{false};
    struct sockaddr_in ntpRemote_;
    void StartMirrorListener(uint64_t connId, const uint8_t aesKey[16]);
    void StopMirrorListener();
    void StopMirrorListenerLocked(bool preserveVideo);
    void MirrorReceiveLoop();
    void StartPresentThread();
    void StopPresentThread();
    void PresentLoop();
    void NotifyDecodedFrame();
    void StartNtpProbe(const std::string& clientIP, uint16_t clientTimingPort);
    void StopNtpProbe();
    void NtpProbeLoop();
    uint16_t AllocateUdpPort();
    void CleanupAuxSockets();

    // Per-session state
    FairPlayContext fairplay_;
    AESCTR_Manual videoDecryptor_;
    uint8_t aesKey_[16] = {};
    uint8_t aesIV_[16] = {};
    bool streamStarted_ = false;

    // HAP Pairing
    HAPPairing hapPairing_;
    bool hapInitialized_ = false;
    std::string pairingPIN_;  // 8-digit PIN for pairing

    // Components
    H264Decoder decoder_;
    D3DRenderer renderer_;
    AudioOutput audio_;

    // Callbacks
    VideoFrameCallback videoCallback_;
    AudioDataCallback audioCallback_;
};
