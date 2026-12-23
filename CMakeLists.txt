cmake_minimum_required(VERSION 3.20)

# vcpkg toolchain (if exists)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/vcpkg/scripts/buildsystems/vcpkg.cmake")
    set(CMAKE_TOOLCHAIN_FILE "${CMAKE_CURRENT_SOURCE_DIR}/vcpkg/scripts/buildsystems/vcpkg.cmake"
        CACHE STRING "Vcpkg toolchain file")
endif()

project(WinAirplay VERSION 1.0.0 LANGUAGES C CXX)

if(WIN32)
    enable_language(RC)
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)

# Sources
set(SOURCES
    src/main.cpp
    src/airplay_server.cpp
    src/mdns_advertiser.cpp
    src/fairplay.cpp
    src/crypto.cpp
    src/h264_decoder.cpp
    src/d3d_renderer.cpp
    src/audio_output.cpp
    src/hap_pairing.cpp
    third_party/playfair/playfair.c
    third_party/playfair/hand_garble.c
    third_party/playfair/modified_md5.c
    third_party/playfair/omg_hax.c
    third_party/playfair/sap_hash.c
    src/winairplay.rc
    src/winairplay.ico
)

set(HEADERS
    src/resource.h
    src/airplay_server.h
    src/mdns_advertiser.h
    src/fairplay.h
    src/crypto.h
    src/h264_decoder.h
    src/d3d_renderer.h
    src/audio_output.h
    src/utils.h
)

add_executable(${PROJECT_NAME} WIN32 ${SOURCES} ${HEADERS})

# Include paths
target_include_directories(${PROJECT_NAME} PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/mdns
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/playfair
)

# Find OpenSSL (from vcpkg)
find_package(OpenSSL REQUIRED)

# Windows libraries
target_link_libraries(${PROJECT_NAME} PRIVATE
    OpenSSL::SSL
    OpenSSL::Crypto
    ws2_32          # Winsock2
    iphlpapi        # GetAdaptersInfo (for MAC address)
    bcrypt          # Windows CNG (AES)
    mf              # Media Foundation
    mfplat          # Media Foundation Platform
    mfreadwrite     # Media Foundation ReadWrite
    mfuuid          # Media Foundation UUIDs
    shlwapi         # Shell lightweight
    d3d11           # Direct3D 11
    dxgi            # DXGI
    windowscodecs   # Windows Imaging Component
    winmm           # Windows Multimedia (WASAPI timing)
    d3dcompiler     # D3D shader compilation
    mfreadwrite     # Media Foundation SourceReader
    "${CMAKE_CURRENT_SOURCE_DIR}/dnssd.lib"  # Bonjour SDK
)

# Compiler options
target_compile_definitions(${PROJECT_NAME} PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _WIN32_WINNT=0x0A00
    UNICODE
    _UNICODE
    _CRT_SECURE_NO_WARNINGS
    _WINSOCK_DEPRECATED_NO_WARNINGS
)

if(MSVC)
    target_compile_options(${PROJECT_NAME} PRIVATE /W3 /utf-8)
    # Link runtime statically for portable builds
    set_property(TARGET ${PROJECT_NAME} PROPERTY
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
endif()

# Manifest for DPI awareness and common controls
if(MSVC)
    target_link_options(${PROJECT_NAME} PRIVATE
        /MANIFEST:EMBED
        /MANIFESTINPUT:${CMAKE_CURRENT_SOURCE_DIR}/src/app.manifest
    )
endif()

# Standalone decoder test
add_executable(test_decoder src/test_decoder.cpp)
target_include_directories(test_decoder PRIVATE src)
target_compile_definitions(test_decoder PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00 UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS)
target_link_libraries(test_decoder PRIVATE mf mfplat mfuuid d3d11 dxgi)
set_property(TARGET test_decoder PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreadedDLL")

# SourceReader decode test
add_executable(test_decode_sr src/test_decode_sr.cpp)
target_compile_definitions(test_decode_sr PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00 UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS)
target_link_libraries(test_decode_sr PRIVATE mf mfplat mfreadwrite mfuuid)
set_property(TARGET test_decode_sr PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreadedDLL")

# Test client for end-to-end pipeline
add_executable(test_client src/test_client.cpp)
target_compile_definitions(test_client PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00 UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS)
target_link_libraries(test_client PRIVATE ws2_32)
set_property(TARGET test_client PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreadedDLL")
