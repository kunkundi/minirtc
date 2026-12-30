/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-12
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _MINIRTC_TYPES_H_
#define _MINIRTC_TYPES_H_

/**
 * @file minirtc_types.h
 * @brief Shared C types, callbacks, configuration and inline value helpers.
 *
 * This header is self-contained. Include minirtc.h to call the peer API.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(_MSC_VER)
#define MINIRTC_API __declspec(dllexport)
#elif defined(__GNUC__)
#define MINIRTC_API __attribute__((visibility("default")))
#else
#define MINIRTC_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

/// Opaque owned handle. Create with MiniRtcCreatePeer; release only with MiniRtcDestroyPeer.
typedef struct MiniRtcPeer MiniRtcPeerPtr;

/// Synchronous startup failures. Asynchronous login errors use MiniRtcSignalStatus.
typedef enum MiniRtcStartupErrorKind {
  MiniRtcStartupOk = 0,
  MiniRtcStartupInvalidProxy,
  MiniRtcStartupPeerCreationFailed,
  MiniRtcStartupSignalingFailed,
  MiniRtcStartupResourceExhausted
} MiniRtcStartupErrorKind;

typedef struct MiniRtcStartupError {
  MiniRtcStartupErrorKind kind;
  int system_error;  ///< Numeric system error when available, otherwise zero.
} MiniRtcStartupError;

// -----------------------------------------------------------------------------
// Connection types and routing policy
// -----------------------------------------------------------------------------

/// Signaling connection/login events; MiniRtcInit() does not wait for these events.
typedef enum MiniRtcSignalStatus {
  /// Opening the signaling connection.
  MiniRtcSignalConnecting = 0,
  /// Signaling login completed successfully.
  MiniRtcSignalConnected,
  /// Connection or login failed.
  MiniRtcSignalFailed,
  /// Signaling connection closed.
  MiniRtcSignalClosed,
  /// Attempting to reconnect to the signaling server.
  MiniRtcSignalReconnecting,
  /// Signaling transport reported server closure.
  MiniRtcSignalServerClosed,
  /// TLS certificate verification failed.
  MiniRtcSignalTlsCertError,
  /// The server announced shutdown or restart. The client will reconnect.
  MiniRtcSignalServerRestarting
} MiniRtcSignalStatus;

/// Status of a remote session, independent of the WSS signaling connection.
typedef enum MiniRtcConnectionStatus {
  /// Session negotiation or transport setup is starting.
  MiniRtcConnectionConnecting = 0,
  /// The transport reports that the session is usable.
  MiniRtcConnectionConnected,
  /// ICE candidates are being gathered.
  MiniRtcConnectionGathering,
  /// Connectivity was lost; the session may be retired.
  MiniRtcConnectionDisconnected,
  /// Negotiation or transport establishment failed.
  MiniRtcConnectionFailed,
  /// The session was closed or explicitly cleared.
  MiniRtcConnectionClosed,
  /// The signaling server rejected the target password.
  MiniRtcConnectionIncorrectPassword,
  /// The signaling server could not find the target ID.
  MiniRtcConnectionNoSuchTransmissionId,
  /// The target exists but is not available for joining.
  MiniRtcConnectionRemoteUnavailable,
  /// The enabled network proxy produced no usable local TURN relay candidate.
  MiniRtcConnectionProxyRelayUnavailable
} MiniRtcConnectionStatus;

/// Opt in before starting the peer. Required connections fail closed on legacy peers.
typedef enum MiniRtcDataOnlyMode {
  MiniRtcDataOnlyDisabled = 0,
  MiniRtcDataOnlySupported,
  MiniRtcDataOnlyRequired
} MiniRtcDataOnlyMode;

/// Cause captured at the ICE component transition, before transport cleanup.
typedef enum MiniRtcIceFailure {
  MiniRtcIceFailureUnknown = 0,
  MiniRtcIceFailureDirectConsentExpired,
  MiniRtcIceFailureRelayConsentExpired,
  MiniRtcIceFailureConsentRevoked,
  MiniRtcIceFailureCandidatesExhausted,
  MiniRtcIceFailureSocketClosed,
  MiniRtcIceFailureDtls,
  MiniRtcIceFailureDataOnlyUnsupported
} MiniRtcIceFailure;

typedef void (*MiniRtcOnIceFailure)(MiniRtcIceFailure reason,
    const char* remote_peer_id, size_t remote_peer_id_size, void* user_data);

/// Observed transport path in a network report, not a requested TURN policy.
typedef enum MiniRtcTraversalMode {
  MiniRtcTraversalP2P = 0,
  MiniRtcTraversalRelay,
  MiniRtcTraversalUnknown
} MiniRtcTraversalMode;

/// ICE candidate policy; enabled relay modes still require valid TURN access.
typedef uint8_t MiniRtcTurnMode;
enum {
  /// Direct/STUN candidates only.
  MiniRtcTurnDisabled = 0,
  /// Direct candidates plus TURN/UDP and TURN/TCP fallback.
  MiniRtcTurnAutoUdpTcp,
  /// Relay-only candidates using TURN/UDP.
  MiniRtcTurnForceUdp,
  /// Relay-only candidates using TURN/TCP.
  MiniRtcTurnForceTcp,
  /// Relay-only candidates using all server-issued TURN transports (UDP preferred).
  MiniRtcTurnForceUdpTcp,
};

// The library also emits the original linkable symbols for prebuilt callers.
#ifndef MINIRTC_TURN_INLINE
#define MINIRTC_TURN_INLINE static inline
#endif

/// Validate before narrowing a persisted or IPC integer to the uint8_t enum.
MINIRTC_TURN_INLINE bool MiniRtcIsValidTurnMode(int64_t mode)
{
    return mode >= MiniRtcTurnDisabled && mode <= MiniRtcTurnForceUdpTcp;
}

/// Candidate policy is independent of the available server-issued transports.
MINIRTC_TURN_INLINE bool MiniRtcIsRelayOnly(MiniRtcTurnMode mode)
{
    return mode == MiniRtcTurnForceUdp || mode == MiniRtcTurnForceTcp || mode == MiniRtcTurnForceUdpTcp;
}

MINIRTC_TURN_INLINE const char *MiniRtcTurnModeName(MiniRtcTurnMode mode)
{
    const char *const names[] = {"disabled", "auto_udp_tcp", "force_udp", "force_tcp", "force_udp_tcp"};
    return MiniRtcIsValidTurnMode(mode) ? names[mode] : "invalid";
}

#undef MINIRTC_TURN_INLINE

/// Progress of a tracked join request on a dedicated peer.
typedef uint8_t MiniRtcJoinProgress;
enum {
  MiniRtcJoinProgressUnknown = 0,
  MiniRtcJoinProgressWaitingForLogin = 1,
  MiniRtcJoinProgressSubmitted = 2,
  MiniRtcJoinProgressReceived = 3,
  MiniRtcJoinProgressNegotiating = 4,
  MiniRtcJoinProgressRejected = 5,
  MiniRtcJoinProgressLoginTimeout = 6,
  MiniRtcJoinProgressResponseTimeout = 7,
  MiniRtcJoinProgressReceivedTimeout = 8,
  MiniRtcJoinProgressSendFailed = 9,
  MiniRtcJoinProgressSignalInterrupted = 10,
  MiniRtcJoinProgressCertificateError = 11,
  MiniRtcJoinProgressRemoteLeft = 12,
  MiniRtcJoinProgressInvalidOffer = 13,
  MiniRtcJoinProgressCancelled = 14,
};

/// Detailed join rejection category from signaling error_code or legacy reason.
typedef uint8_t MiniRtcJoinFailureKind;
enum {
  MiniRtcJoinFailureKindPasswordRequired = 0,
  MiniRtcJoinFailureKindAuthenticationFailed = 1,
  MiniRtcJoinFailureKindNoSuchTransmission = 2,
  MiniRtcJoinFailureKindRemoteUnavailable = 3,
  MiniRtcJoinFailureKindThrottled = 4,
  MiniRtcJoinFailureKindBusy = 5,
  MiniRtcJoinFailureKindNotAuthenticated = 6,
  MiniRtcJoinFailureKindUnknown = 7,
};

typedef struct {
  MiniRtcJoinFailureKind kind;
  MiniRtcConnectionStatus status;
  /// Positive seconds for throttled/busy responses only.
  int retry_after;
} MiniRtcJoinFailure;

/// Parsed secure signaling endpoint. host preserves IPv6 brackets. target is
/// empty for the root path; an initial query is normalized to start with '/'.
/// port is zero when omitted. host + target fits the signal_server_ip field of MiniRtcParams.
typedef struct {
  char host[256];
  char target[256];
  int port;
} MiniRtcSignalServerAddress;

// -----------------------------------------------------------------------------
// Media settings and frames
// -----------------------------------------------------------------------------

/// Video quality preset used by adaptation/bitrate policy, not a fixed bitrate.
typedef enum MiniRtcVideoQuality {
  MiniRtcVideoQualityLow = 0,
  MiniRtcVideoQualityMedium,
  MiniRtcVideoQualityHigh
} MiniRtcVideoQuality;

/// Preferred native video codec. H.265 requires hardware HEVC Main encoding to send and decoding to receive.
typedef uint8_t MiniRtcVideoCodec;
enum {
  MiniRtcVideoCodecH264 = 0,
  MiniRtcVideoCodecAV1 = 1,
  MiniRtcVideoCodecH265 = 2,
  MiniRtcVideoCodecH264Only = 3,  ///< Negotiate only H.264, even if the other peer prefers another codec.
};

/// Encoding policy for desktop content. Zero selects the low-load policy.
typedef uint8_t MiniRtcDesktopEncodingMode;
enum {
  MiniRtcDesktopEncodingModeLowLoad = 0,  ///< Prefer lower encoder load when supported.
  MiniRtcDesktopEncodingModeEncoderDefault = 1,  ///< Use the encoder's own rate-control settings.
};

/// Local encoder application for an outgoing audio stream; not signaled.
typedef uint8_t MiniRtcAudioContentType;
enum {
  MiniRtcAudioContentTypeSpeech = 0,  ///< Legacy voice-optimized mode (default).
  MiniRtcAudioContentTypeSystemAudio = 1,  ///< Mono playback/mixed audio.
  MiniRtcAudioContentTypeStereoSystemAudio = 2,  ///< Interleaved left/right playback audio.
};

/// Content hint supplied to video encoding and adaptation logic.
typedef uint8_t MiniRtcVideoContentType;
enum {
  /// Camera/video content.
  MiniRtcVideoContentTypeRealtimeVideo = 0,
  /// Screen sharing and desktop content.
  MiniRtcVideoContentTypeScreenContent = 1,
};

/// Video payload rates in bits per second, excluding transport and repair traffic.
typedef struct MiniRtcVideoBitrateEstimate {
  int recommended_bps;  ///< Baseline for the selected content and resolution.
  int maximum_bps;      ///< Content ceiling, or 0 when only the transport limits the rate.
} MiniRtcVideoBitrateEstimate;

/// Preferred tradeoff when video must adapt to bandwidth or processing limits.
typedef uint8_t MiniRtcVideoDegradationPreference;
enum {
  /// Prefer temporal smoothness over resolution.
  MiniRtcVideoDegradationPreferenceMaintainFrameRate = 0,
  /// Prefer spatial detail over frame rate.
  MiniRtcVideoDegradationPreferenceMaintainResolution = 1,
  /// Balance frame-rate and resolution adjustments.
  MiniRtcVideoDegradationPreferenceBalanced = 2,
  /// Fixed frame rate and resolution; bypasses adaptive sender QoS on direct/LAN paths.
  MiniRtcVideoDegradationPreferenceDisabled = 3,
};

typedef struct MiniRtcNativeVideoFrame MiniRtcNativeVideoFrame;

/// Tag selecting exactly one MiniRtcNativeVideoFramePayload member.
typedef uint32_t MiniRtcNativeVideoFrameType;
enum {
  /// No native payload.
  MiniRtcNativeVideoFrameNone = 0,
  /// Host-accessible NV12 planes.
  MiniRtcNativeVideoFrameCpuNv12 = 1,
  /// CUDA device-memory NV12 planes.
  MiniRtcNativeVideoFrameCudaNv12 = 2,
  /// Apple CVPixelBufferRef payload.
  MiniRtcNativeVideoFrameCVPixelBuffer = 3,
  /// Output-only Surface buffer.
  MiniRtcNativeVideoFrameAndroidMediaCodec = 4,
  /// Immutable D3D11 NV12 texture with a DXGI shared handle (Windows input).
  MiniRtcNativeVideoFrameD3D11Nv12 = 5,
  /// Decoded NV12 texture on the decoder device (Windows output).
  MiniRtcNativeVideoFrameD3D11DecodedNv12 = 6,
  /// Output-only OHCodec buffer. See harmony_codec in the payload.
  MiniRtcNativeVideoFrameHarmonyCodec = 7,
};

/// NV12 planes in CPU memory. Strides are bytes per row, including padding.
typedef struct {
  /// Luma plane, height rows.
  const uint8_t* y_plane;
  /// Interleaved UV plane, height / 2 rows.
  const uint8_t* uv_plane;
  /// At least the frame width in bytes.
  uint32_t y_stride;
  /// At least the frame width in bytes.
  uint32_t uv_stride;
} MiniRtcCpuNv12Frame;

/// NV12 in CUDA memory; device addresses must not be dereferenced on the CPU.
typedef struct {
  /// CUdeviceptr-compatible luma address.
  uint64_t y_device_pointer;
  /// CUdeviceptr-compatible interleaved UV address.
  uint64_t uv_device_pointer;
  /// Device luma pitch in bytes, at least width.
  uint32_t y_stride;
  /// Device chroma pitch in bytes, at least width.
  uint32_t uv_stride;
  /// Owning CUcontext; borrowed with the frame.
  void* context;
} MiniRtcCudaNv12Frame;

/// Output-only MediaCodec buffer. render(owner, ANativeWindow*) consumes the
/// buffer once; null detaches its codec from the previous window. Return 0 on
/// success, negative on failure. release(owner) discards unrendered buffers.
/// A codec reset invalidates retained tokens; rendering such a token fails.
/// copy_to_nv12 is null for this type; it cannot be used as encoder input.
typedef struct {
  int (*render)(void* owner, void* native_window);
} MiniRtcAndroidMediaCodecFrame;

/// Access only the member named by the type field of MiniRtcNativeVideoFrame.
typedef union {
  MiniRtcCpuNv12Frame cpu_nv12;
  MiniRtcAndroidMediaCodecFrame android_media_codec;
  /// render(owner, OHNativeWindow*) submits once. A null window detaches the
  /// target even after submission. Releasing an unused token drops the frame.
  struct {
    int (*render)(void* owner, void* native_window);
    const void* decoder;  /// Stable identity while any output token is retained.
  } harmony_codec;
  MiniRtcCudaNv12Frame cuda_nv12;
  /// ID3D11Texture2D and its borrowed IDXGIResource::GetSharedHandle value.
  /// Readers acquire and release keyed mutex key 0 while accessing the pixels.
  struct {
    void* texture;
    void* shared_handle;
    /// Optional. Returns one owned reference to an immutable scaled texture.
    /// Release it through the returned descriptor, including on validation failure.
    const MiniRtcNativeVideoFrame* (*scale)(void* owner, uint32_t width, uint32_t height);
  } d3d11_nv12;
  /// Immutable ID3D11Texture2D, subresource 0. Use its owning device.
  /// width/height describe the visible aperture. copy_to_nv12 crops and
  /// converts to the API's standard BT.601 limited range.
  struct {
    void* texture;
    uint32_t crop_x, crop_y;
    uint32_t full_range, bt709;
  } d3d11_decoded_nv12;
  /// NV12 CVPixelBufferRef; use Apple APIs for plane access.
  void* cv_pixel_buffer;
} MiniRtcNativeVideoFramePayload;

/**
 * @brief Tagged, reference-counted native video storage.
 *
 * NV12 is interpreted as video (limited) range by default. A descriptor is
 * borrowed for an API call/callback. To keep it, copy the descriptor and call
 * retain(owner) before that call returns; call release(owner) after last use.
 * Keeping only the descriptor pointer does not extend its lifetime.
 *
 * Storage must remain valid and unchanged while retained. Owner callbacks must
 * support use from the library's worker threads. Sending native frames may
 * retain storage beyond the send call; sending does not transfer the caller's
 * existing reference. Input descriptors require non-null owner, retain,
 * release, and copy_to_nv12 fields.
 */
