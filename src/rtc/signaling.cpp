#include "signaling.h"

#include <cstring>
#include <functional>
#include <string>
#include <utility>

#include "minirtc_inner.h"

namespace {
constexpr size_t kMaxSignalBytes = 1024 * 1024;
}

int MiniRtcSetIceFailureCallback(MiniRtcPeerPtr* peer, MiniRtcOnIceFailure callback) {
  if (!peer || !peer->peer_connection) return -1;
  peer->peer_connection->SetIceFailureCallback(callback);
  return 0;
}

int MiniRtcInitRegistration(MiniRtcPeerPtr* peer, MiniRtcOnSessionSignal route) {
  if (!peer || !peer->peer_connection || !route) return -1;
  try {
    return peer->peer_connection->Init(peer->pc_params, {}, route);
  } catch (...) {
    return -1;
  }
}

int MiniRtcReportSessionEvent(MiniRtcPeerPtr* peer, uint64_t id, MiniRtcSessionEvent event) {
  if (!peer || !peer->peer_connection) return -1;
  try {
    return peer->peer_connection->ReportSessionEvent(id, event);
  } catch (...) {
    return -1;
  }
}

int MiniRtcInitWithSignaling(MiniRtcPeerPtr* peer, const MiniRtcSignalingTransport* transport) {
  if (!peer || !peer->peer_connection || !transport || transport->struct_size < sizeof(*transport) ||
      !transport->send || !transport->local_id || !*transport->local_id ||
      std::strlen(transport->local_id) > 128 || std::strchr(transport->local_id, '@'))
    return -1;
  try {
    auto params = peer->pc_params;
    params.user_id = transport->local_id;
    return peer->peer_connection->Init(std::move(params),
        [send = transport->send, context = transport->context](const std::string& wire) {
          return send(wire.data(), wire.size(), context);
        });
  } catch (...) {
    return -1;
  }
}

int MiniRtcStartIncomingSession(MiniRtcPeerPtr* peer, const char* remote_id, const char* ice,
                                size_t ice_size, MiniRtcOnSessionEvent observe, void* context) {
  if (!peer || !peer->peer_connection || !remote_id || !*remote_id || std::strlen(remote_id) > 128 ||
      !ice || !ice_size || ice_size > kMaxSignalBytes) return -1;
  try {
    std::function<void(MiniRtcSessionEvent)> notify;
    if (observe) notify = [observe, context](MiniRtcSessionEvent event) { observe(event, context); };
    return peer->peer_connection->StartIncomingSession(remote_id, std::string(ice, ice_size), std::move(notify));
  } catch (...) {
    return -1;
  }
}

int MiniRtcReceiveSignalingMessage(MiniRtcPeerPtr* peer, const char* message, size_t size) {
  if (!peer || !peer->peer_connection || !message || !size || size > kMaxSignalBytes) return -1;
  try {
    return peer->peer_connection->ReceiveSignaling(std::string(message, size));
  } catch (...) {
    return -1;
  }
}

int MiniRtcSetSignalingStatus(MiniRtcPeerPtr* peer, MiniRtcSignalStatus status) {
  if (!peer || !peer->peer_connection) return -1;
  try {
    return peer->peer_connection->UpdateExternalSignalStatus(status);
  } catch (...) {
    return -1;
  }
}
