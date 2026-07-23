// test_client.cpp - C++ AirPlay test client (avoids PowerShell TCP issues)
#include <windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <stdio.h>
#include <vector>
#include <fstream>

#pragma comment(lib, "ws2_32.lib")

inline bool SetNonBlocking(SOCKET sock, bool nb) {
    u_long mode = nb ? 1 : 0;
    return ioctlsocket(sock, FIONBIO, &mode) == 0;
}

bool SendAll(SOCKET sock, const char* data, int len) {
    int sent = 0;
    while (sent < len) {
        int n = send(sock, data + sent, len - sent, 0);
        if (n <= 0) return false;
        sent += n;
    }
    return true;
}

bool RecvAll(SOCKET sock, char* buf, int len) {
    int received = 0;
    while (received < len) {
        int n = recv(sock, buf + received, len - received, 0);
        if (n <= 0) return false;
        received += n;
    }
    return true;
}

int main() {
    printf("=== AirPlay Protocol + Video Pipeline Test ===\n");

    WSADATA wsaData;
    WSAStartup(MAKEWORD(2, 2), &wsaData);

    SOCKET sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock == INVALID_SOCKET) { printf("FAIL: socket\n"); return 1; }

    struct sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(7000);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    // Set connect timeout
    SetNonBlocking(sock, true);
    connect(sock, (struct sockaddr*)&addr, sizeof(addr));
    fd_set writefds; FD_ZERO(&writefds); FD_SET(sock, &writefds);
    struct timeval tv = {3, 0};
    if (select(0, nullptr, &writefds, nullptr, &tv) <= 0) {
        printf("FAIL: connect timeout\n"); return 1;
    }
    // Switch back to blocking
    SetNonBlocking(sock, false);
    struct timeval recvTimeout = {10, 0};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (const char*)&recvTimeout, sizeof(recvTimeout));

    printf("[1] Connected to 127.0.0.1:7000\n");

    char buf[65536];
    int n;

    // Step 1: OPTIONS
    const char* opts = "OPTIONS rtsp://127.0.0.1:7000 RTSP/1.0\r\nCSeq: 1\r\n\r\n";
    SendAll(sock, opts, (int)strlen(opts));
    n = recv(sock, buf, sizeof(buf), 0);
    printf("[2] OPTIONS: %d bytes (%s)\n", n, strstr(buf, "200 OK") ? "OK" : "FAIL");

    // Step 2: GET /server-info
    const char* si = "GET /server-info RTSP/1.0\r\nCSeq: 2\r\n\r\n";
    SendAll(sock, si, (int)strlen(si));
    n = recv(sock, buf, sizeof(buf), 0);
    printf("[3] GET /server-info: %d bytes (%s)\n", n, strstr(buf, "200 OK") ? "OK" : "FAIL");

    // Step 3: FP-SETUP Phase 1
    uint8_t fp1[] = {0x46,0x50,0x4c,0x59, 0x03,0x01,0x00,0x01, 0x00,0x00,0x00,0x10, 0x00,0x00,0x00,0x00};
    const char* fp1h = "POST /fp-setup RTSP/1.0\r\nCSeq: 3\r\nContent-Length: 16\r\nContent-Type: application/octet-stream\r\n\r\n";
    SendAll(sock, fp1h, (int)strlen(fp1h));
    SendAll(sock, (char*)fp1, sizeof(fp1));
    n = recv(sock, buf, sizeof(buf), 0);
    printf("[4] FP Phase 1: %d bytes (%s)\n", n, strstr(buf, "200 OK") ? "OK" : "FAIL");

    // Step 4: FP-SETUP Phase 3
    uint8_t fp3[164] = {};
    fp3[0]=0x46; fp3[1]=0x50; fp3[2]=0x4c; fp3[3]=0x59; fp3[4]=0x03; fp3[7]=0x03;
    for(int i=12;i<164;i++) fp3[i]=(uint8_t)(i%256);
    const char* fp3h = "POST /fp-setup RTSP/1.0\r\nCSeq: 4\r\nContent-Length: 164\r\nContent-Type: application/octet-stream\r\n\r\n";
    SendAll(sock, fp3h, (int)strlen(fp3h));
    SendAll(sock, (char*)fp3, 164);
    n = recv(sock, buf, sizeof(buf), 0);
    printf("[5] FP Phase 3: %d bytes (%s)\n", n, strstr(buf, "200 OK") ? "OK" : "FAIL");

    // Step 5: SETUP
    const char* setup = "SETUP rtsp://127.0.0.1:7000 RTSP/1.0\r\nCSeq: 5\r\nTransport: RTP/AVP/UDP;unicast;interleaved=0-1\r\n\r\n";
    SendAll(sock, setup, (int)strlen(setup));
    n = recv(sock, buf, sizeof(buf), 0);
    printf("[6] SETUP: %d bytes (%s)\n", n, strstr(buf, "200 OK") ? "OK" : "FAIL");

    // Step 6: RECORD
    const char* record = "RECORD rtsp://127.0.0.1:7000 RTSP/1.0\r\nCSeq: 6\r\nSession: CAFEBABE\r\n\r\n";
    SendAll(sock, record, (int)strlen(record));
    Sleep(100); // Let server process RECORD
    n = recv(sock, buf, sizeof(buf), 0);
    printf("[7] RECORD: %d bytes (%s)\n", n, strstr(buf, "200 OK") ? "OK" : "FAIL");

    // Step 7: Read H.264 file and send as video frames
    printf("[8] Sending H.264 video...\n");
    std::ifstream file("test_video.264", std::ios::binary | std::ios::ate);
    if (!file.is_open()) {
        printf("FAIL: Cannot open test_video.264\n");
        // Try MP4
        file.open("test_video.mp4", std::ios::binary | std::ios::ate);
        if (!file.is_open()) {
            printf("FAIL: Cannot open any test video file\n");
            closesocket(sock);
            return 1;
        }
    }
    size_t fileSize = (size_t)file.tellg();
    file.seekg(0);
    std::vector<uint8_t> h264Data(fileSize);
    file.read((char*)h264Data.data(), fileSize);
    file.close();
    printf("    H.264 file: %zu bytes\n", fileSize);

    // Send as length-prefixed frames
    size_t offset = 0;
    int framesSent = 0;
    while (offset < h264Data.size()) {
        uint16_t remaining = (uint16_t)std::min((size_t)65535, h264Data.size() - offset);
        uint8_t lenBuf[2] = { (uint8_t)(remaining >> 8), (uint8_t)(remaining & 0xFF) };

        if (!SendAll(sock, (char*)lenBuf, 2)) {
            printf("    Send error at offset %zu (frame %d)\n", offset, framesSent);
            break;
        }
        if (!SendAll(sock, (char*)h264Data.data() + offset, remaining)) {
            printf("    Payload send error at offset %zu\n", offset);
            break;
        }
        offset += remaining;
        framesSent++;
    }
    printf("    Sent %d chunks, %zu bytes total\n", framesSent, offset);

    Sleep(2000); // Wait for server to process
    printf("\n=== TEST COMPLETE ===\n");

    closesocket(sock);
    WSACleanup();
    return 0;
}
