// h264_decoder.cpp - Live H.264 decoding via ffmpeg subprocess (Annex-B in, NV12 out)
#include "h264_decoder.h"
#include "utils.h"

#include <mferror.h>
#include <wmcodecdsp.h>
#include <codecapi.h>
#include <process.h>
#include <cstdio>
#include <cstring>
#include <vector>
#include <string>
#include <thread>
#include <atomic>
#include <algorithm>
#include <cstring>

#pragma comment(lib, "wmcodecdspuuid.lib")

static IMFMediaType* FindNv12OutputType(IMFTransform* mft) {
    for (DWORD i = 0; i < 30; i++) {
        IMFMediaType* cand = nullptr;
        if (FAILED(mft->GetOutputAvailableType(0, i, &cand))) break;
        GUID sub = GUID_NULL;
        cand->GetGUID(MF_MT_SUBTYPE, &sub);
        if (sub == MFVideoFormat_NV12) return cand;
        cand->Release();
    }
    return nullptr;
}

bool H264Decoder::Initialize(ID3D11Device* d3dDevice) {
    if (initialized_) return true;
    std::lock_guard<std::mutex> lock(writeMutex_);
    if (d3dDevice_) { d3dDevice_->Release(); d3dDevice_ = nullptr; }
    d3dDevice_ = d3dDevice;
    if (d3dDevice_) d3dDevice_->AddRef();

    framesFed_.store(0);
    hwFallbackActive_.store(false);
    activeHardware_.store(false);
    initialized_ = true;

    if (requestedMode_.load() == 0 && d3dDevice_) {
        LOG_INFO("H264: decode mode hardware (D3D11VA MFT, GPU NV12 textures, zero-copy; software fallback ready)");
        return true; // MFT is created lazily once the first SPS gives the frame size
    }
    if (requestedMode_.load() == 0) {
        LOG_WARN("H264: no D3D11 device for hardware decode, using software fallback");
        hwFallbackActive_.store(true);
    }
    if (!StartFfmpegLocked()) {
        initialized_ = false;
        return false;
    }
    return true;
}

bool H264Decoder::InitializeHardwareDecoder(ID3D11Device*) { return false; }

void H264Decoder::ReleaseHardwareDecoderLocked() {
    if (mft_) {
        if (mftStreaming_) {
            mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
            mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
        }
        mft_->Release();
        mft_ = nullptr;
    }
    mftStreaming_ = false;
    mftWidth_ = 0;
    mftHeight_ = 0;
    activeHardware_.store(false);
}

bool H264Decoder::EnsureHardwareDecoderLocked() {
    int w = outWidth_.load();
    int h = outHeight_.load();
    if (mft_ && mftWidth_ == w && mftHeight_ == h) return true;
    if (mft_) ReleaseHardwareDecoderLocked();

    if (!d3dDevice_) {
        LOG_WARN("H264: hardware decode unavailable (no D3D11 device)");
        hwFallbackActive_.store(true);
        return false;
    }
    if (w <= 0 || h <= 0) return false;

    HRESULT hr = S_OK;
    if (!dxgiManager_) {
        hr = MFCreateDXGIDeviceManager(&dxgiResetToken_, &dxgiManager_);
        if (FAILED(hr) || !dxgiManager_) {
            LOG_WARN("H264: MFCreateDXGIDeviceManager failed 0x%08X", (unsigned)hr);
            hwFallbackActive_.store(true);
            return false;
        }
    }
    hr = dxgiManager_->ResetDevice(d3dDevice_, dxgiResetToken_);
    if (FAILED(hr)) {
        LOG_WARN("H264: DXGI device manager ResetDevice failed 0x%08X", (unsigned)hr);
        hwFallbackActive_.store(true);
        return false;
    }

    hr = CoCreateInstance(CLSID_CMSH264DecoderMFT, nullptr, CLSCTX_INPROC_SERVER,
                          IID_PPV_ARGS(&mft_));
    if (FAILED(hr) || !mft_) {
        LOG_WARN("H264: create H264 decoder MFT failed 0x%08X", (unsigned)hr);
        hwFallbackActive_.store(true);
        return false;
    }

    // Low-latency mode is essential: without it the MFT buffers ~10-27 frames.
    if (IMFAttributes* attrs = nullptr; SUCCEEDED(mft_->GetAttributes(&attrs)) && attrs) {
        attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
        attrs->Release();
    }

    hr = mft_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, (ULONG_PTR)dxgiManager_);
    if (FAILED(hr)) {
        LOG_WARN("H264: MFT SET_D3D_MANAGER failed 0x%08X", (unsigned)hr);
        ReleaseHardwareDecoderLocked();
        hwFallbackActive_.store(true);
        return false;
    }

    IMFMediaType* inType = nullptr;
    MFCreateMediaType(&inType);
    inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    inType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    inType->SetUINT32(MF_MT_AVG_BITRATE, 20000000);
    MFSetAttributeSize(inType, MF_MT_FRAME_SIZE, (UINT32)w, (UINT32)h);
    MFSetAttributeRatio(inType, MF_MT_FRAME_RATE, 60, 1);
    MFSetAttributeRatio(inType, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    inType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    hr = mft_->SetInputType(0, inType, 0);
    inType->Release();
    if (FAILED(hr)) {
        LOG_WARN("H264: MFT SetInputType failed 0x%08X", (unsigned)hr);
        ReleaseHardwareDecoderLocked();
        hwFallbackActive_.store(true);
        return false;
    }

    IMFMediaType* outType = FindNv12OutputType(mft_);
    if (!outType) {
        LOG_WARN("H264: MFT has no NV12 output type");
        ReleaseHardwareDecoderLocked();
        hwFallbackActive_.store(true);
        return false;
    }
    hr = mft_->SetOutputType(0, outType, 0);
    outType->Release();
    if (FAILED(hr)) {
        LOG_WARN("H264: MFT SetOutputType failed 0x%08X", (unsigned)hr);
        ReleaseHardwareDecoderLocked();
        hwFallbackActive_.store(true);
        return false;
    }

    mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    mftStreaming_ = true;
    mftWidth_ = w;
    mftHeight_ = h;
    activeHardware_.store(true);
    hwFallbackActive_.store(false);
    LOG_INFO("H264: hardware D3D11VA MFT ready (%dx%d, GPU NV12 textures zero-copy)", w, h);
    return true;
}

