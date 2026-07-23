// d3d_renderer.h - Direct3D 11 fullscreen video renderer
#pragma once
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <stdint.h>
#include <atomic>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

class D3DRenderer {
public:
    D3DRenderer() = default;
    ~D3DRenderer() { Shutdown(); }

    // Initialize D3D11 device and swap chain
    bool Initialize(HWND hwnd, int width, int height);

    // Present a YUV frame to the screen
    void PresentFrame(const uint8_t* yuvData, int width, int height);

    // Toggle fullscreen
    void ToggleFullscreen();

    // Get the D3D11 device (for hardware decoding)
    ID3D11Device* GetDevice() { return device_; }

    // Resize the render target
    void Resize(int width, int height);

    bool IsFullscreen() const { return fullscreen_; }
    HWND GetWindow() const { return hwnd_; }

    void Shutdown();

private:
    HRESULT CreateRenderTargetResources();
    void ReleaseRenderTargetResources();
    HRESULT CreateNV12Texture(int width, int height);
    void CopyYUVtoTexture(const uint8_t* yuvData, int width, int height);

    // D3D11 objects
    ID3D11Device* device_ = nullptr;
    ID3D11DeviceContext* context_ = nullptr;
    IDXGISwapChain1* swapChain_ = nullptr;
    ID3D11RenderTargetView* rtv_ = nullptr;
    ID3D11Texture2D* nv12Texture_ = nullptr;
    ID3D11ShaderResourceView* nv12SRV_ = nullptr;
    ID3D11SamplerState* sampler_ = nullptr;
    ID3D11VertexShader* vertexShader_ = nullptr;
    ID3D11PixelShader* pixelShader_ = nullptr;
    ID3D11InputLayout* inputLayout_ = nullptr;

    int windowWidth_ = 0;
    int windowHeight_ = 0;
    int videoWidth_ = 0;
    int videoHeight_ = 0;
    bool fullscreen_ = false;
    HWND hwnd_ = nullptr;
};
