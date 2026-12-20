/*
 * @Author: DI JUNKUN
 * @Date: 2026-11-30
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _AV1_TEMPORAL_UNIT_H_
#define _AV1_TEMPORAL_UNIT_H_

#include <cstddef>
#include <cstdint>
#include <vector>

namespace minirtc {

// The negotiated format is AV1 Main, 8-bit 4:2:0, in low-overhead OBU format.
struct Av1Sequence {
  std::vector<uint8_t> obu;
  std::vector<uint8_t> ConfigurationRecord() const;
  int level_index = 0;
  bool high_tier = false;
  uint8_t chroma_position = 0;
  int width = 0;
  int height = 0;
  bool reduced_header = false;
  // A negative bit count disables non-reference detection for sequences
  // with timing models or frame IDs that the low-delay encoder does not use.
  int order_hint_bits = -1;
  int screen_content_tools = 0;
  bool adaptive_integer_mv = false;
};

struct Av1TemporalUnit {
  bool has_sequence = false;
  bool sequence_changed = false;
  bool has_picture = false;
  bool key_frame = false;
  bool disposable = false;
};

// Retain the sequence for subsequent frames. Only commit it after validating
// the complete input, including any trailing OBU sizes.
bool ReadAv1TemporalUnit(const uint8_t* data, size_t size, Av1Sequence& sequence,
                         Av1TemporalUnit& unit);

}  // namespace minirtc

#endif