struct MiniRtcNativeVideoFrame {
  /// Set to sizeof(MiniRtcNativeVideoFrame).
  uint32_t struct_size;
  /// Active payload tag.
  MiniRtcNativeVideoFrameType type;
  /// Positive, even pixel width.
  uint32_t width;
  /// Positive, even pixel height.
  uint32_t height;
  MiniRtcNativeVideoFramePayload payload;
  /// Non-null context owning the payload's storage/resources.
  void* owner;
  /// Acquire one reference to the owner.
  void (*retain)(void* owner);
  /// Release one reference to the owner.
  void (*release)(void* owner);
  /// Copy to packed CPU NV12 (Y then UV, no row padding). Destination must hold
  /// at least width * height * 3 / 2 bytes. Return 0 on success, negative on error.
  int (*copy_to_nv12)(void* owner, uint8_t* destination, size_t destination_size);
};

/**
 * @brief Captured input or decoded output video frame; no storage ownership.
 *
 * CPU input needs positive even dimensions and at least width * height * 3 / 2
 * packed NV12 bytes. A valid native descriptor may be supplied instead. All
 * timestamps are microseconds, not Unix time; zero may mean unavailable.
 */
typedef struct {
  /// Packed NV12 pixels. May be null when native_frame is provided. Copy borrowed
  /// callback data before retaining it for later use.
  const char* data;
  /// Logical packed NV12 size, including for native frames.
  size_t size;
  /// Pixel width; must match a supplied native descriptor.
  uint32_t width;
  /// Pixel height; must match a supplied native descriptor.
  uint32_t height;
  /// Send: capture time from MiniRtcGetSystemTimeMicros(); zero selects send-time
  /// fallback. Native receive: RTP/RTCP-derived estimate in the local monotonic
  /// clock, corrected using RTT/2 (symmetric-path assumption). Zero until clock
  /// calibration is ready or when it expires. Not an absolute remote time.
  uint64_t captured_timestamp;
  /// Local receive/reassembly time, when supplied by the receive path.
  uint64_t received_timestamp;
  /// Local decoder completion time, when supplied by the decoder.
  uint64_t decoded_timestamp;
  /// Reserved for application render timing; current receive code leaves zero.
  uint64_t rendered_timestamp;
  /// Optional platform-neutral capture or decoded frame descriptor. The pointer
  /// is valid only for the duration of the API call or receive callback; follow
  /// the descriptor's retain/release contract before keeping a copy.
  const MiniRtcNativeVideoFrame* native_frame;
} MiniRtcVideoFrame;

