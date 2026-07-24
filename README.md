# WinAirplay - AirPlay Receiver for Windows 11

## 项目概述

WinAirplay 是一个在 Windows 11 上运行的 AirPlay 接收器，允许 macOS 设备通过 AirPlay 协议将屏幕镜像到 Windows 计算机。

## 功能状态

### ✅ 已实现的功能

- **mDNS 服务发现**: Mac 可以发现 WinAirplay 服务
- **RTSP 服务器**: 处理 `/info`, `/pair-setup`, `/pair-verify` 等端点
- **H.264 视频解码**: 使用 Windows Media Foundation 进行硬件加速解码
- **视频渲染**: 使用 Direct3D 11 渲染解码后的视频帧
- **全屏支持**: 按 F11 进入全屏模式
- **系统托盘**: 最小化到系统托盘

### ⚠️ 已知限制

**HAP 配对不完整**: macOS 需要完整的 HAP (HomeKit Accessory Protocol) 配对才能建立连接。当前实现提供了基本的端点支持，但缺少完整的密码学操作。

完整的 HAP 配对需要：
- SRP-6a 协议（3072-bit 素数，RFC 5054）
- X25519 密钥交换
- Ed25519 签名
- ChaCha20-Poly1305 认证加密

这些操作需要集成 OpenSSL 或类似的密码学库。

## 构建和运行

### 构建要求

- Visual Studio 2022
- CMake 3.20+
- Windows SDK 10.0.22621.0+

### 构建步骤

```bash
mkdir build
cd build
cmake .. -G "Visual Studio 17 2022" -A x64
cmake --build . --config Release
```

### 运行

```bash
build\Release\WinAirplay.exe --ip=<你的IP地址>
```

## 技术架构

### 组件

- **mDNS Advertiser**: 使用 Windows 原生 API 广播 AirPlay 服务
- **RTSP Server**: 处理 AirPlay 协议的 RTSP 请求
- **H.264 Decoder**: 使用 Media Foundation 进行硬件加速解码
- **D3D11 Renderer**: 渲染解码后的视频帧
- **WASAPI Output**: 音频输出

### 协议流程

1. Mac 通过 mDNS 发现 WinAirplay 服务
2. Mac 连接到 RTSP 服务器并发送 `/info` 请求
3. Mac 发送 `/pair-setup` 请求（HAP 配对开始）
4. Mac 发送 `/pair-verify` 请求（HAP 配对验证）
5. 配对完成后，Mac 发送屏幕镜像数据
6. WinAirplay 解码并渲染视频

## 未来工作

### 完整 HAP 配对实现

要实现完整的 macOS 支持，需要：

1. **集成 OpenSSL 库**
   - 使用 vcpkg 或手动集成
   - 链接到项目

2. **实现 SRP-6a 协议**
   - 参考 andoma/libhap 的 C 实现
   - 使用 OpenSSL 的 SRP 函数

3. **实现 X25519 密钥交换**
   - 使用 OpenSSL 的 EVP 函数

4. **实现 Ed25519 签名**
   - 使用 OpenSSL 的 EVP 函数

5. **实现 ChaCha20-Poly1305**
   - 使用 OpenSSL 的 EVP 函数

### 参考实现

- [andoma/libhap](https://github.com/andoma/libhap) - C 库，使用 OpenSSL
- [d5j6/hap-cpp](https://github.com/d5j6/hap-cpp) - C++ 实现
- [openairplay/airplay2-receiver](https://github.com/openairplay/airplay2-receiver) - Python 实现

## 测试

### 当前测试状态

- ✅ mDNS 服务发现：Mac 可以看到 WinAirplay
- ✅ RTSP 服务器：可以接收请求并返回响应
- ❌ HAP 配对：缺少完整密码学支持，Mac 无法完成配对

### 手动测试

1. 在 Mac 上打开系统偏好设置 → 显示器
2. 点击 AirPlay 下拉菜单
3. 应该可以看到 WinAirplay
4. 尝试连接（由于 HAP 配对不完整，连接会失败）

## 许可

本项目使用 MIT 许可证。

## 贡献

欢迎贡献！特别是完整 HAP 配对实现的贡献。

## 联系方式

如有问题或建议，请提交 GitHub issue。
