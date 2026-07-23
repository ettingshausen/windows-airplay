// audio_output.h - WASAPI audio output
#pragma once
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <stdint.h>
#include <vector>
#include <mutex>

#pragma comment(lib, "ole32.lib")

class AudioOutput {
public:
    AudioOutput() = default;
    ~AudioOutput() { Shutdown(); }

    // Initialize WASAPI audio output
    bool Initialize(int sampleRate = 44100, int channels = 2, int bitsPerSample = 16);

    // Write PCM audio data
    bool WriteAudio(const uint8_t* data, size_t len);

    // Get the number of bytes that can be written without blocking
    size_t AvailableSpace();

    void Pause();
    void Resume();
    void Shutdown();

    bool IsInitialized() const { return initialized_; }

private:
    IMMDeviceEnumerator* enumerator_ = nullptr;
    IMMDevice* device_ = nullptr;
    IAudioClient* audioClient_ = nullptr;
    IAudioRenderClient* renderClient_ = nullptr;
    WAVEFORMATEX format_ = {};
    UINT32 bufferFrameCount_ = 0;
    bool initialized_ = false;
    std::mutex mutex_;
};
