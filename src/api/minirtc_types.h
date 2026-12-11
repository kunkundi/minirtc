/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-12
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _MINIRTC_TYPES_H_
#define _MINIRTC_TYPES_H_

#if defined(_MSC_VER)
#define MINIRTC_API __declspec(dllexport)
#elif defined(__GNUC__)
#define MINIRTC_API __attribute__((visibility("default")))
#else
#define MINIRTC_API
#endif

/// Opaque owned handle. Create with MiniRtcCreatePeer; release only with MiniRtcDestroyPeer.
typedef struct MiniRtcPeer MiniRtcPeerPtr;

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

#endif
