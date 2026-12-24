// h264_decoder.h - H.264 decoding using Windows Media Foundation
#pragma once
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mftransform.h>
#include <mfobjects.h>
#include <d3d11.h>
#include <stdint.h>
#include <vector>
#include <queue>
#include <mutex>
#include <atomic>
#include <functional>
#include <deque>
#include <condition_variable>

#pragma comment(lib, "mf.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")

struct DecodedFrame {
    uint8_t* data = nullptr;    // YUV420 or D3D11 texture data
    int width = 0;
    int height = 0;
    int stride = 0;
    int64_t timestamp = 0;      // Presentation timestamp in 100ns units
    bool isHardware = false;    // True if data is a D3D11 texture pointer
    bool fullRange = true;      // Source YUV range: true = 0-255, false = 16-235
    bool bt709 = true;          // Source YUV matrix: true = BT.709, false = BT.601
    ID3D11Texture2D* texture = nullptr;  // Non-null for hardware decoded frames
    int textureIndex = 0;

    DecodedFrame() = default;
    ~DecodedFrame() {
        if (texture) texture->Release();
        delete[] data;
    }
    DecodedFrame(const DecodedFrame&) = delete;
    DecodedFrame& operator=(const DecodedFrame&) = delete;
};

struct DecoderPerfSnapshot {
    bool valid = false;
    int frames = 0;
    double avgMs = 0;
    double maxMs = 0;
    int gaps22 = 0;
    int gaps30 = 0;
    uint64_t dropped = 0;
    size_t queued = 0;
};

class H264Decoder {
public:
    enum class DecodeMode { Hardware = 0, Software = 1 };

    H264Decoder() = default;
    ~H264Decoder() { Shutdown(); }

    // Requested decoding mode (default: hardware with automatic software fallback).
    void SetDecodeMode(DecodeMode mode);
    DecodeMode GetRequestedDecodeMode() const {
        return requestedMode_.load() == 0 ? DecodeMode::Hardware : DecodeMode::Software;
    }
    bool IsUsingHardware() const { return activeHardware_.load(); }
    bool IsHardwareFallback() const { return hwFallbackActive_.load(); }

    // Reset per-connection state; hardware retries and pending mode changes apply.
    void PrepareForNewStream();

    // Tear down the decoder when a sender stops mirroring so no stale frames
    // remain queued and the next session starts from a clean state.
    void EndStream();

    // Initialize the H.264 decoder
    // Pass a D3D11 device for hardware decoding (can be nullptr for software)
    bool Initialize(ID3D11Device* d3dDevice = nullptr);

    // Feed H.264 NAL unit data to the decoder
    // Returns false if the decoder needs more data
    bool FeedData(const uint8_t* data, size_t len, int64_t timestamp = 0);

    // Get a decoded frame (returns nullptr if no frame available)
    // Caller takes ownership of the returned DecodedFrame
    DecodedFrame* GetFrame();

    // Return only the newest ready frame, discarding stale queued frames.
    DecodedFrame* GetLatestFrame();

    // Flush the decoder
    void Flush();

    // Resolved decoder output size (target size when scaled, else native stream size)
    int GetOutputWidth() const {
        int t = targetWidth_.load();
        return t > 0 ? t : outWidth_.load();
    }
    int GetOutputHeight() const {
        int t = targetHeight_.load();
        return t > 0 ? t : outHeight_.load();
    }
    uint64_t GetDroppedFrames() const { return droppedFrames_.load(); }
    size_t GetQueuedFrames() {
        std::lock_guard<std::mutex> lock(mutex_);
        return outputQueue_.size();
    }

    // Native stream size reported by the latest SPS (0 until known)
    int GetSourceWidth() const { return outWidth_.load(); }
    int GetSourceHeight() const { return outHeight_.load(); }

    // Request a scaled NV12 output size. (0, 0) restores native stream resolution.
    // Restarts the internal ffmpeg process and replays cached SPS/PPS so an active
    // mirroring session keeps decoding without waiting for a new keyframe header.
    void SetTargetResolution(int width, int height);

    // Called from the decoder reader thread whenever a frame enters the queue.
    void SetFrameReadyCallback(std::function<void()> cb);

    void Shutdown();

    // Latest completed 2s cadence window (consumed by the UI thread for logging).
    DecoderPerfSnapshot TakePerfSnapshot();

    bool IsInitialized() const { return initialized_; }

private:
    bool InitializeSoftwareDecoder();
    bool InitializeHardwareDecoder(ID3D11Device* d3dDevice);
    void ReaderLoop();
    void WriterLoop();
    HRESULT ProcessOutput();

    IMFTransform* decoder_ = nullptr;
    IMFMediaType* outputType_ = nullptr;
    bool initialized_ = false;
    bool hardwareMode_ = false;
    bool sequenceHeaderSet_ = false;
    std::mutex mutex_;
    std::deque<DecodedFrame*> outputQueue_;
    int64_t currentTimestamp_ = 0;

    // FFmpeg subprocess pipeline (live decode to NV12 rawvideo)
    HANDLE ffInWrite_ = nullptr;
    HANDLE ffOutRead_ = nullptr;
    HANDLE ffProcess_ = nullptr;
    std::thread readerThread_;
    std::thread writerThread_;
    std::atomic<bool> ffRunning_{false};
    std::mutex writeMutex_;
    std::mutex feedMutex_;
    std::condition_variable feedCv_;
    std::deque<std::vector<uint8_t>> feedQueue_;
    bool feedActive_ = false;
    std::atomic<int> outWidth_{0};
    std::atomic<int> outHeight_{0};
    std::atomic<bool> sourceFullRange_{true};
    std::atomic<bool> sourceBt709_{true};
    std::atomic<bool> colorInfoLogged_{false};
    std::atomic<int> targetWidth_{0};
    std::atomic<int> targetHeight_{0};
    std::atomic<uint64_t> droppedFrames_{0};
    std::mutex perfMutex_;
    DecoderPerfSnapshot perfSnapshot_;
    std::vector<uint8_t> cachedSpsPps_;
    std::vector<uint8_t> cachedSps_;
    std::vector<uint8_t> cachedPps_;
    std::function<void()> frameReadyCallback_;
    std::mutex callbackMutex_;
    bool StartFfmpegLocked();
    void StopFfmpegLocked();
    bool EnqueueSoftwareFrameLocked(const uint8_t* data, size_t len);
    void PublishDecodedFrame(DecodedFrame* frame);
    bool EnsureHardwareDecoderLocked();
    bool DecodeHardwareFrameLocked(const uint8_t* data, size_t len);
    void ReleaseHardwareDecoderLocked();

    // Hardware decode: in-process Media Foundation H.264 decoder MFT using the
    // renderer's D3D11 device (D3D11VA) and GPU NV12 texture output (zero-copy).
    std::atomic<int> requestedMode_{0};      // 0 = hardware, 1 = software
    std::atomic<bool> activeHardware_{false};
    std::atomic<bool> hwFallbackActive_{false};
    std::atomic<uint64_t> framesFed_{0};
    ID3D11Device* d3dDevice_ = nullptr;
    IMFTransform* mft_ = nullptr;
    IMFDXGIDeviceManager* dxgiManager_ = nullptr;
    UINT dxgiResetToken_ = 0;
    int mftWidth_ = 0;
    int mftHeight_ = 0;
    bool mftStreaming_ = false;
};
