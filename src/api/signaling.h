/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-11
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _SIGNALING_H_
#define _SIGNALING_H_

/**
 * @file signaling.h
 * @brief Built-in signaling services, external transports and session routing.
 *
 * Included by minirtc.h. This header also works on its own for signaling adapters.
 */

#include "minirtc_types.h"

#ifdef __cplusplus
extern "C" {
#endif

// -----------------------------------------------------------------------------
// Built-in signaling transport
// -----------------------------------------------------------------------------

/// Parse a host, host/path, or wss/https URL, trimming outer whitespace. On
/// success write a fully initialized result and return 0; invalid input or
/// output pointers return -1. Input is borrowed for the call and read by size.
MINIRTC_API int MiniRtcParseSignalServerAddress(
    const char* input, size_t input_size, MiniRtcSignalServerAddress* output);

/// Normalize host:port or an http:// proxy URL. An empty input selects direct
/// signaling. MiniRtcSignalingProxyCapacity accommodates every supported URL.
/// Returns -1 for invalid input, credentials, paths, or insufficient space.
MINIRTC_API int MiniRtcNormalizeSignalingProxy(
    const char* input, size_t input_size, char* output, size_t output_capacity);

/**
 * @brief Send an application-supplied payload over the open signaling socket.
 * @param message Non-null buffer containing a service-compatible payload.
 * @param size Positive byte count; the buffer need not be NUL-terminated.
 * @return 0 after submitting to an open socket; -1 for an invalid peer,
 * null/empty payload, or unavailable socket.
 *
 * Keep the buffer valid until return. The API does not validate JSON, wait for a
 * server response, or carry media. Handle applicable replies in MiniRtcOnSignalMessage.
 */
MINIRTC_API int MiniRtcSendSignalMessage(
    MiniRtcPeerPtr* peer_ptr, const char* message, size_t size);

/**
 * @brief Retry signaling now, skipping the exponential reconnect backoff.
 * @return 0 when signaling is authenticated or a retry was requested; -1 for
 * an invalid peer or unavailable transport. Call after MiniRtcInit. Login is replayed
 * by the existing reconnect path, so callers do not re-authenticate.
 */
MINIRTC_API int MiniRtcReconnectSignal(MiniRtcPeerPtr* peer_ptr);

/// Optional. Set before initialization. For a classified ICE failure this
/// callback replaces the single MiniRtcConnectionFailed notification and
/// receives the same user_data. Other status notifications are unchanged.
MINIRTC_API int MiniRtcSetIceFailureCallback(
    MiniRtcPeerPtr* peer, MiniRtcOnIceFailure callback);

/** Check an authenticated socket after a wake or network change. Existing
 * login attempts and reconnect backoff continue on their original schedule. */
MINIRTC_API int MiniRtcVerifySignal(MiniRtcPeerPtr* peer_ptr);

/** Resume signaling after app suspension. Wake an ordinary reconnect delay or
 * promptly probe an open socket. Preserve handshakes and server retry delays. */
MINIRTC_API int MiniRtcResumeSignal(MiniRtcPeerPtr* peer_ptr);

// -----------------------------------------------------------------------------
// Join tracking and rejection details
// -----------------------------------------------------------------------------

/// Start one tracked Join per dedicated peer. A fresh retry uses a new peer.
/// A return of zero means the attempt was registered; inspect its progress
/// for immediate failures. attempt_id and timeout_ms must both be nonzero.
MINIRTC_API int MiniRtcStartTrackedJoin(MiniRtcPeerPtr* peer, const char* transmission_id,
                                        uint64_t attempt_id, uint32_t timeout_ms);
/// Evaluates the original monotonic deadline, including while login is queued.
MINIRTC_API MiniRtcJoinProgress MiniRtcPollTrackedJoin(MiniRtcPeerPtr* peer, uint64_t attempt_id);
/// Stop waiting and suppress a queued Join. Leave/destroy the peer to release it.
MINIRTC_API void MiniRtcCancelTrackedJoin(MiniRtcPeerPtr* peer, uint64_t attempt_id);

/// Parse a borrowed JSON join rejection. Recognized error_code values take
/// precedence over legacy reason strings. Invalid/missing data returns an
/// Unknown/MiniRtcConnectionFailed result with zero retry_after. Exceptions are contained.
MINIRTC_API MiniRtcJoinFailure MiniRtcParseJoinFailure(const char* message, size_t message_size);

// -----------------------------------------------------------------------------
// Optional signaling service features
// -----------------------------------------------------------------------------

/// Configure optional per-endpoint diagnostics before MiniRtcInit. Directory is private UTF-8.
MINIRTC_API int MiniRtcSetDiagnosticDirectory(MiniRtcPeerPtr* peer, const char* directory);
/// Read current installation details or the most recent local failure, even after a server change.
MINIRTC_API int MiniRtcReadDiagnosticReport(const char* directory, const char* host, int port,
                                           bool last_failure, char* output, size_t capacity);

/// Opt in to versioned announcements from a supporting signaling service.
/// Set before MiniRtcInit. The directory path is copied.
MINIRTC_API int MiniRtcSetAnnouncementCacheDirectory(MiniRtcPeerPtr* peer_ptr,
                                                     const char* directory);

// -----------------------------------------------------------------------------
// Transport and session callbacks
// -----------------------------------------------------------------------------

/// RTC workers may call send under a lock. Copy or queue the borrowed JSON
/// and return 0 on acceptance or -1 on failure. Do not re-enter the peer.
typedef int (*MiniRtcSignalingSend)(const char* message, size_t size, void* context);

typedef struct {
  uint32_t struct_size;  ///< Set to sizeof(MiniRtcSignalingTransport).
  const char* local_id;  ///< Authenticated, NUL-terminated ID, 1 to 128 bytes, excluding '@'.
  MiniRtcSignalingSend send;
  void* context;
} MiniRtcSignalingTransport;

typedef enum MiniRtcSessionEvent {
  MiniRtcSessionConnected = 0,
  MiniRtcSessionClosed = 1,
  MiniRtcSessionDirect = 2,
  MiniRtcSessionRelay = 3,
  /// Registration owner lost its endpoint. Notify the remote and retire the session.
  MiniRtcSessionAborted = 4
} MiniRtcSessionEvent;

typedef void (*MiniRtcOnSessionEvent)(MiniRtcSessionEvent event, void* context);

/// Registration-only mode delegates media to another peer, possibly in a
/// different process. Tickets, acknowledgments and recovery stay here.
typedef enum MiniRtcSessionSignalType {
  MiniRtcSessionStart = 0,    ///< Pass data to MiniRtcStartIncomingSession as ICE JSON.
  MiniRtcSessionMessage = 1,  ///< Pass data to MiniRtcReceiveSignalingMessage unchanged.
  MiniRtcSessionEnd = 2       ///< Retire this endpoint. No payload.
} MiniRtcSessionSignalType;

typedef struct {
  MiniRtcSessionSignalType type;
  uint64_t session_id;    ///< Nonzero local generation. A rejoin gets a new ID.
  const char* local_id;   ///< NUL-terminated authenticated ID without credentials.
  const char* remote_id;  ///< NUL-terminated remote ID.
  const char* data;       ///< Borrowed bytes, NULL for End.
  size_t size;
} MiniRtcSessionSignal;

/// Called in signaling order on the registration worker. Copy borrowed fields
/// and return 0 once queued. A nonzero return aborts this generation. Do not
/// wait for the endpoint or destroy the peer from the callback.
typedef int (*MiniRtcOnSessionSignal)(const MiniRtcSessionSignal* signal, void* user_data);

// -----------------------------------------------------------------------------
// Registration and session reporting
// -----------------------------------------------------------------------------

/// Use instead of MiniRtcInit for an incoming-only registration. Uses the
/// peer's ordinary login, proxy, status, message and user_data settings.
/// No media streams or ICE worker are needed. Returns 0 on startup, -1 on error.
MINIRTC_API int MiniRtcInitRegistration(MiniRtcPeerPtr* peer, MiniRtcOnSessionSignal route);

/// Forward endpoint observations to the registration that issued session_id.
/// Report Closed on normal teardown or Aborted if the endpoint was lost.
/// Returns 0 on success and -1 for invalid, closed or superseded sessions.
MINIRTC_API int MiniRtcReportSessionEvent(
    MiniRtcPeerPtr* registration, uint64_t session_id, MiniRtcSessionEvent event);

// -----------------------------------------------------------------------------
// Media peers using an external signaling transport
// -----------------------------------------------------------------------------

/// Initialize after stream registration. The descriptor and ID are read
/// during this call. Keep the callback and its context alive until
/// MiniRtcDestroyPeer returns. Returns 0 on success and -1 on failure.
MINIRTC_API int MiniRtcInitWithSignaling(MiniRtcPeerPtr* peer, const MiniRtcSignalingTransport* transport);

/// Start the offer side of an authorized session. remote_id is NUL-terminated.
/// ice contains ice_size bytes of version-1 ICE configuration JSON (at most 1 MiB).
/// observe may be NULL. Its events belong to this negotiation and may arrive
/// on RTC workers. Keep the callback and context alive until peer destruction
/// completes and queue observations without re-entering the peer.
MINIRTC_API int MiniRtcStartIncomingSession(MiniRtcPeerPtr* peer, const char* remote_id,
                                            const char* ice, size_t ice_size,
                                            MiniRtcOnSessionEvent observe, void* context);

/// Deliver one complete signaling message (up to 1 MiB). Serialize delivery
/// and status changes per peer and stop both before destruction.
MINIRTC_API int MiniRtcReceiveSignalingMessage(MiniRtcPeerPtr* peer, const char* message, size_t size);

/// Connecting, Reconnecting and ServerRestarting suspend sending and preserve
/// RTC sessions. Connected resumes signaling and replays reports. Closed,
/// ServerClosed, Failed and TlsCertError retire sessions and interrupt joins.
MINIRTC_API int MiniRtcSetSignalingStatus(MiniRtcPeerPtr* peer, MiniRtcSignalStatus status);

#ifdef __cplusplus
}
#endif

#endif
