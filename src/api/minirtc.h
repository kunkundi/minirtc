/*
 * @Author: DI JUNKUN
 * @Date: 2026-10-02
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _MINIRTC_H_
#define _MINIRTC_H_

/**
 * @file minirtc.h
 * @brief Public C API for signaling, media, and application data transport.
 *
 * Zero-initialize MiniRtcParams and set the endpoints and callbacks. Call
 * MiniRtcCreatePeer, register streams, then MiniRtcInit. Wait for
 * MiniRtcSignalConnected before MiniRtcJoinConnection and for
 * MiniRtcConnectionConnected before sending media or data. Finish with
 * MiniRtcLeaveConnection and MiniRtcDestroyPeer.
 *
 * This header includes shared types and configuration from minirtc_types.h
 * and optional signaling extensions from signaling.h.
 *
 * Callbacks may run on internal worker threads and may overlap. Keep them short,
 * synchronize application state, and dispatch UI work to the appropriate thread.
 * Do not let exceptions escape callbacks or synchronously destroy their peer.
 * Callback buffers, identifiers, frames, and statistics are borrowed for the
 * callback duration; copy data or retain a native frame before asynchronous use.
 */

#include "minirtc_types.h"
#include "signaling.h"

#ifdef __cplusplus
extern "C" {
#endif

// -----------------------------------------------------------------------------
// Logging and platform setup
// -----------------------------------------------------------------------------

/**
 * @brief Configure process-wide logging, including before the first MiniRtcCreatePeer.
 *
 * A callback receives diagnostics on the asynchronous logging worker and owns
 * filtering/storage. It replaces the default outputs. A null callback restores
 * the defaults. MiniRtcLogOff disables logging.
 * By default, logs go to a rotating file in the directory selected at peer
 * creation and to the attached debugger on Windows or the console elsewhere.
 *
 * Calls are serialized. Replacement waits for the previous callback to finish,
 * so its user_data may be released after this function returns successfully.
 * Queued records may be delivered to the newly selected callback. Keep callback
 * context alive until replacement completes. Callbacks must return promptly,
 * contain exceptions, and avoid MiniRTC calls or waiting for their callers.
 * Callback exceptions are contained by the library.
 *
 * @return 0 on success, -1 for an invalid level, -2 when called from a log
 * callback, or -3 when the output could not be configured. Configure before
 * MiniRtcCreatePeer to route startup diagnostics through the selected output.
 */
MINIRTC_API int MiniRtcConfigureLogging(
    MiniRtcLogLevel level, MiniRtcOnLog callback, void* user_data);

/// Optional process-wide UTC bounds (Unix seconds) for signaling TLS and ICE
/// expiration. Return false when no authenticated time is available. The
/// callback must be thread safe, nonblocking and valid for the process lifetime.
/// Pass NULL to restore the system clock (the default).
typedef bool (*MiniRtcVerificationClock)(int64_t* earliest, int64_t* latest);
MINIRTC_API void MiniRtcSetVerificationClock(MiniRtcVerificationClock clock);

/// Supply Android's JavaVM* as an opaque pointer from JNI_OnLoad before creating
/// peers. The VM must outlive all peers/codecs. A null pointer clears the VM and
/// leaves software codecs available. Returns 0 on Android, -1 on other platforms.
MINIRTC_API int MiniRtcSetAndroidJavaVm(void* java_vm);

// -----------------------------------------------------------------------------
// Peer lifecycle and configuration
// -----------------------------------------------------------------------------

/**
 * @brief Allocate a peer and capture its configuration; does not connect.
 * @param params Zero-initialized configuration with required fields populated.
 * @return An owned handle, or NULL for invalid input or allocation failure.
 *
 * Initializes logging using log_path and copies configuration strings.
 * Initialization checks the signaling endpoint. Release the handle with MiniRtcDestroyPeer.
 */
MINIRTC_API MiniRtcPeerPtr* MiniRtcCreatePeer(const MiniRtcParams* params);

/**
 * @brief Create a peer with a log directory supplied outside the fixed-size params field.
 * @param log_directory Null-terminated path, read during this call. A null pointer
 * selects params->log_path. An empty path selects "logs".
 * The process-wide logger keeps its directory once initialized.
 */
MINIRTC_API MiniRtcPeerPtr* MiniRtcCreatePeerWithLogDirectory(
    const MiniRtcParams* params, const char* log_directory);

/// Create with an explicit video preference in direct settings mode.
MINIRTC_API MiniRtcPeerPtr* MiniRtcCreatePeerWithVideoCodec(
    const MiniRtcParams* params, const char* log_directory, MiniRtcVideoCodec codec);

/// Create a peer with a proxy for signaling and relayed ID sessions.
MINIRTC_API MiniRtcPeerPtr* MiniRtcCreatePeerWithNetworkProxy(
    const MiniRtcParams* params, const char* log_directory, MiniRtcVideoCodec codec,
    const MiniRtcNetworkProxy* config);

/// Create a peer whose signaling connections use an HTTP CONNECT proxy.
/// Empty proxy selects direct signaling. Returns NULL for invalid proxy text.
/// The proxy is copied during creation and reused for every signaling retry.
MINIRTC_API MiniRtcPeerPtr* MiniRtcCreatePeerWithSignalingProxy(
    const MiniRtcParams* params, const char* log_directory, MiniRtcVideoCodec codec,
    const char* proxy);

/// Store this peer's ICE history in <directory>/ice-paths-v1. Set before
/// initialization. The UTF-8 directory is resolved and copied at call time.
/// If unset, MiniRTC uses the minirtc subdirectory of the user cache.
MINIRTC_API int MiniRtcSetIcePathCacheDirectory(MiniRtcPeerPtr* peer,
                                                const char* directory);

/**
 * @brief Read configuration and start asynchronous signaling/login.
 * @return 0 on startup, -1 for invalid configuration or a startup error.
 *
 * Choose one initializer per peer. Set any desired callbacks before creation.
 * Callbacks can start during this call. Observe MiniRtcOnSignalStatus to determine
 * login success; a zero return alone does not mean signaling is connected.
 */
MINIRTC_API int MiniRtcInit(MiniRtcPeerPtr* peer_ptr);

/// Read immediately after peer creation, stream registration or MiniRtcInit
/// on the calling thread. These calls reset the result on success.
MINIRTC_API MiniRtcStartupError MiniRtcGetLastStartupError(void);

/**
 * @brief Update the parameters this peer uses for future remote connections.
 * Call after MiniRtcInit. All four fields take effect together for connections
 * that begin negotiating after the update. Active sessions keep their parameters.
 * @return 0 on success, -1 for a null argument or an invalid settings value.
 */
MINIRTC_API int MiniRtcUpdateConnectionParams(
    MiniRtcPeerPtr* peer, const MiniRtcConnectionParams* params);

/**
 * @brief Stop the peer, release its resources, and set the caller's handle null.
 * @param peer_ptr Address of a live handle returned by MiniRtcCreatePeer.
 *
 * A null pointer or an already cleared handle is a no-op.
 * Stop concurrent API calls and frame producers first. Keep callback state alive
 * until this call completes, and do not call it synchronously from a callback.
 */
MINIRTC_API void MiniRtcDestroyPeer(MiniRtcPeerPtr** peer_ptr);

// -----------------------------------------------------------------------------
// Signaling and remote sessions
// -----------------------------------------------------------------------------

/**
 * @brief Request a remote session through the signaling service.
 * @param transmission_id Non-empty, NUL-terminated target identity in the
 * signaling service's format. Treat embedded credentials as sensitive.
 * @return 0 if sent or queued, -1 for an invalid peer or unavailable signaling.
 *
 * Register streams before joining. During signaling connection/reconnection,
 * one pending join is retained; a newer request replaces it. Wait for MiniRtcConnectionConnected
 * through MiniRtcOnConnectionStatus before sending media or application data.
 * A rejected join can report MiniRtcConnectionNoSuchTransmissionId for an unknown
 * target or MiniRtcConnectionRemoteUnavailable for an existing but unavailable target.
 */
MINIRTC_API int MiniRtcJoinConnection(MiniRtcPeerPtr* peer_ptr, const char* transmission_id);

/**
 * @brief Request session leave or cancel a pending join.
 * @param transmission_id Non-empty, NUL-terminated session identity understood
 * by the signaling service.
 * @return -1 for invalid arguments or unavailable signaling, otherwise 0.
 * A zero return does not confirm that the server processed the request.
 *
 * The internal leave path clears current peer sessions when it can proceed;
 * this is not a selective per-remote disconnect API. Signaling remains alive.
 */
MINIRTC_API int MiniRtcLeaveConnection(MiniRtcPeerPtr* peer_ptr, const char* transmission_id);

/**
 * @brief As a session host, disconnect one remote peer and notify it via WSS.
 * @param transmission_id Non-empty, NUL-terminated hosted session identity.
 * @param remote_user_id Non-empty, NUL-terminated remote identity to disconnect.
 * @return 0 if the notification was queued, -1 for invalid arguments, an absent
 * peer, or unavailable signaling. An existing local peer is closed even when
 * signaling is unavailable. Other peers and signaling remain active.
 *
 * Requires a signaling server supporting disconnect_peer. MiniRtcConnectionClosed is emitted
 * locally; transport cleanup runs on the ICE worker.
 */
MINIRTC_API int MiniRtcDisconnectPeerConnection(
    MiniRtcPeerPtr* peer_ptr, const char* transmission_id, const char* remote_user_id);

// -----------------------------------------------------------------------------
// Stream registration
// -----------------------------------------------------------------------------

/**
 * @brief Register an outgoing video stream for subsequent session negotiation.
 * @param stream_id Non-null, non-empty, NUL-terminated unique stream name.
 * @return 0 on registration, -1 for an invalid peer or empty stream name.
 *
 * Register before connections are negotiated. Existing sessions are not
 * renegotiated, and duplicate names are not rejected. The name is copied.
 */
MINIRTC_API int MiniRtcAddVideoStream(MiniRtcPeerPtr* peer_ptr, const char* stream_id);

/// Register an outgoing audio stream with the legacy Speech profile.
/// Naming, timing, ownership, and return values follow MiniRtcAddVideoStream.
MINIRTC_API int MiniRtcAddAudioStream(MiniRtcPeerPtr* peer_ptr, const char* stream_id);

/// Register an outgoing audio stream with an explicit local encoder profile.
/// Call before negotiation, with a unique stream name. The PCM format, Opus
/// payload, and FEC negotiation are the same as for MiniRtcAddAudioStream.
/// Returns -1 for an invalid peer, stream name, or content type.
MINIRTC_API int MiniRtcAddAudioStreamWithContentType(
    MiniRtcPeerPtr* peer_ptr, const char* stream_id,
    MiniRtcAudioContentType content_type);

/**
 * @brief Register an application-data stream before session negotiation.
 * @param stream_id Non-null, non-empty, NUL-terminated unique name; copied.
 * @param reliable true for reliable transport, false for unreliable transport.
 * @return 0 on registration, -1 for an invalid peer or empty stream name.
 *
 * Use MiniRtcSendReliableDataFrame for a reliable stream and MiniRtcSendDataFrame otherwise.
 * Re-registering a name leaves its existing reliability setting unchanged.
 * Existing sessions are not renegotiated. Browser sessions map ordinary streams
 * to separate DataChannels whose labels and callback source IDs are stream_id.
 * Reliable channels are ordered; unreliable channels are unordered/no retries.
 * Legacy control/input aliases retain the shared control channel. Applications
 * own payload serialization, protocol versions, and processing acknowledgements.
 */
MINIRTC_API int MiniRtcAddDataStream(
    MiniRtcPeerPtr* peer_ptr, const char* stream_id, bool reliable);

// -----------------------------------------------------------------------------
// Video transmission and control
// -----------------------------------------------------------------------------

/**
 * @brief Estimate video payload rates without creating a peer.
 *
 * Supply positive dimensions or 0 for both to use the quality preset's pixel
 * limit. Larger frames are capped at that limit. Supply a positive frame rate.
 * Screen sharing scales with frame rate up to 144 fps. Real-time video uses
 * a resolution-based estimate and has no content-specific ceiling.
 *
 * @return Recommended and maximum payload rates in bits per second. Invalid
 * arguments yield two zeros. Use MiniRtcUpdateVideoBitrateLimit separately
 * to set a per-peer video budget, including repair traffic.
 */
MINIRTC_API MiniRtcVideoBitrateEstimate MiniRtcEstimateVideoBitrate(
    MiniRtcVideoContentType content_type, MiniRtcVideoQuality quality,
    int width, int height, int frame_rate);

/**
 * @brief Submit a captured NV12 video frame to all current peer sessions.
 * @param video_frame Valid CPU or native frame as described by MiniRtcVideoFrame.
 * @param stream_id Non-null, NUL-terminated name registered by MiniRtcAddVideoStream.
 * @return -1 for an invalid peer or frame; otherwise 0, even if no peer exists
 * or the internal transport drops/rejects the frame.
 *
 * Keep CPU bytes and the descriptor valid until return. CPU input is copied;
 * native storage may be retained for asynchronous encoding. A successful return
 * is not an encoding or delivery acknowledgment.
 */
MINIRTC_API int MiniRtcSendVideoFrame(
    MiniRtcPeerPtr* peer_ptr, const MiniRtcVideoFrame* video_frame, const char* stream_id);

/**
 * @brief Submit video to one current peer using MiniRtcSendVideoFrame's frame contract.
 * @param remote_peer_id Non-null buffer holding the exact connection ID,
 * without login credentials.
 * @param remote_peer_id_size ID byte count; a trailing NUL is not required and
 * must not be included in the count. Keep the ID buffer valid until return.
 * @return -1 for invalid input or an absent remote ID, otherwise 0.
 * A zero return does not guarantee encoding or delivery.
 *
 * stream_id follows MiniRtcSendVideoFrame. Use the ID reported with MiniRtcConnectionConnected by
 * MiniRtcOnConnectionStatus.
 */
MINIRTC_API int MiniRtcSendVideoFrameToPeer(MiniRtcPeerPtr* peer_ptr,
    const MiniRtcVideoFrame* video_frame, const char* stream_id, const char* remote_peer_id,
    size_t remote_peer_id_size);

/** Apply live outgoing video settings to one connected peer without
 * reconnecting. Returns 0 when applied, -1 for invalid settings, an unknown
 * peer, an unsupported transport, or encoder initialization failure. Continue
 * supplying frames. Live rates are 15, 30, 60, 120 and 144 fps. Waits for
 * the encode queue; never call from
 * an encoder or encoded-frame callback. Safe to call from the received-data
 * callback.
 */
MINIRTC_API int MiniRtcUpdateVideoSettings(MiniRtcPeerPtr* peer_ptr, const char* remote_id,
    size_t remote_id_size, MiniRtcVideoQuality quality, int frame_rate,
    MiniRtcVideoDegradationPreference preference);

/** Set the combined video bandwidth budget for one peer, including FEC/RTX.
 * 0 removes the limit; otherwise accepts [1, 100000000] bits per second.
 * Congestion control may allocate less. This is a sustained video target,
 * not a packet shaper; audio and data are independent. Returns 0 when queued,
 * -1 for invalid input, an unknown peer or an unsupported transport.
 */
MINIRTC_API int MiniRtcUpdateVideoBitrateLimit(
    MiniRtcPeerPtr* peer_ptr, const char* remote_id, size_t remote_id_size, int max_bitrate_bps);

/** Advisory capture limit in FPS for this peer's active desktop streams.
 * Zero means keep the requested rate (including unknown peers and WebRTC).
 * For a shared source, take the highest effective request across all viewers.
 */
MINIRTC_API int MiniRtcGetVideoSourceFrameRateLimit(
    MiniRtcPeerPtr* peer_ptr, const char* remote_id, size_t remote_id_size);

/** Opt in to scalable video coding for future native connections.
 * Off by default. The sender stays on L1T1 even under network loss.
 * Pass true to request L1T2 and allow AV1 spatial negotiation. Spatial
 * layering requires both peers to opt in. Call before initialization
 * or between negotiations. INI peers can set [video encoding] experimental_svc.
 * Active sessions retain their settings. Returns -1 for an invalid peer.
 */
MINIRTC_API int MiniRtcSetExperimentalSvc(MiniRtcPeerPtr* peer, bool enabled);

/** Enable adaptive video smoothing on an active native connection.
 * Off by default. For INI-based peers, set [video decoding] playout_smoothing.
 * When enabled, holds early frames for at most 50 ms before decoding.
 * Sending mouse or keyboard data temporarily bypasses the delay.
 * Returns -1 for an invalid peer, remote ID or unsupported transport.
 */
MINIRTC_API int MiniRtcSetVideoPlayoutSmoothing(
    MiniRtcPeerPtr* peer, const char* remote_id, size_t remote_id_size, bool enabled);

/** Limit the outgoing spatial and temporal layers of one native video stream.
 * Each maximum ID is 0 (base only) or 1 (allow both, the default). The
 * encoder and network can select fewer layers. Single-layer encoders keep
 * sending their base layer. Limits apply to subsequent frames, without
 * changing the codec or forcing a keyframe. The stream ID is NUL-terminated.
 * Returns 0 when recorded, -1 for invalid IDs, unknown streams or peers,
 * or transports without layer control.
 */
MINIRTC_API int MiniRtcSetVideoLayerLimit(
    MiniRtcPeerPtr* peer_ptr, const char* remote_id, size_t remote_id_size,
    const char* stream_id, int max_spatial_id, int max_temporal_id);

/** Bound outgoing video for one peer to a physical-pixel viewport. Preserves
 * aspect ratio and never upscales; quality/network adaptation may send less.
 * width/height must both be 0 (restore source size), or both in [2, 16384].
 * Applied independently to each display. Requests fresh keyframes for this
 * peer, including when the bound is unchanged. Does not change the desktop mode.
 * Returns 0 on success, -1 for invalid input, unknown peer or unsupported
 * transport. Safe from the received-data callback.
 */
MINIRTC_API int MiniRtcUpdateVideoResolution(
    MiniRtcPeerPtr* peer_ptr, const char* remote_id, size_t remote_id_size, int width, int height);

/** Set both outgoing video minimums for one connected peer.
 * Pass 0 (default) to remove the floor, or [2, 16384] physical pixels.
 * Odd values round up to even. Applies to each display independently,
 * including startup and recovery. The floor takes priority over adaptive
 * resizing and the quality preset. It cannot enlarge the source or override
 * viewport, encoder or negotiated receiver limits.
 *
 * min_quality is a best-effort target. Off (default) keeps normal adaptation.
 * Low, Medium and High favor detail by reducing FPS under bitrate or codec-
 * specific quantizer pressure. Frames can still be sent below the target.
 * Neither minimum reserves bandwidth or changes the desktop mode.
 * Returns 0 on success, -1 for invalid parameters or an unavailable peer.
 */
MINIRTC_API int MiniRtcUpdateVideoMinimums(
    MiniRtcPeerPtr* peer_ptr, const char* remote_id, size_t remote_id_size,
    int min_short_edge, MiniRtcVideoQualityFloor min_quality);

/** Update only the short edge, preserving the current encoding quality floor. */
MINIRTC_API int MiniRtcUpdateVideoMinShortEdge(
    MiniRtcPeerPtr* peer_ptr, const char* remote_id, size_t remote_id_size, int min_short_edge);

/** Pause/resume all outgoing video channels for one peer. New frames and stale
 * encoder output are discarded while paused; queued video, RTX/FEC, probing
 * and padding are stopped on the pacer queue. Resume requests fresh keyframes.
 * Keeps the connection, capture source, audio/data and video settings intact.
 * Returns 0 when accepted (pacer cleanup is asynchronous), -1 for an invalid
 * peer/ID or unsupported transport. Idempotent; safe from received-data callbacks.
 * Packets already handed to the network cannot be recalled.
 */
MINIRTC_API int MiniRtcSetVideoSendPaused(
    MiniRtcPeerPtr* peer_ptr, const char* remote_id, size_t remote_id_size, bool paused);

/**
 * @brief Request a key frame from local outgoing video encoders.
 * @param stream_id NUL-terminated video stream name; null/empty selects all.
 * @return 0 if at least one peer connection accepts the request, otherwise -1
 * (including an invalid peer or no current connections).
 *
 * Continue supplying captured frames. Acceptance does not confirm stream
 * existence or key-frame delivery, and does not request a remote encoder.
 */
MINIRTC_API int MiniRtcRequestVideoKeyFrame(MiniRtcPeerPtr* peer_ptr, const char* stream_id);

/** Ask a specific remote RTP sender to refresh a negotiated video stream.
 * Uses receiver-side RTCP FIR pacing and keeps decoding incoming frames.
 * Returns 0 if a request was sent, -1 if unavailable or already paced.
 */
MINIRTC_API int MiniRtcRequestRemoteVideoKeyFrame(
    MiniRtcPeerPtr* peer_ptr, const char* remote_id, size_t remote_id_size,
    const char* stream_id);

/// Request local key frames for all outgoing video streams on current peers.
/// Return values and asynchronous behavior follow MiniRtcRequestVideoKeyFrame.
MINIRTC_API int MiniRtcRequestAllVideoKeyFrames(MiniRtcPeerPtr* peer_ptr);

// -----------------------------------------------------------------------------
// Audio transmission and control
// -----------------------------------------------------------------------------

/**
 * @brief Submit 10 ms of PCM audio to all current peer sessions.
 * @param audio_frame 48 kHz mono signed 16-bit PCM; exactly 960 bytes.
 * @param stream_id Non-null, NUL-terminated name registered by MiniRtcAddAudioStream.
 * @return -1 for an invalid peer or null/empty audio input; otherwise the
 * internal dispatch result. Zero does not confirm encoding or delivery and
 * can also be returned when there are no peer sessions.
 *
 * Keep the frame and its borrowed PCM buffer valid until return. The wrapper
 * only checks non-empty input; the caller must supply the required PCM format.
 */
MINIRTC_API int MiniRtcSendAudioFrame(
    MiniRtcPeerPtr* peer_ptr, const MiniRtcAudioFrame* audio_frame, const char* stream_id);

/**
 * @brief Submit PCM to one current peer using MiniRtcSendAudioFrame's input contract.
 *
 * Remote ID buffer/length rules follow MiniRtcSendVideoFrameToPeer.
 * @return -1 for an invalid peer, null/empty audio input, or absent remote ID;
 * otherwise the internal dispatch result. Zero is not a delivery acknowledgment
 * and does not confirm that the encoder accepted the PCM format.
 */
MINIRTC_API int MiniRtcSendAudioFrameToPeer(MiniRtcPeerPtr* peer_ptr,
    const MiniRtcAudioFrame* audio_frame, const char* stream_id, const char* remote_peer_id,
    size_t remote_peer_id_size);

/** Pause/resume all outgoing audio channels for one peer. Paused PCM input and
 * queued audio packets are discarded; resuming sends only fresh audio. Keeps
 * capture, the connection and video/data intact. Returns 0 when applied, -1 for
 * an invalid peer/ID or unsupported transport. Idempotent; safe from received-data
 * callbacks. Packets already handed to the network cannot be recalled.
 */
MINIRTC_API int MiniRtcSetAudioSendPaused(
    MiniRtcPeerPtr* peer_ptr, const char* remote_id, size_t remote_id_size, bool paused);

// -----------------------------------------------------------------------------
// Application data transmission
// -----------------------------------------------------------------------------

/**
 * @brief Submit application bytes to all peers on an unreliable data stream.
 * @param data Non-null buffer, valid until return; embedded zero bytes are valid.
 * @param size Number of payload bytes; must be greater than zero.
 * @param stream_id Non-null, NUL-terminated name registered with reliable=false.
 * @return 0 if every current peer accepted the data, -1 for invalid arguments
 * or no peers, otherwise the first transport error. A partial broadcast may
 * have reached some peers. Do not retry the entire broadcast blindly.
 */
MINIRTC_API int MiniRtcSendDataFrame(
    MiniRtcPeerPtr* peer_ptr, const char* data, size_t size, const char* stream_id);

/**
 * @brief Submit application bytes to one peer on an unreliable data stream.
 *
 * Data/stream rules follow MiniRtcSendDataFrame; remote ID rules follow
 * MiniRtcSendVideoFrameToPeer. Returns -1 for invalid arguments or an absent
 * remote ID, otherwise the transport result. Zero means accepted for sending.
 */
MINIRTC_API int MiniRtcSendDataFrameToPeer(MiniRtcPeerPtr* peer_ptr, const char* data, size_t size,
    const char* stream_id, const char* remote_peer_id, size_t remote_peer_id_size);

/// Submit bytes to all peers on a stream registered with reliable=true.
/// Buffer lifetime and validation follow MiniRtcSendDataFrame. Retry the entire
/// payload only on MiniRtcSendWouldBlock. Zero indicates acceptance for sending.
MINIRTC_API int MiniRtcSendReliableDataFrame(
    MiniRtcPeerPtr* peer_ptr, const char* data, size_t size, const char* stream_id);

/// Submit application bytes to one peer on a stream registered as reliable.
/// Buffer/ID lifetime and caller validation duties follow MiniRtcSendDataFrameToPeer.
/// Returns -1 for an invalid peer or absent remote ID, otherwise the transport
/// send result. Retry the same payload later on MiniRtcSendWouldBlock.
MINIRTC_API int MiniRtcSendReliableDataFrameToPeer(MiniRtcPeerPtr* peer_ptr, const char* data,
    size_t size, const char* stream_id, const char* remote_peer_id, size_t remote_peer_id_size);

// -----------------------------------------------------------------------------
// IP direct sessions
// -----------------------------------------------------------------------------

/// Initialize an authenticated direct peer using the supplied options.
MINIRTC_API int MiniRtcInitDirectPeer(MiniRtcPeerPtr* peer, const MiniRtcDirectOptions* options);

/// Start offer/answer negotiation for a configured direct peer.
MINIRTC_API int MiniRtcStartDirectSession(MiniRtcPeerPtr* peer, bool offerer);

/// Deliver a payload received over the authenticated direct signaling channel.
MINIRTC_API int MiniRtcReceiveDirectSignal(
    MiniRtcPeerPtr* peer, const char* message, size_t message_size);

/// Close the peer's direct session.
MINIRTC_API int MiniRtcCloseDirectSession(MiniRtcPeerPtr* peer);

// -----------------------------------------------------------------------------
// Address, proxy and timing helpers
// -----------------------------------------------------------------------------

/// Check the proxy with one blocking WSS connection without registering an ID.
/// A positive result is the HTTP status of a refused CONNECT. SOCKS5 failures
/// return -1000 minus the protocol status (method, authentication, or CONNECT).
MINIRTC_API int MiniRtcCheckNetworkProxy(const MiniRtcNetworkProxy* config, const char* host, int port);

/// Normalize a full-session proxy URL into a caller-owned buffer.
MINIRTC_API int MiniRtcNormalizeNetworkProxy(const char* input, size_t size,
    char* output, size_t capacity);

/// Validate a numeric unicast direct-peer address and write canonical text with
/// a numeric IPv6 scope. Link-local IPv6 requires a local zone. output_capacity
/// includes the trailing NUL; 129 bytes accommodates every accepted address.
/// Return 0 on success, -1 for invalid input or insufficient output capacity.
MINIRTC_API int MiniRtcNormalizeDirectAddress(
    const char* input, size_t input_size, char* output, size_t output_capacity);

/// Return 1 for a compatible pair of valid direct-peer addresses, 0 otherwise.
/// Families must match; IPv6 link-local scope and classification must match.
MINIRTC_API int MiniRtcIsDirectAddressPair(
    const char* local, size_t local_size, const char* remote, size_t remote_size);

/**
 * @brief Read the peer's monotonic clock in microseconds for frame timestamps.
 * @return Current clock value, 0 before clock initialization, or -1 for an
 * invalid peer. Call after MiniRtcInit; this is not a Unix/wall-clock timestamp.
 */
MINIRTC_API int64_t MiniRtcGetSystemTimeMicros(MiniRtcPeerPtr* peer_ptr);

// -----------------------------------------------------------------------------
// Legacy connection settings
// -----------------------------------------------------------------------------

/// @deprecated Use MiniRtcUpdateConnectionParams for new code. This entry point
/// selects H.264 or AV1 and preserves the peer's desktop encoding mode.
MINIRTC_API int MiniRtcUpdateConnectionSettings(MiniRtcPeerPtr* peer,
    bool hardware_acceleration, bool prefer_av1, MiniRtcTurnMode turn_mode);

/// @deprecated Use MiniRtcUpdateConnectionParams for new code. This entry point
/// preserves the peer's desktop encoding mode.
MINIRTC_API int MiniRtcUpdateConnectionSettingsWithCodec(MiniRtcPeerPtr* peer,
    bool hardware_acceleration, MiniRtcVideoCodec video_codec, MiniRtcTurnMode turn_mode);

#ifdef __cplusplus
}
#endif

#endif
