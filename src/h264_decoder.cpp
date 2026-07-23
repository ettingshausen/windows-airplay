// h264_decoder.cpp - H.264 decoding using Media Foundation MFT
#include "h264_decoder.h"
#include "utils.h"

#include <guiddef.h>
#include <wmcodecdsp.h>
#include <mferror.h>
#include <evr.h>

// Media Foundation H.264 decoder CLSID
// {62CE7E72-4C71-4d20-B15D-452831A87D9D} - MSMPE Decoder
// {42061AF2-58A1-4031-BCF3-218A1A62D532} - HW H.264

bool H264Decoder::Initialize(ID3D11Device* d3dDevice) {
    HRESULT hr = MFStartup(MF_VERSION);
    if (FAILED(hr)) {
        LOG_ERROR("MFStartup failed: 0x%08X", hr);
        return false;
    }

    // Try hardware decoder first
    if (d3dDevice && InitializeHardwareDecoder(d3dDevice)) {
        LOG_INFO("H264: Using hardware decoder");
        hardwareMode_ = true;
        initialized_ = true;
        return true;
    }

    // Fallback to software decoder
    if (InitializeSoftwareDecoder()) {
        LOG_INFO("H264: Using software decoder");
        hardwareMode_ = false;
        initialized_ = true;
        return true;
    }

    LOG_ERROR("H264: Failed to initialize any decoder");
    MFShutdown();
    return false;
}

bool H264Decoder::InitializeSoftwareDecoder() {
    HRESULT hr;

    // Create the H.264 decoder MFT
    // CLSID_CMSH264DecoderMFT = {62CE7E72-4C71-4d20-B15D-452831A87D9D}
    CLSID clsidDecoder = {0x62CE7E72, 0x4C71, 0x4d20,
        {0xB1, 0x5D, 0x45, 0x28, 0x31, 0xA8, 0x7D, 0x9D}};

    hr = CoCreateInstance(clsidDecoder, nullptr, CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(&decoder_));
    if (FAILED(hr)) {
        LOG_ERROR("Failed to create H264 decoder MFT: 0x%08X", hr);
        return false;
    }

    // Set input type (H.264)
    IMFMediaType* inputType = nullptr;
    hr = MFCreateMediaType(&inputType);
    if (FAILED(hr)) return false;

    inputType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    inputType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    inputType->SetUINT32(MF_MT_MPEG2_PROFILE, 66); // eAVEncH264VProfile_Base = 66

    hr = decoder_->SetInputType(0, inputType, 0);
    inputType->Release();
    if (FAILED(hr)) {
        LOG_ERROR("Failed to set input type: 0x%08X", hr);
        return false;
    }

    // Set output type (NV12)
    IMFMediaType* outType = nullptr;
    hr = MFCreateMediaType(&outType);
    if (FAILED(hr)) return false;

    outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    outType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);

    hr = decoder_->SetOutputType(0, outType, 0);
    if (SUCCEEDED(hr)) {
        outputType_ = outType;
    } else {
        // Let decoder choose output type
        outType->Release();
        hr = decoder_->GetOutputAvailableType(0, 0, &outputType_);
        if (FAILED(hr)) {
            LOG_ERROR("Failed to get output type: 0x%08X", hr);
            return false;
        }
    }

    // Send MFT_MESSAGE_NOTIFY_BEGIN_STREAMING
    decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);

    return true;
}

bool H264Decoder::InitializeHardwareDecoder(ID3D11Device* d3dDevice) {
    // Try to enumerate and find a hardware H.264 decoder
    HRESULT hr;

    // Enumerate MFTs for H.264 video decoding
    IMFActivate** ppActivate = nullptr;
    UINT32 count = 0;

    MFT_REGISTER_TYPE_INFO inputInfo = { MFMediaType_Video, MFVideoFormat_H264 };
    MFT_REGISTER_TYPE_INFO outputInfo = { MFMediaType_Video, MFVideoFormat_NV12 };

    hr = MFTEnumEx(
        MFT_CATEGORY_VIDEO_DECODER,
        MFT_ENUM_FLAG_HARDWARE,
        &inputInfo,
        &outputInfo,
        &ppActivate,
        &count);

    if (FAILED(hr) || count == 0) {
        LOG_WARN("No hardware H264 decoder found");
        return false;
    }

    // Activate the first hardware decoder
    hr = ppActivate[0]->ActivateObject(IID_PPV_ARGS(&decoder_));

    for (UINT32 i = 0; i < count; i++) {
        ppActivate[i]->Release();
    }
    CoTaskMemFree(ppActivate);

    if (FAILED(hr)) {
        LOG_ERROR("Failed to activate HW decoder: 0x%08X", hr);
        return false;
    }

    // Set input/output types (same as software)
    IMFMediaType* inputType = nullptr;
    hr = MFCreateMediaType(&inputType);
    if (SUCCEEDED(hr)) {
        inputType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        inputType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        decoder_->SetInputType(0, inputType, 0);
        inputType->Release();
    }

    hr = decoder_->GetOutputAvailableType(0, 0, &outputType_);
    if (FAILED(hr)) return false;

    decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    return true;
}

