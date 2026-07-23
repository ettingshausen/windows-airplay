// d3d_renderer.cpp - Direct3D 11 fullscreen video renderer
#include "d3d_renderer.h"
#include "utils.h"
#include <d3dcompiler.h>

// Simple fullscreen quad vertex shader (HLSL compiled inline)
static const char kVertexShader[] = R"(
struct VS_INPUT {
    float3 pos : POSITION;
    float2 tex : TEXCOORD;
};
struct VS_OUTPUT {
    float4 pos : SV_POSITION;
    float2 tex : TEXCOORD;
};
VS_OUTPUT main(VS_INPUT input) {
    VS_OUTPUT output;
    output.pos = float4(input.pos, 1.0);
    output.tex = input.tex;
    return output;
}
)";

// NV12 to RGBA pixel shader
static const char kPixelShader[] = R"(
Texture2D<float> texY : register(t0);
Texture2D<float2> texUV : register(t1);
SamplerState samp : register(s0);

float3 YUVtoRGB(float y, float2 uv) {
    float u = uv.x - 0.5;
    float v = uv.y - 0.5;
    float r = y + 1.402 * v;
    float g = y - 0.344136 * u - 0.714136 * v;
    float b = y + 1.772 * u;
    return float3(r, g, b);
}

float4 main(float4 pos : SV_POSITION, float2 tex : TEXCOORD) : SV_TARGET {
    float y = texY.Sample(samp, tex);
    float2 uv = texUV.Sample(samp, tex);
    float3 rgb = YUVtoRGB(y, uv);
    return float4(rgb, 1.0);
}
)";

struct Vertex {
    float x, y, z;
    float u, v;
};

bool D3DRenderer::Initialize(HWND hwnd, int width, int height) {
    hwnd_ = hwnd;
    windowWidth_ = width;
    windowHeight_ = height;

    HRESULT hr;

    // Create D3D11 device
    D3D_FEATURE_LEVEL featureLevels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
    };
    D3D_FEATURE_LEVEL featureLevel;

    UINT createFlags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
#ifdef _DEBUG
    createFlags |= D3D11_CREATE_DEVICE_DEBUG;
#endif

    hr = D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
        createFlags, featureLevels, 2,
        D3D11_SDK_VERSION, &device_, &featureLevel, &context_);

    if (FAILED(hr)) {
        LOG_ERROR("D3D11CreateDevice failed: 0x%08X", hr);
        return false;
    }

    // Get DXGI device
    IDXGIDevice1* dxgiDevice = nullptr;
    hr = device_->QueryInterface(IID_PPV_ARGS(&dxgiDevice));
    if (FAILED(hr)) return false;

    // Get DXGI adapter
    IDXGIAdapter* dxgiAdapter = nullptr;
    hr = dxgiDevice->GetAdapter(&dxgiAdapter);
    dxgiDevice->Release();
    if (FAILED(hr)) return false;

    // Get DXGI factory
    IDXGIFactory2* dxgiFactory = nullptr;
    hr = dxgiAdapter->GetParent(IID_PPV_ARGS(&dxgiFactory));
    dxgiAdapter->Release();
    if (FAILED(hr)) return false;

    // Create swap chain
    DXGI_SWAP_CHAIN_DESC1 scDesc = {};
    scDesc.Width = width;
    scDesc.Height = height;
    scDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    scDesc.SampleDesc.Count = 1;
    scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scDesc.BufferCount = 2;
    scDesc.Scaling = DXGI_SCALING_STRETCH;
    scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    scDesc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;

    hr = dxgiFactory->CreateSwapChainForHwnd(
        device_, hwnd, &scDesc, nullptr, nullptr, &swapChain_);
    dxgiFactory->Release();

    if (FAILED(hr)) {
        LOG_ERROR("CreateSwapChain failed: 0x%08X", hr);
        return false;
    }

    // Create shaders
    ID3DBlob* vsBlob = nullptr;
    ID3DBlob* psBlob = nullptr;
    ID3DBlob* errorBlob = nullptr;

    hr = D3DCompile(kVertexShader, strlen(kVertexShader), "VS",
        nullptr, nullptr, "main", "vs_4_0", 0, 0, &vsBlob, &errorBlob);
    if (FAILED(hr)) {
        LOG_ERROR("Vertex shader compile failed");
        return false;
    }

    hr = D3DCompile(kPixelShader, strlen(kPixelShader), "PS",
        nullptr, nullptr, "main", "ps_4_0", 0, 0, &psBlob, &errorBlob);
    if (FAILED(hr)) {
        LOG_ERROR("Pixel shader compile failed");
        return false;
    }

    hr = device_->CreateVertexShader(vsBlob->GetBufferPointer(),
        vsBlob->GetBufferSize(), nullptr, &vertexShader_);
    if (FAILED(hr)) return false;

    hr = device_->CreatePixelShader(psBlob->GetBufferPointer(),
        psBlob->GetBufferSize(), nullptr, &pixelShader_);
    if (FAILED(hr)) return false;

    // Create input layout
    D3D11_INPUT_ELEMENT_DESC layout[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    hr = device_->CreateInputLayout(layout, 2,
        vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), &inputLayout_);

    vsBlob->Release();
    psBlob->Release();

    // Create sampler
    D3D11_SAMPLER_DESC sampDesc = {};
    sampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sampDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sampDesc.MinLOD = 0;
    sampDesc.MaxLOD = D3D11_FLOAT32_MAX;
    hr = device_->CreateSamplerState(&sampDesc, &sampler_);

    // Create render target
    return SUCCEEDED(CreateRenderTargetResources());
}