bool H264Decoder::DecodeHardwareFrameLocked(const uint8_t* data, size_t len) {
    if (!mft_ || !data || len == 0) return false;

    IMFMediaBuffer* buf = nullptr;
    HRESULT hr = MFCreateMemoryBuffer((DWORD)len, &buf);
    if (FAILED(hr) || !buf) return false;
    BYTE* p = nullptr;
    hr = buf->Lock(&p, nullptr, nullptr);
    if (FAILED(hr) || !p) { buf->Release(); return false; }
    memcpy(p, data, len);
    buf->Unlock();
    buf->SetCurrentLength((DWORD)len);

    IMFSample* sample = nullptr;
    MFCreateSample(&sample);
    sample->AddBuffer(buf);
    buf->Release();
    LONGLONG ts = (LONGLONG)framesFed_.load() * 166667LL;
    sample->SetSampleTime(ts);
    sample->SetSampleDuration(166667);
    hr = mft_->ProcessInput(0, sample, 0);
    sample->Release();
    if (FAILED(hr)) {
        LOG_WARN("H264: hardware ProcessInput failed 0x%08X", (unsigned)hr);
        return false;
    }

    MFT_OUTPUT_STREAM_INFO osi = {};
    hr = mft_->GetOutputStreamInfo(0, &osi);
    if (FAILED(hr)) return false;

    for (int guard = 0; guard < 16; guard++) {
        MFT_OUTPUT_DATA_BUFFER odb = {};
        IMFSample* provided = nullptr;
        if (!(osi.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES)) {
            IMFMediaBuffer* ob = nullptr;
            MFCreateMemoryBuffer(osi.cbSize ? osi.cbSize : (DWORD)(mftWidth_ * mftHeight_ * 3 / 2), &ob);
            MFCreateSample(&provided);
            provided->AddBuffer(ob);
            ob->Release();
        }
        odb.dwStreamID = 0;
        odb.pSample = provided;
        DWORD status = 0;
        hr = mft_->ProcessOutput(0, 1, &odb, &status);
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
            if (provided) provided->Release();
            return true;
        }
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            if (odb.pSample) odb.pSample->Release();
            if (provided && odb.pSample != provided) provided->Release();
            IMFMediaType* newOut = FindNv12OutputType(mft_);
            if (!newOut) return false;
            hr = mft_->SetOutputType(0, newOut, 0);
            newOut->Release();
            if (FAILED(hr)) return false;
            mft_->GetOutputStreamInfo(0, &osi);
            continue;
        }
        if (FAILED(hr)) {
            LOG_WARN("H264: hardware ProcessOutput failed 0x%08X", (unsigned)hr);
            if (odb.pSample) odb.pSample->Release();
            if (provided && odb.pSample != provided) provided->Release();
            return false;
        }

        IMFSample* out = odb.pSample ? odb.pSample : provided;
        bool ok = true;
        if (out) {
            IMFMediaBuffer* mb = nullptr;
            if (SUCCEEDED(out->GetBufferByIndex(0, &mb)) && mb) {
                IMFDXGIBuffer* dxb = nullptr;
                if (SUCCEEDED(mb->QueryInterface(IID_PPV_ARGS(&dxb))) && dxb) {
                    ID3D11Texture2D* tex = nullptr;
                    UINT sub = 0;
                    if (SUCCEEDED(dxb->GetResource(IID_PPV_ARGS(&tex))) && tex) {
                        dxb->GetSubresourceIndex(&sub);
                        LARGE_INTEGER qpc = {};
                        QueryPerformanceCounter(&qpc);
                        auto* frame = new DecodedFrame();
                        frame->width = mftWidth_;
                        frame->height = mftHeight_;
                        frame->stride = 0;
                        frame->data = nullptr;
                        frame->isHardware = true;
                        frame->fullRange = sourceFullRange_.load();
                        frame->bt709 = sourceBt709_.load();
                        frame->texture = tex; // owns the reference returned by GetResource
                        frame->textureIndex = (int)sub;
                        frame->timestamp = (int64_t)qpc.QuadPart;
                        PublishDecodedFrame(frame);
                    } else {
                        ok = false;
                    }
                    dxb->Release();
                } else {
                    ok = false;
                }
                mb->Release();
            } else {
                ok = false;
            }
            out->Release();
        }
        if (provided && odb.pSample != provided) provided->Release();
        if (!ok) {
            LOG_WARN("H264: hardware frame did not expose a D3D11 NV12 texture");
            return false;
        }
    }
    return true;
}