/// Captured 10 ms of 48 kHz signed 16-bit PCM (480 samples per channel).
/// Keep the borrowed input buffer valid until the send call returns.
typedef struct {
  /// PCM samples, not already encoded Opus packets.
  const char* data;
  /// Byte count; 960 for mono or 1920 for interleaved stereo.
  size_t size;
  /// Monotonic microseconds; zero uses fallback.
  uint64_t captured_timestamp;
} MiniRtcAudioFrame;

// -----------------------------------------------------------------------------
// Application data
// -----------------------------------------------------------------------------

/// No bytes were accepted because the reliable queue is full. Retry the same
/// payload later. Broadcasts return this only if every peer was blocked.
enum { MiniRtcSendWouldBlock = -3 };

/// Legacy payload categories; current send functions use typed frames/streams.
typedef enum MiniRtcDataType {
  MiniRtcDataTypeVideo = 0,
  MiniRtcDataTypeAudio,
  MiniRtcDataTypeData
} MiniRtcDataType;

// -----------------------------------------------------------------------------
// Network statistics
// -----------------------------------------------------------------------------

/// Receive statistics from the reporting transport; counters are cumulative.
typedef struct {
  /// Bits per second over the latest reporting interval.
  uint32_t bitrate;
  /// RTP packets counted since statistics creation.
  uint32_t rtp_packet_count;
  /// Per-media loss fraction [0, 1], not a percentage.
  float loss_rate;
} MiniRtcInboundStats;