HRESULT D3DRenderer::CreateRenderTargetResources() {
    ID3D11Texture2D* backBuffer = nullptr;
    HRESULT hr = swapChain_->GetBuffer(0, IID_PPV_ARGS(&backBuffer));
    if (FAILED(hr)) return hr;

    hr = device_->CreateRenderTargetView(backBuffer, nullptr, &rtv_);
    backBuffer->Release();
    return hr;
}

void D3DRenderer::ReleaseRenderTargetResources() {
    if (rtv_) { rtv_->Release(); rtv_ = nullptr; }
}

HRESULT D3DRenderer::CreateNV12Texture(int width, int height) {
    // Release old texture
    if (nv12SRV_) { nv12SRV_->Release(); nv12SRV_ = nullptr; }
    if (nv12Texture_) { nv12Texture_->Release(); nv12Texture_ = nullptr; }

    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_NV12;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DYNAMIC;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

    HRESULT hr = device_->CreateTexture2D(&desc, nullptr, &nv12Texture_);
    if (FAILED(hr)) return hr;

    // Create SRVs for Y and UV planes
    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
    srvDesc.Format = DXGI_FORMAT_R8_UNORM;
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MostDetailedMip = 0;
    srvDesc.Texture2D.MipLevels = 1;
    // Y plane SRV - we use a single SRV for simplicity
    // For NV12, we need separate Y and UV SRVs
    // But for our simple shader, we'll use one texture and handle it in the shader

    // For now, just create the texture without SRVs
    // We'll copy data directly
    return S_OK;
}