// Caller holds writeMutex_. Spawns ffmpeg with the current target resolution and
// replays cached SPS/PPS so a restarted pipeline can decode the very next frame.
bool H264Decoder::StartFfmpegLocked() {
    SECURITY_ATTRIBUTES sa = { sizeof(sa), nullptr, TRUE };

    HANDLE inRead = nullptr, inWrite = nullptr;
    HANDLE outRead = nullptr, outWrite = nullptr;
    if (!CreatePipe(&inRead, &inWrite, &sa, 1024 * 1024)) {
        LOG_ERROR("H264: CreatePipe stdin failed %d", GetLastError());
        return false;
    }
    if (!CreatePipe(&outRead, &outWrite, &sa, 1024 * 1024)) {
        LOG_ERROR("H264: CreatePipe stdout failed %d", GetLastError());
        CloseHandle(inRead); CloseHandle(inWrite);
        return false;
    }
    SetHandleInformation(inWrite, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(outRead, HANDLE_FLAG_INHERIT, 0);

    // Resolve ffmpeg.exe on PATH
    wchar_t ffmpegPath[MAX_PATH] = {};
    if (!SearchPathW(nullptr, L"ffmpeg.exe", nullptr, MAX_PATH, ffmpegPath, nullptr)) {
        wcscpy_s(ffmpegPath, L"ffmpeg.exe");
    }

    int tw = targetWidth_.load();
    int th = targetHeight_.load();

    std::wstring cmd = std::wstring(L"\"") + ffmpegPath +
        L"\" -hide_banner -loglevel error -flags low_delay -threads 1 "
        L"-probesize 32 -analyzeduration 0 -f h264 -i pipe:0 ";
    if (tw > 0 && th > 0) {
        wchar_t filter[256] = {};
        swprintf(filter, 256,
                 L"-vf scale=%d:%d:force_original_aspect_ratio=decrease,"
                 L"pad=%d:%d:(ow-iw)/2:(oh-ih)/2:black -s %dx%d ",
                 tw, th, tw, th, tw, th);
        cmd += filter;
    }
    cmd += L"-f rawvideo -pix_fmt nv12 pipe:1";
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');

    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = inRead;
    si.hStdOutput = outWrite;
    HANDLE nul = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             &sa, OPEN_EXISTING, 0, nullptr);
    if (nul != INVALID_HANDLE_VALUE) si.hStdError = nul;

    PROCESS_INFORMATION pi = {};
    BOOL ok = CreateProcessW(ffmpegPath, cmdBuf.data(), nullptr, nullptr, TRUE,
                             0, nullptr, nullptr, &si, &pi);
    CloseHandle(inRead);
    CloseHandle(outWrite);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!ok) {
        LOG_ERROR("H264: Failed to start ffmpeg (%lu)", GetLastError());
        CloseHandle(inWrite); CloseHandle(outRead);
        return false;
    }

    ffInWrite_ = inWrite;
    ffOutRead_ = outRead;
    ffProcess_ = pi.hProcess;
    CloseHandle(pi.hThread);
    ffRunning_ = true;
    initialized_ = true;

    // ffmpeg needs parameter sets again after a pipeline restart.
    if (!cachedSpsPps_.empty()) {
        DWORD written = 0;
        WriteFile(ffInWrite_, cachedSpsPps_.data(), (DWORD)cachedSpsPps_.size(), &written, nullptr);
        LOG_INFO("H264: replayed %zu bytes of cached SPS/PPS to new ffmpeg process",
                 cachedSpsPps_.size());
    }

    {
        std::lock_guard<std::mutex> flock(feedMutex_);
        feedQueue_.clear();
        feedActive_ = true;
    }
    writerThread_ = std::thread(&H264Decoder::WriterLoop, this);

    if (tw > 0 && th > 0) {
        LOG_INFO("H264: ffmpeg decoder started (scaled NV12 %dx%d)", tw, th);
    } else {
        LOG_INFO("H264: ffmpeg decoder started (native resolution NV12)");
    }
    readerThread_ = std::thread(&H264Decoder::ReaderLoop, this);
    return true;
}

