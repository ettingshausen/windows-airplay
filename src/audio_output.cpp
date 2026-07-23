// audio_output.cpp - WASAPI audio output implementation
#include "audio_output.h"
#include "utils.h"

bool AudioOutput::Initialize(int sampleRate, int channels, int bitsPerSample) {
    HRESULT hr;

    hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    // Ignore RPC_E_CHANGED_MODE - COM already initialized

    hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr,
        CLSCTX_ALL, IID_PPV_ARGS(&enumerator_));
    if (FAILED(hr)) {
        LOG_ERROR("Failed to create MMDeviceEnumerator: 0x%08X", hr);
        return false;
    }

    // Get default audio renderer
    hr = enumerator_->GetDefaultAudioEndpoint(eRender, eConsole, &device_);
    if (FAILED(hr)) {
        LOG_ERROR("Failed to get default audio endpoint: 0x%08X", hr);
        return false;
    }

    // Activate audio client
    hr = device_->Activate(__uuidof(IAudioClient), CLSCTX_ALL,
        nullptr, (void**)&audioClient_);
    if (FAILED(hr)) {
        LOG_ERROR("Failed to activate audio client: 0x%08X", hr);
        return false;
    }

    // Get mix format
    WAVEFORMATEX* mixFormat = nullptr;
    hr = audioClient_->GetMixFormat(&mixFormat);
    if (FAILED(hr)) {
        LOG_ERROR("Failed to get mix format: 0x%08X", hr);
        return false;
    }

    // Use our format if compatible, otherwise use mix format
    format_.wFormatTag = WAVE_FORMAT_PCM;
    format_.nChannels = channels;
    format_.nSamplesPerSec = sampleRate;
    format_.wBitsPerSample = bitsPerSample;
    format_.nBlockAlign = (channels * bitsPerSample) / 8;
    format_.nAvgBytesPerSec = sampleRate * format_.nBlockAlign;
    format_.cbSize = 0;

    // Initialize in shared mode
    REFERENCE_TIME bufferDuration = 10000000; // 1 second buffer
    hr = audioClient_->Initialize(
        AUDCLNT_SHAREMODE_SHARED,
        AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
        bufferDuration, 0, &format_, nullptr);

    if (FAILED(hr)) {
        LOG_WARN("Audio init with requested format failed (0x%08X), using mix format", hr);
        // Use the mix format instead
        memcpy(&format_, mixFormat, sizeof(WAVEFORMATEX));
        hr = audioClient_->Initialize(
            AUDCLNT_SHAREMODE_SHARED, 0,
            bufferDuration, 0, mixFormat, nullptr);
        if (FAILED(hr)) {
            LOG_ERROR("Audio init with mix format also failed: 0x%08X", hr);
            CoTaskMemFree(mixFormat);
            return false;
        }
    }

    CoTaskMemFree(mixFormat);

    // Get buffer size
    hr = audioClient_->GetBufferSize(&bufferFrameCount_);
    if (FAILED(hr)) return false;

    // Get render client
    hr = audioClient_->GetService(__uuidof(IAudioRenderClient),
        (void**)&renderClient_);
    if (FAILED(hr)) return false;

    // Start the audio stream
    hr = audioClient_->Start();
    if (FAILED(hr)) {
        LOG_ERROR("AudioClient Start failed: 0x%08X", hr);
        return false;
    }

    initialized_ = true;
    LOG_INFO("Audio: Initialized %d Hz, %d channels, %d-bit, buffer %u frames",
             sampleRate, channels, bitsPerSample, bufferFrameCount_);
    return true;
}

bool AudioOutput::WriteAudio(const uint8_t* data, size_t len) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_ || !renderClient_) return false;

    // Get number of padding frames
    UINT32 padding = 0;
    HRESULT hr = audioClient_->GetCurrentPadding(&padding);
    if (FAILED(hr)) return false;

    // Calculate available frames
    UINT32 availableFrames = bufferFrameCount_ - padding;
    UINT32 framesToWrite = (UINT32)(len / format_.nBlockAlign);
    if (framesToWrite > availableFrames) {
        framesToWrite = availableFrames;
    }

    if (framesToWrite == 0) return true; // Buffer full, skip

    // Get buffer
    BYTE* pData = nullptr;
    hr = renderClient_->GetBuffer(framesToWrite, &pData);
    if (FAILED(hr)) return false;

    // Copy audio data
    size_t bytesToWrite = framesToWrite * format_.nBlockAlign;
    memcpy(pData, data, bytesToWrite);

    // Release buffer
    hr = renderClient_->ReleaseBuffer(framesToWrite, 0);
    return SUCCEEDED(hr);
}

size_t AudioOutput::AvailableSpace() {
    if (!initialized_ || !audioClient_) return 0;

    UINT32 padding = 0;
    audioClient_->GetCurrentPadding(&padding);
    UINT32 available = bufferFrameCount_ - padding;
    return available * format_.nBlockAlign;
}

void AudioOutput::Pause() {
    if (audioClient_) audioClient_->Stop();
}

void AudioOutput::Resume() {
    if (audioClient_) audioClient_->Start();
}

void AudioOutput::Shutdown() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (audioClient_) { audioClient_->Stop(); audioClient_->Release(); audioClient_ = nullptr; }
    if (renderClient_) { renderClient_->Release(); renderClient_ = nullptr; }
    if (device_) { device_->Release(); device_ = nullptr; }
    if (enumerator_) { enumerator_->Release(); enumerator_ = nullptr; }
    initialized_ = false;
}
