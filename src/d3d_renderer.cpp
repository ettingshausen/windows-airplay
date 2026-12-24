// d3d_renderer.cpp - Direct3D 11 fullscreen video renderer
#include "d3d_renderer.h"
#include "utils.h"
#include <d3dcompiler.h>
#include <d3d10.h>
#include <cstring>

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
cbuffer Params : register(b0) {
    float2 cropScale;
    float fullRange;
    float bt709;
};
Texture2D<float> texY : register(t0);
Texture2D<float2> texUV : register(t1);
SamplerState samp : register(s0);

float3 YUVtoRGB(float y, float2 uv, float fullRange, float bt709) {
    if (fullRange < 0.5) {
        // Studio swing 16-235 / 16-240 -> full range.
        y = (y * 255.0 - 16.0) * (1.0 / 219.0);
        uv = (uv * 255.0 - 128.0) * (1.0 / 224.0);
    } else {
        uv -= 0.5;
    }
    float u = uv.x;
    float v = uv.y;
    if (bt709 > 0.5) {
        float r = y + 1.5748 * v;
        float g = y - 0.187324 * u - 0.468124 * v;
        float b = y + 1.8556 * u;
        return float3(r, g, b);
    }
    float r = y + 1.402 * v;
    float g = y - 0.344136 * u - 0.714136 * v;
    float b = y + 1.772 * u;
    return float3(r, g, b);
}

float4 main(float4 pos : SV_POSITION, float2 tex : TEXCOORD) : SV_TARGET {
    float2 st = tex * cropScale;
    float y = texY.Sample(samp, st);
    float2 uv = texUV.Sample(samp, st);
    float3 rgb = YUVtoRGB(y, uv, fullRange, bt709);
    return float4(rgb, 1.0);
}
)";

// BGRA texture present (welcome screen drawn by GDI into a DIB).
static const char kImagePixelShader[] = R"(
Texture2D<float4> tex : register(t0);
SamplerState samp : register(s0);

float4 main(float4 pos : SV_POSITION, float2 uv : TEXCOORD) : SV_TARGET {
    return float4(tex.Sample(samp, uv).rgb, 1.0);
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

    UINT createFlags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
#ifdef _DEBUG
    createFlags |= D3D11_CREATE_DEVICE_DEBUG;
#endif

    hr = D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
        createFlags, featureLevels, 2,
        D3D11_SDK_VERSION, &device_, &featureLevel, &context_);
    if (FAILED(hr)) {
        // Retry without video support (software renderer / old driver).
        createFlags &= ~D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
        hr = D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
            createFlags, featureLevels, 2,
            D3D11_SDK_VERSION, &device_, &featureLevel, &context_);
    }

    if (FAILED(hr)) {
        LOG_ERROR("D3D11CreateDevice failed: 0x%08X", hr);
        return false;
    }

    // Decoder MFT and renderer share this device from two threads.
    {
        ID3D10Multithread* mt = nullptr;
        if (SUCCEEDED(device_->QueryInterface(__uuidof(ID3D10Multithread), (void**)&mt))) {
            mt->SetMultithreadProtected(TRUE);
            mt->Release();
        }
    }

    if (FAILED(device_->QueryInterface(IID_PPV_ARGS(&videoDevice_))) ||
        FAILED(context_->QueryInterface(IID_PPV_ARGS(&videoContext_)))) {
        if (videoDevice_) { videoDevice_->Release(); videoDevice_ = nullptr; }
        if (videoContext_) { videoContext_->Release(); videoContext_ = nullptr; }
        LOG_INFO("Renderer: D3D11 video processor unavailable (hardware decode will fall back)");
    } else {
        LOG_INFO("Renderer: D3D11 video processor ready for zero-copy hardware decode");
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

    ID3DBlob* imgBlob = nullptr;
    hr = D3DCompile(kImagePixelShader, strlen(kImagePixelShader), "PSImage",
        nullptr, nullptr, "main", "ps_4_0", 0, 0, &imgBlob, &errorBlob);
    if (FAILED(hr)) {
        LOG_ERROR("Image pixel shader compile failed");
        return false;
    }
    hr = device_->CreatePixelShader(imgBlob->GetBufferPointer(),
        imgBlob->GetBufferSize(), nullptr, &imageShader_);
    imgBlob->Release();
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

    // Static fullscreen quad (created once instead of per presented frame)
    {
        Vertex vertices[] = {
            {-1, -1, 0, 0, 1},
            {-1,  1, 0, 0, 0},
            { 1, -1, 0, 1, 1},
            { 1,  1, 0, 1, 0},
        };
        D3D11_BUFFER_DESC vbDesc = {};
        vbDesc.ByteWidth = sizeof(vertices);
        vbDesc.Usage = D3D11_USAGE_IMMUTABLE;
        vbDesc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        D3D11_SUBRESOURCE_DATA vbData = {};
        vbData.pSysMem = vertices;
        hr = device_->CreateBuffer(&vbDesc, &vbData, &vertexBuffer_);
        if (FAILED(hr)) return false;

        D3D11_BUFFER_DESC cbDesc = {};
        cbDesc.ByteWidth = 16;
        cbDesc.Usage = D3D11_USAGE_DYNAMIC;
        cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        hr = device_->CreateBuffer(&cbDesc, nullptr, &cropCB_);
        if (FAILED(hr)) return false;
    }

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

    // Create swap chain and initial render target
    return CreateSwapChainLocked();
}