// Caller holds writeMutex_.
void H264Decoder::StopFfmpegLocked() {
    ffRunning_ = false;
    {
        std::lock_guard<std::mutex> flock(feedMutex_);
        feedActive_ = false;
        feedQueue_.clear();
    }
    feedCv_.notify_all();

    // Terminate ffmpeg first: this closes both pipe ends so a writer blocked in
    // WriteFile and the reader blocked in ReadFile return immediately.
    if (ffProcess_) {
        if (WaitForSingleObject(ffProcess_, 100) == WAIT_TIMEOUT) {
            TerminateProcess(ffProcess_, 0);
            WaitForSingleObject(ffProcess_, 500);
        }
    }
    if (writerThread_.joinable()) writerThread_.join();
    if (readerThread_.joinable()) readerThread_.join();
    if (ffInWrite_) {
        CloseHandle(ffInWrite_);
        ffInWrite_ = nullptr;
    }
    if (ffProcess_) {
        CloseHandle(ffProcess_);
        ffProcess_ = nullptr;
    }
    if (ffOutRead_) {
        CloseHandle(ffOutRead_);
        ffOutRead_ = nullptr;
    }
}

void H264Decoder::SetTargetResolution(int width, int height) {
    if (width < 0 || height < 0) return;
    if (width == 0 || height == 0) { width = 0; height = 0; }

    std::lock_guard<std::mutex> lock(writeMutex_);
    if (targetWidth_.load() == width && targetHeight_.load() == height) return;

    targetWidth_.store(width);
    targetHeight_.store(height);
    if (width > 0 && height > 0) {
        LOG_INFO("H264: output target set to %dx%d", width, height);
    } else {
        LOG_INFO("H264: output target set to native source resolution");
    }

    if (initialized_) {
        if (requestedMode_.load() == 0 && !hwFallbackActive_.load()) {
            // Hardware path renders with GPU scaling; re-create MFT on next frame.
            ReleaseHardwareDecoderLocked();
            std::lock_guard<std::mutex> qlock(mutex_);
            while (!outputQueue_.empty()) {
                delete outputQueue_.front();
                outputQueue_.pop_front();
            }
        } else {
            StopFfmpegLocked();
            {
                std::lock_guard<std::mutex> qlock(mutex_);
                while (!outputQueue_.empty()) {
                    delete outputQueue_.front();
                    outputQueue_.pop_front();
                }
            }
            if (!StartFfmpegLocked()) {
                LOG_ERROR("H264: failed to restart ffmpeg for new target resolution");
            }
        }
    }
}

