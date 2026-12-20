#include "av1_temporal_unit.h"

#include <algorithm>
#include <utility>

#include "dav1d/dav1d.h"

namespace minirtc {
namespace {

bool ReadSequence(const uint8_t* data, size_t size, Av1Sequence& sequence) {
  Dav1dSequenceHeader header{};
  if (dav1d_parse_sequence_header(&header, data, size) != 0 ||
      header.profile != 0 || header.hbd != 0 ||
      header.layout != DAV1D_PIXEL_LAYOUT_I420)
    return false;
  const auto& op = header.operating_points[0];
  // dav1d 1.4.3 exposes the raw major-level bits for a reduced still header.
  const int major_offset = header.reduced_still_picture_header ? 0 : 2;
  sequence.level_index = (op.major_level - major_offset) * 4 + op.minor_level;
  sequence.width = header.max_width;
  sequence.height = header.max_height;
  sequence.reduced_header = header.reduced_still_picture_header;
  if (!sequence.reduced_header && !header.decoder_model_info_present &&
      !header.frame_id_numbers_present) {
    sequence.order_hint_bits = header.order_hint ? header.order_hint_n_bits : 0;
    sequence.screen_content_tools = header.screen_content_tools;
    sequence.adaptive_integer_mv = header.force_integer_mv == DAV1D_ADAPTIVE;
  }
  sequence.obu.assign(data, data + size);
  sequence.high_tier = op.tier;
  sequence.chroma_position = header.chr;
  return true;
}

// AV1 5.9.2. A temporal ID on its own does not guarantee that this
// picture can be skipped independently. Only accept a displayed inter
// frame that updates none of the eight reference slots.
bool IsNonReferenceInter(const Av1Sequence& sequence, const uint8_t* data,
                         size_t size) {
  if (sequence.order_hint_bits < 0 || sequence.order_hint_bits > 8 ||
      size < 4 || (data[0] & 0xf0) != 0x30) return false;
  const bool error_resilient = (data[0] & 0x08) != 0;
  int offset = 6;  // through disable_cdf_update
  bool screen_tools = sequence.screen_content_tools != 0;
  if (sequence.screen_content_tools == DAV1D_ADAPTIVE) {
    screen_tools = (data[0] & 0x02) != 0;
    ++offset;
  }
  if (screen_tools && sequence.adaptive_integer_mv) ++offset;
  offset += 1 + sequence.order_hint_bits;  // frame_size_override_flag, order_hint
  if (!error_resilient) offset += 3;       // primary_ref_frame
  // The last bit of refresh_frame_flags is at most bit 27.
  const uint32_t prefix = (uint32_t(data[0]) << 24) | (uint32_t(data[1]) << 16) |
                          (uint32_t(data[2]) << 8) | data[3];
  return ((prefix >> (24 - offset)) & 0xff) == 0;
}
}  // namespace

std::vector<uint8_t> Av1Sequence::ConfigurationRecord() const {
  // ISO/IEC 14496-12 av1C, Main profile with 8-bit 4:2:0 chroma.
  std::vector<uint8_t> record{0x81, static_cast<uint8_t>(level_index),
      static_cast<uint8_t>((high_tier << 7) | 0x0c | chroma_position), 0};
  record.insert(record.end(), obu.begin(), obu.end());
  return record;
}

bool ReadAv1TemporalUnit(const uint8_t* data, size_t size, Av1Sequence& sequence,
                         Av1TemporalUnit& unit) {
  unit = {};
  if (!data || !size) return false;
  Av1Sequence replacement;
  bool single_picture = true;
  bool has_tiles = false;
  for (size_t offset = 0; offset < size;) {
    const size_t start = offset;
    const uint8_t header = data[offset++];
    if ((header & 0x83) != 0x02) return false;
    if (header & 0x04) {
      if (offset == size || (data[offset++] & 7)) return false;
      if (data[offset - 1] & 0x18) single_picture = false;  // spatial layer
    }
    uint64_t length = 0;
    for (int i = 0;; ++i) {
      if (i == 8 || offset == size) return false;
      const auto byte = data[offset++];
      length |= uint64_t(byte & 127) << (7 * i);
      if (!(byte & 128)) break;
    }
    if (length > size - offset) return false;
    const size_t end = offset + static_cast<size_t>(length);
    const unsigned type = (header >> 3) & 15;
    if (type == 1) {
      if (unit.has_sequence || unit.has_picture) return false;
      unit.has_sequence = true;
      if (!std::equal(data + start, data + end,
                      sequence.obu.begin(), sequence.obu.end())) {
        if (!ReadSequence(data + start, end - start, replacement)) return false;
        unit.sequence_changed = true;
      }
    } else if ((type == 3 || type == 6) && !unit.has_picture) {
      if (!length) return false;
      const auto& active = unit.sequence_changed ? replacement : sequence;
      // show_existing_frame=0, frame_type=KEY_FRAME, show_frame=1.
      unit.key_frame = active.reduced_header || (data[offset] & 0xf0) == 0x10;
      unit.has_picture = true;
      unit.disposable = IsNonReferenceInter(active, data + offset, length);
      has_tiles = type == 6;
    } else if (type == 4 && unit.has_picture && length) {
      has_tiles = true;
    } else if (type != 2 && type != 15) {
      // Preserve additional pictures, metadata and unrecognized OBUs.
      single_picture = false;
    }
    offset = end;
  }
  if (unit.sequence_changed) sequence = std::move(replacement);
  unit.disposable &= single_picture && has_tiles && !unit.has_sequence;
  return true;
}
}  // namespace minirtc