/// Send statistics from the reporting transport; not delivery acknowledgments.
typedef struct {
  /// Bits per second over the latest reporting interval.
  uint32_t bitrate;
  /// RTP packets counted since statistics creation.
  uint32_t rtp_packet_count;
} MiniRtcOutboundStats;

/**
 * @brief Per-media and aggregate transport statistics.
 *
 * Native transport reports approximately once per second. Totals sum video,
 * audio, and data counters/rates. Per-media and total bitrates saturate at
 * UINT32_MAX bits per second. The native total inbound loss fraction is the
 * number of missing packets divided by the expected packet count across all
 * streams in the reporting interval, or zero if no packets were expected.
 * Availability depends on the backend. An initial login report contains zero
 * counters, unavailable RTT and MiniRtcTraversalUnknown.
 */
typedef struct MiniRtcNetTrafficStats {
  MiniRtcInboundStats video_inbound_stats;
  MiniRtcOutboundStats video_outbound_stats;
  MiniRtcInboundStats audio_inbound_stats;
  MiniRtcOutboundStats audio_outbound_stats;
  MiniRtcInboundStats data_inbound_stats;
  MiniRtcOutboundStats data_outbound_stats;
  MiniRtcInboundStats total_inbound_stats;
  MiniRtcOutboundStats total_outbound_stats;
  bool srtp_active;
  /// Set to -1 when no RTT sample is available. Zero is a valid RTT.
  double rtt_ms;
  // Actual local video backends, including software fallback. Empty until
  // available; distinct backends across streams are joined with " / ".
  char video_encoder[128];
  char video_decoder[128];
  /// Selected direct ICE endpoints as IPv4:port or [IPv6]:port.
  /// Both are empty for relay paths and before a pair is selected.
  char local_endpoint[64];
  char remote_endpoint[64];
  /// Name of the latest captured stream if its hardware HEVC encoder stopped
  /// after repeated timeouts. Otherwise empty.
  char hevc_timeout_stream[128];
  /// Transport from this peer to the selected TURN allocation: UDP, TCP or TLS.
  /// Empty before selection, on direct paths, or when only the remote peer relays.
  /// This is not the relay candidate's peer-side transport or the proxy tunnel.
  char relay_protocol[8];
} MiniRtcNetTrafficStats;