// ---- Minimal H.264 SPS parser (for native resolution) ----
namespace {
class BitReader {
public:
    BitReader(const uint8_t* d, size_t n) : d_(d), n_(n) {}
    int ReadBit() {
        if (bitPos_ >= n_ * 8) return 0;
        int b = (d_[bitPos_ >> 3] >> (7 - (bitPos_ & 7))) & 1;
        bitPos_++;
        return b;
    }
    uint32_t ReadBits(int n) {
        uint32_t v = 0;
        for (int i = 0; i < n; i++) v = (v << 1) | (uint32_t)ReadBit();
        return v;
    }
    int ReadUE() {
        int zeros = 0;
        while (ReadBit() == 0 && zeros < 31) zeros++;
        if (zeros >= 31) return -1;
        if (zeros == 0) return 0;
        return (int)((1u << zeros) - 1u + ReadBits(zeros));
    }
    int ReadSE() {
        int ue = ReadUE();
        if (ue <= 0) return ue;
        return (ue & 1) ? (ue + 1) / 2 : -(ue / 2);
    }
    size_t Pos() const { return bitPos_; }
    void SkipScalingList(int size) {
        int last = 8, next = 8;
        for (int j = 0; j < size; j++) {
            if (next != 0) {
                int delta = ReadSE();
                next = (last + delta + 256) % 256;
            }
            last = (next == 0) ? last : next;
        }
    }
private:
    const uint8_t* d_;
    size_t n_;
    size_t bitPos_ = 0;
};

struct H264ColorInfo {
    bool fullRange = true;
    bool videoSignalTypePresent = false;
    bool colourDescriptionPresent = false;
    int colourPrimaries = 2;
    int transferCharacteristics = 2;
    int matrixCoefficients = 2;
};

bool ParseH264SPS(const uint8_t* nal, size_t len, int& width, int& height,
                  H264ColorInfo* color = nullptr) {
    if (len < 4) return false;
    // Remove emulation prevention bytes (00 00 03 -> 00 00)
    std::vector<uint8_t> rbsp;
    rbsp.reserve(len);
    int zeros = 0;
    for (size_t i = 0; i < len; i++) {
        uint8_t b = nal[i];
        if (zeros >= 2 && b == 3) { zeros = 0; continue; }
        rbsp.push_back(b);
        zeros = (b == 0) ? zeros + 1 : 0;
    }
    BitReader br(rbsp.data(), rbsp.size());
    int profile = br.ReadBits(8);
    br.ReadBits(8); // constraint flags
    br.ReadBits(8); // level
    int spsId = br.ReadUE();
    if (spsId < 0) return false;

    int chromaFormatIdc = 1;
    bool separateColourPlane = false;
    if (profile == 100 || profile == 110 || profile == 122 || profile == 244 ||
        profile == 44 || profile == 83 || profile == 86 || profile == 118 ||
        profile == 128 || profile == 138 || profile == 139 || profile == 134 || profile == 135) {
        chromaFormatIdc = br.ReadUE();
        if (chromaFormatIdc == 3) separateColourPlane = br.ReadBit() != 0;
        br.ReadUE(); // bit_depth_luma_minus8
        br.ReadUE(); // bit_depth_chroma_minus8
        br.ReadBit(); // qpprime_y_zero_transform_bypass_flag
        int seqScaling = br.ReadBit();
        if (seqScaling) {
            int lists = (chromaFormatIdc != 3) ? 8 : 12;
            for (int i = 0; i < lists; i++) {
                if (br.ReadBit()) br.SkipScalingList(i < 6 ? 16 : 64);
            }
        }
    }
    int log2MaxFrameNum = br.ReadUE();
    (void)log2MaxFrameNum;
    int pocType = br.ReadUE();
    if (pocType == 0) {
        br.ReadUE();
    } else if (pocType == 1) {
        br.ReadBit();
        br.ReadSE(); br.ReadSE();
        int numRef = br.ReadUE();
        for (int i = 0; i < numRef && i < 256; i++) br.ReadSE();
    }
    br.ReadUE(); // max_num_ref_frames
    br.ReadBit(); // gaps_in_frame_num_value_allowed_flag
    int picWidthMbsMinus1 = br.ReadUE();
    int picHeightMapUnitsMinus1 = br.ReadUE();
    int frameMbsOnly = br.ReadBit();
    if (!frameMbsOnly) br.ReadBit(); // mb_adaptive_frame_field_flag
    br.ReadBit(); // direct_8x8_inference_flag
    int cropFlag = br.ReadBit();
    int cropLeft = 0, cropRight = 0, cropTop = 0, cropBottom = 0;
    if (cropFlag) {
        cropLeft = br.ReadUE(); cropRight = br.ReadUE();
        cropTop = br.ReadUE(); cropBottom = br.ReadUE();
    }
    if (picWidthMbsMinus1 < 0 || picHeightMapUnitsMinus1 < 0) return false;
    int subWidthC = 1, subHeightC = 1;
    if (chromaFormatIdc == 1) { subWidthC = 2; subHeightC = 2; }
    else if (chromaFormatIdc == 2) { subWidthC = 2; subHeightC = 1; }
    if (separateColourPlane) { subWidthC = 1; subHeightC = 1; }
    int frameHeightUnits = (2 - frameMbsOnly);
    width = (picWidthMbsMinus1 + 1) * 16 - (cropLeft + cropRight) * subWidthC;
    height = frameHeightUnits * (picHeightMapUnitsMinus1 + 1) * 16 - (cropTop + cropBottom) * subHeightC * frameHeightUnits;
    if (width <= 0 || height <= 0 || width > 16384 || height > 16384) return false;

    if (color) {
        H264ColorInfo ci;
        // VUI parameters start right after frame cropping.
        if (br.ReadBit()) { // vui_parameters_present_flag
            if (br.ReadBit()) { // aspect_ratio_info_present_flag
                int aspectRatioIdc = br.ReadBits(8);
                if (aspectRatioIdc == 255) {
                    br.ReadBits(16); // sar_width
                    br.ReadBits(16); // sar_height
                }
            }
            if (br.ReadBit()) { // overscan_info_present_flag
                br.ReadBit();   // overscan_appropriate_flag
            }
            if (br.ReadBit()) { // video_signal_type_present_flag
                ci.videoSignalTypePresent = true;
                br.ReadBits(3); // video_format
                ci.fullRange = br.ReadBit() != 0; // video_full_range_flag
                if (br.ReadBit()) { // colour_description_present_flag
                    ci.colourDescriptionPresent = true;
                    ci.colourPrimaries = (int)br.ReadBits(8);
                    ci.transferCharacteristics = (int)br.ReadBits(8);
                    ci.matrixCoefficients = (int)br.ReadBits(8);
                }
            }
        }
        *color = ci;
    }
    return true;
}
} // namespace

void H264Decoder::WriterLoop() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    while (true) {
        std::vector<uint8_t> chunk;
        {
            std::unique_lock<std::mutex> lock(feedMutex_);
            feedCv_.wait(lock, [this]() { return !feedActive_ || !feedQueue_.empty(); });
            if (feedQueue_.empty()) {
                if (!feedActive_) break;
                continue;
            }
            chunk = std::move(feedQueue_.front());
            feedQueue_.pop_front();
        }
        feedCv_.notify_all(); // free capacity for the producer

        HANDLE h = ffInWrite_;
        if (!h) break;
        size_t off = 0;
        bool ok = true;
        while (off < chunk.size()) {
            DWORD written = 0;
            DWORD n = (DWORD)std::min<size_t>(chunk.size() - off, 1 << 20);
            if (!WriteFile(h, chunk.data() + off, n, &written, nullptr) || written == 0) {
                ok = false;
                break;
            }
            off += written;
        }
        if (!ok) {
            if (feedActive_) {
                LOG_WARN("H264: writer pipe write failed (%lu)", GetLastError());
                std::lock_guard<std::mutex> flock(feedMutex_);
                feedActive_ = false;
                feedQueue_.clear();
                feedCv_.notify_all();
            }
            break;
        }
    }
    feedCv_.notify_all();
    LOG_INFO("H264: writer thread exiting");
}

