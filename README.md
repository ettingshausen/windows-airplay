# WinAirplay - AirPlay Receiver for Windows 11

WinAirplay 是一个 Windows 11 上的 AirPlay 2 接收端，让 Mac / iPad 通过“屏幕镜像”把画面投到 Windows。项目包含可交互的桌面界面、托盘驻留、分辨率缩放与全屏显示。

## 功能

- **AirPlay 2 屏幕镜像**: 通过 Bonjour 广播 `_airplay._tcp` / `_raop._tcp`，支持 macOS 的屏幕镜像会话
- **HAP 配对**: SRP-6a（3072-bit / RFC 5054）、Ed25519、X25519、HKDF-SHA512、ChaCha20-Poly1305 加密控制通道；临时配对（transient）与 PIN 配对
- **FairPlay 与镜像视频**: `fp-setup` key 解密、镜像数据流 AES-CTR 解密、SPS/PPS 缓存
- **H.264 解码**: 默认使用 Media Foundation H.264 Decoder MFT + D3D11VA 硬件解码（Intel Iris Xe），输出 NV12 GPU 纹理；硬件不可用时自动回退到 ffmpeg 软件解码
- **零拷贝呈现**: 硬解帧通过 D3D11 Video Processor 直接从解码纹理缩放/色彩转换到交换链后台缓冲，不经 CPU 拷贝；软件解码路径仍支持 GPU 着色器缩放
- **Direct3D 11 渲染**: NV12 着色器渲染，在 GPU 上等比缩放到所选窗口/全屏分辨率并自动加黑边，切换分辨率或全屏时无需重启解码管道
- **现代桌面 UI**: 主窗口、设置页、托盘菜单、右键菜单、快捷键
  - `Settings` 按钮 / `Ctrl+,` / 右键菜单 / 托盘菜单打开设置
  - 分辨率可选：自动（跟随发送端）、1280×720、1920×1080、2560×1440、3840×2160，并写入 `%APPDATA%\WinAirplay\settings.ini`
  - 解码模式可选：硬件解码（默认，D3D11VA，失败自动软件兜底）或软件解码（ffmpeg）；设置保存在同一配置文件，投屏进行中切换会在下次连接生效
  - 选择固定分辨率时自动调整主窗口大小并适配屏幕工作区；自动模式下跟随发送端分辨率调整窗口
  - `F11` / `Alt+Enter` / 双击视频进入或退出全屏；全屏输出分辨率默认使用当前显示器分辨率，退出后恢复用户设置
  - 关闭主窗口时驻留系统托盘

## 运行要求

- Windows 10 1809+ / Windows 11，Direct3D 11 显卡
- `ffmpeg.exe` 在 `PATH` 中
- OpenSSL 运行库 DLL 与 `WinAirplay.exe` 放在同一目录（或放在 `PATH` 中）
- 防火墙允许 TCP 7000/7001 以及镜像数据端口

## 运行

```bat
WinAirplay.exe --ip=<本机局域网或 Tailscale IP> --pin=3939
```

常用参数：

- `--ip=<IP>`：绑定并广播到指定网卡地址（交互模式下也可在控制台选择网卡）
- `--pin=<PIN>`：指定配对 PIN；与 Mac 临时配对时请使用 `3939`
- `--res=auto|1280x720|1920x1080|2560x1440|3840x2160`：本次启动临时覆盖分辨率（也会被设置页保存）
- `--decode=hardware|software`：本次启动临时覆盖解码模式（默认 hardware）
- `--headless`：无窗口协议调试模式

在 Mac 上打开“控制中心 → 屏幕镜像”，选择 WinAirplay 即可。若设备提示配对码，输入界面显示的 PIN（默认 `3939`）。

## 构建

需要 Visual Studio（C++ 桌面工作负载）、CMake 3.20+、Windows SDK，以及 vcpkg 提供的 OpenSSL / Bonjour SDK 依赖。

```bash
cmake -S . -B build -G "Visual Studio 17 2022" -A x64 ^
  -DCMAKE_TOOLCHAIN_FILE="<vcpkg>/scripts/buildsystems/vcpkg.cmake"
cmake --build build --config Release
```

产物位于 `build\Release\WinAirplay.exe`，运行前确保 `ffmpeg.exe` 可在 `PATH` 中找到，并把 OpenSSL DLL 复制到同目录。

## 界面快捷操作

| 操作 | 作用 |
| --- | --- |
| `F11` / `Alt+Enter` / 双击视频 | 全屏 / 退出全屏 |
| `Esc` | 退出全屏；等待界面下隐藏到托盘 |
| `Ctrl+,` | 打开设置 |
| 右键主窗口 / 托盘图标 | 设置、分辨率、全屏、隐藏到托盘、退出 |
| 托盘图标双击 | 恢复主窗口 |

## 技术架构

- `src/airplay_server.cpp`：RTSP、二进制 plist 协议、HAP 配对、FairPlay、镜像流接收与 NTP 探测
- `src/hap_pairing.cpp`：HAP pair-setup / pair-verify 与密钥持久化
- `src/h264_decoder.cpp`：ffmpeg 子进程解码、SPS 解析、目标分辨率切换与 SPS/PPS 缓存
- `src/d3d_renderer.cpp`：D3D11 NV12 渲染与窗口大小变更
- `src/main.cpp`：主窗口、等待界面、设置窗口、分辨率/全屏逻辑与托盘
- `src/mdns_advertiser.cpp`：Bonjour mDNS 广播

## 已知限制

- 音频输出仍是占位实现（视频镜像可用）
- 长时间运行后的异常断流重连、多显示器热插拔的极端情况未做完整回归测试
- 软件兜底依赖外部 `ffmpeg.exe`；硬件解码依赖 D3D11VA 可用（需 Intel/NVIDIA/AMD 显卡驱动正常，设备管理器中无 Code 43）

## 许可

MIT
