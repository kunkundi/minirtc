# MiniRTC build and integration guide

[Project overview](../README.md) · [中文](INTEGRATION.md)

[Build](#build) · [Integration](#integration) · [Frames and ownership](#frames) · [Connectivity](#network) · [Troubleshooting](#validation)

<a id="build"></a>

## Build

### Tools and dependencies

Install Git, [Xmake](https://xmake.io/guide/quick-start.html#installation), and a C++17 toolchain: MSVC with the Windows SDK on Windows, GCC / Clang on Linux, or the Xcode toolchain on macOS. The Windows x64 libyuv dependency also uses `clang-cl`. iOS builds require full Xcode and the iPhoneOS SDK.

[xmake.lua](../xmake.lua) and the [thirdparty recipes](../thirdparty/xmake.lua) resolve codecs, libnice, libdatachannel, SRTP, KCP, and the UPnP dependency stack. Recipes bring in build tools such as CMake, Meson, Ninja, and NASM. The first build needs access to dependency sources; build time depends on the package cache.

### Desktop platforms

```sh
git clone https://github.com/kunkundi/minirtc.git
cd minirtc
xmake f -m release --USE_CUDA=false -y
xmake b minirtc
```

Replace `release` with `debug` for a debug build. Use `-p` / `-a` to select a platform and architecture explicitly. Windows currently uses the static CRT (`MT`); keep the final application's runtime configuration compatible.

**CUDA:** this example targets Linux x86-64. Install the appropriate CUDA SDK and NVIDIA driver first, and replace the SDK path with your local path:

```sh
xmake f -p linux -a x86_64 -m release \
  --USE_CUDA=true --CUDA_DIR=/usr/local/cuda -y
xmake b minirtc
```

On Windows, use `--USE_CUDA=true` with `CUDA_PATH` or `--CUDA_DIR`. A CUDA build also requires `hardware_acceleration=true` in `MiniRtcParams` to request the hardware path. VideoToolbox on Apple platforms does not require CUDA.

### iOS

The current CrossDesk iOS integration targets **iOS 16.0+ on physical arm64 devices**. Run from the MiniRTC root in a macOS terminal:

```sh
xmake f -c -p iphoneos -a arm64 -m release \
  --target_minver=16.0 --USE_CUDA=false -y
xmake b minirtc
```

This builds an iOS static library, not an App or XCFramework, and does not establish simulator support. Reconfigure the target platform before returning to desktop builds. See CrossDesk's [iOS build script](https://github.com/kunkundi/crossdesk/blob/HEAD/apps/ios/scripts/build_minirtc_ios.sh) for dependency merging, linking, and SDK environment handling in an Xcode project.

### Android

Android arm64 supports MediaCodec H.264 / AV1 encoding and decoding when `hardware_acceleration=true`, falling back to OpenH264 / SVT-AV1 encoding and OpenH264 / dav1d decoding when hardware is unavailable or fails. UPnP is disabled. SVT-AV1 uses its built-in `getauxval` CPU detection to dispatch NEON and optional instructions at runtime. Use Xmake 3.1.1 and NDK r28c; from this repository's root, point `ANDROID_NDK_HOME` at the installed NDK:

```sh
xmake f -p android -a arm64-v8a -m release --ndk="$ANDROID_NDK_HOME" \
  --ndk_sdkver=26 --runtimes=c++_static --policies=package.precompiled:n -y
xmake b minirtc
```

All Android support lives in this repository. An embedding application can include its `xmake.lua` directly while keeping build and package caches in a separate directory. Before creating a peer, the Android host must export its system TrustManager roots to an app-owned PEM file and set `SSL_CERT_FILE` to that path. MiniRTC loads that file explicitly and verifies the certificate chain and hostname. Android uses the same decode task submission logic as the other platforms; compressed-frame queue length and waiting time are currently unbounded.

To send AV1, set `params.av1_encoding = true`, add a video stream and submit NV12 frames. With hardware acceleration enabled, MediaCodec is tried first and falls back to SVT-AV1; with it disabled, encoding uses SVT-AV1 directly. Real-time performance depends on the selected codec, device, resolution, and frame rate.

### HarmonyOS

The repository includes a `harmony` Xmake target path, dependency recipes, and a native H.264 / AV1 decoder with software fallback. Encoding currently uses OpenH264 / SVT-AV1. See CrossDesk's [HarmonyOS build guide](https://github.com/kunkundi/crossdesk/blob/HEAD/apps/harmony/README.md) for SDK selection and app integration. Physical-device support depends on the SDK, permissions, and decoder capabilities; these are development integrations.

### Options and artifacts

| Option | Default | Description |
| --- | --- | --- |
| `MINIRTC_ENABLE_AOM` | `false` | Enable libaom for [two-spatial-layer AV1 sending](#video-layers). Receivers can leave it off. |
| `USE_CUDA` | `false` | Compile NVIDIA codec backends on supported platforms |
| `CUDA_DIR` | Empty; auto-detected | Explicit configuration takes priority, followed by `CUDA_PATH` / `CUDA_HOME` and common installation paths |
| `MINIRTC_INCLUDE_VIRTUAL_ICE_INTERFACES` | `false` | Allow ICE candidate gathering from VPN / TUN and other virtual interfaces |

```sh
xmake show -t minirtc
xmake install -o build/install minirtc
```

The first command shows the resolved target and dependencies; the second installs the library and public headers under `build/install`. The archive is `libminirtc.a`, or `minirtc.lib` on Windows. Copying this archive alone is insufficient to link a complete application: matching dependency libraries, system libraries, and Apple frameworks are also needed. Use Xmake's resolved configuration as the dependency source of truth.

Useful commands: `xmake f --menu` shows options, `xmake b -vy minirtc` enables verbose build output, and `xmake b -r minirtc` rebuilds the target.

<a id="integration"></a>

## Integration

For ordinary integration, include `<minirtc.h>`. When distributing the SDK manually, keep the three headers in the same directory. Each compiles independently in C11 and C++17.

| Header | When to use it |
| --- | --- |
| [`minirtc.h`](../src/api/minirtc.h) | Manage peers, register streams, exchange media and data, or start direct sessions. Includes shared types and signaling extensions. |
| [`minirtc_types.h`](../src/api/minirtc_types.h) | Define configuration, callbacks, frames and network reports. Includes TURN policy and statistics initialization helpers. |
| [`signaling.h`](../src/api/signaling.h) | Manage built-in signaling, track join requests, supply external signaling or route incoming sessions. |

C and C++ use the same prefixed constants, such as `MiniRtcVideoCodecH264`. In C, initialize configuration with `MiniRtcParams params = {0};`. Use `MiniRtcEmptyNetTrafficStats()` to initialize a report with `rtt_ms` set to `-1` until a sample is available. Zero represents a valid 0 ms sample.

1. Zero-initialize `MiniRtcParams`, then set endpoints, media options, and callbacks. Enable TURN and SRTP as needed.
2. Call `MiniRtcCreatePeer(&params)` and check the result. Register streams with `MiniRtcAddVideoStream`, `MiniRtcAddAudioStream`, and `MiniRtcAddDataStream` before negotiating a session.
3. Call `MiniRtcInit(peer)` to start asynchronous signaling. **A zero return value does not mean login succeeded**; wait for `MiniRtcSignalConnected` through `on_signal_status`.
4. Call `MiniRtcJoinConnection(peer, target_id)` to request a session. `user_id` identifies the local peer and `target_id` identifies the remote peer. The signaling service defines identity formats, registration and authentication.
5. After `on_connection_status` reports `MiniRtcConnectionConnected`, send media or data using the registered stream names. API return values do not confirm remote delivery.
6. Call `MiniRtcLeaveConnection` to leave the session. Stop application capture and sending tasks before calling `MiniRtcDestroyPeer(&peer);`. Destruction clears the pointer. Repeating the call with a null handle is safe.

### Configuration example

This function builds parameters for direct configuration; it does not open a network connection. Replace the example IP. Implement the callbacks in your application and add the required media/data receive callbacks before calling `MiniRtcCreatePeer`.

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

`signal_server_ip` accepts a hostname, an IP address, a host/path, or a `wss://` / `https://` URL. An explicit port in the address takes precedence over `signal_server_port`. Use `MiniRtcParseSignalServerAddress` to validate and split the address. The example port `9099` is supplied by the application.

`direct_start_bitrate_bps` and `relay_start_bitrate_bps` set the local native media sender's initial bandwidth estimates for direct and relay paths, in bps, within 300000–20000000. Both estimates default to 300000 bps for zero or out-of-range values. The sender uses probe results and network feedback to adjust the rate after connection. With `use_cfg_file=true`, `MiniRtcInit` reads the same keys from the INI's `[bandwidth]` section, using defaults for missing or invalid values. Rebuild the application and library together for the extended `MiniRtcParams` structure.

`disable_receiver_padding_probing` defaults to `false`, preserving receiver-side padding probes. With `true`, each native connection suppresses padding probes until its first local video RTP packet enters the send queue; receiving remote video or sending audio/application data does not lift the restriction. Once local video starts, normal probing and ALR bandwidth recovery during static content remain available; the video pause API still controls paused sending. This applies to direct and relay paths, not browser WebRTC. INI mode reads the same boolean key from `[bandwidth]`, defaulting to `false` for missing or invalid values. Changing the parameter after creating a connection does not update that connection.

<a id="registration"></a>

### Incoming session routing

Choose one initializer per peer. Use `MiniRtcInit` for ordinary device login or `MiniRtcInitDirectPeer` for IP direct sessions. To separate registration and media, create two kinds of peers.

1. Create a registration peer with the usual `MiniRtcParams` and call `MiniRtcInitRegistration(peer, route)`. It handles login, delivery receipts, session tickets and recovery reports without registering streams or starting an ICE worker.
2. The worker calls `route(signal, user_data)` in signaling order. Copy the required fields of `MiniRtcSessionSignal` into a queue and return `0` promptly. A nonzero return aborts this admission. All pointers are borrowed for the callback. A rejoin gets a new `session_id` and reports for the old ID are rejected.
3. Register streams on the media peer and call `MiniRtcInitWithSignaling` with `signal->local_id` and a send callback. Route outbound messages back to the registration peer for transmission with `MiniRtcSendSignalMessage`. Dispatch incoming events as follows.

| Event | Media peer action |
| --- | --- |
| `MiniRtcSessionStart` | Pass `remote_id`, `data` and `size` to `MiniRtcStartIncomingSession`. Associate the observer context with the `session_id`. |
| `MiniRtcSessionMessage` | Pass the original bytes and size to `MiniRtcReceiveSignalingMessage`. |
| `MiniRtcSessionEnd` | Stop this session and release its media resources. |

Queue observations for the registration owner to call `MiniRtcReportSessionEvent(registration, session_id, event)`. Report `MiniRtcSessionClosed` on normal teardown and `MiniRtcSessionAborted` if endpoint creation fails or the endpoint disappears. Avoid waiting for another process or destroying a peer inside a callback.

### Using an existing signaling channel (optional C API)

After creating the peer and registering its streams, include `<minirtc.h>` in C or C++ to bind the authenticated device ID and send callback to the peer. The callback receives a JSON buffer, its byte count and the caller's context. Return `0` when queued or `-1` on failure. Initialization reads the descriptor during the call. Keep the callback and context valid until peer destruction completes.

```c
#include <minirtc.h>

int bind_signaling(MiniRtcPeerPtr* peer, const char* local_id,
                   MiniRtcSignalingSend send, void* context) {
  MiniRtcSignalingTransport transport = {sizeof(transport), local_id, send, context};
  return MiniRtcInitWithSignaling(peer, &transport);
}
```

Applications that authorize incoming connections themselves can generate an offer with `MiniRtcStartIncomingSession(peer, remote_id, ice, ice_size, observe, context)`. Pass a version-1 ICE configuration JSON buffer with an expiry, configuration ID and server list. Supply its byte count as `ice_size`. The optional observer receives the `MiniRtcSessionEvent` for this negotiation and the supplied context. The application manages its own tickets and recovery reports in this mode.

With the built-in signaling protocol, the signaling module handles admissions, delivery receipts, tickets and recovery reports. Deliver messages addressed to the peer in order through `MiniRtcReceiveSignalingMessage(peer, message, size)`. During a temporary interruption, pass `MiniRtcSignalReconnecting` to `MiniRtcSetSignalingStatus` to preserve established RTC sessions. After reauthentication, pass `MiniRtcSignalConnected` to resume signaling and replay session reports. Pass `MiniRtcSignalClosed` when the channel closes permanently to retire the sessions.

### IP direct signaling

Authenticate the signaling channel and register streams before calling `MiniRtcInitDirectPeer` and `MiniRtcStartDirectSession`. Use the same `session_id` on both peers and set `offerer = true` on exactly one peer.

Copy and queue the local routing message from `send_signal`. Check `transmission_id`, `user_id` and `remote_user_id` against the authenticated session, then construct the outgoing JSON as shown below. Include the agreed `session_id` on every message and omit the three local routing fields. Deliver messages in order to `MiniRtcReceiveDirectSignal`. Forwarding the callback payload unchanged triggers `MiniRtcDirectInvalidSignal`.

| Local message | Message for the remote peer |
| --- | --- |
| `offer` or `answer` | Keep `type` and `sdp`. |
| `new_candidate` | Set `type` to `candidate`, keep `ufrag` and copy the `sdp` value into `candidate`. |
| `new_candidate` with `sdp` equal to `a=end-of-candidates\r\n` | Set `type` to `candidate`, keep `ufrag`, set `end_of_candidates = true` and omit `candidate`. |

### Callbacks and threads

The optional `params.on_signal_exchange` callback adapts application-specific signaling authentication. `MiniRtcSignalExchangeStagePrepareLogin` supplies the default login request on every WebSocket open; `MiniRtcSignalExchangeStageIncomingMessage` supplies incoming messages before internal handling, including login results. Return `0` for normal processing, a positive number for the JSON bytes written into `response` (sent by the engine while consuming the current message), or `-1` to fail authentication without fallback. Respect the supplied output capacity and never destroy the peer synchronously inside the callback.

With an adapter, the application owns authentication state and reconnect credentials; MiniRTC does not apply its built-in reconnect token or password fallback. Standard successful login replies still update engine connection state. Keys, tokens and authorization fields remain opaque to the engine. Clients without an adapter retain their existing behavior. The added `MiniRtcParams` field requires rebuilding both application and library; initialize configuration with `MiniRtcParams params = {0};`.

- `on_signal_status`, `on_connection_status` and `on_net_status_report` are optional for ID sessions. Monitor the first two to distinguish login from an established media session. IP direct sessions require `on_connection_status`.
- Receive video through `on_receive_video_frame`, audio through `on_receive_audio_buffer`, and application data through `on_receive_data_buffer`. The legacy `on_receive_video_buffer` field is not wired into the current video-frame dispatch path.
- `on_signal_message` receives messages not consumed by the internal signaling handler; it is not a tap for every raw signaling message.
- In `on_net_status_report`, an `rtt_ms` of `-1` means a sample is unavailable. C code constructing its own statistics can use `MiniRtcNetTrafficStats stats = { .rtt_ms = -1 };` for that initial state.
- Callbacks can run on internal worker threads. Dispatch UI work to the application thread, copy or retain data as needed, and avoid destroying a peer synchronously inside its callback. Creation copies `user_id` and the configuration strings. Keep callbacks and `user_data` valid until destruction completes.
- Read identifiers and buffers using their supplied lengths, without relying on an extra `\0` terminator. Network-report pointers are also borrowed for the callback duration.

<a id="frames"></a>

## Media formats and memory

| Data | Current contract |
| --- | --- |
| CPU video input | `MiniRtcVideoFrame`: packed NV12, positive even dimensions, at least `width × height × 3 / 2` bytes |
| Native video | `MiniRtcNativeVideoFrame`: inspect `type` for CPU NV12, CUDA NV12, `CVPixelBuffer`, or Android MediaCodec output |
| Audio input | `MiniRtcAudioFrame`: 48 kHz, mono, 16-bit PCM, 10 ms per frame: 480 samples / 960 bytes |
| Timestamps | Capture timestamps use monotonic microseconds; use `MiniRtcGetSystemTimeMicros(peer)`, not Unix milliseconds |
| Unreliable data | Register with `MiniRtcAddDataStream(..., false)` and use `MiniRtcSendDataFrame` |
| Reliable data | Register with `MiniRtcAddDataStream(..., true)` and use `MiniRtcSendReliableDataFrame` |

When a reliable send returns `MiniRtcSendWouldBlock`, no bytes were accepted. Keep the original payload and retry it in order later. A broadcast returns this code only when every peer is blocked. Other failures can indicate partial delivery, so avoid retrying an entire broadcast.

Frame/data sending APIs have corresponding `*ToPeer` variants for a specific remote peer. `MiniRtcRequestVideoKeyFrame` / `MiniRtcRequestAllVideoKeyFrames` request keyframes from local sending encoders; they are not general remote-decoder recovery commands.

With native output, `frame.data` may be null even though `size` still contains the logical NV12 size. Check `native_frame` first. If packed CPU data is needed, check that `copy_to_nv12` exists and check its result; do not dereference CUDA addresses as CPU pointers. Android MediaCodec output has no `copy_to_nv12`: use `payload.android_media_codec.render(owner, ANativeWindow*)`, which consumes the output buffer once. This output-only frame cannot be submitted as encoder input, and codec resets invalidate retained tokens.

**Retaining native frames beyond a callback:** descriptor pointers are valid only during the API call or callback. Copy the descriptor and call `retain(owner)` before keeping it; call `release(owner)` after its last use. Saving the pointer or copying only `MiniRtcVideoFrame` does not retain the owner. Copy CPU buffers before asynchronous use as well. Input descriptors must set `struct_size`, dimensions, payload, owner, and callbacks correctly; see [native_video_frame.h](../src/frame/native_video_frame.h) for validation.

The initial `video_frame_rate` accepts 30, 60, 120 or 144 fps. Other values normalize to 60. During a session, `MiniRtcUpdateVideoSettings` also accepts 15 fps. Degradation preferences are `MaintainFrameRate`, `MaintainResolution`, and `Balanced`. The application still supplies captured frames at an appropriate cadence.

### Set video size and quality floors

After `MiniRtcConnectionConnected`, the sender can set a floor for all displays on that connection using the remote ID and byte count from the callback. Apply it again after reconnecting.

```c
int result = MiniRtcUpdateVideoMinimums(
    peer, remote_id, remote_id_size, 720, MiniRtcVideoQualityFloorMedium);
```

Pass 0 to remove the short-edge floor (the default), or 2–16384 physical pixels. Odd values round up to the next even number. The function returns 0 on success and -1 for invalid input or an unavailable connection. Each display keeps its aspect ratio. With a floor of 720, 1920×1080 can shrink to 1280×720, 1080×1920 to 720×1280, and 800×600 stays at its original size.

The floor applies at startup, during bandwidth and encoder adaptation, and on keyframe retries. It takes precedence over the quality preset. The source, the viewport set by `MiniRtcUpdateVideoResolution`, the encoder and the negotiated receiver limits still bound the result. The floor constrains encoder input dimensions without changing SVC layer selection or reserving bandwidth. A constrained link may require heavier compression or longer frame intervals.

The last argument sets a best-effort quality floor, independent of the preset in `MiniRtcUpdateVideoSettings`. Both floors default to off. Pass `0, MiniRtcVideoQualityFloorOff` to clear both. Use `MiniRtcUpdateVideoMinShortEdge` to change only the short edge.

| Quality floor | H.264 QP | H.265 average QP | AV1 quantizer (0–63) |
| --- | ---: | ---: | ---: |
| `MiniRtcVideoQualityFloorOff` | — | — | — |
| `MiniRtcVideoQualityFloorLow` | 40 | 38 | 46 |
| `MiniRtcVideoQualityFloorMedium` | 37 | ≈35 | 42 |
| `MiniRtcVideoQualityFloorHigh` | 34 | ≈31 | 36 |

These are adaptation thresholds for delta frames. An enabled floor reduces the frame rate when the picture budget is tight or the mean quantizer stays above the threshold. The sender can step down to 5 fps and recover as conditions improve. When usable feedback is missing, including HEVC with only sample QP, the sender estimates cost from the bitrate and picture size. It can send frames below the target to avoid freezing. The thresholds do not impose a hard per-frame QP cap or guarantee identical visual quality across encoders.

### Bitrate pushback for native screen sharing

The sender checks whether the queue needs at least 60 ms to drain and the recent delta frame size exceeds the remaining budget. Two consecutive overruns within 250 ms cap the encoder target by up to 15% of the current allocation, accounting for reductions already applied by the pacer. Frame cadence uses the original media budget. The cap expires after 150 ms below 30 ms of queued media, or after 600 ms without another confirmed overrun. The sender still rejects new frames if the queue reaches 120 ms or the oldest packet has waited 150 ms.

### Video playout smoothing on native connections

Smoothing is off by default. For INI-based ID connections, set the default for new connections in the MiniRTC configuration file.

```ini
[video decoding]
playout_smoothing = true
```

On an active native ID or direct IP connection, call `MiniRtcSetVideoPlayoutSmoothing(peer, remote_id, remote_id_size, true)` to enable smoothing for all incoming video streams. Pass `false` to disable it. Reconnecting restores the default. Smoothing delays early frames by up to 50 ms before decoding. Keyframes and frames in recovery bypass the delay, as do all frames for 750 ms after local mouse or keyboard input.

<a id="video-layers"></a>

### Scalable video coding (SVC) on native connections

Native video defaults to a single layer (L1T1). High RTT and sustained packet loss do not enable L1T2. For INI-based ID connections, enable layering on the sender with the following setting.

```ini
[video encoding]
experimental_svc = true
```

For ID or direct IP connections, call `MiniRtcSetExperimentalSvc(peer, true)` after creating the peer and before negotiation. Pass `false` to return to one layer. At initialization, an explicit INI value takes precedence over an earlier API call. Only future native connections use the new setting. Active connections keep their settings. The `playout_smoothing` setting under `[video decoding]` controls receive smoothing independently.

Enabling SVC requests L1T2 and allows AV1 spatial negotiation. Encoders without temporal layering support can fall back to one layer. Temporal layering is a sender setting. Spatial AV1 requires both peers to opt in and a sender built with libaom. `MiniRtcSetVideoLayerLimit` only caps existing layers and cannot enable SVC.

Native H.264 and H.265 peers can negotiate `a=x-minirtc-discardable:1 14`. Each disposable T1 packet and the first packet of the following T0 delta frame carry a four-byte RTP extension. This requires the one-byte absolute send time extension on a different ID. The receiver can then skip missing T1 packets while preserving earlier reference losses for repair. Peers without this capability use normal loss recovery.

Layer IDs start at zero. Each video stream uses one SSRC. All spatial layers for a capture share one RTP timestamp. The sender filters temporal enhancement frames before assigning RTP sequence numbers or generating repair packets. When the pacing queue backs up, the sender can suspend T1 until the queue drains. Keyframes always belong to T0.

| Mode | Encoder | Layer selection |
| --- | --- | --- |
| `L1T2` | OpenH264, NVENC H.264 / H.265 / AV1, Android MediaCodec H.264 | T0 typically retains half the frame rate at the same resolution |
| `L1T2` | Windows Media Foundation, AMD AMF or low-latency macOS 11.3+ VideoToolbox for H.264 / H.265 | Request two temporal layers where supported. Filter only pictures the bitstream or encoder identifies as non-reference |
| `L1T2` | SVT-AV1 | All low-delay reference pictures belong to T0. Only higher-level non-reference pictures belong to T1. Available in default builds |
| `L1T2` | Windows Media Foundation, AMD AMF and Android MediaCodec for AV1 | Request two temporal layers. Only filter a single displayed inter picture when its header confirms that it refreshes no reference slots |
| `L2T2` | libaom AV1 with `MINIRTC_ENABLE_AOM` enabled | S0 has about half the input width and height. S1 preserves the full size. At low rates the sender suspends S1. It resumes from the current S0 base picture without an extra keyframe. Inputs with a short side below 180 pixels use `L1T2` |

[NVENC 13.0](https://docs.nvidia.com/video-technologies/video-codec-sdk/13.0/nvenc-video-encoder-api-prog-guide/) probes temporal SVC support separately for H.264, H.265 and AV1. With SVC enabled, MiniRTC requests L1T2 when the device supports at least two layers and retries with a single layer if the driver rejects the configuration. Windows also tries Media Foundation when direct NVENC cannot enable layered H.265. The `video_encoder` statistic reports NVENC L1T2 only after the bitstream contains an independently discardable picture.

Some Intel AV1 drivers emit extra keyframes during bitrate changes and can report an asynchronous error after accepting a new bitrate. Media Foundation reopens the encoder at the current bitrate and retries the frame. A startup error or a second failure in the same session disables the layering request on retry.

Native peers negotiate two spatial layers for AV1 separately in each direction. The sender advertises `a=x-minirtc-av1-svc-send:L2T2` and the receiver advertises `a=x-minirtc-av1-svc-recv:L2T2`. The receiver uses dav1d for the negotiated direction. Render each frame at its reported dimensions. Legacy peers retain a single resolution. The sender can still filter non-reference SVT-AV1 pictures. Browser connections do not use these private attributes.

After connecting, use `MiniRtcSetVideoLayerLimit` to cap one outgoing stream for one peer. The final arguments are the maximum spatial and temporal IDs respectively. Each accepts 0 or 1. Replace `display` with your registered outgoing stream ID.

```c
// Base layers only. Use (0, 1) to keep both temporal layers at the lower resolution.
int result = MiniRtcSetVideoLayerLimit(peer, remote_id, remote_id_size, "display", 0, 0);
```

Pass `(1, 1)` to restore automatic selection. A return value of 0 means the caps were recorded for subsequent frames. Encoder capabilities and available bitrate can further limit the layers. Single-layer encoders keep sending their base layer. Invalid arguments, unknown peers or streams, and unsupported transports return -1.

<a id="video-bitrate"></a>

### Estimate video bitrate

Call `MiniRtcEstimateVideoBitrate` without creating a peer. Supply positive dimensions and a positive frame rate. The quality preset caps the pixel count. Set both dimensions to zero to use that cap directly.

```c
#include <minirtc.h>

MiniRtcVideoBitrateEstimate EstimateScreenVideo(void) {
  return MiniRtcEstimateVideoBitrate(
      MiniRtcVideoContentTypeScreenContent, MiniRtcVideoQualityHigh,
      1920, 1080, 60);
}
```

Both fields are in bits per second. `recommended_bps` is the suggested video payload rate. `maximum_bps` is the ceiling for this content. Screen sharing uses a continuous estimate based on pixel count and frame rate, with a minimum area of 320×180 pixels and a maximum of 144 fps. For cameras, pass `MiniRtcVideoContentTypeRealtimeVideo`. The estimate depends on resolution and `maximum_bps` is zero because the transport allocates bandwidth. Two zero fields indicate invalid input.

At 60 fps, the recommended rate and ceiling are 17 and 20 Mbps for 1080p and 50 and 64 Mbps for UHD (3840×2160). Other sizes use their actual pixel count within the preset limits. On native connections, balanced mode also uses recent delta frame sizes, encoder quantization parameters (QP) and queue health to adjust resolution per stream. This feedback only affects live adaptation. It leaves the estimate unchanged.

To migrate from `screen_bitrate.h`, include `<minirtc.h>` and link the updated MiniRTC library. The query estimates payload rates only. When setting a per-peer video budget with `MiniRtcUpdateVideoBitrateLimit`, allow for multiple streams, packet overhead and repair traffic.

<a id="network"></a>

## Connectivity and configuration

### Session ICE configuration

Current clients advertise `ice_config_version: 1`. The server supplies a complete, expiring `ice` list per connection; it replaces local STUN / TURN endpoints. Configure extra or backup endpoints with the server's `CROSSDESK_ICE_SERVERS`. An explicitly empty list allows host candidates only; a forced-relay mode still requires a matching TURN endpoint.

After negotiating this capability, MiniRTC rejects missing, invalid, or expired per-connection configuration. With older servers, it accepts fresh legacy `turn` credentials; without either usable format, connection setup fails. Static fields in `MiniRtcParams` do not override a server-issued list. See [connection setup](../src/pc/peer_connection.cpp) and the [ICE schema](../src/ice/ice_server_config.h).

### TURN, UPnP, and virtual interfaces

| `turn_mode` | Behavior |
| --- | --- |
| `MiniRtcTurnDisabled` | Direct / STUN candidates only |
| `MiniRtcTurnAutoUdpTcp` | Direct candidates plus TURN UDP / TCP fallback |
| `MiniRtcTurnForceUdp` | TURN UDP relay only |
| `MiniRtcTurnForceTcp` | TURN TCP relay only |
| `MiniRtcTurnForceUdpTcp` | Relay-only using server-issued UDP / TCP; prefer viable UDP candidates |

- With the current CrossDesk Server, login and negotiation messages carry temporary TURN credentials. MiniRTC validates `host`, `port`, `username`, `password`, and `expires_at` on receipt, then updates configuration for subsequent connections. Do not embed `COTURN_AUTH_SECRET` in the application.
- The example leaves static TURN endpoints and credentials empty and uses server-issued values. Relay connections require correctly configured Coturn, a reachable advertised address, and valid credentials. `MiniRtcTurnAutoUdpTcp` does not deploy a relay service.
- Desktop libnice builds enable UPnP and can attempt gateway mapping outside forced-relay modes. The iOS, Android, and HarmonyOS recipes disable UPnP; support also depends on the gateway.
- With Trickle ICE, the offerer starts local and STUN gathering once signaling accepts the Offer. It sends queued candidates in order and starts TURN only after processing a valid Answer. Proxy, forced relay, reliable ICE and pinned LAN connections retain their existing timing. Set `MINIRTC_ICE_EARLY_GATHER=0` to disable this behavior. Early cancellation can incur extra STUN requests.
- Automatic mode can defer backup TURN/UDP endpoints for 150 ms when the same peers and network have a DTLS-verified in-memory direct path from the last five minutes that was ready within one second of gathering. The first UDP endpoint in each address family and all TCP/TLS endpoints keep their normal timing. Only a ready, DTLS-verified direct UDP path skips backup allocations. The end-of-candidates marker waits for this decision. Set `MINIRTC_ICE_STAGE_TURN=0` to disable staging.
- Desktop builds can use the second ordinary UDP host check for a waiting pair of the other address family. Android, iOS and HarmonyOS builds gather a global IPv6 address and an IPv4 address early when both are available. A matching current path hint goes first. Ordinary direct UDP checks can still cover the other family if it arrives later through Trickle ICE, including reflexive remote candidates. Triggered checks and reconnect hints keep precedence. Pacing, check budgets and TURN fallback timing are unchanged.
- With negotiated relay upgrades and no remaining direct pairs to check, the controlling peer can nominate the only validated UDP relay pair on a single-component stream. If the peer is still gathering, it allows up to 250 ms for late direct candidates. Direct upgrades continue after nomination.
- When both peers support relay upgrades, direct checks can continue for 30 seconds after the first relay selection. The controlling peer can nominate the first validated direct UDP pair without waiting for a second path. Forced-relay modes skip upgrades.
- If both peers negotiate `a=x-minirtc-late-check:1` in SDP and verify the DTLS peer, a session still using TURN can recheck existing direct UDP pairs 60–65 seconds after the first relay selection. A second check at 180–185 seconds requires a previous valid direct response on the local endpoint. Busy processes skip checks. Each endpoint selects at most two pairs per round and sends at most 12 scheduled requests in six seconds, including retransmissions and nomination. Checks reuse existing sockets and require no extra signaling round trip or TURN allocation.
- Older peers and proxy connections skip late checks. Set `MINIRTC_ICE_LATE_CHECKS=0` before starting the process to disable late checks while preserving the initial upgrade window.
- When both peers support relay upgrades, a single-component direct UDP path can become ready after fresh validation and nomination with consent in both directions. Other high-priority checks continue in the background. This also applies to first connections and cache misses.
- The client records a path only after DTLS verification and direct UDP readiness. In-memory entries are scoped to the signaling service and peer IDs, with a limit of 128. Matching current candidates take precedence for 30 seconds. The previous local port is preferred for five minutes. Entries expire after 30 minutes or a local address list change.
- At normal session close, the client saves up to 128 records in `ice-paths-v1`. Set the directory for each peer with `MiniRtcSetIcePathCacheDirectory(peer, directory)` before initialization. The default is the `minirtc` subdirectory of the user cache. Records contain hashed peer and network identifiers, interface index, local port, candidate type, timestamps and connection metrics. No raw IDs, IP addresses, remote ports or credentials are written. A matching network and interface allow one attempt to bind the previous local port for seven days after success, with immediate fallback to OS allocation. For 30 days, latency, reliability and recency can prioritize one current candidate.
- Android, iOS and HarmonyOS builds also save the verified direct path asynchronously once it has stayed ready for two seconds. This preserves a recent success if the OS terminates the app before disconnect. The final update at close still accounts for the session once.
- The optional ranking digest matches the peers, signaling service, IPv4 address set, non-link-local IPv6 /64 prefix set and outgoing interface index. IPv4 paths require the same source address. Android, iOS and HarmonyOS can also match an IPv6 source within the same outgoing /64 after privacy address rotation, including on IPv6-only networks. This only prioritizes a current candidate and never reuses a port. Source selection uses a resolved ICE service address locally without sending packets. Older records and unknown routes require exact matches. Set `MINIRTC_ICE_HISTORY_RANK=0` to disable learning and matching this digest.
- Reconnection still requires fresh ICE checks and sends no probes solely to historical addresses. Forced relay, proxies, reliable ICE and pinned LAN connections skip both caches. Set `MINIRTC_ICE_PATH_HISTORY=0` before startup for memory only, or `MINIRTC_ICE_PATH_CACHE=0` to disable both caches. Fast readiness remains available. The switches leave existing cache files in place.
- Several virtual-interface prefixes are excluded by default, including Docker, TUN / TAP, WireGuard, Tailscale, and ZeroTier. Windows checks both the adapter's friendly name and its driver description and skips addresses in `198.18.0.0/15`, a range commonly used by Fake-IP tunnels. To gather candidates through a VPN or on that subnet, reconfigure and build with `--MINIRTC_INCLUDE_VIRTUAL_ICE_INTERFACES=true`. See the [libnice recipe](../thirdparty/libnice/xmake.lua) for the list and patches.

### TLS and INI configuration

Signaling uses WSS with system certificate trust support. For a self-signed server, trust its root certificate on the application device and check certificate validity and hostname / IP matching. Certificate failures are reported as `MiniRtcSignalTlsCertError`. See [CrossDesk Server](https://github.com/kunkundi/crossdesk-server) for deployment and ports.

With `use_cfg_file=true`, server and media settings are read from the INI file at `cfg_path`; corresponding direct `MiniRtcParams` fields are not used as per-field fallback values. `cfg_path` is a fixed character array, so copy the path into it. Callbacks, `user_id`, and `user_data` still come from `MiniRtcParams`.

[config/config.ini](../config/config.ini) is a historical example containing old endpoints and static TURN credentials, not a ready-to-use current deployment configuration. INI defaults also differ from zero-initialized `MiniRtcParams`. Refer to [PeerConnection::Init](../src/pc/peer_connection.cpp) for supported fields and parsing rules.

<a id="validation"></a>

## Troubleshooting and validation

| Symptom | What to check |
| --- | --- |
| `MiniRtcInit` succeeds but login does not | Observe signaling callbacks and check WSS endpoint, reachability, and certificate trust |
| Crash during login | Check callback signatures and keep their context valid through peer destruction |
| Login works but a session fails | Check both peers' service, remote ID / password, TURN credentials, UDP / TCP, and relay ports |
| Black video with native output | Handle `native_frame`, not only `data`; verify type, stride, owner lifetime, and renderer |
| Audio input rejected | Supply exactly 10 ms of 48 kHz mono 16-bit PCM per call |
| CUDA build or link failure | Verify platform / architecture, SDK path, driver, dependencies, and final application link settings |
| Missing UPnP / libnice symbols or extensions | Use the current recipes and patches; avoid mixing old caches or a different GLib / GUPnP stack |

Build with `xmake build turn_policy_test`, then run `xmake run turn_policy_test` to check TURN policy and follow the [ICE test instructions](../tests/ice/README.md) for the Coturn integration tests. The [legacy PeerConnection sample](../tests/peerconnection/host.cpp) uses removed APIs.

Validate on the target platform with two-peer login, direct / forced TURN sessions, media and data transfer, and teardown/reconnection. Compiling against the public header does not replace network and media tests. See CrossDesk's [desktop integration](https://github.com/kunkundi/crossdesk/blob/HEAD/apps/desktop/src/gui/runtime/gui_runtime.cpp) and [iOS bridge](https://github.com/kunkundi/crossdesk/blob/HEAD/apps/ios/CrossDeskMobile/Bridge/CrossDeskRTCBridge.h) for application code.

### Selected relay protocol

`stats.relay_protocol` reports the native transport’s selected local client-to-TURN protocol (`UDP`, `TCP`, or `TLS`). It is empty before selection, on a direct path, or when only the remote peer relays. Do not infer it from `NiceCandidate::transport`, the configured list, or the outer VPN transport. Rebuild all consumers when updating this statistics struct.
