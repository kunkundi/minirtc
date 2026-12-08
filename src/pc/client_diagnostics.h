/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-08
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _CLIENT_DIAGNOSTICS_H_
#define _CLIENT_DIAGNOSTICS_H_

#include <filesystem>
#include <nlohmann/json.hpp>
#include <string>

namespace minirtc {

struct ClientDiagnostics {
  std::filesystem::path directory;
  std::string id, server;
  static ClientDiagnostics Open(const char *directory, const char *host,
                                int port);
  void Failure(const char *stage, const nlohmann::json &message) const noexcept;
};

} // namespace minirtc

#endif