bool D3DRenderer::CreateSwapChainLocked() {
    if (!device_ || !hwnd_ || windowWidth_ <= 0 || windowHeight_ <= 0) return false;
    IDXGIDevice1* dxgiDevice = nullptr;
    HRESULT hr = device_->QueryInterface(IID_PPV_ARGS(&dxgiDevice));
    if (FAILED(hr)) return false;

    IDXGIAdapter* dxgiAdapter = nullptr;
    hr = dxgiDevice->GetAdapter(&dxgiAdapter);
    dxgiDevice->SetMaximumFrameLatency(2);
    dxgiDevice->Release();
    if (FAILED(hr)) return false;

    IDXGIFactory2* dxgiFactory = nullptr;
    hr = dxgiAdapter->GetParent(IID_PPV_ARGS(&dxgiFactory));
    dxgiAdapter->Release();
    if (FAILED(hr)) return false;

    DXGI_SWAP_CHAIN_DESC1 scDesc = {};
    scDesc.Width = (UINT)windowWidth_;
    scDesc.Height = (UINT)windowHeight_;
    scDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    scDesc.SampleDesc.Count = 1;
    scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scDesc.BufferCount = 3;
    scDesc.Scaling = DXGI_SCALING_STRETCH;
    scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    scDesc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;

    hr = dxgiFactory->CreateSwapChainForHwnd(
        device_, hwnd_, &scDesc, nullptr, nullptr, &swapChain_);
    dxgiFactory->Release();
    if (FAILED(hr) || !swapChain_) {
        swapChain_ = nullptr;
        LOG_ERROR("CreateSwapChain failed: 0x%08X", hr);
        return false;
    }
    hr = CreateRenderTargetResources();
    if (FAILED(hr)) {
        LOG_ERROR("Renderer: create render target failed: 0x%08X", hr);
        swapChain_->Release();
        swapChain_ = nullptr;
        return false;
    }
    LOG_INFO("Renderer: swap chain ready (%dx%d)", windowWidth_, windowHeight_);
    return true;
}

void D3DRenderer::ReleaseSwapChainLocked() {
    ReleaseVideoProcessorLocked();
    ReleaseRenderTargetResources();
    if (context_) {
        context_->OMSetRenderTargets(0, nullptr, nullptr);
        context_->Flush();
    }
    if (swapChain_) {
        swapChain_->Release();
        swapChain_ = nullptr;
    }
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
    if (nv12SRVUV_) { nv12SRVUV_->Release(); nv12SRVUV_ = nullptr; }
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

    // Create separate SRVs for Y (R8) and UV (R8G8) planes of the NV12 texture
    D3D11_SHADER_RESOURCE_VIEW_DESC srvY = {};
    srvY.Format = DXGI_FORMAT_R8_UNORM;
    srvY.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvY.Texture2D.MostDetailedMip = 0;
    srvY.Texture2D.MipLevels = 1;
    hr = device_->CreateShaderResourceView(nv12Texture_, &srvY, &nv12SRV_);
    if (FAILED(hr)) { LOG_ERROR("Create SRV Y failed: 0x%08X", hr); return hr; }

    D3D11_SHADER_RESOURCE_VIEW_DESC srvUV = {};
    srvUV.Format = DXGI_FORMAT_R8G8_UNORM;
    srvUV.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvUV.Texture2D.MostDetailedMip = 0;
    srvUV.Texture2D.MipLevels = 1;
    hr = device_->CreateShaderResourceView(nv12Texture_, &srvUV, &nv12SRVUV_);
    if (FAILED(hr)) { LOG_ERROR("Create SRV UV failed: 0x%08X", hr); return hr; }
    return S_OK;
}

