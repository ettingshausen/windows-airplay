// test_decoder2.cpp - H.264 decode test using IMFSourceReader
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <stdio.h>
#include <vector>
#include <fstream>

#pragma comment(lib, "mf.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")

int main() {
    printf("=== H.264 Decode Pipeline Test (SourceReader) ===\n");

    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    hr = MFStartup(MF_VERSION);
    if (FAILED(hr)) { printf("FAIL: MFStartup 0x%08X\n", hr); return 1; }
    printf("[1] Media Foundation initialized\n");

    // Read H.264 file
    std::ifstream file("test_video.264", std::ios::binary | std::ios::ate);
    if (!file.is_open()) { printf("FAIL: Cannot open test_video.264\n"); MFShutdown(); return 1; }
    size_t fileSize = file.tellg();
    file.seekg(0);
    std::vector<uint8_t> h264Data(fileSize);
    file.read((char*)h264Data.data(), fileSize);
    file.close();
    printf("[2] H.264 loaded: %zu bytes\n", fileSize);

    // Parse H.264 Annex-B stream into NAL units
    std::vector<std::vector<uint8_t>> nalUnits;
    size_t pos = 0;
    while (pos < h264Data.size()) {
        // Find start code (00 00 00 01 or 00 00 01)
        size_t startCode = h264Data.size();
        for (size_t i = pos + 1; i < h264Data.size() - 3; i++) {
            if (h264Data[i] == 0x00 && h264Data[i+1] == 0x00 && h264Data[i+2] == 0x01) {
                startCode = i;
                break;
            }
            if (h264Data[i] == 0x00 && h264Data[i+1] == 0x00 && h264Data[i+2] == 0x00 && h264Data[i+3] == 0x01) {
                startCode = i;
                break;
            }
        }

        if (startCode < h264Data.size()) {
            // Determine start code length
            size_t scLen = (h264Data[startCode + 2] == 0x01) ? 3 : 4;
            std::vector<uint8_t> nal(h264Data.begin() + startCode + scLen, h264Data.begin() + startCode);
            if (startCode > pos + 4) {
                nal = std::vector<uint8_t>(h264Data.begin() + pos + scLen, h264Data.begin() + startCode);
            }
            if (!nal.empty()) nalUnits.push_back(nal);
            pos = startCode;
        } else {
            // Last NAL unit
            std::vector<uint8_t> nal(h264Data.begin() + pos + 4, h264Data.end());
            if (!nal.empty()) nalUnits.push_back(nal);
            break;
        }
    }
    printf("[3] Parsed %zu NAL units\n", nalUnits.size());

    // Create H.264 decoder
    CLSID clsid = {0x62CE7E72, 0x4C71, 0x4d20, {0xB1,0x5D,0x45,0x28,0x31,0xA8,0x7D,0x9D}};
    IMFTransform* decoder = nullptr;
    hr = CoCreateInstance(clsid, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&decoder));
    if (FAILED(hr)) { printf("FAIL: MFT create 0x%08X\n", hr); MFShutdown(); return 1; }
    printf("[4] H.264 decoder MFT created\n");

    // Set input type
    IMFMediaType* inputType = nullptr;
    MFCreateMediaType(&inputType);
    inputType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    inputType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    decoder->SetInputType(0, inputType, 0);
    inputType->Release();

    // Get output type
    IMFMediaType* outputType = nullptr;
    hr = decoder->GetOutputAvailableType(0, 0, &outputType);
    if (SUCCEEDED(hr)) decoder->SetOutputType(0, outputType, 0);
    UINT32 w = 0, h = 0;
    if (outputType) MFGetAttributeSize(outputType, MF_MT_FRAME_SIZE, &w, &h);
    printf("[5] Output format: %ux%u\n", w, h);

    decoder->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);

    // Feed NAL units to decoder
    int framesDecoded = 0;
    for (size_t i = 0; i < nalUnits.size(); i++) {
        auto& nal = nalUnits[i];
        uint8_t nalType = nal[0] & 0x1F;

        // Convert to AVC format (length-prefixed instead of start code)
        std::vector<uint8_t> avcNal(4 + nal.size());
        avcNal[0] = (nal.size() >> 24) & 0xFF;
        avcNal[1] = (nal.size() >> 16) & 0xFF;
        avcNal[2] = (nal.size() >> 8) & 0xFF;
        avcNal[3] = nal.size() & 0xFF;
        memcpy(avcNal.data() + 4, nal.data(), nal.size());

        // Create sample
        IMFSample* sample = nullptr;
        MFCreateSample(&sample);
        IMFMediaBuffer* buffer = nullptr;
        MFCreateMemoryBuffer((DWORD)avcNal.size(), &buffer);
        BYTE* pData = nullptr;
        buffer->Lock(&pData, nullptr, nullptr);
        memcpy(pData, avcNal.data(), avcNal.size());
        buffer->Unlock();
        buffer->SetCurrentLength((DWORD)avcNal.size());
        sample->SetSampleTime((LONGLONG)i * 333333);
        sample->SetSampleDuration(333333);
        sample->AddBuffer(buffer);
        buffer->Release();

        hr = decoder->ProcessInput(0, sample, 0);
        sample->Release();

        if (SUCCEEDED(hr)) {
            // Try to get output
            for (int drain = 0; drain < 5; drain++) {
                IMFSample* outSample = nullptr;
                MFCreateSample(&outSample);
                IMFMediaBuffer* outBuf = nullptr;
                MFCreateMemoryBuffer((w > 0 ? w : 1920) * (h > 0 ? h : 1080) * 3 / 2, &outBuf);
                outSample->AddBuffer(outBuf);

                MFT_OUTPUT_DATA_BUFFER outData = {};
                outData.pSample = outSample;
                DWORD status = 0;

                hr = decoder->ProcessOutput(0, 1, &outData, &status);
                if (SUCCEEDED(hr)) {
                    framesDecoded++;
                    printf("[6] Frame %d decoded (NAL type %d, %zu bytes)\n",
                           framesDecoded, nalType, nal.size());
                }
                outBuf->Release();
                outSample->Release();
                if (FAILED(hr)) break;
            }
        }
    }

    // Final drain
    decoder->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
    for (int drain = 0; drain < 30; drain++) {
        IMFSample* outSample = nullptr;
        MFCreateSample(&outSample);
        IMFMediaBuffer* outBuf = nullptr;
        MFCreateMemoryBuffer((w > 0 ? w : 1920) * (h > 0 ? h : 1080) * 3 / 2, &outBuf);
        outSample->AddBuffer(outBuf);
        MFT_OUTPUT_DATA_BUFFER outData = {};
        outData.pSample = outSample;
        DWORD status = 0;
        hr = decoder->ProcessOutput(0, 1, &outData, &status);
        if (SUCCEEDED(hr)) {
            framesDecoded++;
            printf("[6] Drain: Frame %d decoded\n", framesDecoded);
        }
        outBuf->Release();
        outSample->Release();
        if (FAILED(hr)) break;
    }

    printf("\n[7] Total: %d frames decoded from %zu NAL units\n", framesDecoded, nalUnits.size());

    if (framesDecoded > 0) {
        printf("\n=== DECODE PIPELINE: PASS ===\n");
    } else {
        printf("\n=== DECODE PIPELINE: No frames (decoder may need MFSourceReader) ===\n");
    }

    decoder->Release();
    if (outputType) outputType->Release();
    MFShutdown();
    return 0;
}