void H264Decoder::ReaderLoop() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    LARGE_INTEGER qfreq = {};
    QueryPerformanceFrequency(&qfreq);
    LARGE_INTEGER prevOut = {};
    ULONGLONG statsStart = GetTickCount64();
    int outCount = 0, outIntervals = 0, outGaps22 = 0, outGaps30 = 0;
    double outSumMs = 0, outMaxMs = 0;
    while (ffRunning_) {
        int w = targetWidth_.load() > 0 ? targetWidth_.load() : outWidth_.load();
        int h = targetHeight_.load() > 0 ? targetHeight_.load() : outHeight_.load();
        if (w <= 0 || h <= 0) { Sleep(5); continue; }
        size_t frameSize = (size_t)w * h * 3 / 2;
        uint8_t* buf = new uint8_t[frameSize];
        DWORD got = 0, total = 0;
        bool ok = true;
        while (total < frameSize) {
            if (!ReadFile(ffOutRead_, buf + total, (DWORD)(frameSize - total), &got, nullptr)) {
                ok = false; break;
            }
            if (got == 0) { ok = false; break; }
            total += got;
        }
        if (!ok) { delete[] buf; break; }
        // If resolution changed while reading, drop this frame
        int cw = targetWidth_.load() > 0 ? targetWidth_.load() : outWidth_.load();
        int ch = targetHeight_.load() > 0 ? targetHeight_.load() : outHeight_.load();
        if (cw != w || ch != h) { delete[] buf; continue; }

        LARGE_INTEGER doneQpc = {};
        QueryPerformanceCounter(&doneQpc);
        auto* frame = new DecodedFrame();
        frame->width = w;
        frame->height = h;
        frame->stride = w;
        frame->data = buf; // buffer ownership moves directly to the frame (no extra copy)
        frame->timestamp = (int64_t)doneQpc.QuadPart; // QPC ticks when decode completed
        frame->isHardware = false;
        frame->fullRange = sourceFullRange_.load();
        frame->bt709 = sourceBt709_.load();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            // Small bounded FIFO for the dedicated render thread. In normal
            // operation the queue holds 0-1 frames; if we ever fall behind,
            // drop the oldest stale frame instead of building latency.
            while (outputQueue_.size() >= 4) { delete outputQueue_.front(); outputQueue_.pop_front(); droppedFrames_.fetch_add(1); }
            outputQueue_.push_back(frame);
        }
        std::function<void()> cb;
        {
            std::lock_guard<std::mutex> cbLock(callbackMutex_);
            cb = frameReadyCallback_;
        }
        if (cb) cb();

        LARGE_INTEGER nowQpc = doneQpc;
        if (prevOut.QuadPart != 0) {
            double dtMs = (nowQpc.QuadPart - prevOut.QuadPart) * 1000.0 / qfreq.QuadPart;
            outSumMs += dtMs;
            outIntervals++;
            if (dtMs > outMaxMs) outMaxMs = dtMs;
            if (dtMs > 22.0) outGaps22++;
            if (dtMs > 30.0) outGaps30++;
        }
        prevOut = nowQpc;
        outCount++;
        ULONGLONG nowMs = GetTickCount64();
        if (nowMs - statsStart >= 2000) {
            DecoderPerfSnapshot snap;
            snap.valid = true;
            snap.frames = outCount;
            snap.avgMs = outIntervals ? outSumMs / outIntervals : 0.0;
            snap.maxMs = outMaxMs;
            snap.gaps22 = outGaps22;
            snap.gaps30 = outGaps30;
            snap.dropped = droppedFrames_.load();
            snap.queued = GetQueuedFrames();
            {
                std::lock_guard<std::mutex> plock(perfMutex_);
                perfSnapshot_ = snap;
            }
            statsStart = nowMs;
            outCount = outIntervals = outGaps22 = outGaps30 = 0;
            outSumMs = outMaxMs = 0;
        }
    }
    LOG_INFO("H264: ffmpeg reader loop ended");
}