/// Zero counters with unavailable RTT, for initial reports and cache resets.
static inline MiniRtcNetTrafficStats MiniRtcEmptyNetTrafficStats(void) {
#ifdef __cplusplus
  MiniRtcNetTrafficStats stats{};
#else
  MiniRtcNetTrafficStats stats = {0};
#endif
  stats.rtt_ms = -1;
  return stats;
}

// -----------------------------------------------------------------------------
// Logging types
// -----------------------------------------------------------------------------

/// Process-wide logging threshold. Build-time filtering can remove trace/debug.
typedef int32_t MiniRtcLogLevel;
enum {
  MiniRtcLogTrace = 0,
  MiniRtcLogDebug,
  MiniRtcLogInfo,
  MiniRtcLogWarn,
  MiniRtcLogError,
  MiniRtcLogCritical,
  MiniRtcLogOff,
};

/// Borrowed diagnostic record, valid for the duration of MiniRtcOnLog.
typedef struct {
  MiniRtcLogLevel level;
  /// Microseconds since the Unix epoch.
  int64_t timestamp_us;
  /// NUL-terminated source path, or NULL.
  const char* source_file;
  /// Zero when the source location is unavailable.
  int source_line;
  /// Read message_size bytes, including any embedded NULs.
  const char* message;
  size_t message_size;
} MiniRtcLogRecord;