bool H264Decoder::FeedData(const uint8_t* data, size_t len, int64_t timestamp) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_ || !decoder_) return false;

    currentTimestamp_ = timestamp;

    // Create a media sample
    IMFSample* sample = nullptr;
    HRESULT hr = MFCreateSample(&sample);
    if (FAILED(hr)) return false;

    // Create a media buffer
    IMFMediaBuffer* buffer = nullptr;
    hr = MFCreateMemoryBuffer((DWORD)len, &buffer);
    if (FAILED(hr)) {
        sample->Release();
        return false;
    }

    // Copy data into buffer
    BYTE* pBuffer = nullptr;
    DWORD cbMaxLength = 0, cbCurrentLength = 0;
    hr = buffer->Lock(&pBuffer, &cbMaxLength, &cbCurrentLength);
    if (FAILED(hr)) {
        buffer->Release();
        sample->Release();
        return false;
    }

    memcpy(pBuffer, data, len);
    buffer->Unlock();
    buffer->SetCurrentLength((DWORD)len);

    // Set sample time
    sample->SetSampleTime(timestamp * 100); // Convert to 100ns units
    sample->SetSampleDuration(333333); // ~30fps

    // Add buffer to sample
    sample->AddBuffer(buffer);
    buffer->Release();

    // Feed to decoder
    hr = decoder_->ProcessInput(0, sample, 0);
    sample->Release();

    if (FAILED(hr)) {
        // MFT might need more data or need output to be drained
        if (hr == MF_E_NOTACCEPTING) {
            // Drain output first
            ProcessOutput();
            return false;
        }
        LOG_WARN("ProcessInput failed: 0x%08X", hr);
        return false;
    }

    // Try to get output
    ProcessOutput();
    return true;
}

HRESULT H264Decoder::ProcessOutput() {
    if (!decoder_) return E_FAIL;

    MFT_OUTPUT_STREAM_INFO streamInfo = {};
    HRESULT hr = decoder_->GetOutputStreamInfo(0, &streamInfo);
    if (FAILED(hr)) return hr;

    // Create output sample
    IMFSample* outputSample = nullptr;
    hr = MFCreateSample(&outputSample);
    if (FAILED(hr)) return hr;

    IMFMediaBuffer* outBuffer = nullptr;
    DWORD bufferSize = (streamInfo.cbSize > 0) ? streamInfo.cbSize : (1920 * 1080 * 3 / 2);
    hr = MFCreateMemoryBuffer(bufferSize, &outBuffer);
    if (FAILED(hr)) {
        outputSample->Release();
        return hr;
    }

    outputSample->AddBuffer(outBuffer);

    MFT_OUTPUT_DATA_BUFFER outputData = {};
    outputData.dwStreamID = 0;
    outputData.pSample = outputSample;
    outputData.dwStatus = 0;

    DWORD processStatus = 0;
    hr = decoder_->ProcessOutput(0, 1, &outputData, &processStatus);

    if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
        outBuffer->Release();
        outputSample->Release();
        return S_OK; // Normal - need more input
    }

    if (SUCCEEDED(hr)) {
        // We got a decoded frame
        LONGLONG sampleTime = 0;
        outputSample->GetSampleTime(&sampleTime);

        // Get the decoded data
        BYTE* pData = nullptr;
        DWORD dataLen = 0;
        hr = outBuffer->Lock(&pData, nullptr, &dataLen);

        if (SUCCEEDED(hr) && dataLen > 0) {
            // Get output media type for dimensions
            UINT32 width = 1920, height = 1080;
            MFGetAttributeSize(outputType_, MF_MT_FRAME_SIZE, &width, &height);

            auto* frame = new DecodedFrame();
            frame->width = width;
            frame->height = height;
            frame->stride = width;
            frame->timestamp = sampleTime / 100; // Back to ms
            frame->data = new uint8_t[dataLen];
            memcpy(frame->data, pData, dataLen);
            frame->isHardware = false;

            outputQueue_.push(frame);
        }

        outBuffer->Unlock();
    }

    outBuffer->Release();
    outputSample->Release();
    return hr;
}

DecodedFrame* H264Decoder::GetFrame() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (outputQueue_.empty()) return nullptr;
    auto* frame = outputQueue_.front();
    outputQueue_.pop();
    return frame;
}

void H264Decoder::Flush() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (decoder_) {
        decoder_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
    }
    // Clear output queue
    while (!outputQueue_.empty()) {
        delete outputQueue_.front();
        outputQueue_.pop();
    }
}

void H264Decoder::Shutdown() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (decoder_) {
        decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        decoder_->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
        decoder_->Release();
        decoder_ = nullptr;
    }
    if (outputType_) {
        outputType_->Release();
        outputType_ = nullptr;
    }
    while (!outputQueue_.empty()) {
        delete outputQueue_.front();
        outputQueue_.pop();
    }
    if (initialized_) {
        MFShutdown();
        initialized_ = false;
    }
}
