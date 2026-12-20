# MiniRTC 构建与接入指南

[返回项目首页](../README_ZH.md) · [English](INTEGRATION_EN.md)

[构建](#build) · [接入流程](#integration) · [媒体与内存](#frames) · [连接配置](#network) · [排查与验证](#validation)

<a id="build"></a>

## 构建

### 环境与依赖

需要 Git、[Xmake](https://xmake.io/guide/quick-start.html#installation) 和 C++17 工具链：Windows 使用 MSVC 与 Windows SDK，x64 的 libyuv 依赖还使用 `clang-cl`；Linux 使用 GCC / Clang，macOS 使用 Xcode 工具链。iOS 构建需要完整 Xcode 与 iPhoneOS SDK。

依赖由 [xmake.lua](../xmake.lua) 与 [thirdparty](../thirdparty/xmake.lua) 的包配方解析，包括编解码库、libnice、libdatachannel、SRTP、KCP 和 UPnP 依赖栈。配方会引入 CMake、Meson、Ninja、NASM 等构建工具；首次构建需要访问依赖源，耗时与缓存状态有关。

### 桌面平台

```sh
git clone https://github.com/kunkundi/minirtc.git
cd minirtc
xmake f -m release --USE_CUDA=false -y
xmake b minirtc
```

将 `release` 改为 `debug` 可构建调试版本；使用 `-p` / `-a` 显式指定平台和架构。Windows 当前设置静态 CRT（`MT`），最终应用应保持运行库配置一致。

**CUDA：** 以下是 Linux x86-64 示例，需先安装匹配的 CUDA SDK 与 NVIDIA 驱动，并将路径替换为本机实际路径：

```sh
xmake f -p linux -a x86_64 -m release \
  --USE_CUDA=true --CUDA_DIR=/usr/local/cuda -y
xmake b minirtc
```

Windows 可使用 `--USE_CUDA=true` 配合 `CUDA_PATH` 或 `--CUDA_DIR` 指定 SDK。编入 CUDA 后仍需在 `MiniRtcParams` 中设置 `hardware_acceleration=true`；Apple 的 VideoToolbox 不需要 CUDA。

### iOS

当前 CrossDesk iOS 集成使用 **iOS 16.0+、arm64 真机**。在 macOS 终端的 MiniRTC 根目录执行：

```sh
xmake f -c -p iphoneos -a arm64 -m release \
  --target_minver=16.0 --USE_CUDA=false -y
xmake b minirtc
```

此命令生成 iOS 静态库，不会生成 App 或 XCFramework，也不代表模拟器构建已验证。切回桌面构建时应重新配置目标平台。Xcode 工程的依赖合并、链接和 SDK 环境处理可参考 CrossDesk 的 [iOS 构建脚本](https://github.com/kunkundi/crossdesk/blob/HEAD/apps/ios/scripts/build_minirtc_ios.sh)。

### Android

Android arm64 在 `hardware_acceleration=true` 时优先使用 MediaCodec 进行 H.264 / AV1 编解码；硬件不可用或失败时，编码回退到 OpenH264 / SVT-AV1，解码回退到 OpenH264 / dav1d。UPnP 关闭。SVT-AV1 使用内置的 `getauxval` CPU 检测，按运行设备选择 NEON 及扩展指令。使用 Xmake 3.1.1 和 NDK r28c，在本仓库根目录执行，`ANDROID_NDK_HOME` 指向已安装的 NDK：

```sh
xmake f -p android -a arm64-v8a -m release --ndk="$ANDROID_NDK_HOME" \
  --ndk_sdkver=26 --runtimes=c++_static --policies=package.precompiled:n -y
xmake b minirtc
```

Android 适配直接维护在本仓库内。宿主工程可直接包含本仓库的 `xmake.lua`，同时为构建产物和依赖缓存设置独立目录。创建 Peer 前，Android 宿主需将系统 TrustManager 根证书导出到应用私有 PEM 文件，并将 `SSL_CERT_FILE` 设置为该路径；MiniRTC 显式加载此文件并校验证书链及主机名。Android 与其他平台使用相同的解码任务提交逻辑，当前未限制压缩帧的解码排队长度和等待时间。

AV1 发送端设置 `params.av1_encoding = true`，添加视频流后提交 NV12 帧。启用硬件加速时先尝试 MediaCodec，失败后回退 SVT-AV1；关闭硬件加速时直接使用 SVT-AV1。实时性能取决于实际选中的编解码器、设备、分辨率和帧率。

### HarmonyOS

仓库已包含 `harmony` 平台的 Xmake 构建路径、依赖配方，以及带软件回退的 H.264 / AV1 原生解码器；编码当前使用 OpenH264 / SVT-AV1。SDK 选择和应用集成见 CrossDesk 的 [鸿蒙构建说明](https://github.com/kunkundi/crossdesk/blob/HEAD/apps/harmony/README.md)。真机能力受 SDK、权限与硬件解码器影响，当前按开发集成使用。

### 选项与产物

| 选项 | 默认值 | 说明 |
| --- | --- | --- |
| `MINIRTC_ENABLE_AOM` | `false` | 使用 libaom 发送 [AV1 双空间层视频](#video-layers)，接收端无需开启 |
| `USE_CUDA` | `false` | 在支持的平台编入 NVIDIA 编解码后端 |
| `CUDA_DIR` | 空，自动检测 | 优先显式配置，再检查 `CUDA_PATH` / `CUDA_HOME` 及常见安装路径 |
| `MINIRTC_INCLUDE_VIRTUAL_ICE_INTERFACES` | `false` | 是否允许从 VPN / TUN 等虚拟接口收集 ICE 候选 |

```sh
xmake show -t minirtc
xmake install -o build/install minirtc
```

第一条命令显示当前目标与依赖信息；第二条将库和公开头文件安装到 `build/install`。库为 `libminirtc.a` 或 Windows 上的 `minirtc.lib`。仅复制该静态库并不足以链接完整应用，还需要对应架构和配置的依赖库、系统库及 Apple frameworks。完整依赖以 Xmake 解析结果为准。

常用诊断命令：`xmake f --menu` 查看选项，`xmake b -vy minirtc` 输出详细构建日志，`xmake b -r minirtc` 重建目标。

<a id="integration"></a>

## 接入流程

常规接入只需包含 `<minirtc.h>`。手动分发 SDK 时，请将以下三个头文件放在同一目录。每个头文件都能独立用于 C11 和 C++17。

| 头文件 | 适用场景 |
| --- | --- |
| [`minirtc.h`](../src/api/minirtc.h) | 创建和管理 Peer、注册流、收发媒体或数据、建立直连。已包含公共类型和信令扩展 |
| [`minirtc_types.h`](../src/api/minirtc_types.h) | 定义配置、回调、媒体帧和网络统计，使用 TURN 模式与统计初始化辅助函数 |
| [`signaling.h`](../src/api/signaling.h) | 管理内置信令、跟踪加入请求、接入外部信令或分派入站会话 |

C 和 C++ 共用带类型前缀的常量，例如 `MiniRtcVideoCodecH264`。C 调用方使用 `MiniRtcParams params = {0};` 初始化配置。用 `MiniRtcEmptyNetTrafficStats()` 初始化网络统计。未采样的 `rtt_ms` 为 `-1`，零表示有效的 0 ms。

1. 将 `MiniRtcParams` 清零，然后填写地址、媒体选项和回调。根据需要启用 TURN 和 SRTP。
2. `MiniRtcCreatePeer(&params)` 创建实例；检查返回值。注册 `MiniRtcAddVideoStream`、`MiniRtcAddAudioStream` 和 `MiniRtcAddDataStream`，在会话协商前固定流名称。
3. 调用 `MiniRtcInit(peer)` 启动异步信令连接。**返回 0 不表示登录成功**；以 `on_signal_status` 收到 `MiniRtcSignalConnected` 为准。
4. 发起方调用 `MiniRtcJoinConnection(peer, target_id)` 请求加入会话。`user_id` 是本地登录身份，`target_id` 是远端目标。两者的格式、注册和认证规则由信令服务决定。
5. `on_connection_status` 收到 `MiniRtcConnectionConnected` 后，根据已注册的流名称发送媒体或数据。API 返回值不代表远端已收到内容。
6. 退出会话调用 `MiniRtcLeaveConnection`；停止应用侧采集和发送任务，再用 `MiniRtcDestroyPeer(&peer);` 销毁实例。销毁后指针置空，重复销毁空指针安全。

### 初始化配置示例

以下函数构造直接配置模式的参数，不发起网络连接。替换示例 IP；回调由应用实现，在 `MiniRtcCreatePeer` 前补充需要的媒体和数据接收回调。

```c
#include <stdio.h>
#include "minirtc.h"

MiniRtcParams MakeParams(const char* login_identity,
                         MiniRtcOnSignalStatus on_signal,
                         MiniRtcOnConnectionStatus on_connection,
                         MiniRtcOnNetStatusReport on_stats, void* context) {
  MiniRtcParams params = {0};
  params.use_cfg_file = false;
  snprintf(params.signal_server_ip, sizeof(params.signal_server_ip), "%s",
           "203.0.113.10");
  params.signal_server_port = 9099;
  params.hardware_acceleration = true;
  params.native_video_output = false;
  params.av1_encoding = false;
  params.turn_mode = MiniRtcTurnAutoUdpTcp;
  params.direct_start_bitrate_bps = 300000;
  params.relay_start_bitrate_bps = 300000;
  params.disable_receiver_padding_probing = true;
  params.enable_srtp = true;
  params.video_content_type = MiniRtcVideoContentTypeScreenContent;
  params.video_quality = MiniRtcVideoQualityHigh;
  params.video_frame_rate = 60;
  params.video_degradation_preference =
      MiniRtcVideoDegradationPreferenceMaintainResolution;
  params.on_signal_status = on_signal;
  params.on_connection_status = on_connection;
  params.on_net_status_report = on_stats;
  params.user_id = login_identity;
  params.user_data = context;
  return params;
}
```

`signal_server_ip` 支持主机名、IP、主机与路径，以及 `wss://` / `https://` URL。地址中显式指定的端口优先于 `signal_server_port`。可通过 `MiniRtcParseSignalServerAddress` 校验并拆分地址。示例端口 `9099` 由应用填写。

`direct_start_bitrate_bps` 和 `relay_start_bitrate_bps` 设置本机原生媒体发送端的直连、中继起始带宽估计，单位为 bps，范围为 300000–20000000。字段为零或超出范围时均使用 300000 bps。连接后，发送端根据探测结果和网络反馈调整码率。`use_cfg_file=true` 时，`MiniRtcInit` 从 INI 的 `[bandwidth]` 节读取同名键，缺失或非法值使用默认值。扩展后的 `MiniRtcParams` 需要应用与库一起重新编译。

`disable_receiver_padding_probing` 默认为 `false`，保留接收端填充探测。设为 `true` 时，每条原生连接在首个本地视频 RTP 包进入发送队列前不发送填充探测包；收到远端视频、发送音频或应用数据不会解除限制。本地视频开始发送后保留正常探测及静态画面时的 ALR 带宽恢复，视频暂停仍由暂停接口控制。该选项同时适用于直连和中继，不影响浏览器 WebRTC。INI 模式读取 `[bandwidth]` 下的同名布尔键，缺失或非法值为 `false`；创建连接后修改参数不影响已有连接。

<a id="registration"></a>

### 入站会话分派

每个 peer 选择一种初始化方式。常规设备登录使用 `MiniRtcInit`，IP 直连使用 `MiniRtcInitDirectPeer`。只有需要分离注册与媒体时才创建以下两种 peer。

1. 注册端用常规的 `MiniRtcParams` 创建 peer，调用 `MiniRtcInitRegistration(peer, route)`。无需注册流或启动 ICE 线程。库负责登录、投递回执、会话票据和重连上报。
2. `route(signal, user_data)` 按顺序收到 `MiniRtcSessionSignal`。将所需字段复制到队列后立即返回 `0`。返回非零会中止本次接入。所有指针只在回调内有效。相同远端重新接入时会产生新的 `session_id`，旧编号的上报将被拒绝。
3. 媒体端注册流，用 `signal->local_id` 和发送回调调用 `MiniRtcInitWithSignaling`。将出站信令按会话送回注册端，通过 `MiniRtcSendSignalMessage` 发出。按下表处理入站事件。

| 事件 | 媒体端操作 |
| --- | --- |
| `MiniRtcSessionStart` | 将 `remote_id`、`data` 和 `size` 传给 `MiniRtcStartIncomingSession`，用观察回调的上下文关联 `session_id` |
| `MiniRtcSessionMessage` | 将原始字节和长度传给 `MiniRtcReceiveSignalingMessage` |
| `MiniRtcSessionEnd` | 停止该会话并释放其媒体端资源 |

将观察到的事件投递给注册端，调用 `MiniRtcReportSessionEvent(registration, session_id, event)`。正常结束上报 `MiniRtcSessionClosed`，媒体端丢失或创建失败上报 `MiniRtcSessionAborted`。不要在回调内等待另一个进程或同步销毁 peer。

### 使用已有信令通道（可选 C 接口）

创建 peer 并注册媒体和数据流后，可在 C 或 C++ 中包含 `<minirtc.h>`，将已认证的设备 ID 和发送回调绑定到 peer。发送回调接收 JSON 指针、字节数和调用方上下文，入队成功返回 `0`，失败返回 `-1`。描述结构在初始化期间读取，回调和上下文须有效至 peer 销毁完成。

```c
#include <minirtc.h>

int bind_signaling(MiniRtcPeerPtr* peer, const char* local_id,
                   MiniRtcSignalingSend send, void* context) {
  MiniRtcSignalingTransport transport = {sizeof(transport), local_id, send, context};
  return MiniRtcInitWithSignaling(peer, &transport);
}
```

如果应用自行授权入站连接，可调用 `MiniRtcStartIncomingSession(peer, remote_id, ice, ice_size, observe, context)` 发起 offer。`ice` 是版本 1 的 ICE 配置 JSON，包含有效期、配置 ID 和服务器列表。`ice_size` 是 JSON 的字节数。可选的观察回调接收本次协商的 `MiniRtcSessionEvent` 和上下文。应用保管自己的票据并负责重连重报。

采用内置信令协议时，信令模块负责处理已授权的接入、交付回执、会话票据和重连重报。通过 `MiniRtcReceiveSignalingMessage(peer, message, size)` 按序投递发给该 peer 的信令。临时断线时调用 `MiniRtcSetSignalingStatus` 并传入 `MiniRtcSignalReconnecting` 以保留已有 RTC 会话。重新认证后传入 `MiniRtcSignalConnected` 恢复信令并重报会话。通道最终关闭时传入 `MiniRtcSignalClosed` 清理会话。

### IP 直连的信令转换

先认证信令通道并注册媒体流，再调用 `MiniRtcInitDirectPeer` 和 `MiniRtcStartDirectSession`。两端使用同一个 `session_id`，只有一端设置 `offerer = true`。

`send_signal` 回调给出本地路由消息。应用应复制消息并入队，核对 `transmission_id`、`user_id` 和 `remote_user_id` 与已认证会话一致，再按下表构造发往对端的 JSON。每条消息都要带上会话的 `session_id`，并省略上述三个路由字段。接收端按顺序调用 `MiniRtcReceiveDirectSignal`，直接转发回调原文会触发 `MiniRtcDirectInvalidSignal`。

| 本地消息 | 对端消息 |
| --- | --- |
| `offer` 或 `answer` | 保留 `type` 和 `sdp` |
| `new_candidate` | `type` 设为 `candidate`，保留 `ufrag`，将 `sdp` 的值写入 `candidate` |
| `new_candidate` 的 `sdp` 为 `a=end-of-candidates\r\n` | `type` 设为 `candidate`，保留 `ufrag`，设置 `end_of_candidates = true` 并省略 `candidate` |

### 回调与线程

可选的 `params.on_signal_exchange` 用于应用自定义信令认证协议。`MiniRtcSignalExchangeStagePrepareLogin` 在每次 WebSocket 打开时提供默认登录请求，`MiniRtcSignalExchangeStageIncomingMessage` 在内置处理前提供入站消息（包括登录结果）。返回 `0` 继续默认处理；正数表示写入 `response` 的 JSON 字节数，引擎发送该回复并消费当前消息；返回 `-1` 则报告认证失败，不自动回退。输出不得超过传入的容量，回调内不可同步销毁 Peer。

配置此回调后，应用负责认证状态及重连凭据；MiniRTC 不使用内置重连令牌或密码回退。标准成功登录回复仍交由引擎更新连接状态。引擎不解释应用的密钥、令牌或授权字段，未配置回调的客户端保留原行为。`MiniRtcParams` 增加了字段，接入方需使用 `MiniRtcParams params = {0};` 初始化，并重新编译应用及库。

- `on_signal_status`、`on_connection_status` 和 `on_net_status_report` 在 ID 会话中按需设置。建议监听前两项以区分登录完成与媒体连接建立。IP 直连要求提供 `on_connection_status`。
- 视频使用 `on_receive_video_frame`，音频使用 `on_receive_audio_buffer`，应用数据使用 `on_receive_data_buffer`。旧字段 `on_receive_video_buffer` 不接入当前视频帧分发路径。
- `on_signal_message` 接收未被库内部信令处理器消费的消息；它不是全部原始信令的监听器。
- `on_net_status_report` 收到的 `rtt_ms` 为 `-1` 时表示尚无样本。C 程序自行构造统计值时，可用 `MiniRtcNetTrafficStats stats = { .rtt_ms = -1 };` 表示同一初始状态。
- 回调可来自内部工作线程。将 UI 操作投递到应用线程，及时复制或保留需要的数据，并避免在回调内同步销毁 Peer。创建时库会复制 `user_id` 和配置字符串。回调与 `user_data` 必须保持有效，直至销毁完成。
- 标识和缓冲区按回调给出的长度读取，不依赖额外的 `\0` 终止符。网络报告的指针也是回调期间借用的。

<a id="frames"></a>

## 媒体格式与内存

| 数据 | 当前约定 |
| --- | --- |
| CPU 视频输入 | `MiniRtcVideoFrame`：连续 NV12，正偶数宽高，至少 `width × height × 3 / 2` 字节 |
| 原生视频 | `MiniRtcNativeVideoFrame`：按 `type` 区分 CPU NV12、CUDA NV12、`CVPixelBuffer` 或 Android MediaCodec 输出 |
| 音频输入 | `MiniRtcAudioFrame`：48 kHz、单声道、16-bit PCM，每帧 10 ms，即 480 个采样 / 960 字节 |
| 时间戳 | 采集时间使用单调时钟微秒；可用 `MiniRtcGetSystemTimeMicros(peer)`，不要混用 Unix 毫秒 |
| 普通数据 | `MiniRtcAddDataStream(..., false)` 配合 `MiniRtcSendDataFrame` |
| 可靠数据 | `MiniRtcAddDataStream(..., true)` 配合 `MiniRtcSendReliableDataFrame` |

可靠数据发送返回 `MiniRtcSendWouldBlock` 表示本次没有接收任何字节。保留原块，稍后按原顺序重试。广播只有在所有接收端均暂满时才返回此值，其他失败可能已有部分接收端成功，不要整批重发。

所有发送接口都有相应的 `*ToPeer` 形式用于指定远端。`MiniRtcRequestVideoKeyFrame` / `MiniRtcRequestAllVideoKeyFrames` 用于请求本地发送编码器产生关键帧，不是通用的远端解码恢复命令。

启用原生输出后，`frame.data` 可以为空，即使 `size` 仍为逻辑 NV12 大小。接收端应先检查 `native_frame`；需要连续 CPU 数据时先检查 `copy_to_nv12` 是否存在，再调用并检查返回值，不能直接解引用 CUDA 地址。Android MediaCodec 输出没有 `copy_to_nv12`，应使用 `payload.android_media_codec.render(owner, ANativeWindow*)`，该操作只消费一次输出缓冲区；此类型不能作为编码输入，编解码器重置后保留的令牌会失效。

**跨回调保留原生帧：** 描述符指针只在当前调用 / 回调中有效。先复制描述符并调用 `retain(owner)`，最后调用 `release(owner)`；仅保存指针或复制 `MiniRtcVideoFrame` 不会延长所有者生命周期。CPU 缓冲区也应在异步使用前复制。输入描述符须正确设置 `struct_size`、尺寸、载荷、所有者与回调，具体校验见 [native_video_frame.h](../src/frame/native_video_frame.h)。

`video_frame_rate` 初始配置支持 30、60、120 和 144 fps，其他值归一化为 60。会话中的 `MiniRtcUpdateVideoSettings` 还支持 15 fps。降级策略可选 `MaintainFrameRate`、`MaintainResolution`、`Balanced`。应用仍负责按合适的频率提交采集帧。

### 设置编码尺寸和画质下限

发送端在收到 `MiniRtcConnectionConnected` 后，使用回调提供的远端 ID 和字节数，为该连接的所有显示流设置下限。重新连接后需再次设置。

```c
int result = MiniRtcUpdateVideoMinimums(
    peer, remote_id, remote_id_size, 720, MiniRtcVideoQualityFloorMedium);
```

短边参数传入 0 可取消尺寸下限，也是未调用接口时的默认行为。有效范围为 2～16384 个物理像素，奇数向上取偶。成功返回 0，参数无效或连接不可用时返回 -1。每个显示器按自身比例计算，例如设置 720 后，1920×1080 可降至 1280×720，1080×1920 可降至 720×1280，800×600 保持原尺寸。

下限适用于启动、带宽或编码负载降档和关键帧重试，优先于画质预设。源尺寸、`MiniRtcUpdateVideoResolution` 设置的视口、编码器及接收端协商的上限仍然有效。下限约束编码输入尺寸，不改变 SVC 分层选择或预留带宽。弱网下可能出现更强的压缩或更长的帧间隔。

最后一个参数配置最低画质，独立于 `MiniRtcUpdateVideoSettings` 的画质预设。两个下限默认都关闭。传入 `0, MiniRtcVideoQualityFloorOff` 可同时关闭。只想调整短边时，可调用 `MiniRtcUpdateVideoMinShortEdge` 保留当前画质下限。

| 最低画质 | H.264 QP | H.265 平均 QP | AV1 量化值（0～63） |
| --- | ---: | ---: | ---: |
| `MiniRtcVideoQualityFloorOff` | — | — | — |
| `MiniRtcVideoQualityFloorLow` | 40 | 38 | 46 |
| `MiniRtcVideoQualityFloorMedium` | 37 | 约 35 | 42 |
| `MiniRtcVideoQualityFloorHigh` | 34 | 约 31 | 36 |

表中数值是预测帧的调节阈值。开启后，单帧可用码量不足或一段时间内的平均量化值超过阈值时，发送端优先降帧率，最低可调到 5 FPS，条件改善后逐档恢复。没有可靠反馈时（例如 H.265 只有局部 QP 样本），发送端按码率和画面尺寸估算。为了尽量保持出画，允许个别帧或弱网时段低于目标画质。接口不强制每帧的 QP 上限，也不保证各编码器的主观观感完全一致。

### 原生屏幕共享的码率回压

发送队列预计还需至少 60 ms 才能发完，而且按最近的预测帧大小估算，下一帧会超出剩余预算时，发送端会记录一次超限。相邻两次超限间隔不超过 250 ms 才触发回压。回压仅限制编码器目标码率，最多下调当前预算的 15%，并扣除发送队列已经施加的限制。帧率仍按原媒体预算计算。队列降至 30 ms 以下持续 150 ms 或连续 600 ms 没有再次确认超限后，解除这项限制。队列达到 120 ms 或最老包等待达到 150 ms 时，仍会拒绝新帧。

### 原生连接的接收平滑

接收平滑默认关闭。使用 INI 初始化的 ID 连接可以在 MiniRTC 配置文件中设置新连接的默认值。

```ini
[video decoding]
playout_smoothing = true
```

ID 连接和 IP 直连都可在连接成功后为指定远端开启平滑。该设置对当前原生连接的所有接收视频流生效，重新连接时恢复默认值。

```cpp
int rc = MiniRtcSetVideoPlayoutSmoothing(peer, remote_id, remote_id_size, true);
```

调用成功返回 0，无效参数、找不到远端或不支持的传输返回 -1。传入 `false` 可关闭平滑。浏览器 WebRTC 的播放时序由浏览器控制。

平滑器按流统计最近 60 帧的采集到组帧耗时，至少取得 12 个有效样本后才开始调节。当第 95 百分位与最小值相差至少 8 ms 时，提前到达的帧在解码前最多等待 50 ms。等待前序帧或解码器已经消耗的时间会从中扣除。关键帧、进入软恢复的帧、缺少有效采集时间的帧直接放行。在本端向 `mouse` 或 `keyboard` 通道发送数据后的 750 ms 内，接收端暂停平滑。

弱网纠错与该开关独立。双方协商 `rs-v1`、RTX 和 `a=x-minirtc-fec-span:1` 后，RTT 超过 75 ms 时，小型预测帧可以共用一个纠错块，最长收集 50 ms。媒体包正常发送，只有校验包需要等待。关键帧和不支持该扩展的对端继续按帧纠错。

<a id="video-layers"></a>

### 原生连接的可伸缩视频编码（SVC）

原生视频默认使用单层（L1T1），高 RTT 或持续丢包也不会自动开启 L1T2。使用 INI 初始化的 ID 连接可在发送端显式开启分层。

```ini
[video encoding]
experimental_svc = true
```

对于 ID 连接或 IP 直连，可在创建 Peer 后、开始协商前调用 `MiniRtcSetExperimentalSvc(peer, true)`。传入 `false` 恢复单层。初始化时，INI 中的显式设置优先于此前的 API 设置。开关只影响之后协商的原生连接，已有连接保持原设置。接收平滑由 `[video decoding]` 下的 `playout_smoothing` 独立控制。

开启后，发送端向编码器请求 L1T2，并允许协商 AV1 空间分层。不支持时域分层的编码器可以回退到单层。时域分层仅需发送端开启。AV1 空间分层需要双方开启，且发送端须编入 libaom。`MiniRtcSetVideoLayerLimit` 只限制已启用的层，不能开启 SVC。

原生 H.264 和 H.265 连接协商 `a=x-minirtc-discardable:1 14` 后，发送端会在可丢弃的 T1 包和紧随其后的 T0 预测帧首包中附带 4 字节的 RTP 扩展。接收端据此跳过缺失的 T1，继续等待更早的参考帧修复。未协商该能力或无法确认范围时，按常规丢包处理。该机制需要已有的单字节绝对发送时间扩展，且其 ID 不能占用 14。

层号从 0 开始。每路视频使用一个 SSRC，同一采集时刻的所有空间层共用一个 RTP 时间戳。发送端在分配 RTP 序号和生成纠错包之前过滤时域增强帧。发送队列积压时可暂时只发 T0，队列恢复后再发 T1。关键帧始终属于 T0。

| 模式 | 编码器 | 切层行为 |
| --- | --- | --- |
| `L1T2` | OpenH264、NVENC H.264 / H.265 / AV1、Android MediaCodec H.264 | 保持分辨率，T0 通常保留约一半帧率 |
| `L1T2` | Windows Media Foundation、AMD AMF、macOS 11.3+ 低延迟 VideoToolbox 的 H.264 / H.265 | 支持时请求两个时域层。只过滤码流或编码器明确标识的非参考帧 |
| `L1T2` | SVT-AV1 | 将低延迟编码的所有参考帧归入 T0，只有高层非参考帧归入 T1。默认构建即可使用 |
| `L1T2` | Windows Media Foundation、AMD AMF、Android MediaCodec 的 AV1 | 请求两个时域层。仅当单帧码流明确不更新任何参考槽时，才允许过滤该帧。无法确认时保留原帧 |
| `L2T2` | 启用 `MINIRTC_ENABLE_AOM` 的 libaom AV1 | S0 宽高约为输入的一半，S1 为完整尺寸。码率降低时暂停 S1，恢复时从当前 S0 的基础时域帧重建 S1 的参考关系，无需额外关键帧。输入短边小于 180 像素时使用 `L1T2` |

[NVENC 13.0](https://docs.nvidia.com/video-technologies/video-codec-sdk/13.0/nvenc-video-encoder-api-prog-guide/) 分别查询 H.264、H.265 和 AV1 的时域 SVC 能力。开启 SVC 且设备支持至少两层时请求 L1T2。驱动拒绝该配置时，编码器会按单层重试。Windows 上直连 NVENC 无法启用 H.265 分层时，还会尝试 Media Foundation。仅在码流中检测到可独立丢弃的帧后，统计中的 `video_encoder` 才会标出 NVENC 的 L1T2 模式。

部分 Intel AV1 驱动在调整码率时会额外产生关键帧，也可能在接受新码率后异步报错。Media Foundation 编码器会按当前码率重新打开并重试该帧。若启动即报错或同一会话再次报错，重试时不再请求分层。

AV1 双空间层按方向协商。发送方声明 `a=x-minirtc-av1-svc-send:L2T2`，接收方声明 `a=x-minirtc-av1-svc-recv:L2T2`。该方向协商成功后用 dav1d 解码，应用应按每帧实际宽高显示。旧版对端保留单一分辨率，发送端仍可过滤 SVT-AV1 的非参考帧。浏览器连接不使用这些私有属性。

连接建立后，调用 `MiniRtcSetVideoLayerLimit` 限制发往指定对端的一路视频。最后两个参数依次是最高空间层和最高时域层，均可取 0 或 1。将 `display` 换成注册的发送流 ID。

```c
// 只允许基础层。使用 (0, 1) 可在低分辨率下保留两个时域层。
int result = MiniRtcSetVideoLayerLimit(peer, remote_id, remote_id_size, "display", 0, 0);
```

传入 `(1, 1)` 恢复默认的自动选择。返回 0 表示已记录上限，后续帧仍受编码器能力和可用码率约束。单层编码器继续发送基础层。参数无效、对端或发送流不存在、传输方式不支持时返回 -1。

<a id="video-bitrate"></a>

### 估算视频码率

调用 `MiniRtcEstimateVideoBitrate` 无需创建 Peer。传入正的宽、高和帧率。引擎按画质预设限制像素数，宽高同时传 0 时直接使用该预设的像素上限。

```c
#include <minirtc.h>

MiniRtcVideoBitrateEstimate EstimateScreenVideo(void) {
  return MiniRtcEstimateVideoBitrate(
      MiniRtcVideoContentTypeScreenContent, MiniRtcVideoQualityHigh,
      1920, 1080, 60);
}
```

结果单位为 bit/s。`recommended_bps` 是建议视频载荷码率，`maximum_bps` 是该内容的码率上限。屏幕共享按像素总数和帧率连续估算，最低按 320×180 的像素数计算，最高按 144 fps 计算。相机视频使用 `MiniRtcVideoContentTypeRealtimeVideo`，按分辨率估算，`maximum_bps` 为 0 表示由传输层分配带宽。两个字段同时为 0 表示参数无效。

同样是 60 fps，1080p 的建议值和上限分别为 17 和 20 Mbps，4K（3840×2160）为 50 和 64 Mbps。其他尺寸按实际像素数计算。原生连接的平衡模式还会按流统计近期增量帧的大小，结合编码器量化参数（QP）和队列状态调整可用分辨率。此反馈只影响运行时选择，不改变查询结果。

从旧版 `screen_bitrate.h` 迁移时，改为包含 `<minirtc.h>` 并链接新版 MiniRTC。查询仅返回视频载荷估值，不测量带宽。应用调用 `MiniRtcUpdateVideoBitrateLimit` 设置每个远端的总视频预算时，需自行考虑多路视频、协议和重传冗余开销。

<a id="network"></a>

## 连接与配置

### 会话 ICE 配置

当前客户端上报 `ice_config_version: 1`，由服务端为每次连接下发带有效期的完整 `ice` 列表，替代本地 STUN / TURN 地址。额外或备用节点应配置在服务端的 `CROSSDESK_ICE_SERVERS`。显式空列表表示仅使用本地候选；强制中继模式仍要求列表中存在匹配的 TURN 节点。

协商该能力后，MiniRTC 会拒绝缺失、格式错误或过期的会话配置。兼容旧服务端时可接收未过期的旧 `turn` 凭据；两种有效配置都没有时，连接建立失败。`MiniRtcParams` 的静态地址不会覆盖服务端列表。实现见 [连接配置](../src/pc/peer_connection.cpp) 与 [ICE 数据结构](../src/ice/ice_server_config.h)。

### TURN、UPnP 与虚拟网卡

| `turn_mode` | 行为 |
| --- | --- |
| `MiniRtcTurnDisabled` | 仅直连 / STUN 候选 |
| `MiniRtcTurnAutoUdpTcp` | 直连候选，加 TURN UDP / TCP 回退 |
| `MiniRtcTurnForceUdp` | 仅 TURN UDP 中继 |
| `MiniRtcTurnForceTcp` | 仅 TURN TCP 中继 |
| `MiniRtcTurnForceUdpTcp` | 仅中继，使用服务端下发的 UDP / TCP；可用候选优先 UDP |

- 与当前 CrossDesk Server 配合时，登录和协商消息会携带临时 TURN 凭据。库收到时校验 `host`、`port`、`username`、`password`、`expires_at`，更新后续连接配置；无需把 `COTURN_AUTH_SECRET` 写入应用。
- 示例参数将静态 TURN 地址与用户名 / 密码留空，使用服务端下发值。需要中继时，服务端必须正确配置 Coturn、公布可达地址并签发有效凭据；`MiniRtcTurnAutoUdpTcp` 本身不会部署中继服务。
- 桌面 libnice 构建启用 UPnP，可在非强制中继模式尝试网关映射。iOS、Android 和 HarmonyOS 配方禁用 UPnP；实际映射能力还取决于网关。
- 使用 Trickle ICE 时，发起端在 Offer 成功交给信令层后开始收集本地和 STUN 候选。处理有效 Answer 后才按序发出候选并启动 TURN。代理、强制中继、可靠 ICE 和指定地址直连沿用原时序。设置 `MINIRTC_ICE_EARLY_GATHER=0` 可关闭提前收集。提前取消可能多产生 STUN 请求。
- 自动模式下，若同一网络和设备对在 5 分钟内有通过 DTLS 验证的内存记录，且上次从收集到直连就绪不超过 1 秒，备用 TURN/UDP 最多推迟 150 毫秒。各地址族的首个 UDP 节点和 TCP/TLS 不参与这次推迟。只有本次 UDP 直连已就绪并通过 DTLS 验证才省去备用分配。候选结束标记会等待分配决策完成。设置 `MINIRTC_ICE_STAGE_TURN=0` 可关闭分阶段分配。
- 桌面端可在第二次普通 UDP 主机检查时优先覆盖另一地址族。Android、iOS 和 HarmonyOS 构建在双栈环境下优先收集一个全局 IPv6 地址和一个 IPv4 地址，命中历史提示的当前地址排在最前。另一地址族的候选通过 Trickle ICE 延迟到达时，后续普通 UDP 直连检查仍可优先覆盖它，包括对端的反射候选。触发检查和重连提示保持优先，检查节奏、发送预算及 TURN 回退时序不变。
- 双方支持中继转直连且单组件没有可继续检查的直连候选时，控制端可提名唯一通过检查的 UDP 中继路径。若对端仍在收集，最多额外等待 250 毫秒以接收迟到的直连候选。后续的直连升级照常进行。
- 双方支持中继转直连时，首次选中中继后的 30 秒内仍会尝试直连。普通 UDP 直连候选对一旦通过验证，控制端即可发起首次提名，无需等待第二条路径。强制中继模式不执行升级。
- 双方在 SDP 中协商 `a=x-minirtc-late-check:1` 并完成 DTLS 身份验证后，仍走中继的会话可在首次选中中继后 60～65 秒复查已有的直连 UDP 候选对。仅当本端曾收到有效的直连响应时，才可在 180～185 秒再次复查。进程繁忙时跳过。每端每轮最多选择 2 对，在 6 秒内最多主动发送 12 次检查请求（含重传和提名）。复查复用原有套接字，无需额外信令往返或新建 TURN 分配。
- 旧版对端和代理连接不启用上述延后复查。启动进程前设置 `MINIRTC_ICE_LATE_CHECKS=0` 可关闭延后复查，保留首轮升级。
- 双方支持中继转直连时，单组件 UDP 直连通过本次检查和提名、且双方收发许可有效后即可就绪。其余高优先级检查继续在后台完成。首次连接和未命中缓存时也适用。
- 客户端按信令服务、本机与对端 ID 隔离成功路径。仅在 DTLS 验证通过且 UDP 直连就绪后记录。进程内最多保存 128 组，30 秒内优先检查匹配的当前候选，5 分钟内优先复用本地端口，30 分钟后或本机地址列表变化时失效。
- 正常关闭会话时，客户端将最多 128 条长期记录写入 `ice-paths-v1`。应用可在初始化前调用 `MiniRtcSetIcePathCacheDirectory(peer, directory)` 指定该 peer 的缓存目录。未指定时使用用户缓存目录下的 `minirtc` 子目录。文件保存设备对和网络的哈希、网卡索引、本地端口、候选类型、时间及连接表现，不写入明文设备 ID、IP、对端端口或凭据。只有本地网络和接口匹配才使用历史。在最后一次成功后的 7 天内尝试绑定原本地端口一次，端口占用时立即回退到系统分配。30 天内可以根据历史耗时、成功情况和新旧程度优先检查一条当前候选。
- Android、iOS 和 HarmonyOS 构建还会在同一条已通过 DTLS 验证的 UDP 直连路径持续就绪 2 秒后异步保存一次，减少应用在断开前被系统终止时丢失的记录。正常关闭时仍会更新记录，每次会话只统计一次连接表现。
- 新记录可附带仅用于排序的摘要。设备对、信令服务、IPv4 地址集合、非链路本地 IPv6 的 /64 前缀集合和出口网卡索引必须一致。IPv4 路径还要求出口地址相同。Android、iOS 和 HarmonyOS 的 IPv6 路径允许临时地址在同一出口 /64 内轮换，也适用于纯 IPv6 网络。摘要命中只优先检查当前候选，不复用旧端口。出口通过已解析的 ICE 服务地址在本地选择，不发送数据。无法确认出口时或读取旧格式记录时只做严格匹配。设置 `MINIRTC_ICE_HISTORY_RANK=0` 可关闭该摘要的学习和使用。
- 重连仍需本次会话的 ICE 验证，不向历史地址单独发包。强制中继、代理、可靠 ICE 和指定地址的局域网直连跳过缓存。启动前设置 `MINIRTC_ICE_PATH_HISTORY=0` 可禁用磁盘读写，保留内存缓存。设置 `MINIRTC_ICE_PATH_CACHE=0` 关闭两级缓存，保留快速就绪。关闭开关不会删除原有缓存文件。
- Windows、Linux 和 macOS 使用设备 ID 建连时，优先发布和检查系统能够识别为有线以太网的直连候选。Wi-Fi 和介质类型未知的候选仍参与连通性检查，有线路径不可达时可通过其他可达候选建连。
- 默认忽略若干虚拟接口前缀，包括 Docker、TUN / TAP、WireGuard、Tailscale、ZeroTier。Windows 同时匹配网卡显示名称和驱动描述，并跳过 Fake-IP 隧道常用的 `198.18.0.0/15` 地址。需要通过 VPN 或该网段收集候选时，以 `--MINIRTC_INCLUDE_VIRTUAL_ICE_INTERFACES=true` 重新配置并构建。列表与补丁见 [libnice 配方](../thirdparty/libnice/xmake.lua)。

### TLS 与 INI 配置

信令通过 WSS 连接，证书验证使用系统信任能力。自签服务端需要在运行应用的设备上信任根证书；排查证书有效期与主机名 / IP，证书错误通过 `MiniRtcSignalTlsCertError` 报告。服务部署和端口说明见 [CrossDesk Server](https://github.com/kunkundi/crossdesk-server)。

`use_cfg_file=true` 时，从 `cfg_path` 指向的 INI 读取服务器与媒体配置，直接填写的对应 `MiniRtcParams` 字段不会作为逐项回退值。`cfg_path` 是固定字符数组，应复制路径内容；回调、`user_id`、`user_data` 仍由 `MiniRtcParams` 提供。

[config/config.ini](../config/config.ini) 是历史配置示例，包含旧地址和静态 TURN 凭据，不能直接作为当前部署配置使用。INI 缺省值与零初始化的 `MiniRtcParams` 也不同；支持的字段与解析规则以 [PeerConnection::Init](../src/pc/peer_connection.cpp) 为准。

<a id="validation"></a>

## 排查与验证

| 现象 | 检查方向 |
| --- | --- |
| `MiniRtcInit` 返回成功但未登录 | 等待信令状态回调，检查 WSS 地址、服务可达性及证书 |
| 登录时崩溃 | 检查回调签名以及上下文是否存活至销毁完成 |
| 可登录但无法建立会话 | 检查双方服务、远端 ID / 密码、TURN 凭据、UDP / TCP 与中继端口 |
| 启用原生输出后黑屏 | 不要只读取 `data`；检查帧类型、stride、所有者生命周期及渲染路径 |
| 音频帧被拒绝 | 确认是 48 kHz 单声道 16-bit PCM，且每次提交恰好 10 ms |
| CUDA 编译或链接失败 | 检查平台 / 架构、SDK 路径、驱动、依赖与最终应用的链接设置 |
| UPnP / libnice 符号或扩展缺失 | 检查是否使用当前包配方与补丁，避免混用旧缓存或另一套 GLib / GUPnP |

用 `xmake build turn_policy_test` 构建并执行 `xmake run turn_policy_test` 验证 TURN 模式，并按 [ICE 测试说明](../tests/ice/README.md) 运行 Coturn 联调。[旧 PeerConnection 示例](../tests/peerconnection/host.cpp) 使用已移除的接口。

验证集成时，至少构建目标平台并完成两端登录、直连 / 强制 TURN、媒体收发、数据收发与退出重连。公开头文件的编译检查不能替代这些网络和媒体测试。实际应用可参考 CrossDesk 的 [桌面集成](https://github.com/kunkundi/crossdesk/blob/HEAD/apps/desktop/src/gui/runtime/gui_runtime.cpp) 和 [iOS 桥接](https://github.com/kunkundi/crossdesk/blob/HEAD/apps/ios/CrossDeskMobile/Bridge/CrossDeskRTCBridge.h)。

### 当前中继协议

原生传输的网络统计通过 `stats.relay_protocol` 报告本机到 TURN 服务器实际使用的协议（`UDP`、`TCP` 或 `TLS`）。选定候选对之前、直连时或仅对端使用中继时，该字段为空。更新 SDK 后需重新编译使用此统计结构的程序。