void D3DRenderer::PresentFrame(const uint8_t* yuvData, int width, int height) {
    if (!device_ || !context_ || !swapChain_ || !rtv_) return;

    // Create or recreate NV12 texture if dimensions changed
    if (width != videoWidth_ || height != videoHeight_) {
        CreateNV12Texture(width, height);
        videoWidth_ = width;
        videoHeight_ = height;
    }

    if (!nv12Texture_) return;

    // Copy YUV data to texture
    D3D11_MAPPED_SUBRESOURCE mapped;
    HRESULT hr = context_->Map(nv12Texture_, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
    if (FAILED(hr)) return;

    // NV12 layout: Y plane followed by interleaved UV plane
    uint8_t* dest = (uint8_t*)mapped.pData;
    int destPitch = mapped.RowPitch;

    // Copy Y plane
    for (int y = 0; y < height; y++) {
        memcpy(dest + y * destPitch, yuvData + y * width, width);
    }

    // Copy UV plane (interleaved, half height)
    const uint8_t* uvSrc = yuvData + width * height;
    for (int y = 0; y < height / 2; y++) {
        memcpy(dest + (height + y) * destPitch, uvSrc + y * width, width);
    }

    context_->Unmap(nv12Texture_, 0);

    // Render
    float clearColor[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    context_->ClearRenderTargetView(rtv_, clearColor);

    // Set viewport
    D3D11_VIEWPORT viewport = {};
    viewport.Width = (float)windowWidth_;
    viewport.Height = (float)windowHeight_;
    viewport.MaxDepth = 1.0f;
    context_->RSSetViewports(1, &viewport);

    context_->OMSetRenderTargets(1, &rtv_, nullptr);
    context_->IASetInputLayout(inputLayout_);
    context_->VSSetShader(vertexShader_, nullptr, 0);
    context_->PSSetShader(pixelShader_, nullptr, 0);
    context_->PSSetSamplers(0, 1, &sampler_);

    // Draw fullscreen quad
    Vertex vertices[] = {
        {-1, -1, 0, 0, 1},
        {-1,  1, 0, 0, 0},
        { 1, -1, 0, 1, 1},
        { 1,  1, 0, 1, 0},
    };

    D3D11_BUFFER_DESC vbDesc = {};
    vbDesc.ByteWidth = sizeof(vertices);
    vbDesc.Usage = D3D11_USAGE_DYNAMIC;
    vbDesc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    vbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

    ID3D11Buffer* vb = nullptr;
    device_->CreateBuffer(&vbDesc, nullptr, &vb);

    D3D11_MAPPED_SUBRESOURCE vbMapped;
    context_->Map(vb, 0, D3D11_MAP_WRITE_DISCARD, 0, &vbMapped);
    memcpy(vbMapped.pData, vertices, sizeof(vertices));
    context_->Unmap(vb, 0);

    UINT stride = sizeof(Vertex);
    UINT offset = 0;
    context_->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);

    // Bind NV12 texture (simplified - needs proper SRV setup)
    // For now, just present what we have
    context_->Draw(4, 0);

    vb->Release();

    swapChain_->Present(1, 0); // VSync enabled
}

void D3DRenderer::ToggleFullscreen() {
    if (!swapChain_) return;

    fullscreen_ = !fullscreen_;

    if (fullscreen_) {
        // Enter fullscreen
        DXGI_SWAP_CHAIN_DESC desc;
        swapChain_->GetDesc(&desc);
        SetWindowLong(hwnd_, GWL_STYLE, WS_POPUP | WS_VISIBLE);
        SetWindowPos(hwnd_, HWND_TOP, 0, 0,
            GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN),
            SWP_FRAMECHANGED);
        swapChain_->SetFullscreenState(TRUE, nullptr);
    } else {
        // Exit fullscreen
        swapChain_->SetFullscreenState(FALSE, nullptr);
        SetWindowLong(hwnd_, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE);
        SetWindowPos(hwnd_, HWND_TOP, 100, 100, windowWidth_, windowHeight_,
            SWP_FRAMECHANGED);
    }
}

void D3DRenderer::Resize(int width, int height) {
    windowWidth_ = width;
    windowHeight_ = height;

    ReleaseRenderTargetResources();
    if (swapChain_) {
        swapChain_->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0);
    }
    CreateRenderTargetResources();
}

void D3DRenderer::Shutdown() {
    ReleaseRenderTargetResources();
    if (nv12SRV_) { nv12SRV_->Release(); nv12SRV_ = nullptr; }
    if (nv12Texture_) { nv12Texture_->Release(); nv12Texture_ = nullptr; }
    if (sampler_) { sampler_->Release(); sampler_ = nullptr; }
    if (inputLayout_) { inputLayout_->Release(); inputLayout_ = nullptr; }
    if (pixelShader_) { pixelShader_->Release(); pixelShader_ = nullptr; }
    if (vertexShader_) { vertexShader_->Release(); vertexShader_ = nullptr; }
    if (swapChain_) { swapChain_->Release(); swapChain_ = nullptr; }
    if (context_) { context_->Release(); context_ = nullptr; }
    if (device_) { device_->Release(); device_ = nullptr; }
}