// Updates native resolution + SPS/PPS cache. Caller holds writeMutex_.
static void ScanStream(const uint8_t* data, size_t len,
                       std::atomic<int>& outW, std::atomic<int>& outH,
                       std::atomic<bool>& outFullRange, std::atomic<bool>& outBt709,
                       std::atomic<bool>& colorLogged,
                       std::vector<uint8_t>& cachedSps,
                       std::vector<uint8_t>& cachedPps,
                       std::vector<uint8_t>& cachedSpsPps) {
    bool cacheDirty = false;
    size_t i = 0;
    while (i + 4 < len) {
        size_t scLen = 0;
        if (data[i] == 0 && data[i+1] == 0 && data[i+2] == 1) scLen = 3;
        else if (i + 5 <= len && data[i] == 0 && data[i+1] == 0 && data[i+2] == 0 && data[i+3] == 1) scLen = 4;
        if (!scLen) { i++; continue; }
        size_t nalStart = i + scLen;
        if (nalStart >= len) break;
        int nalType = data[nalStart] & 0x1F;
        size_t nalEnd = len;
        for (size_t j = nalStart + 1; j + 2 < len; j++) {
            if (data[j] == 0 && data[j+1] == 0 &&
                (data[j+2] == 1 || (j + 3 < len && data[j+2] == 0 && data[j+3] == 1))) {
                nalEnd = j; break;
            }
        }
        if (nalType == 7) {
            int w = 0, h = 0;
            H264ColorInfo colorInfo;
            if (ParseH264SPS(data + nalStart + 1, nalEnd - nalStart - 1, w, h, &colorInfo)) {
                if (outW.load() != w || outH.load() != h) {
                    LOG_INFO("H264: SPS resolution %dx%d", w, h);
                    outW.store(w);
                    outH.store(h);
                }
                bool fullRange = outFullRange.load();
                bool bt709 = outBt709.load();
                if (colorInfo.videoSignalTypePresent) {
                    fullRange = colorInfo.fullRange;
                    if (colorInfo.colourDescriptionPresent) {
                        if (colorInfo.matrixCoefficients == 1 ||
                            colorInfo.matrixCoefficients == 9 ||
                            colorInfo.matrixCoefficients == 10) {
                            bt709 = true;
                        } else if (colorInfo.matrixCoefficients == 5 ||
                                   colorInfo.matrixCoefficients == 6) {
                            bt709 = false;
                        } else {
                            bt709 = h >= 720;
                        }
                    } else {
                        bt709 = h >= 720;
                    }
                    outFullRange.store(fullRange);
                    outBt709.store(bt709);
                }
                if (!colorLogged.exchange(true)) {
                    LOG_INFO("H264: SPS color: signal=%d full_range=%d desc=%d "
                             "primaries=%d transfer=%d matrix=%d -> %s %s",
                             colorInfo.videoSignalTypePresent ? 1 : 0,
                             colorInfo.fullRange ? 1 : 0,
                             colorInfo.colourDescriptionPresent ? 1 : 0,
                             colorInfo.colourPrimaries,
                             colorInfo.transferCharacteristics,
                             colorInfo.matrixCoefficients,
                             fullRange ? "full-range" : "limited-range",
                             bt709 ? "BT.709" : "BT.601");
                }
            }
            cachedSps.assign({0, 0, 0, 1});
            cachedSps.insert(cachedSps.end(), data + nalStart, data + nalEnd);
            cacheDirty = true;
        } else if (nalType == 8) {
            cachedPps.assign({0, 0, 0, 1});
            cachedPps.insert(cachedPps.end(), data + nalStart, data + nalEnd);
            cacheDirty = true;
        }
        i = nalEnd;
    }
    if (cacheDirty) {
        cachedSpsPps = cachedSps;
        cachedSpsPps.insert(cachedSpsPps.end(), cachedPps.begin(), cachedPps.end());
    }
}

void H264Decoder::PublishDecodedFrame(DecodedFrame* frame) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        while (outputQueue_.size() >= 4) {
            delete outputQueue_.front();
            outputQueue_.pop_front();
            droppedFrames_.fetch_add(1);
        }
        outputQueue_.push_back(frame);
    }
    std::function<void()> cb;
    {
        std::lock_guard<std::mutex> cbLock(callbackMutex_);
        cb = frameReadyCallback_;
    }
    if (cb) cb();
}

bool H264Decoder::EnqueueSoftwareFrameLocked(const uint8_t* data, size_t len) {
    {
        std::unique_lock<std::mutex> flock(feedMutex_);
        // Never drop compressed H.264 data: dropping one frame corrupts all
        // following reference frames. Block the caller if the queue is full.
        feedCv_.wait(flock, [this]() { return !feedActive_ || feedQueue_.size() < 8; });
        if (!feedActive_) return false;
        feedQueue_.emplace_back(data, data + len);
    }
    feedCv_.notify_one();
    return true;
}

bool H264Decoder::FeedData(const uint8_t* data, size_t len, int64_t timestamp) {
    (void)timestamp;
    if (!data || len == 0) return false;
    std::lock_guard<std::mutex> lock(writeMutex_);
    if (!initialized_) return false;

    ScanStream(data, len, outWidth_, outHeight_,
               sourceFullRange_, sourceBt709_, colorInfoLogged_,
               cachedSps_, cachedPps_, cachedSpsPps_);
    framesFed_.fetch_add(1);

    if (requestedMode_.load() == 0 && !hwFallbackActive_.load()) {
        bool hwOk = false;
        if (mft_ || EnsureHardwareDecoderLocked()) {
            hwOk = DecodeHardwareFrameLocked(data, len);
        }
        if (hwOk) return true;
        if (mft_ || !hwFallbackActive_.load()) {
            LOG_WARN("H264: hardware decode unavailable, switching to software fallback");
            hwFallbackActive_.store(true);
        }
        ReleaseHardwareDecoderLocked();
        {
            std::lock_guard<std::mutex> qlock(mutex_);
            while (!outputQueue_.empty()) {
                delete outputQueue_.front();
                outputQueue_.pop_front();
            }
        }
    }

    // Software fallback / software-only mode: ffmpeg subprocess pipeline.
    if (!feedActive_) {
        StopFfmpegLocked();
        if (!StartFfmpegLocked()) {
            LOG_ERROR("H264: failed to start software ffmpeg decoder");
            return false;
        }
    }
    return EnqueueSoftwareFrameLocked(data, len);
}