typedef void (*MiniRtcOnLog)(const MiniRtcLogRecord* record, void* user_data);

// -----------------------------------------------------------------------------
// Peer callbacks
// -----------------------------------------------------------------------------

/**
 * @brief Receive decoded PCM audio or application data for a named source.
 * @param data Borrowed bytes; may contain embedded zeros.
 * @param size Byte count; not a string terminator.
 * @param remote_peer_id Sender identifier, read using remote_peer_id_size.
 * @param remote_peer_id_size Sender ID byte count, excluding a trailing NUL.
 * @param source_id Source/stream label, read using source_id_size.
 * @param source_id_size Source label byte count, excluding a trailing NUL.
 * @param user_data The application context supplied in MiniRtcParams.
 *
 * Buffer type depends on which MiniRtcParams callback holds this function. Copy bytes
 * and identifiers before dispatching them to another thread or storing them.
 */
typedef void (*MiniRtcOnReceiveBuffer)(const char* data, size_t size, const char* remote_peer_id,
    const size_t remote_peer_id_size, const char* source_id, const size_t source_id_size,
    void* user_data);

/// Receive a borrowed decoded frame. Inspect native_frame before assuming data
/// is non-null; copy CPU pixels or copy/retain the native descriptor for later use.
/// Identifiers and user_data follow the MiniRtcOnReceiveBuffer contract.
typedef void (*MiniRtcOnReceiveVideoFrame)(const MiniRtcVideoFrame* video_frame,
    const char* remote_peer_id, const size_t remote_peer_id_size, const char* source_id,
    const size_t source_id_size, void* user_data);

/// Borrowed complete Annex B H.264 access unit before decoding. Return nonzero
/// to request a remote keyframe (callers must rate-limit requests). Other codecs
/// do not invoke this callback. Copy bytes before returning; never block here.
typedef int (*MiniRtcOnReceiveEncodedVideo)(const uint8_t* data, size_t size, int64_t timestamp_us,
    const char* remote_peer_id, size_t peer_size, const char* source_id, size_t source_size,
    void* user_data);

/// Report signaling/login state and the current local peer ID. The server may
/// assign or change that ID at login. Optional for built-in signaling.
typedef void (*MiniRtcOnSignalStatus)(
    MiniRtcSignalStatus status, const char* peer_id, const size_t peer_id_size, void* user_data);

/// Receive a borrowed signaling payload not consumed by MiniRTC's internal
/// handler, plus failed user_join_transmission replies (including error_code
/// and retry_after) before MiniRtcOnConnectionStatus. Optional; not a raw observer.
typedef void (*MiniRtcOnSignalMessage)(const char* message, size_t size, void* user_data);

/// Stage supplied to the application signaling adapter.
typedef int MiniRtcSignalExchangeStage;
enum {
  MiniRtcSignalExchangeStagePrepareLogin = 0,
  MiniRtcSignalExchangeStageIncomingMessage = 1,
};

/**
 * Optional application protocol adapter, called on the signaling thread.
 * PrepareLogin receives the default login request on every WebSocket open.
 * IncomingMessage runs before internal message handling, including login replies.
 * Return 0 to keep normal processing; a positive byte count sends the JSON object
 * written into response (replacing the login request or consuming the incoming
 * message); return -1 to fail signaling authentication without a fallback.
 * Never exceed response_capacity. Buffers are borrowed for this call only.
 * With an adapter, the application owns authentication/reconnect credentials;
 * MiniRTC does not apply its built-in reconnect-token/password fallback.
 * The adapter owns protocol semantics, keys and persistence; MiniRTC transports
 * opaque JSON and continues to handle standard successful/failed login replies.
 */
typedef int (*MiniRtcOnSignalExchange)(MiniRtcSignalExchangeStage stage, const char* message,
    size_t size, char* response, size_t response_capacity, void* user_data);

/// Report state for the named remote peer, including failed join responses.
typedef void (*MiniRtcOnConnectionStatus)(MiniRtcConnectionStatus status,
    const char* remote_peer_id, const size_t remote_peer_id_size, void* user_data);

/**
 * @brief Report the local/remote peer IDs, observed path, and borrowed statistics.
 *
 * Optional. Read identifiers by their supplied lengths. The initial
 * login report uses MiniRtcTraversalUnknown and MiniRtcEmptyNetTrafficStats().
 * Its peer_id may contain login credentials. Redact it before logging.
 * Copy the statistics value before using it outside this callback.
 */
