# MiniRTC

MiniRTC 是轻量级跨平台实时音视频传输引擎，支持相机视频、屏幕共享、语音、系统音频和应用数据。引擎负责媒体编解码、P2P / TURN 连接和网络自适应，应用负责采集、播放、渲染及业务协议。

[English](README.md) · [公开 API](src/api/minirtc.h) · [CrossDesk](https://github.com/kunkundi/crossdesk) · [信令服务端](https://github.com/kunkundi/crossdesk-server)

[![Platform](https://img.shields.io/badge/platform-Windows%20%7C%20Linux%20%7C%20macOS%20%7C%20iOS%20%7C%20Android%20%7C%20HarmonyOS-blue?style=flat)](#platforms)
[![License: LGPL v3](https://img.shields.io/badge/license-LGPL--3.0-blue)](LICENSE)
[![GitHub issues](https://img.shields.io/github/issues/kunkundi/minirtc)](https://github.com/kunkundi/minirtc/issues)

[核心能力](#features) · [平台与编解码](#platforms) · [构建](#build) · [接入流程](#integration) · [媒体与内存](#frames) · [连接配置](#network) · [排查与验证](#validation)

<a id="features"></a>

## 核心能力

- **媒体传输：** H.264、H.265 和 AV1 视频、Opus 音频、多媒体流和面向指定 Peer 的发送接口。
- **连接与穿透：** WSS 信令、ICE / STUN、TURN UDP / TCP、动态 TURN 凭据，以及可用网关上的 UPnP 映射。
- **网络自适应：** SRTP、RTP / RTCP、NACK 重传、带宽估计、拥塞控制，以及帧率 / 分辨率降级策略。
- **数据传输：** 可靠与非可靠数据流；键鼠、剪贴板、文件等数据的序列化与业务处理由应用实现。
- **浏览器互通：** 通过 libdatachannel 路径与 [CrossDesk Web Client](https://github.com/kunkundi/crossdesk-web-client) 交互。需要匹配的信令与媒体协商，不是任意 WebRTC 服务的即插即用客户端。

构建产物是 **C++17 静态库**，公开函数使用 C 链接。C11 和 C++17 程序均可直接包含 `<minirtc.h>`，链接时需带上 C++ 运行库和 MiniRTC 的依赖库。

<a id="platforms"></a>

## 平台与编解码

| 平台 | 编码 | 解码 |
| --- | --- | --- |
| Windows x64 | H.264 NVENC / WMF → OpenH264，H.265 NVENC / WMF / AMF → Kvazaar，AV1 NVENC / WMF → SVT-AV1 | H.264：NVDEC、D3D11VA 或 OpenH264；H.265：NVDEC 或 WMF（D3D11VA）；AV1：NVDEC、D3D11VA 或 dav1d |
| Linux x86-64 | H.264 VA-API → NVENC → OpenH264，H.265 VA-API → NVENC → Kvazaar，AV1 NVENC → SVT-AV1 | H.264 VA-API → NVDEC → OpenH264，H.265 VA-API → NVDEC，AV1 NVDEC → dav1d |
| Linux arm64 | H.264 VA-API → OpenH264，H.265 VA-API → Kvazaar，AV1 SVT-AV1 | H.264 VA-API → OpenH264，H.265 VA-API，AV1 dav1d |
| macOS | H.264 VideoToolbox → OpenH264，H.265 VideoToolbox → Kvazaar，AV1 SVT-AV1 | H.264：VideoToolbox 或 OpenH264；H.265：VideoToolbox；AV1：VideoToolbox 或 dav1d |
| iOS | H.264：VideoToolbox；AV1：SVT-AV1 | H.264 / H.265：VideoToolbox；AV1：VideoToolbox 或 dav1d |
| Android arm64 | H.264 / AV1：MediaCodec，失败回退 OpenH264 / SVT-AV1 | H.265：MediaCodec 硬解。H.264 / AV1：MediaCodec，失败回退 OpenH264 / dav1d |
| HarmonyOS arm64（开发版） | H.264：OpenH264；AV1：SVT-AV1 | H.265：OHCodec 硬解。H.264 / AV1 原生解码，失败回退 OpenH264 / dav1d |

Windows、macOS 和 Linux 构建均包含 Kvazaar，即使关闭 `USE_CUDA` 或 `USE_VAAPI` 也可使用。双方协商 H.265 后，若硬编无法启动或运行中出错，Kvazaar 可接管编码，以 H.265 关键帧继续发送。Linux 上若 VA-API 编码报错或单帧耗时达到 1 秒，本次连接将停用 VA-API 编码，重连后重新检测硬件。

创建原生连接时，向 `MiniRtcCreatePeerWithVideoCodec` 传入 `MiniRtcVideoCodecH265` 即可优先使用 HEVC Main（8 位 4:2:0）。要将后续连接切换到 HEVC，可调用 `MiniRtcUpdateConnectionParams`，在参数中指定 `video_codec = MiniRtcVideoCodecH265`，启用硬件加速，并传入所需的 TURN 模式和桌面编码模式。协商时会检查发送端的 HEVC 硬编和接收端的 HEVC 硬解能力。Windows 可使用 Media Foundation 硬件编码器和支持 D3D11 的 HEVC 解码器（如 HEVC 视频扩展），启用 CUDA 构建时也可使用 NVENC/NVDEC。macOS 使用 VideoToolbox，Linux 优先使用 VA-API，其次使用 NVENC/NVDEC。默认使用 H.264，与旧版对端协商时也可回退到 H.264。若要固定使用 H.264，可传入 `MiniRtcVideoCodecH264Only`，即使对端优先选择 HEVC 或 AV1 也会使用 H.264。

SVT-AV1 软件编码在「平衡」模式下，目标超过 60 FPS 时使用 M10，目标不超过 60 FPS 时使用 M8。「帧率优先」使用 M10，「画质优先」使用 M8。M10 以部分压缩效率换取编码速度，实际帧率取决于画面内容与 CPU 性能。

硬件路径要求 `hardware_acceleration=true`，并受构建配置和设备能力影响。iOS 不构建 OpenH264，真机 H.264 依赖 VideoToolbox；模拟器解码路径可使用 VideoToolbox 软件实现，但不代表所有模拟器配置都已验证。Apple 设备支持时使用 VideoToolbox 硬解 AV1。NVENC 编码使用 Video Codec SDK 12.0 接口，需要与之兼容的 NVIDIA 驱动。可选 libaom 后端不替代默认 AV1 工厂。

原生输出随后端使用 CPU NV12、CUDA NV12、Apple `CVPixelBuffer` 或 Android MediaCodec 缓冲区，不代表每条路径都零拷贝。详见 [编码工厂](src/media/video/encode/video_encoder_factory.cpp)、[解码工厂](src/media/video/decode/video_decoder_factory.cpp) 和 [帧生命周期](docs/INTEGRATION.md#frames)。

### Windows AMD AMF 编码

Windows x64 构建可通过 `xmake f --AMD_AMF_SDK_DIR=<AMF SDK 仓库路径>` 启用原生 AMF。已验证 SDK `v1.4.35`。AMF 运行时由 AMD 显卡驱动提供。收到 AMD 采集设备的 D3D11 NV12 纹理后，编码工厂尝试在同一设备上使用 AMF 编码 H.264、HEVC 或 AV1。初始化或编码失败时优先回退到同一采集设备的 WMF，随后使用既有的 Windows 回退路径。

### Windows Media Foundation 编码缓冲

Intel Quick Sync 使用 HEVC 共享桌面时，每个编码器在采集显卡上创建独立的 D3D11 设备，只在复制到编码输入表面时打开共享 NV12 纹理，避免编码器重启导致采集池的互斥锁失效。MiniRTC 会在 Quick Sync 复用样本前清除其 QP 属性。HEVC 自适应只使用整帧平均 QP。

Quick Sync 的 H.264 缓冲大小由驱动决定。对于 HEVC，MiniRTC 可以在极低码率下为关键帧预留更多缓冲，在高码率下限制启动时的突发流量。若启动失败，则使用驱动默认值重试。驱动返回 `S_FALSE` 拒绝在线调整码率时，MiniRTC 会合并请求，并根据重新发送关键帧的开销决定何时重启编码。

「画质优先」模式在带宽不足时降低编码帧率以保留细节。「平衡」模式优先维持较高帧率，通常会等待 500 毫秒，确认码率变化引起的帧率限制持续生效。在这两种模式下，目标码率升至启动码率的三倍以上或降至一半以下时，编码器可在后台准备新的 HEVC 流。准备期间，MiniRTC 可拉大发帧间隔或短暂推迟开销较大的关键帧。原生 HEVC 连接选择「高」画质时，会为桌面文字保留更多像素。

其他 Media Foundation 桌面编码器可在进程启动前通过以下变量设置 `CODECAPI_AVEncCommonBufferSize`。缓冲大小与平均码率、发送准入分别控制。

| 变量 | 行为 |
| --- | --- |
| `MINIRTC_WMF_BUFFER_MS` | 默认 300；普通帧请求该时长，IDR/恢复至少 600ms。0 禁止本程序配置该属性，并不关闭驱动内部缓冲。允许 100–2000ms。 |
| `MINIRTC_WMF_INITIAL_BUFFER_MS` | 可选初始化实验，允许 100–2000ms，包含首个 IDR。未设置、0 或无效值使用 `max(普通帧时长, 600)`；不覆盖上一变量的禁用状态。 |

300/600 两个普通帧选项默认采用相同的初始化恢复预算。预算按协商码率换算为 bytes，限制到 4096–131072，再适配已知驱动范围。实验性初始化 300ms 与默认初始化 600ms 应使用第二个变量在全新进程/MFT 中对照，不能忽略首帧、周期 IDR、FIR 恢复和画质。

初始化读回成功不代表支持运行时修改。动态请求必须读回已知且满足要求的值；`S_OK`、`IsSupported` 或未知读回均不能证明生效。紧预算失败后最多请求一次恢复预算，失败即停止该实例的可选写入，不重建、不丢弃待处理 IDR；若恢复仅保留旧值，也停止动态探测。正常分辨率重建后重新查询能力。

`WMF encoder buffer state` 日志分别记录初始化确认、`dynamic_capability`、最近请求和当前读回值。`fixed_readback` 表示保留当前观察到的固定 bytes；随码率变化，`readback_equivalent_ms` 也会改变，不能持续称为 600ms。停止写入后仍周期性及在 IDR 后只读观察。`readback_verified` 仅验证属性变化，不能证明码流 HRD 合规或单帧硬上限。可选设置破坏初始化时保留一次不写该属性的全新 MFT 重试。

<a id="build"></a>

## 快速构建

准备 Git、[Xmake](https://xmake.io/guide/quick-start.html#installation) 和 C++17 编译器。Windows 使用 MSVC 与 Windows SDK，x64 的 libyuv 依赖还使用 `clang-cl`；macOS 使用 Xcode，Linux 使用 GCC / Clang。

```sh
git clone https://github.com/kunkundi/minirtc.git
cd minirtc
xmake f -m release --USE_CUDA=false -y
xmake b minirtc
```

首次构建由 Xmake 解析和下载依赖，生成 `libminirtc.a` 或 `minirtc.lib`；最终应用还需链接匹配的依赖库与系统库。CUDA、iOS、Android、HarmonyOS、构建选项及安装方法见 [构建指南](docs/INTEGRATION.md#build)。嵌入 CrossDesk 的构建应使用对应应用的平台脚本。

<a id="integration"></a>

## 接入应用

常规接入只需包含 [`<minirtc.h>`](src/api/minirtc.h)。它引入[公共类型与配置](src/api/minirtc_types.h)和[信令扩展](src/api/signaling.h)，并按功能组织 Peer 生命周期、流注册、媒体收发和直连接口。公开名称统一使用 `MiniRtc` 前缀。

只使用类型、配置或回调的模块可以单独包含 `<minirtc_types.h>`。创建 Peer 前即可通过 [`MiniRtcEstimateVideoBitrate`](docs/INTEGRATION.md#video-bitrate) 估算相机视频或屏幕共享的载荷码率。

1. 清零 `MiniRtcParams`，填写信令地址、本机身份、编解码选项、TURN 模式、SRTP 和回调。
2. 创建 Peer 并检查结果，在协商前注册视频、音频和数据流。
3. 调用 `MiniRtcInit`，等待 `MiniRtcSignalConnected`；返回 0 本身不表示登录成功。
4. 加入远程会话，等待 `MiniRtcConnectionConnected` 后再发送帧或数据。
5. 结束时停止应用侧采集和发送、退出会话，再销毁 Peer。

从 [初始化示例与回调约定](docs/INTEGRATION.md#integration) 开始，并以 [公开头文件](src/api/minirtc.h) 为接口依据。ID 会话的状态和网络报告回调按需设置。注册与媒体分属不同进程时，参见[入站会话分派](docs/INTEGRATION.md#registration)。

<a id="frames"></a>

## 媒体与内存

- CPU 视频输入为连续 **NV12**，宽高为正偶数。
- 音频输入为 **48 kHz、单声道、16-bit PCM**，每帧恰好 **10 ms / 960 字节**。
- 采集时间戳使用**单调时钟微秒**。
- 回调缓冲区是借用数据。异步使用前复制 CPU 数据；原生描述符需复制并保留所有者，使用后释放。Android MediaCodec 输出使用独立的渲染约定。

实现采集与渲染前请阅读 [媒体格式和生命周期](docs/INTEGRATION.md#frames)。

<a id="network"></a>

## 连接与自托管

使用 [CrossDesk Server](https://github.com/kunkundi/crossdesk-server) 提供 WSS 信令，Coturn 提供中继。当前会话使用服务端下发的 ICE 列表和临时 TURN 凭据；额外 STUN / TURN 节点在服务端配置。两端需要兼容的信令服务并信任其证书。

[ICE 与 TURN 模式](docs/INTEGRATION.md#network) · [TLS 与 INI 配置](docs/INTEGRATION.md#tls-与-ini-配置) · [浏览器客户端](https://github.com/kunkundi/crossdesk-web-client)

<a id="validation"></a>

## 排查与验证

[排查指南](docs/INTEGRATION.md#validation) 覆盖登录、回调、原生帧、音频、CUDA 和依赖问题。集成后需在目标平台验证登录、直连 / 中继、媒体与数据传输及退出重连；当前 Xmake 没有为旧 `tests/` 目录注册可直接运行的目标。

## 反馈与许可

[提交问题](https://github.com/kunkundi/minirtc/issues)时附上源码版本、目标平台 / 架构、Xmake 配置、编解码与 TURN 模式，以及脱敏日志。

MiniRTC 原创代码使用 [LGPL-3.0-only](LICENSE)。第三方代码、依赖和分发注意事项见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。
