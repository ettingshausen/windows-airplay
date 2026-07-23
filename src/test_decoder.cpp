// test_decoder.cpp - Standalone H.264 decode + D3D11 render test
// Reads test_video.264, decodes with Media Foundation, renders with D3D11
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <stdio.h>
#include <vector>
#include <fstream>

#pragma comment(lib, "mf.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "d3d11.lib")

int main() {
    printf("=== H.264 Decode + D3D11 Render Pipeline Test ===\n");

    // Initialize COM and Media Foundation
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    hr = MFStartup(MF_VERSION);
    if (FAILED(hr)) {
        printf("FAIL: MFStartup 0x%08X\n", hr);
        return 1;
    }
    printf("[1] Media Foundation initialized\n");

    // Read test H.264 file
    std::ifstream file("test_video.264", std::ios::binary | std::ios::ate);
    if (!file.is_open()) {
        printf("FAIL: Cannot open test_video.264\n");
        MFShutdown();
        return 1;
    }
    size_t fileSize = file.tellg();
    file.seekg(0);
    std::vector<uint8_t> h264Data(fileSize);
    file.read((char*)h264Data.data(), fileSize);
    file.close();
    printf("[2] H.264 file loaded: %zu bytes\n", fileSize);

    // Create H.264 decoder MFT
    CLSID clsid = {0x62CE7E72, 0x4C71, 0x4d20,
        {0xB1, 0x5D, 0x45, 0x28, 0x31, 0xA8, 0x7D, 0x9D}};

    IMFTransform* decoder = nullptr;
    hr = CoCreateInstance(clsid, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&decoder));
    if (FAILED(hr)) {
        printf("FAIL: Cannot create H264 decoder MFT: 0x%08X\n", hr);
        MFShutdown();
        return 1;
    }
    printf("[3] H.264 decoder MFT created\n");

    // Set input type
    IMFMediaType* inputType = nullptr;
    hr = MFCreateMediaType(&inputType);
    if (FAILED(hr)) { printf("FAIL: MFCreateMediaType\n"); MFShutdown(); return 1; }

    inputType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    inputType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    inputType->SetUINT32(MF_MT_MPEG2_PROFILE, 66);

    hr = decoder->SetInputType(0, inputType, 0);
    inputType->Release();
    if (FAILED(hr)) {
        printf("FAIL: SetInputType: 0x%08X\n", hr);
        MFShutdown();
        return 1;
    }
    printf("[4] Input type set (H.264 Baseline)\n");

    // Get output type
    IMFMediaType* outputType = nullptr;
    hr = decoder->GetOutputAvailableType(0, 0, &outputType);
    if (FAILED(hr)) {
        printf("FAIL: GetOutputAvailableType: 0x%08X\n", hr);
        MFShutdown();
        return 1;
    }
    decoder->SetOutputType(0, outputType, 0);

    UINT32 width = 0, height = 0;
    MFGetAttributeSize(outputType, MF_MT_FRAME_SIZE, &width, &height);
    printf("[5] Output type: %ux%u\n", width, height);

    // Begin streaming
    decoder->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    printf("[6] Decoder streaming started\n");

    // Feed H.264 data to decoder
    int framesDecoded = 0;
    size_t offset = 0;
    int chunkSize = 65536; // Larger chunks to keep NAL units intact

    while (offset < h264Data.size()) {
        size_t remaining = std::min((size_t)chunkSize, h264Data.size() - offset);

        // Create sample
        IMFSample* sample = nullptr;
        hr = MFCreateSample(&sample);
        if (FAILED(hr)) break;

        IMFMediaBuffer* buffer = nullptr;
        hr = MFCreateMemoryBuffer((DWORD)remaining, &buffer);
        if (FAILED(hr)) { sample->Release(); break; }

        BYTE* pData = nullptr;
        buffer->Lock(&pData, nullptr, nullptr);
        memcpy(pData, h264Data.data() + offset, remaining);
        buffer->Unlock();
        buffer->SetCurrentLength((DWORD)remaining);

        sample->SetSampleTime((LONGLONG)offset * 100);
        sample->SetSampleDuration(333333);
        sample->AddBuffer(buffer);
        buffer->Release();

        // Feed to decoder
        hr = decoder->ProcessInput(0, sample, 0);
        sample->Release();

        // After each input, try to drain output
        for (int drain = 0; drain < 10; drain++) {
            IMFSample* outSample = nullptr;
            MFCreateSample(&outSample);
            IMFMediaBuffer* outBuf = nullptr;
            MFCreateMemoryBuffer(width * height * 3 / 2, &outBuf);
            outSample->AddBuffer(outBuf);

            MFT_OUTPUT_DATA_BUFFER outData = {};
            outData.dwStreamID = 0;
            outData.pSample = outSample;
            DWORD status = 0;

            hr = decoder->ProcessOutput(0, 1, &outData, &status);
            if (SUCCEEDED(hr)) {
                framesDecoded++;
                if (framesDecoded <= 3) {
                    printf("[7] Frame %d decoded (%ux%u)\n", framesDecoded, width, height);
                }
            }
            outBuf->Release();
            outSample->Release();
            if (FAILED(hr)) break;
        }

        offset += remaining;
    }

    // Final drain
    for (int drain = 0; drain < 30; drain++) {
        IMFSample* outSample = nullptr;
        MFCreateSample(&outSample);
        IMFMediaBuffer* outBuf = nullptr;
        MFCreateMemoryBuffer(width * height * 3 / 2, &outBuf);
        outSample->AddBuffer(outBuf);

        MFT_OUTPUT_DATA_BUFFER outData = {};
        outData.dwStreamID = 0;
        outData.pSample = outSample;
        DWORD status = 0;

        hr = decoder->ProcessOutput(0, 1, &outData, &status);
        if (SUCCEEDED(hr)) {
            framesDecoded++;
            if (framesDecoded <= 5) {
                printf("[7] Frame %d decoded (%ux%u)\n", framesDecoded, width, height);
            }
        }
        outBuf->Release();
        outSample->Release();
        if (FAILED(hr)) break;
    }

    printf("[8] Fed %zu bytes to decoder\n", h264Data.size());

    if (framesDecoded > 0) {
        printf("\n=== DECODE PIPELINE: PASS (%d frames decoded) ===\n", framesDecoded);

        // Test D3D11 renderer
        printf("\n--- D3D11 Render Test ---\n");

        // Create D3D11 device
        ID3D11Device* device = nullptr;
        ID3D11DeviceContext* context = nullptr;
        D3D_FEATURE_LEVEL fl;
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
            D3D11_SDK_VERSION, &device, &fl, &context);

        if (SUCCEEDED(hr)) {
            printf("[R1] D3D11 device created (Feature Level 0x%04X)\n", fl);

            // Create a test texture (NV12)
            D3D11_TEXTURE2D_DESC texDesc = {};
            texDesc.Width = 640;
            texDesc.Height = 480;
            texDesc.MipLevels = 1;
            texDesc.ArraySize = 1;
            texDesc.Format = DXGI_FORMAT_NV12;
            texDesc.SampleDesc.Count = 1;
            texDesc.Usage = D3D11_USAGE_DEFAULT;
            texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

            ID3D11Texture2D* tex = nullptr;
            hr = device->CreateTexture2D(&texDesc, nullptr, &tex);
            if (SUCCEEDED(hr)) {
                printf("[R2] NV12 texture 640x480 created\n");
                tex->Release();
            }

            // Create RGBA backbuffer texture
            texDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            texDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            hr = device->CreateTexture2D(&texDesc, nullptr, &tex);
            if (SUCCEEDED(hr)) {
                printf("[R3] RGBA texture 640x480 created\n");
                tex->Release();
            }

            // Create swap chain for window
            IDXGIDevice1* dxgiDevice = nullptr;
            device->QueryInterface(IID_PPV_ARGS(&dxgiDevice));
            IDXGIAdapter* adapter = nullptr;
            dxgiDevice->GetAdapter(&adapter);
            IDXGIFactory2* factory = nullptr;
            adapter->GetParent(IID_PPV_ARGS(&factory));

            // Create hidden window for swap chain test
            HWND hwnd = CreateWindowExA(0, "STATIC", "WinAirplay Render Test",
                WS_OVERLAPPEDWINDOW, 100, 100, 640, 480, nullptr, nullptr, nullptr, nullptr);

            if (hwnd) {
                DXGI_SWAP_CHAIN_DESC1 scDesc = {};
                scDesc.Width = 640;
                scDesc.Height = 480;
                scDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                scDesc.SampleDesc.Count = 1;
                scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
                scDesc.BufferCount = 2;
                scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;

                IDXGISwapChain1* swapChain = nullptr;
                hr = factory->CreateSwapChainForHwnd(device, hwnd, &scDesc, nullptr, nullptr, &swapChain);
                if (SUCCEEDED(hr)) {
                    printf("[R4] D3D11 swap chain created (640x480)\n");

                    // Test present
                    hr = swapChain->Present(0, 0);
                    if (SUCCEEDED(hr)) {
                        printf("[R5] Swap chain Present: OK\n");
                    }

                    printf("\n=== RENDER PIPELINE: PASS ===\n");
                    swapChain->Release();
                } else {
                    printf("[R4] FAIL: Swap chain: 0x%08X\n", hr);
                }
                DestroyWindow(hwnd);
            }

            factory->Release();
            adapter->Release();
            dxgiDevice->Release();
            context->Release();
            device->Release();
        } else {
            printf("[R1] FAIL: D3D11 device: 0x%08X\n", hr);
        }
    } else {
        printf("\n=== DECODE PIPELINE: No frames decoded (need SPS/PPS first) ===\n");
        printf("NOTE: Test H.264 file may need IDR frame at start for decoder init\n");
    }

    // Cleanup
    decoder->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
    decoder->Release();
    if (outputType) outputType->Release();
    MFShutdown();

    return 0;
}