typedef void (*MiniRtcOnNetStatusReport)(const char* peer_id, const size_t peer_id_size,
    MiniRtcTraversalMode mode, const MiniRtcNetTrafficStats* stats, const char* remote_peer_id,
    const size_t remote_peer_id_size, void* user_data);

// -----------------------------------------------------------------------------
// Peer configuration
// -----------------------------------------------------------------------------

// Nonstandard return values for the three live video update functions.
enum { MiniRtcRenegotiationNoChanges = 1, MiniRtcRenegotiationRetry = -2 };

typedef enum MiniRtcRenegotiationStatus {
  MiniRtcRenegotiationReady,
  MiniRtcRenegotiationApplied,
  MiniRtcRenegotiationFailed,
  MiniRtcRenegotiationClosed
} MiniRtcRenegotiationStatus;

typedef struct MiniRtcRenegotiationEvent {
  MiniRtcRenegotiationStatus status;
  const char* remote_id;
  size_t remote_id_size;
  bool supported;  ///< Whether this peer can change its outgoing video streams.
  const char* const* stream_ids;
  size_t stream_count;
} MiniRtcRenegotiationEvent;

/// The event and its NUL-terminated stream IDs are valid only during the call.
/// IDs describe the confirmed outgoing set, even after failure. Applied may
/// contain only a subset of the requested streams.
/// Closed ends the current session. Do not destroy the peer in this callback.
typedef void (*MiniRtcOnRenegotiation)(const MiniRtcRenegotiationEvent* event, void* user_data);

/**
 * @brief Peer configuration. Zero-initialize the structure and set the required fields.
 *
 * Zero initialization is not an application preset: it disables TURN/SRTP and
 * leaves endpoints unset. All character arrays must be NUL-terminated.
 * MiniRtcCreatePeer copies the configuration strings, including user_id.
 * Callbacks and user_data must remain valid until peer destruction completes.
 *
 * ICE servers and temporary credentials come only from signaling.
 * With use_cfg_file=true, the INI supplies signaling and media settings instead
 * of their direct fields below; missing INI values do not fall back to those
 * fields. Callbacks, user_id, user_data, and log_path still come from this
 * structure.
 */
typedef struct {
  /// Select INI configuration instead of direct settings.
  bool use_cfg_file;
  /// INI path; relative paths use the process working dir.
  char cfg_path[256];

  /// Signaling host with optional path, or wss/https URL. WSS uses system trust.
  /// An explicit URL port overrides signal_server_port.
  char signal_server_ip[256];
  /// WSS port; no automatic default in direct mode.
  int signal_server_port;
  /// Logger directory for MiniRtcCreatePeer; an empty value uses "logs".
  char log_path[256];
  /// Request available hardware video codecs for the negotiated format.
  bool hardware_acceleration;
  /// Request a native_frame descriptor for decoded frames. Decoders without
  /// descriptor support continue to provide CPU pixels in the data field.
  bool native_video_output;
  /// Request AV1 video encoding; false selects H.264.
  bool av1_encoding;
  /// Candidate policy; zero means MiniRtcTurnDisabled.
  MiniRtcTurnMode turn_mode;
  /// Enable native media SRTP; browser WebRTC uses encryption.
  bool enable_srtp;
  /// Screen sharing or real-time video hint.
  MiniRtcVideoContentType video_content_type;

  /// Adaptation/quality preset.
  MiniRtcVideoQuality video_quality;
  /// 30, 60, 120 or 144 fps; other values normalize to 60.
  uint32_t video_frame_rate;
  /// Adaptation priority.
  MiniRtcVideoDegradationPreference video_degradation_preference;

  /// Legacy field; current video dispatch uses on_receive_video_frame instead.
  MiniRtcOnReceiveBuffer on_receive_video_buffer;
  /// Optional decoded PCM receiver.
  MiniRtcOnReceiveBuffer on_receive_audio_buffer;
  /// Optional application-data receiver.
  MiniRtcOnReceiveBuffer on_receive_data_buffer;

  /// Optional decoded-frame receiver.
  MiniRtcOnReceiveVideoFrame on_receive_video_frame;

  /// Optional signaling state notifications.
  MiniRtcOnSignalStatus on_signal_status;
  /// Optional signaling/rejected-join receiver.
  MiniRtcOnSignalMessage on_signal_message;
  /// Required for IP direct sessions, optional for ID sessions.
  MiniRtcOnConnectionStatus on_connection_status;
  /// Optional, includes the assigned identity at login.
  MiniRtcOnNetStatusReport on_net_status_report;

  /// Local login identity in the signaling service's format. Copied at creation.
  /// This may contain credentials. Supply the remote identity when joining.
  const char* user_id;
  /// Opaque caller-owned context forwarded to all callbacks.
  void* user_data;
  /// Optional application protocol adapter.
  MiniRtcOnSignalExchange on_signal_exchange;
  /// Optional native H.264 tap.
  MiniRtcOnReceiveEncodedVideo on_receive_encoded_video;

  /// Native P2P/direct-IP congestion-control starting estimate in bps.
  /// Zero or values outside [300000, 20000000] use the default 2500000.
  /// INI mode reads [bandwidth] direct_start_bitrate_bps instead.
  int direct_start_bitrate_bps;
  /// Native TURN congestion-control starting estimate in bps.
  /// Zero or values outside [300000, 20000000] use the default 1500000.
  /// INI mode reads [bandwidth] relay_start_bitrate_bps instead.
  int relay_start_bitrate_bps;
  /// Suppress native padding probes until the first local video packet is queued.
  /// False preserves receiver-side probing. True still permits sender probing,
  /// including ALR recovery during static video, after local video starts.
  /// Applies per connection to direct and relay paths; browser WebRTC is separate.
  /// INI mode reads [bandwidth] disable_receiver_padding_probing (default false).
  bool disable_receiver_padding_probing;
  /// Zero initialization selects MiniRtcDesktopEncodingModeLowLoad.
  /// INI mode reads [video encoding] disable_desktop_realtime_rate_control.
  MiniRtcDesktopEncodingMode desktop_encoding_mode;

  /// Negotiate video updates through the existing session signaling path.
  bool enable_renegotiation;
  /// Required to initiate changes. Receive-only applications may leave this NULL.
  MiniRtcOnRenegotiation on_renegotiation;
} MiniRtcParams;