void H264Decoder::SetDecodeMode(DecodeMode mode) {
    bool hw = (mode == DecodeMode::Hardware);
    std::lock_guard<std::mutex> lock(writeMutex_);
    requestedMode_.store(hw ? 0 : 1);
    hwFallbackActive_.store(false);
    if (!initialized_) {
        LOG_INFO("H264: decode mode set to %s", hw ? "hardware" : "software");
        return;
    }
    if (framesFed_.load() == 0) {
        ReleaseHardwareDecoderLocked();
        StopFfmpegLocked();
        {
            std::lock_guard<std::mutex> qlock(mutex_);
            while (!outputQueue_.empty()) {
                delete outputQueue_.front();
                outputQueue_.pop_front();
            }
        }
        activeHardware_.store(false);
        if (!hw) {
            if (!StartFfmpegLocked()) {
                LOG_ERROR("H264: failed to start software decoder for decode mode change");
            }
        }
        LOG_INFO("H264: decode mode applied -> %s", hw ? "hardware (D3D11VA MFT)" : "software (ffmpeg)");
    } else {
        LOG_INFO("H264: decode mode %s will apply on the next mirror connection", hw ? "hardware" : "software");
    }
}

void H264Decoder::PrepareForNewStream() {
    std::lock_guard<std::mutex> lock(writeMutex_);
    if (!initialized_) return;
    framesFed_.store(0);
    sourceFullRange_.store(true);
    sourceBt709_.store(true);
    colorInfoLogged_.store(false);
    hwFallbackActive_.store(false);
    ReleaseHardwareDecoderLocked();
    StopFfmpegLocked();
    {
        std::lock_guard<std::mutex> qlock(mutex_);
        while (!outputQueue_.empty()) {
            delete outputQueue_.front();
            outputQueue_.pop_front();
        }
    }
    if (requestedMode_.load() == 1) {
        if (!StartFfmpegLocked()) {
            LOG_ERROR("H264: failed to start software decoder for new stream");
        }
        LOG_INFO("H264: new stream using software decode (ffmpeg)");
    } else {
        LOG_INFO("H264: new stream using hardware decode (D3D11VA MFT, GPU zero-copy; automatic software fallback)");
    }
}

void H264Decoder::EndStream() {
    std::lock_guard<std::mutex> lock(writeMutex_);
    if (!initialized_) return;
    framesFed_.store(0);
    hwFallbackActive_.store(false);
    ReleaseHardwareDecoderLocked();
    StopFfmpegLocked();
    {
        std::lock_guard<std::mutex> qlock(mutex_);
        while (!outputQueue_.empty()) {
            delete outputQueue_.front();
            outputQueue_.pop_front();
        }
    }
    outWidth_.store(0);
    outHeight_.store(0);
    sourceFullRange_.store(true);
    sourceBt709_.store(true);
    colorInfoLogged_.store(false);
    activeHardware_.store(false);
    LOG_INFO("H264: stream decoder stopped");
}

DecodedFrame* H264Decoder::GetLatestFrame() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (outputQueue_.empty()) return nullptr;
    DecodedFrame* latest = outputQueue_.back();
    outputQueue_.pop_back();
    while (!outputQueue_.empty()) {
        delete outputQueue_.front();
        outputQueue_.pop_front();
        droppedFrames_.fetch_add(1);
    }
    return latest;
}

DecodedFrame* H264Decoder::GetFrame() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (outputQueue_.empty()) return nullptr;
    DecodedFrame* f = outputQueue_.front();
    outputQueue_.pop_front();
    return f;
}

void H264Decoder::Flush() {
    std::lock_guard<std::mutex> lock(mutex_);
    while (!outputQueue_.empty()) {
        delete outputQueue_.front();
        outputQueue_.pop_front();
    }
}

void H264Decoder::SetFrameReadyCallback(std::function<void()> cb) {
    std::lock_guard<std::mutex> cbLock(callbackMutex_);
    frameReadyCallback_ = std::move(cb);
}

DecoderPerfSnapshot H264Decoder::TakePerfSnapshot() {
    std::lock_guard<std::mutex> plock(perfMutex_);
    DecoderPerfSnapshot snap = perfSnapshot_;
    perfSnapshot_.valid = false;
    return snap;
}

void H264Decoder::Shutdown() {
    if (!initialized_ && !ffProcess_ && !mft_ && !d3dDevice_) return;
    std::lock_guard<std::mutex> lock(writeMutex_);
    ReleaseHardwareDecoderLocked();
    StopFfmpegLocked();
    {
        std::lock_guard<std::mutex> qlock(mutex_);
        while (!outputQueue_.empty()) {
            delete outputQueue_.front();
            outputQueue_.pop_front();
        }
    }
    if (dxgiManager_) {
        dxgiManager_->Release();
        dxgiManager_ = nullptr;
    }
    if (d3dDevice_) {
        d3dDevice_->Release();
        d3dDevice_ = nullptr;
    }
    initialized_ = false;
}
