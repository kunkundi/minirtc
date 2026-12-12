/*
 * @Author: DI JUNKUN
 * @Date: 2026-10-10
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _JOIN_FAILURE_H_
#define _JOIN_FAILURE_H_

#include <limits>
#include <nlohmann/json.hpp>
#include <string_view>

#include "minirtc_types.h"

namespace minirtc {

struct JoinFailure {
  MiniRtcJoinFailureKind kind = MiniRtcJoinFailureKindUnknown;
  MiniRtcConnectionStatus status = MiniRtcConnectionFailed;
  int retry_after = 0;
};

inline MiniRtcJoinFailureKind ClassifyJoinFailure(std::string_view reason,
                                           std::string_view code = {}) {
  if (!code.empty()) {
    if (code == "PASSWORD_REQUIRED") return MiniRtcJoinFailureKindPasswordRequired;
    if (code == "AUTHENTICATION_FAILED")
      return MiniRtcJoinFailureKindAuthenticationFailed;
    if (code == "REMOTE_UNAVAILABLE" || code == "REMOTE_UNRESPONSIVE") return MiniRtcJoinFailureKindRemoteUnavailable;
    if (code == "AUTHENTICATION_THROTTLED") return MiniRtcJoinFailureKindThrottled;
    if (code == "CREDENTIAL_SERVICE_BUSY" || code == "CREDENTIAL_RATE_LIMITED")
      return MiniRtcJoinFailureKindBusy;
    if (code == "NOT_AUTHENTICATED") return MiniRtcJoinFailureKindNotAuthenticated;
    // A legacy reason must not override a new error code we don't understand.
    return MiniRtcJoinFailureKindUnknown;
  }
  if (reason == "Incorrect password" || reason == "Authentication failed")
    return MiniRtcJoinFailureKindAuthenticationFailed;
  if (reason == "No such transmission id")
    return MiniRtcJoinFailureKindNoSuchTransmission;
  if (reason == "Remote unavailable") return MiniRtcJoinFailureKindRemoteUnavailable;
  if (reason == "Too many authentication attempts")
    return MiniRtcJoinFailureKindThrottled;
  if (reason == "Credential service busy" ||
      reason == "Too many credential requests")
    return MiniRtcJoinFailureKindBusy;
  if (reason == "Not authenticated") return MiniRtcJoinFailureKindNotAuthenticated;
  return MiniRtcJoinFailureKindUnknown;
}

inline MiniRtcConnectionStatus JoinFailureStatus(std::string_view reason,
                                          std::string_view code = {}) {
  switch (ClassifyJoinFailure(reason, code)) {
    case MiniRtcJoinFailureKindPasswordRequired:
    case MiniRtcJoinFailureKindAuthenticationFailed:
      return MiniRtcConnectionIncorrectPassword;
    case MiniRtcJoinFailureKindNoSuchTransmission:
      return MiniRtcConnectionNoSuchTransmissionId;
    case MiniRtcJoinFailureKindRemoteUnavailable:
      return MiniRtcConnectionRemoteUnavailable;
    default:
      return MiniRtcConnectionFailed;
  }
}

inline JoinFailure ParseJoinFailure(const nlohmann::json& message) {
  auto field = [&](const char* key) -> std::string_view {
    const auto it = message.find(key);
    return it != message.end() && it->is_string()
               ? std::string_view(it->get_ref<const std::string&>())
               : std::string_view{};
  };
  JoinFailure failure;
  failure.kind = ClassifyJoinFailure(field("reason"), field("error_code"));
  failure.status = JoinFailureStatus(field("reason"), field("error_code"));
  const auto retry = message.find("retry_after");
  if ((failure.kind == MiniRtcJoinFailureKindThrottled ||
       failure.kind == MiniRtcJoinFailureKindBusy) &&
      retry != message.end() && retry->is_number_integer() && *retry > 0 &&
      *retry <= std::numeric_limits<int>::max()) {
    failure.retry_after = retry->get<int>();
  }
  return failure;
}

}  // namespace minirtc

#endif
