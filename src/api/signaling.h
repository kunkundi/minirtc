/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-11
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _SIGNALING_H_
#define _SIGNALING_H_

#include <stddef.h>
#include <stdint.h>

#include "minirtc_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/// RTC workers may call send under a lock. Copy or queue the borrowed JSON
/// and return 0 on acceptance or -1 on failure. Do not re-enter the peer.
typedef int (*MiniRtcSignalingSend)(const char* message, size_t size, void* context);

typedef struct {
  uint32_t struct_size;  ///< Set to sizeof(MiniRtcSignalingTransport).
  const char* local_id;  ///< Authenticated, NUL-terminated ID, 1 to 128 bytes, excluding '@'.
  MiniRtcSignalingSend send;
  void* context;
} MiniRtcSignalingTransport;

/// Initialize after stream registration. The descriptor and ID are read
/// during this call. Keep the callback and its context alive until
/// MiniRtcDestroyPeer returns. Returns 0 on success and -1 on failure.
MINIRTC_API int MiniRtcInitWithSignaling(MiniRtcPeerPtr* peer, const MiniRtcSignalingTransport* transport);

typedef enum MiniRtcSessionEvent {
  MiniRtcSessionConnected = 0,
  MiniRtcSessionClosed = 1,
  MiniRtcSessionDirect = 2,
  MiniRtcSessionRelay = 3
} MiniRtcSessionEvent;

typedef void (*MiniRtcOnSessionEvent)(MiniRtcSessionEvent event, void* context);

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

/// Reconnecting preserves RTC sessions. Connected resumes signaling and
/// replays pending reports. Closed retires the sessions.
MINIRTC_API int MiniRtcSetSignalingStatus(MiniRtcPeerPtr* peer, MiniRtcSignalStatus status);

#ifdef __cplusplus
}
#endif

#endif