/// Parameters updated together by MiniRtcUpdateConnectionParams.
/// With zero initialization the codec is H.264, hardware acceleration and TURN are off, and
/// desktop encoding uses LowLoad.
typedef struct {
  MiniRtcVideoCodec video_codec;
  bool hardware_acceleration;
  MiniRtcTurnMode turn_mode;
  MiniRtcDesktopEncodingMode desktop_encoding_mode;
} MiniRtcConnectionParams;

// -----------------------------------------------------------------------------
// Proxy configuration
// -----------------------------------------------------------------------------

/// Buffer size for a normalized HTTP proxy URL including the terminating NUL.
enum { MiniRtcSignalingProxyCapacity = 272 };

/// Full ID-session proxy. Strings are copied at creation. Credentials are optional.
enum { MiniRtcNetworkProxyVersion = 1 };
typedef struct MiniRtcNetworkProxy {
  size_t struct_size;
  uint32_t version;
  const char* url;
  const char* username;
  const char* password;
} MiniRtcNetworkProxy;

/// Results of a signaling proxy connectivity check.
typedef enum MiniRtcProxyCheckResult {
  MiniRtcProxyWssReady = 0, MiniRtcProxyInvalid = -1, MiniRtcProxyConnectionFailed = -2,
  MiniRtcProxyCertificateFailed = -3, MiniRtcProxyTimeout = -4
} MiniRtcProxyCheckResult;

// -----------------------------------------------------------------------------
// IP direct configuration
// -----------------------------------------------------------------------------

/// Error reported by an authenticated IP direct session.
typedef enum MiniRtcDirectError {
  MiniRtcDirectInvalidSignal = 1,
  MiniRtcDirectSignalSendFailed,
  MiniRtcDirectDtlsHandshakeFailed,
  MiniRtcDirectRequiredCryptoUnsupported,
  MiniRtcDirectSrtpInstallFailed,
  MiniRtcDirectNetworkPolicyFailed,
  MiniRtcDirectFingerprintMissing,
  MiniRtcDirectFingerprintMismatch,
  MiniRtcDirectSrtpKeyExportFailed
} MiniRtcDirectError;

/**
 * @brief Configuration for an authenticated IP direct session.
 *
 * Direct peers never log in, join a cloud session, or request STUN/TURN.
 * The caller authenticates its signaling channel before initialization.
 * send_signal receives native MiniRTC signaling JSON; copy/enqueue it before
 * returning. Callback contexts remain alive until
 * MiniRtcCloseDirectSession/MiniRtcDestroyPeer returns.
 */
typedef struct MiniRtcDirectOptions {
  /// Set to sizeof(MiniRtcDirectOptions).
  uint32_t struct_size;
  /// Must be 1.
  uint32_t version;
  const char* local_id;
  const char* remote_id;
  const char* session_id;
  /// Authenticated WSS local IPv4/IPv6, with a local zone for link-local.
  const char* local_address;
  /// Authenticated WSS peer IPv4/IPv6, with a local zone for link-local.
  const char* remote_address;
  bool offerer;
  /// Required. Copy/enqueue the borrowed payload and return 0 on success.
  int (*send_signal)(const char* message, size_t message_size, void* context);
  /// Required. Receives errors with the context supplied below.
  void (*on_error)(MiniRtcDirectError error, void* context);
  void* context;
} MiniRtcDirectOptions;

#ifdef __cplusplus
}
#endif

#endif
