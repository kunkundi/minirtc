/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-10
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _BULK_DATA_CHANNEL_H_
#define _BULK_DATA_CHANNEL_H_

#include <string_view>

namespace minirtc {

inline bool IsBulkDataChannel(std::string_view name) {
  return name == "file" || name == "file_feedback" || name == "clipboard_files";
}

inline constexpr unsigned kBulkWindowSegments = 4096;
inline constexpr unsigned kInitialBulkBytesPerSecond = 2 * 1024 * 1024;

}  // namespace minirtc

#endif
