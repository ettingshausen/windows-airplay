// test_decode_sr.cpp - H.264 decode test using IMFSourceReader (file-based)
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <stdio.h>

#pragma comment(lib, "mf.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")

int main() {
    printf("=== H.264 Decode Test (IMFSourceReader) ===\n");

    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    hr = MFStartup(MF_VERSION);
    if (FAILED(hr)) { printf("FAIL: MFStartup 0x%08X\n", hr); return 1; }
    printf("[1] MF initialized\n");

    // Set H.264 media type for decoder output
    IMFMediaType* h264Type = nullptr;
    hr = MFCreateMediaType(&h264Type);
    if (FAILED(hr)) { printf("FAIL: MFCreateMediaType 0x%08X\n", hr); MFShutdown(); return 1; }
    h264Type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    h264Type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    MFSetAttributeSize(h264Type, MF_MT_FRAME_SIZE, 640, 480);
    printf("[2] Media type: H.264 640x480\n");

    // Create SourceReader from H.264 file
    IMFSourceReader* reader = nullptr;
    IMFAttributes* attrs = nullptr;
    MFCreateAttributes(&attrs, 1);
    attrs->SetUnknown(MF_SOURCE_READER_ASYNC_CALLBACK, nullptr); // Use sync mode

    hr = MFCreateSourceReaderFromURL(L"test_video.264", attrs, &reader);
    attrs->Release();

    if (FAILED(hr)) {
        printf("FAIL: MFCreateSourceReaderFromURL 0x%08X\n", hr);
        printf("NOTE: SourceReader may not support raw H.264 files directly.\n");
        printf("      Trying with MP4 container...\n");

        // Try with MP4 file instead
        hr = MFCreateSourceReaderFromURL(L"test_video.mp4", nullptr, &reader);
        if (FAILED(hr)) {
            printf("FAIL: MP4 also failed 0x%08X\n", hr);
            MFShutdown();
            return 1;
        }
    }
    printf("[3] SourceReader created\n");

    // Select first video stream
    reader->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);

    // Set output type to NV12 (decoded)
    IMFMediaType* nv12Type = nullptr;
    MFCreateMediaType(&nv12Type);
    nv12Type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    nv12Type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    reader->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, nv12Type);
    nv12Type->Release();

    // Get actual output type
    IMFMediaType* outType = nullptr;
    reader->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &outType);
    if (outType) {
        UINT32 w = 0, h = 0;
        MFGetAttributeSize(outType, MF_MT_FRAME_SIZE, &w, &h);
        GUID subtype = {};
        outType->GetGUID(MF_MT_SUBTYPE, &subtype);
        printf("[4] Output: %ux%u\n", w, h);
        outType->Release();
    }

    // Read decoded frames
    int framesDecoded = 0;
    for (int i = 0; i < 100; i++) {
        DWORD streamFlags = 0;
        LONGLONG timestamp = 0;
        IMFSample* sample = nullptr;

        hr = reader->ReadSample(
            (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM,
            0, nullptr, &streamFlags, &timestamp, &sample);

        if (FAILED(hr) || (streamFlags & MF_SOURCE_READERF_ENDOFSTREAM)) {
            printf("[5] End of stream or error at frame %d (hr=0x%08X, flags=0x%X)\n",
                   framesDecoded, hr, streamFlags);
            break;
        }

        if (sample) {
            framesDecoded++;
            DWORD totalLen = 0;
            sample->GetTotalLength(&totalLen);

            // Get frame buffer info
            IMFMediaBuffer* buf = nullptr;
            sample->GetBufferByIndex(0, &buf);
            if (buf) {
                BYTE* pData = nullptr;
                DWORD maxLen = 0, curLen = 0;
                buf->Lock(&pData, &maxLen, &curLen);
                if (framesDecoded <= 5) {
                    printf("[6] Frame %d: %u bytes, ts=%lld ms\n",
                           framesDecoded, curLen, timestamp / 10000);
                }
                buf->Unlock();
                buf->Release();
            }
            sample->Release();
        }
    }

    printf("\n[7] Total decoded frames: %d\n", framesDecoded);

    if (framesDecoded > 0) {
        printf("\n=== DECODE PIPELINE: PASS (%d frames decoded via IMFSourceReader) ===\n",
               framesDecoded);
    } else {
        printf("\n=== DECODE: No frames decoded ===\n");
    }

    h264Type->Release();
    reader->Release();
    MFShutdown();
    return 0;
}
