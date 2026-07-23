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

class H264Decoder {
public:
    H264Decoder() = default;
    ~H264Decoder() { Shutdown(); }

    // Initialize the H.264 decoder
    // Pass a D3D11 device for hardware decoding (can be nullptr for software)
    bool Initialize(ID3D11Device* d3dDevice = nullptr);

    // Feed H.264 NAL unit data to the decoder
    // Returns false if the decoder needs more data
    bool FeedData(const uint8_t* data, size_t len, int64_t timestamp = 0);

    // Get a decoded frame (returns nullptr if no frame available)
    // Caller takes ownership of the returned DecodedFrame
    DecodedFrame* GetFrame();

    // Flush the decoder
    void Flush();

    void Shutdown();

    bool IsInitialized() const { return initialized_; }

private:
    bool InitializeSoftwareDecoder();
    bool InitializeHardwareDecoder(ID3D11Device* d3dDevice);
    HRESULT ProcessOutput();

    IMFTransform* decoder_ = nullptr;
    IMFMediaType* outputType_ = nullptr;
    bool initialized_ = false;
    bool hardwareMode_ = false;
    bool sequenceHeaderSet_ = false;
    std::mutex mutex_;
    std::queue<DecodedFrame*> outputQueue_;
    int64_t currentTimestamp_ = 0;
};