void D3DRenderer::RenderSRVs(ID3D11ShaderResourceView* y, ID3D11ShaderResourceView* uv,
                             float cropU, float cropV, int width, int height) {
    if (!device_ || !context_ || !swapChain_ || !rtv_ || !y || !uv ||
        width <= 0 || height <= 0 || windowWidth_ <= 0 || windowHeight_ <= 0) return;

    const bool fullRange = sourceFullRange_.load();
    const bool bt709 = sourceBt709_.load();
    if (cropCB_) {
        D3D11_MAPPED_SUBRESOURCE cm = {};
        if (SUCCEEDED(context_->Map(cropCB_, 0, D3D11_MAP_WRITE_DISCARD, 0, &cm))) {
            float vals[4] = { cropU, cropV, fullRange ? 1.0f : 0.0f, bt709 ? 1.0f : 0.0f };
            memcpy(cm.pData, vals, sizeof(vals));
            context_->Unmap(cropCB_, 0);
        }
    }

    float clearColor[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    context_->ClearRenderTargetView(rtv_, clearColor);

    // Letterbox viewport preserving the video aspect ratio.
    float videoAspect = (float)width / (float)height;
    float windowAspect = (float)windowWidth_ / (float)windowHeight_;
    int vpW = windowWidth_, vpH = windowHeight_, vpX = 0, vpY = 0;
    if (windowAspect > videoAspect) {
        vpW = (int)(windowHeight_ * videoAspect + 0.5f);
        vpX = (windowWidth_ - vpW) / 2;
    } else {
        vpH = (int)(windowWidth_ / videoAspect + 0.5f);
        vpY = (windowHeight_ - vpH) / 2;
    }
    D3D11_VIEWPORT viewport = {};
    viewport.TopLeftX = (float)vpX;
    viewport.TopLeftY = (float)vpY;
    viewport.Width = (float)vpW;
    viewport.Height = (float)vpH;
    viewport.MaxDepth = 1.0f;
    context_->RSSetViewports(1, &viewport);

    context_->OMSetRenderTargets(1, &rtv_, nullptr);
    context_->IASetInputLayout(inputLayout_);
    context_->VSSetShader(vertexShader_, nullptr, 0);
    context_->PSSetShader(pixelShader_, nullptr, 0);
    context_->PSSetConstantBuffers(0, 1, &cropCB_);
    context_->PSSetSamplers(0, 1, &sampler_);
    context_->PSSetShaderResources(0, 1, &y);
    context_->PSSetShaderResources(1, 1, &uv);

    UINT stride = sizeof(Vertex);
    UINT offset = 0;
    context_->IASetVertexBuffers(0, 1, &vertexBuffer_, &stride, &offset);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    context_->Draw(4, 0);

    HRESULT phr = swapChain_->Present(0, 0);
    videoActive_ = true;
    static std::atomic<int> presentLogs{0};
    if (presentLogs.fetch_add(1) < 3) {
        LOG_INFO("Renderer: presented %dx%d frame in %dx%d window (hr=0x%08X)",
                 width, height, windowWidth_, windowHeight_, (unsigned)phr);
    }
}

void D3DRenderer::PresentFrame(const uint8_t* yuvData, int width, int height) {
    std::lock_guard<std::mutex> lock(renderMutex_);
    if (!device_ || !context_ || !swapChain_ || !rtv_ || !yuvData || width <= 0 || height <= 0) return;
    if (windowWidth_ <= 0 || windowHeight_ <= 0) return;
    if (!streamActive_.load()) return;

    if (width != videoWidth_ || height != videoHeight_) {
        CreateNV12Texture(width, height);
        videoWidth_ = width;
        videoHeight_ = height;
    }
    if (!nv12Texture_) return;

    static std::atomic<int> mapFailLogs{0};
    D3D11_MAPPED_SUBRESOURCE mapped = {};
    HRESULT hr = context_->Map(nv12Texture_, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
    if (FAILED(hr)) {
        if (mapFailLogs.fetch_add(1) < 3) LOG_ERROR("Renderer: Map NV12 failed: 0x%08X", hr);
        return;
    }
    uint8_t* dest = (uint8_t*)mapped.pData;
    int destPitch = mapped.RowPitch;
    const uint8_t* uvSrc = yuvData + width * height;
    if (destPitch == width) {
        memcpy(dest, yuvData, (size_t)width * height * 3 / 2);
    } else {
        for (int y = 0; y < height; y++)
            memcpy(dest + (size_t)y * destPitch, yuvData + (size_t)y * width, width);
        for (int y = 0; y < height / 2; y++)
            memcpy(dest + (size_t)(height + y) * destPitch, uvSrc + (size_t)y * width, width);
    }
    context_->Unmap(nv12Texture_, 0);
    RenderSRVs(nv12SRV_, nv12SRVUV_, 1.0f, 1.0f, width, height);
}

void D3DRenderer::ClearDecoderTextureCacheLocked() {
    for (auto& e : decoderSrvCache_) {
        if (e.y) e.y->Release();
        if (e.uv) e.uv->Release();
        if (e.texture) e.texture->Release();
    }
    decoderSrvCache_.clear();
    for (auto& e : vpInputCache_) {
        if (e.view) e.view->Release();
        if (e.texture) e.texture->Release();
    }
    vpInputCache_.clear();
}

void D3DRenderer::ReleaseVideoProcessorLocked() {
    if (vpOutputView_) { vpOutputView_->Release(); vpOutputView_ = nullptr; }
    if (vpOutputTexture_) { vpOutputTexture_->Release(); vpOutputTexture_ = nullptr; }
    if (videoProcessor_) { videoProcessor_->Release(); videoProcessor_ = nullptr; }
    if (vpEnum_) { vpEnum_->Release(); vpEnum_ = nullptr; }
    for (auto& e : vpInputCache_) {
        if (e.view) e.view->Release();
        if (e.texture) e.texture->Release();
    }
    vpInputCache_.clear();
    vpInW_ = vpInH_ = vpOutW_ = vpOutH_ = 0;
    vpColorSet_ = false;
}

bool D3DRenderer::EnsureVideoProcessorLocked(int inW, int inH) {
    if (!videoDevice_ || !videoContext_) return false;
    if (videoProcessor_ && vpEnum_ && vpInW_ == inW && vpInH_ == inH &&
        vpOutW_ == windowWidth_ && vpOutH_ == windowHeight_) return true;
    ReleaseVideoProcessorLocked();
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd = {};
    cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    cd.InputWidth = (UINT)inW;
    cd.InputHeight = (UINT)inH;
    cd.OutputWidth = (UINT)windowWidth_;
    cd.OutputHeight = (UINT)windowHeight_;
    cd.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
    HRESULT hr = videoDevice_->CreateVideoProcessorEnumerator(&cd, &vpEnum_);
    if (FAILED(hr)) {
        static std::atomic<int> e1{0};
        if (e1.fetch_add(1) < 3) LOG_ERROR("Renderer: CreateVideoProcessorEnumerator failed 0x%08X", hr);
        return false;
    }
    hr = videoDevice_->CreateVideoProcessor(vpEnum_, 0, &videoProcessor_);
    if (FAILED(hr) || !videoProcessor_) {
        static std::atomic<int> e2{0};
        if (e2.fetch_add(1) < 3) LOG_ERROR("Renderer: CreateVideoProcessor failed 0x%08X", hr);
        ReleaseVideoProcessorLocked();
        return false;
    }
    videoContext_->VideoProcessorSetStreamFrameFormat(videoProcessor_, 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
    videoContext_->VideoProcessorSetStreamAutoProcessingMode(videoProcessor_, 0, FALSE);
    vpInW_ = inW;
    vpInH_ = inH;
    vpOutW_ = windowWidth_;
    vpOutH_ = windowHeight_;
    return true;
}

bool D3DRenderer::RenderVideoTextureLocked(ID3D11Texture2D* texture, UINT slice, int width, int height) {
    if (!videoDevice_ || !videoContext_ || !texture || !rtv_ || !swapChain_) return false;
    if (!EnsureVideoProcessorLocked(width, height)) return false;

    VpInputEntry* entry = nullptr;
    for (auto& e : vpInputCache_) {
        if (e.texture == texture && e.slice == slice) { entry = &e; break; }
    }
    if (!entry) {
        if (vpInputCache_.size() >= 16) {
            for (auto& e : vpInputCache_) {
                if (e.view) e.view->Release();
                if (e.texture) e.texture->Release();
            }
            vpInputCache_.clear();
        }
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd = {};
        ivd.FourCC = 0;
        ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        ivd.Texture2D.MipSlice = 0;
        ivd.Texture2D.ArraySlice = slice;
        ID3D11VideoProcessorInputView* view = nullptr;
        HRESULT hr = videoDevice_->CreateVideoProcessorInputView(texture, vpEnum_, &ivd, &view);
        if (FAILED(hr) || !view) {
            static std::atomic<int> e3{0};
            if (e3.fetch_add(1) < 3) LOG_ERROR("Renderer: CreateVideoProcessorInputView failed 0x%08X", hr);
            return false;
        }
        VpInputEntry e = {};
        e.texture = texture;
        e.texture->AddRef();
        e.slice = slice;
        e.view = view;
        vpInputCache_.push_back(e);
        entry = &vpInputCache_.back();
    }

    ID3D11Texture2D* backBuffer = nullptr;
    HRESULT hr = swapChain_->GetBuffer(0, IID_PPV_ARGS(&backBuffer));
    if (FAILED(hr) || !backBuffer) return false;
    if (backBuffer != vpOutputTexture_) {
        if (vpOutputView_) { vpOutputView_->Release(); vpOutputView_ = nullptr; }
        if (vpOutputTexture_) { vpOutputTexture_->Release(); vpOutputTexture_ = nullptr; }
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd = {};
        ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        hr = videoDevice_->CreateVideoProcessorOutputView(backBuffer, vpEnum_, &ovd, &vpOutputView_);
        if (FAILED(hr) || !vpOutputView_) {
            static std::atomic<int> e4{0};
            if (e4.fetch_add(1) < 3) LOG_ERROR("Renderer: CreateVideoProcessorOutputView failed 0x%08X", hr);
            backBuffer->Release();
            return false;
        }
        vpOutputTexture_ = backBuffer; // keep reference until next buffer / resize
    } else {
        backBuffer->Release();
    }

    RECT full = { 0, 0, windowWidth_, windowHeight_ };
    videoContext_->VideoProcessorSetOutputTargetRect(videoProcessor_, TRUE, &full);
    RECT src = { 0, 0, width, height };
    videoContext_->VideoProcessorSetStreamSourceRect(videoProcessor_, 0, TRUE, &src);

    // Explicitly configure color conversion. Driver defaults for NV12 can
    // assume studio range (16-235), clipping full-range (0-255) screen content.
    const bool fullRange = sourceFullRange_.load();
    const bool bt709 = sourceBt709_.load();
    if (!vpColorSet_ || vpFullRange_ != fullRange || vpBt709_ != bt709) {
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE inCs = {};
        inCs.Usage = 0;
        inCs.RGB_Range = 0;
        inCs.YCbCr_Matrix = bt709 ? 1 : 0;
        inCs.YCbCr_xvYCC = 0;
        inCs.Nominal_Range = fullRange
            ? D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255
            : D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
        videoContext_->VideoProcessorSetStreamColorSpace(videoProcessor_, 0, &inCs);
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE outCs = {};
        outCs.Usage = 0;
        outCs.RGB_Range = 0; // full-range 0-255 RGB back buffer
        outCs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
        videoContext_->VideoProcessorSetOutputColorSpace(videoProcessor_, &outCs);
        vpColorSet_ = true;
        vpFullRange_ = fullRange;
        vpBt709_ = bt709;
        LOG_INFO("Renderer: video processor color %s %s -> RGB full",
                 fullRange ? "full-range" : "limited-range",
                 bt709 ? "BT.709" : "BT.601");
    }

    float videoAspect = (float)width / (float)height;
    float windowAspect = (float)windowWidth_ / (float)windowHeight_;
    RECT dst = { 0, 0, windowWidth_, windowHeight_ };
    if (windowAspect > videoAspect) {
        int w = (int)(windowHeight_ * videoAspect + 0.5f);
        dst.left = (windowWidth_ - w) / 2;
        dst.right = dst.left + w;
    } else {
        int h = (int)(windowWidth_ / videoAspect + 0.5f);
        dst.top = (windowHeight_ - h) / 2;
        dst.bottom = dst.top + h;
    }
    videoContext_->VideoProcessorSetStreamDestRect(videoProcessor_, 0, TRUE, &dst);
    videoContext_->VideoProcessorSetStreamAlpha(videoProcessor_, 0, FALSE, 1.0f);

    // Clear letterbox bars, make sure the back buffer is not bound as an RTV.
    float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    context_->ClearRenderTargetView(rtv_, black);
    context_->OMSetRenderTargets(0, nullptr, nullptr);

    D3D11_VIDEO_PROCESSOR_STREAM stream = {};
    stream.Enable = TRUE;
    stream.OutputIndex = 0;
    stream.InputFrameOrField = 0;
    stream.pInputSurface = entry->view;
    hr = videoContext_->VideoProcessorBlt(videoProcessor_, vpOutputView_, 0, 1, &stream);
    if (FAILED(hr)) {
        static std::atomic<int> e5{0};
        if (e5.fetch_add(1) < 3) LOG_ERROR("Renderer: VideoProcessorBlt failed 0x%08X", hr);
        return false;
    }

    HRESULT phr = swapChain_->Present(0, 0);
    videoActive_ = true;
    static std::atomic<int> presentLogs{0};
    if (presentLogs.fetch_add(1) < 3) {
        LOG_INFO("Renderer: presented %dx%d GPU texture zero-copy in %dx%d window (hr=0x%08X)",
                 width, height, windowWidth_, windowHeight_, (unsigned)phr);
    }
    return true;
}

void D3DRenderer::ClearDecoderTextureCache() {
    std::lock_guard<std::mutex> lock(renderMutex_);
    ClearDecoderTextureCacheLocked();
}

void D3DRenderer::SetSourceColorSpace(bool fullRange, bool bt709) {
    sourceFullRange_.store(fullRange);
    sourceBt709_.store(bt709);
}

void D3DRenderer::BeginVideoStream() {
    std::lock_guard<std::mutex> lock(renderMutex_);
    if (!swapChain_ && !CreateSwapChainLocked()) {
        LOG_ERROR("Renderer: failed to create swap chain for video stream");
    }
    streamActive_.store(true);
}

void D3DRenderer::EndVideoStream() {
    std::lock_guard<std::mutex> lock(renderMutex_);
    streamActive_.store(false);
    videoActive_.store(false);
    ClearDecoderTextureCacheLocked();
    // Flip-model swap chains keep their last presented frame composed over
    // the HWND even after Present() stops. Release the chain so the welcome
    // screen can replace it; PresentImageBGRA / the next stream recreates it.
    ReleaseSwapChainLocked();
}

void D3DRenderer::PresentImageBGRA(const uint8_t* pixels, int width, int height) {
    std::lock_guard<std::mutex> lock(renderMutex_);
    if (!device_ || !context_ || !hwnd_ || !imageShader_ || !pixels ||
        width <= 0 || height <= 0) return;
    if (!swapChain_ && !CreateSwapChainLocked()) return;
    if (!rtv_ || windowWidth_ <= 0 || windowHeight_ <= 0) return;

    if (width != imageWidth_ || height != imageHeight_ || !imageTexture_ || !imageSRV_) {
        if (imageSRV_) { imageSRV_->Release(); imageSRV_ = nullptr; }
        if (imageTexture_) { imageTexture_->Release(); imageTexture_ = nullptr; }
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = (UINT)width;
        td.Height = (UINT)height;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DYNAMIC;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        HRESULT hr = device_->CreateTexture2D(&td, nullptr, &imageTexture_);
        if (FAILED(hr) || !imageTexture_) {
            LOG_ERROR("Renderer: welcome texture failed: 0x%08X", hr);
            if (imageTexture_) { imageTexture_->Release(); imageTexture_ = nullptr; }
            return;
        }
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MostDetailedMip = 0;
        sd.Texture2D.MipLevels = 1;
        hr = device_->CreateShaderResourceView(imageTexture_, &sd, &imageSRV_);
        if (FAILED(hr) || !imageSRV_) {
            LOG_ERROR("Renderer: welcome SRV failed: 0x%08X", hr);
            imageTexture_->Release(); imageTexture_ = nullptr;
            if (imageSRV_) { imageSRV_->Release(); imageSRV_ = nullptr; }
            return;
        }
        imageWidth_ = width;
        imageHeight_ = height;
    }

    D3D11_MAPPED_SUBRESOURCE mapped = {};
    HRESULT hr = context_->Map(imageTexture_, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
    if (FAILED(hr)) return;
    const size_t rowBytes = (size_t)width * 4;
    for (int y = 0; y < height; y++) {
        memcpy((uint8_t*)mapped.pData + (size_t)y * mapped.RowPitch,
               pixels + (size_t)y * rowBytes, rowBytes);
    }
    context_->Unmap(imageTexture_, 0);

    if (!streamActive_.load()) videoActive_.store(false);

    float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    context_->ClearRenderTargetView(rtv_, black);
    D3D11_VIEWPORT vp = {};
    vp.TopLeftX = 0;
    vp.TopLeftY = 0;
    vp.Width = (float)windowWidth_;
    vp.Height = (float)windowHeight_;
    vp.MaxDepth = 1.0f;
    context_->RSSetViewports(1, &vp);
    context_->OMSetRenderTargets(1, &rtv_, nullptr);
    context_->IASetInputLayout(inputLayout_);
    context_->VSSetShader(vertexShader_, nullptr, 0);
    context_->PSSetShader(imageShader_, nullptr, 0);
    context_->PSSetSamplers(0, 1, &sampler_);
    context_->PSSetShaderResources(0, 1, &imageSRV_);
    UINT stride = sizeof(Vertex);
    UINT offset = 0;
    context_->IASetVertexBuffers(0, 1, &vertexBuffer_, &stride, &offset);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    context_->Draw(4, 0);
    hr = swapChain_->Present(0, 0);
    static std::atomic<int> welcomeLogs{0};
    if (welcomeLogs.fetch_add(1) < 3) {
        LOG_INFO("Renderer: welcome page presented via D3D (%dx%d, hr=0x%08X)",
                 width, height, (unsigned)hr);
    }
}

void D3DRenderer::PresentTexture(ID3D11Texture2D* texture, UINT subresource, int width, int height) {
    std::lock_guard<std::mutex> lock(renderMutex_);
    if (!device_ || !context_ || !swapChain_ || !rtv_ || !texture ||
        width <= 0 || height <= 0 || windowWidth_ <= 0 || windowHeight_ <= 0) return;
    if (!streamActive_.load()) return;

    D3D11_TEXTURE2D_DESC td = {};
    texture->GetDesc(&td);
    if (td.Format != DXGI_FORMAT_NV12) {
        static std::atomic<int> fmtLogs{0};
        if (fmtLogs.fetch_add(1) < 3) LOG_ERROR("Renderer: unsupported GPU frame format %u", (unsigned)td.Format);
        return;
    }
    UINT slice = td.ArraySize > 1 ? (subresource % td.ArraySize) : 0;

    // Preferred zero-copy path: D3D11 Video Processor reads the decoder's
    // D3D11_BIND_DECODER NV12 texture directly and converts/scales it on the
    // GPU into the swap chain back buffer. No CPU copy, no shader SRV needed.
    if (videoDevice_ && videoContext_) {
        if (RenderVideoTextureLocked(texture, slice, width, height)) return;
        // fall through to SRV attempt if video processor failed
    }

    DecoderSrvEntry* entry = nullptr;
    for (auto& e : decoderSrvCache_) {
        if (e.texture == texture && e.slice == slice) { entry = &e; break; }
    }
    if (!entry) {
        if (decoderSrvCache_.size() >= 24) ClearDecoderTextureCacheLocked();
        DecoderSrvEntry e = {};
        e.texture = texture;
        e.texture->AddRef();
        e.slice = slice;
        e.width = td.Width;
        e.height = td.Height;

        D3D11_SHADER_RESOURCE_VIEW_DESC yd = {};
        D3D11_SHADER_RESOURCE_VIEW_DESC ud = {};
        yd.Format = DXGI_FORMAT_R8_UNORM;
        ud.Format = DXGI_FORMAT_R8G8_UNORM;
        if (td.ArraySize > 1) {
            yd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
            yd.Texture2DArray.MostDetailedMip = 0;
            yd.Texture2DArray.MipLevels = 1;
            yd.Texture2DArray.FirstArraySlice = slice;
            yd.Texture2DArray.ArraySize = 1;
            ud.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
            ud.Texture2DArray.MostDetailedMip = 0;
            ud.Texture2DArray.MipLevels = 1;
            ud.Texture2DArray.FirstArraySlice = slice;
            ud.Texture2DArray.ArraySize = 1;
        } else {
            yd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            yd.Texture2D.MostDetailedMip = 0;
            yd.Texture2D.MipLevels = 1;
            ud.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            ud.Texture2D.MostDetailedMip = 0;
            ud.Texture2D.MipLevels = 1;
        }
        HRESULT hr = device_->CreateShaderResourceView(texture, &yd, &e.y);
        if (FAILED(hr)) {
            LOG_ERROR("Renderer: GPU frame Y SRV failed: 0x%08X", hr);
            e.texture->Release();
            return;
        }
        hr = device_->CreateShaderResourceView(texture, &ud, &e.uv);
        if (FAILED(hr)) {
            LOG_ERROR("Renderer: GPU frame UV SRV failed: 0x%08X", hr);
            e.y->Release(); e.texture->Release();
            return;
        }
        decoderSrvCache_.push_back(e);
        entry = &decoderSrvCache_.back();
    }
    float cropU = entry->width ? (float)width / (float)entry->width : 1.0f;
    float cropV = entry->height ? (float)height / (float)entry->height : 1.0f;
    RenderSRVs(entry->y, entry->uv, cropU, cropV, width, height);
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
    if (width <= 0 || height <= 0) return;
    std::lock_guard<std::mutex> lock(renderMutex_);
    windowWidth_ = width;
    windowHeight_ = height;
    if (!swapChain_) return;
    // Back buffer references and video processor output dimensions are invalidated.
    ReleaseVideoProcessorLocked();

    // Release every reference to the back buffer before ResizeBuffers
    if (context_) {
        context_->OMSetRenderTargets(0, nullptr, nullptr);
        context_->Flush();
    }
    ReleaseRenderTargetResources();
    HRESULT hr = swapChain_->ResizeBuffers(0, (UINT)width, (UINT)height, DXGI_FORMAT_UNKNOWN, 0);
    if (FAILED(hr)) {
        LOG_ERROR("Renderer: ResizeBuffers(%dx%d) failed: 0x%08X", width, height, (unsigned)hr);
    }
    hr = CreateRenderTargetResources();
    if (FAILED(hr)) {
        LOG_ERROR("Renderer: CreateRenderTargetResources after resize failed: 0x%08X", (unsigned)hr);
    }
}

void D3DRenderer::Shutdown() {
    ClearDecoderTextureCacheLocked();
    if (cropCB_) { cropCB_->Release(); cropCB_ = nullptr; }
    ReleaseVideoProcessorLocked();
    if (videoProcessor_) { videoProcessor_->Release(); videoProcessor_ = nullptr; }
    if (vpEnum_) { vpEnum_->Release(); vpEnum_ = nullptr; }
    if (videoContext_) { videoContext_->Release(); videoContext_ = nullptr; }
    if (videoDevice_) { videoDevice_->Release(); videoDevice_ = nullptr; }
    ReleaseRenderTargetResources();
    if (nv12SRV_) { nv12SRV_->Release(); nv12SRV_ = nullptr; }
    if (nv12SRVUV_) { nv12SRVUV_->Release(); nv12SRVUV_ = nullptr; }
    if (nv12Texture_) { nv12Texture_->Release(); nv12Texture_ = nullptr; }
    if (sampler_) { sampler_->Release(); sampler_ = nullptr; }
    if (inputLayout_) { inputLayout_->Release(); inputLayout_ = nullptr; }
    if (vertexBuffer_) { vertexBuffer_->Release(); vertexBuffer_ = nullptr; }
    if (pixelShader_) { pixelShader_->Release(); pixelShader_ = nullptr; }
    if (imageShader_) { imageShader_->Release(); imageShader_ = nullptr; }
    if (imageSRV_) { imageSRV_->Release(); imageSRV_ = nullptr; }
    if (imageTexture_) { imageTexture_->Release(); imageTexture_ = nullptr; }
    if (vertexShader_) { vertexShader_->Release(); vertexShader_ = nullptr; }
    if (swapChain_) { swapChain_->Release(); swapChain_ = nullptr; }
    if (context_) { context_->Release(); context_ = nullptr; }
    if (device_) { device_->Release(); device_ = nullptr; }
}
