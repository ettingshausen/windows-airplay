// d3d_renderer.h - Direct3D 11 fullscreen video renderer
#pragma once
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <stdint.h>
#include <atomic>
#include <mutex>
#include <vector>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

class D3DRenderer {
public:
    D3DRenderer() = default;
    ~D3DRenderer() { Shutdown(); }

    // Initialize D3D11 device and swap chain
    bool Initialize(HWND hwnd, int width, int height);

    // Present a CPU NV12 frame to the screen
    void PresentFrame(const uint8_t* yuvData, int width, int height);

    // Zero-copy present of a decoded GPU NV12 texture (hardware decode path).
    void PresentTexture(ID3D11Texture2D* texture, UINT subresource, int width, int height);

    // Source NV12 color properties from the H.264 SPS (range + YUV matrix).
    void SetSourceColorSpace(bool fullRange, bool bt709);

    // Stream lifecycle: gate presentation so stale queued frames cannot
    // reappear after the sender stops, and reset the visible video state.
    void BeginVideoStream();
    void EndVideoStream();

    // Present a CPU-rendered BGRA image (the welcome page) through the swap
    // chain so it replaces the last composed video frame reliably.
    void PresentImageBGRA(const uint8_t* pixels, int width, int height);

    // Release cached SRVs for hardware decoder textures (on stream end).
    void ClearDecoderTextureCache();

    // Toggle fullscreen
    void ToggleFullscreen();

    // Get the D3D11 device (for hardware decoding)
    ID3D11Device* GetDevice() { return device_; }

    // Resize the render target
    void Resize(int width, int height);

    bool IsFullscreen() const { return fullscreen_; }
    bool HasVideo() const { return videoActive_.load(); }
    HWND GetWindow() const { return hwnd_; }

    void Shutdown();

private:
    bool CreateSwapChainLocked();
    void ReleaseSwapChainLocked();
    HRESULT CreateRenderTargetResources();
    void ReleaseRenderTargetResources();
    HRESULT CreateNV12Texture(int width, int height);
    void CopyYUVtoTexture(const uint8_t* yuvData, int width, int height);
    void RenderSRVs(ID3D11ShaderResourceView* y, ID3D11ShaderResourceView* uv,
                    float cropU, float cropV, int width, int height);
    bool RenderVideoTextureLocked(ID3D11Texture2D* texture, UINT slice, int width, int height);
    bool EnsureVideoProcessorLocked(int inW, int inH);
    void ReleaseVideoProcessorLocked();
    void ClearDecoderTextureCacheLocked();

    struct DecoderSrvEntry {
        ID3D11Texture2D* texture = nullptr;
        UINT slice = 0;
        UINT width = 0;
        UINT height = 0;
        ID3D11ShaderResourceView* y = nullptr;
        ID3D11ShaderResourceView* uv = nullptr;
    };
    std::vector<DecoderSrvEntry> decoderSrvCache_;

    // D3D11 Video Processor: GPU NV12 -> BGRA scaling directly into the swap chain
    struct VpInputEntry {
        ID3D11Texture2D* texture = nullptr;
        UINT slice = 0;
        ID3D11VideoProcessorInputView* view = nullptr;
    };
    ID3D11VideoDevice* videoDevice_ = nullptr;
    ID3D11VideoContext* videoContext_ = nullptr;
    ID3D11VideoProcessorEnumerator* vpEnum_ = nullptr;
    ID3D11VideoProcessor* videoProcessor_ = nullptr;
    ID3D11VideoProcessorOutputView* vpOutputView_ = nullptr;
    ID3D11Texture2D* vpOutputTexture_ = nullptr;
    int vpInW_ = 0;
    int vpInH_ = 0;
    int vpOutW_ = 0;
    int vpOutH_ = 0;
    bool vpColorSet_ = false;
    bool vpFullRange_ = true;
    bool vpBt709_ = true;
    std::vector<VpInputEntry> vpInputCache_;

    // D3D11 objects
    ID3D11Device* device_ = nullptr;
    ID3D11DeviceContext* context_ = nullptr;
    IDXGISwapChain1* swapChain_ = nullptr;
    ID3D11RenderTargetView* rtv_ = nullptr;
    ID3D11Texture2D* nv12Texture_ = nullptr;
    ID3D11ShaderResourceView* nv12SRV_ = nullptr;
    ID3D11ShaderResourceView* nv12SRVUV_ = nullptr;
    ID3D11SamplerState* sampler_ = nullptr;
    ID3D11VertexShader* vertexShader_ = nullptr;
    ID3D11PixelShader* pixelShader_ = nullptr;
    ID3D11PixelShader* imageShader_ = nullptr;
    ID3D11InputLayout* inputLayout_ = nullptr;
    ID3D11Buffer* vertexBuffer_ = nullptr;
    ID3D11Buffer* cropCB_ = nullptr;
    ID3D11Texture2D* imageTexture_ = nullptr;
    ID3D11ShaderResourceView* imageSRV_ = nullptr;
    int imageWidth_ = 0;
    int imageHeight_ = 0;

    int windowWidth_ = 0;
    int windowHeight_ = 0;
    int videoWidth_ = 0;
    int videoHeight_ = 0;
    bool fullscreen_ = false;
    HWND hwnd_ = nullptr;
    std::atomic<bool> sourceFullRange_{true};
    std::atomic<bool> sourceBt709_{true};
    std::atomic<bool> streamActive_{false};
    std::mutex renderMutex_;
    std::atomic<bool> videoActive_{false};
};
