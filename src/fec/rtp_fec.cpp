#include "rtp_fec.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <cmath>
#include <sstream>

namespace minirtc {
namespace {
constexpr size_t kMaxRepairCost = kFecMaxWirePacket + kFecWireOverhead;
// Preparing two full RS lanes may take more than one pacer burst.
constexpr size_t kBlockCreditLimit = 2 * kFecMaxRepairs * kMaxRepairCost;

constexpr size_t InterleaveLanes(size_t cost) {
  if (!cost) return kFecMaxStride;
  if (cost > kMaxRepairCost) return 1;
  // Aim for two repairs per lane in the first burst. Full-sized packets
  // keep two lanes and can send the remaining parity as credit refills.
  return std::clamp<size_t>(FecRateBudget::kDefaultBurstBytes / 2 / cost,
                            2, kFecMaxStride);
}

struct RepairLayout {
  size_t cost;
  size_t lanes;
  size_t source_cost;
  size_t source_limit;
};

RepairLayout GetRepairLayout(size_t header, size_t max_source, bool interleave) {
  const size_t cost = header + kFecHeaderSize + max_source + 2 + kFecWireOverhead;
  const size_t lanes = interleave ? InterleaveLanes(cost) : 1;
  // Preserve the existing v1 and small-packet credit policy. For the new
  // two/three-lane blocks, source_ratio pays for padded source bytes.
  // The independent rate budget always pays the complete wire cost.
  if (lanes > 1 && lanes < kFecMaxStride)
    return {cost, lanes, max_source, kBlockCreditLimit};
  return {cost, lanes, cost, FecRateBudget::kDefaultBurstBytes};
}

uint16_t Read16(const uint8_t* p) { return (uint16_t(p[0]) << 8) | p[1]; }
uint32_t Read32(const uint8_t* p) {
  return (uint32_t(Read16(p)) << 16) | Read16(p + 2);
}
void Write16(uint8_t* p, size_t value) {
  p[0] = uint8_t(value >> 8);
  p[1] = uint8_t(value);
}
void Write32(uint8_t* p, uint32_t value) {
  Write16(p, value >> 16);
  Write16(p + 2, value);
}
// Validate every optional RTP length before indexing a network buffer.
size_t HeaderSize(const uint8_t* p, size_t size) {
  if (!p || size < 12 || (p[0] >> 6) != 2 || (p[0] & 0x20)) return 0;
  size_t header = 12 + 4 * (p[0] & 15);
  if (header > size) return 0;
  if (p[0] & 0x10) {
    if (size - header < 4) return 0;
    header += 4 + 4 * size_t(Read16(p + header + 2));
  }
  return header < size ? header : 0;
}
}  // namespace

VideoFecCapabilities NegotiateVideoFec(const std::string& section, bool rtx) {
  if (!rtx) return {};
  std::istringstream lines(section);
  std::string line;
  bool attribute = false, payload = false;
  VideoFecCapabilities caps;
  // Duplicates or unknown versions disable just the affected extension.
  bool seen_span = false, seen_interleave = false, seen_feedback = false;
  while (std::getline(lines, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line == kFecSdpAttribute) attribute = true;
    if (line.rfind("a=x-minirtc-fec-span:", 0) == 0) {
      caps.span = !seen_span && line == kFecSpanSdpAttribute;
      seen_span = true;
    } else if (line.rfind("a=x-minirtc-fec-interleave:", 0) == 0) {
      caps.interleave = !seen_interleave && line == kFecInterleaveSdpAttribute;
      seen_interleave = true;
    } else if (line.rfind("a=x-minirtc-fec-feedback:", 0) == 0) {
      caps.feedback = !seen_feedback && line == kFecFeedbackSdpAttribute;
      seen_feedback = true;
    } else if (line.rfind("m=video ", 0) == 0) {
      std::istringstream media(line);
      std::string field;
      for (int i = 0; i < 3; ++i) media >> field;
      while (media >> field)
        if (field == "122") payload = true;
    }
  }
  if (!attribute || !payload) return {};
  caps.enabled = true;
  return caps;
}

bool SupportsRsFec(const std::string& section) {
  return NegotiateVideoFec(section, true).enabled;
}

bool SupportsRsFecSpan(const std::string& section) {
  return NegotiateVideoFec(section, true).span;
}

bool SupportsRsFecInterleave(const std::string& section) {
  return NegotiateVideoFec(section, true).interleave;
}

bool SupportsOpusFec(const std::string& section) {
  std::istringstream lines(section);
  std::string line;
  while (std::getline(lines, line)) {
    if (line.rfind("a=fmtp:111 ", 0) != 0) continue;
    std::istringstream parameters(line.substr(11));
    std::string parameter;
    while (std::getline(parameters, parameter, ';')) {
      const auto begin = parameter.find_first_not_of(" \t\r");
      const auto end = parameter.find_last_not_of(" \t\r");
      if (begin != std::string::npos &&
          parameter.substr(begin, end - begin + 1) == "useinbandfec=1")
        return true;
    }
  }
  return false;
}

void RtpFecSender::Reset() {
  ResetForKeyframe();
  source_scratch_.clear();
  repair_scratch_.clear();
  rate_budget_ = FecRateBudget();
  if (config_.interleave) rate_budget_.SetMaxBurstBytes(kBlockCreditLimit);
}

void RtpFecSender::ResetForKeyframe() {
  // Retire the previous prediction chain, but keep the bounded wire credit
  // accumulated between refreshes. Clearing it here can leave a short IDR
  // entirely unprotected when delta FEC is disabled.
  pending_.clear();
  credit_bytes_ = 0;
  last_packet_ms_ = -1;
}

void RtpFecSender::SetProtection(const FecProtectionConfig& config, int64_t now_ms) {
  if (config.version < config_.version) return;
  auto next = config;
  next.source_ratio = std::isfinite(next.source_ratio) ?
      std::clamp(next.source_ratio, 0.0, 0.25) : 0;
  next.recovery_window_ms = std::clamp<int64_t>(next.recovery_window_ms, 20, 150);
  next.span_window_ms = std::min({next.span_window_ms, kFecMaxSpanMs,
                                  next.recovery_window_ms / 2});
  if (next.span_window_ms < kFecFrameBlockWindowMs) next.span_window_ms = 0;
  if (config_.source_ratio > 0 && next.source_ratio < config_.source_ratio)
    credit_bytes_ *= next.source_ratio / config_.source_ratio;
  if (!next.source_ratio || next.fec_bitrate_bps == 0 ||
      (next.keyframe_only && !keyframe_) ||
      (!next.interleave && pending_.size() > kFecMaxSources) ||
      (spans_frames_ && !next.span_window_ms && !pending_.empty())) {
    pending_.clear();
    credit_bytes_ = 0;
  }
  if (!next.span_window_ms) block_config_.span_window_ms = 0;
  // A short pending block can finish as v1 after negotiation is withdrawn.
  // It must not keep growing under the previous block snapshot.
  if (!next.interleave) {
    block_config_.interleave = false;
    credit_bytes_ =
        std::min<double>(credit_bytes_, FecRateBudget::kDefaultBurstBytes);
  }
  if (next.fec_bitrate_bps < 0) {
    rate_budget_ = FecRateBudget();
  } else {
    rate_budget_.SetMaxBurstBytes(
        next.interleave ? kBlockCreditLimit : FecRateBudget::kDefaultBurstBytes);
    rate_budget_.SetRate(next.fec_bitrate_bps, now_ms);
  }
  config_ = next;
}

FecSymbols RtpFecSender::FlushExpired(uint32_t repair_ssrc, int64_t now_ms) {
  repair_deadline_ms_ = -1;
  if (pending_.empty() || now_ms - first_ms_ < BlockWindowMs()) return {};
  return Flush(repair_ssrc, now_ms);
}

FecSymbols RtpFecSender::AddPacket(const uint8_t* p, size_t size,
                                   uint32_t repair_ssrc, int64_t now_ms,
                                   bool keyframe, size_t frame_packet_count) {
  FecSymbols result;
  repair_deadline_ms_ = -1;
  const size_t header = HeaderSize(p, size);
  if (!header || size > kFecMaxMediaPacket || !repair_ssrc ||
      repair_ssrc == Read32(p + 8)) {
    pending_.clear();
    ++stats_.rejected_packets;
    return result;
  }
  ++stats_.source_packets;
  if (!config_.source_ratio || config_.fec_bitrate_bps == 0) return result;
  if (config_.keyframe_only && !keyframe) {
    ++stats_.delta_packets_skipped;
    // No delta source credit or RS work. A keyframe with a missing marker
    // can still have one final block to flush at this boundary.
    return pending_.empty() ? FecSymbols{} : Flush(repair_ssrc, now_ms);
  }
  if (last_packet_ms_ < 0 && config_.fec_bitrate_bps >= 0)
    rate_budget_.SetRate(config_.fec_bitrate_bps, now_ms);
  if (last_packet_ms_ >= 0 &&
      (now_ms < last_packet_ms_ || now_ms - last_packet_ms_ > 1000)) {
    credit_bytes_ = 0;
    pending_.clear();
  }
  last_packet_ms_ = now_ms;
  // Decide before adding the first fragment. A pending span of small frames
  // must not take the first packets of a large frame out of its RS lanes.
  const bool small_delta = !keyframe && frame_packet_count < kFecMaxSources / 2;
  const auto layout_for = [this, header](size_t max_source) {
    return GetRepairLayout(header, max_source,
                           block_config_.interleave && !spans_frames_);
  };
  if (!pending_.empty()) {
    // Small frames protected one at a time rarely earn a repair from the
    // ratio credit. A negotiated span keeps collecting consecutive frames.
    const auto& last = pending_.back();
    const bool new_frame = Read32(last.data() + 4) != Read32(p + 4);
    bool split = false;
    if (pending_.size() >= kFecMaxSources) {
      // A larger source changes the cost of every repair. Grow only if even
      // an immediate flush can protect each required lane within both budgets.
      const auto layout = layout_for(std::max(max_source_size_, size));
      const size_t required = pending_.size() / kFecMaxSources + 1;
      auto budget = rate_budget_;
      split = required > layout.lanes ||
              required * layout.source_cost > credit_bytes_ ||
              !budget.Consume(required * layout.cost, now_ms,
                              /*preparing_repair=*/true);
    }
    if (split || Read32(last.data() + 8) != Read32(p + 8) || keyframe != keyframe_ ||
        (new_frame != bool(last[1] & 0x80)) ||
        (new_frame && (!small_delta || !block_config_.span_window_ms)) ||
        uint16_t(Read16(last.data() + 2) + 1) != Read16(p + 2) ||
        now_ms < first_ms_ || now_ms - first_ms_ >= BlockWindowMs()) {
      result = Flush(repair_ssrc, now_ms);
    } else if (new_frame) {
      spans_frames_ = true;
    }
  }
  // Let a refresh earn the extra parity allowed by its block ratio.
  // Both the stream and aggregate wire budgets still limit transmission.
  const double ratio = keyframe && config_.keyframe_priority
                           ? std::min(0.25, config_.source_ratio + 0.05)
                           : config_.source_ratio;
  if (pending_.empty()) {
    first_ms_ = now_ms;
    max_source_size_ = 0;
    block_config_ = config_;
    if (!small_delta) block_config_.span_window_ms = 0;
    keyframe_ = keyframe;
    frame_packet_count_ = frame_packet_count;
    spans_frames_ = false;
  }
  max_source_size_ = std::max(max_source_size_, size);
  const auto layout = layout_for(max_source_size_);
  credit_bytes_ = std::min<double>(credit_bytes_ + size * ratio,
                                   layout.source_limit);
  pending_.emplace_back(p, p + size);
  // Avoid delaying an IDR or a substantial block to collect another frame.
  const bool can_span = block_config_.span_window_ms && !keyframe_ &&
                        pending_.size() < kFecMaxSources / 2;
  // A single frame may grow to kFecMaxStride lanes when interleave is
  // negotiated. Spanning multi-frame blocks keep the 16-packet bound.
  const size_t max_block = layout.lanes * kFecMaxSources;
  if (pending_.size() >= max_block || ((p[1] & 0x80) && !can_span)) {
    auto tail = Flush(repair_ssrc, now_ms);
    for (auto& repair : tail) result.push_back(std::move(repair));
  }
  return result;
}

FecSymbols RtpFecSender::Flush(uint32_t repair_ssrc, int64_t now_ms) {
  FecSymbols packets;
  if (pending_.empty()) return packets;
  FecSymbols pending;
  pending.swap(pending_);
  const int64_t deadline = first_ms_ +
      std::min(config_.recovery_window_ms, block_config_.recovery_window_ms);
  if (now_ms >= deadline) {
    ++stats_.expired_blocks;
    return packets;
  }
  const size_t size = max_source_size_ + 2;
  const auto& last = pending.back();
  const size_t header = HeaderSize(last.data(), last.size());
  // A single RS code covers every loss pattern up to its repair count.
  // Splitting a block that already fits one code only weakens it.
  const auto layout = GetRepairLayout(
      header, max_source_size_,
      pending.size() > kFecMaxSources && block_config_.interleave && !spans_frames_);
  const size_t wire_size = layout.cost - kFecWireOverhead;
  if (wire_size > kFecMaxWirePacket) {
    ++stats_.budget_skips;
    return packets;
  }
  const double ratio = std::min(config_.source_ratio, block_config_.source_ratio);
  const double block_ratio = keyframe_ && block_config_.keyframe_priority && ratio > 0
                                 ? std::min(0.25, ratio + 0.05) : ratio;
  size_t repair_count =
      std::min({layout.lanes * kFecMaxRepairs,
                size_t(std::ceil(pending.size() * block_ratio)),
                size_t(credit_bytes_ / layout.source_cost)});
  // A short refresh starts with zero source credit. Even four equal
  // packets at 25% cannot pay for a repair including its headers. Round
  // up only for a whole keyframe, never for each fragment of a long IDR.
  // The standalone ratio-only mode has no independent wire budget.
  if (!repair_count && keyframe_ && (last[1] & 0x80) && ratio > 0 &&
      config_.fec_bitrate_bps > 0 && pending.size() <= kFecMaxSources &&
      (!frame_packet_count_ || frame_packet_count_ == pending.size()))
    repair_count = 1;
  // Even a full send bucket can only refill until the last tick before
  // expiry. The pacer rechecks both live budgets at actual send time.
  if (config_.fec_bitrate_bps >= 0) {
    const int64_t rate = std::min<int64_t>(config_.fec_bitrate_bps, 1'000'000'000);
    const size_t refill = size_t((deadline - now_ms - 1) * rate / 8000);
    repair_count = std::min(
        repair_count, (FecRateBudget::kDefaultBurstBytes + refill) / layout.cost);
  }
  size_t affordable = 0;
  while (affordable < repair_count &&
         rate_budget_.Consume(layout.cost, now_ms, /*preparing_repair=*/true))
    ++affordable;
  repair_count = affordable;
  if (!repair_count) {
    ++stats_.budget_skips;
    return packets;
  }
  const size_t stride = std::min(layout.lanes, repair_count);
  // A mid-block rate cut can still withdraw credit. Protect a contiguous
  // prefix in that case, without ever emitting a lane with more than 16 sources.
  const size_t protected_count = std::min(pending.size(), stride * kFecMaxSources);
  if (protected_count != pending.size()) ++stats_.budget_skips;
  packets.resize(repair_count);
  auto& sources = source_scratch_;
  auto& repairs = repair_scratch_;
  for (size_t lane = 0; lane < stride; ++lane) {
    const size_t lane_sources = (protected_count - lane + stride - 1) / stride;
    const size_t lane_repairs =
        repair_count / stride + (lane < repair_count % stride ? 1 : 0);
    sources.resize(lane_sources);
    for (size_t i = 0; i < lane_sources; ++i) {
      const auto& source = pending[lane + i * stride];
      sources[i].assign(size, 0);
      Write16(sources[i].data(), source.size());
      std::copy(source.begin(), source.end(), sources[i].begin() + 2);
    }
    repairs.clear();
    if (!FecEncoder().EncodeSymbols(sources, lane_repairs, &repairs)) {
      ++stats_.codec_errors;
      continue;
    }
    for (size_t i = 0; i < repairs.size(); ++i) {
      // A paced first burst should cover all lanes before adding depth.
      auto& packet = packets[i * stride + lane];
      packet.resize(wire_size);
      std::copy_n(last.data(), header, packet.data());
      packet[1] = kRsFecPayloadType;
      Write16(packet.data() + 2, 0);  // Pacer owns the RTX sequence space.
      Write32(packet.data() + 8, repair_ssrc);
      auto* h = packet.data() + header;
      h[0] = 'M';
      h[1] = 'F';
      h[2] = stride > 1 ? 2 : 1;
      h[3] = uint8_t(lane_sources);
      h[4] = uint8_t(repairs.size());
      h[5] = uint8_t(lane_sources + i);
      Write16(h + 6, size);
      Write32(h + 8, Read32(pending[lane].data() + 8));
      Write16(h + 12, Read16(pending[lane].data() + 2));
      h[14] = stride > 1 ? kFecInterleaveFlag : (spans_frames_ ? kFecSpanFlag : 0);
      h[15] = stride > 1 ? uint8_t(stride) : 0;
      std::copy(repairs[i].begin(), repairs[i].end(),
                packet.begin() + header + kFecHeaderSize);
    }
  }
  packets.erase(std::remove_if(packets.begin(), packets.end(),
                               [](const auto& p) { return p.empty(); }),
                packets.end());
  credit_bytes_ = std::max(0.0, credit_bytes_ - packets.size() * layout.source_cost);
  if (packets.empty()) return packets;
  repair_deadline_ms_ = repair_deadline_ms_ < 0 ? deadline :
                        std::min(repair_deadline_ms_, deadline);
  stats_.repair_packets += packets.size();
  return packets;
}

struct RtpFecReceiver::Block {
  uint32_t timestamp = 0;
  uint16_t base = 0;
  size_t k = 0, r = 0, size = 0;
  int64_t arrival = 0;
  bool done = false;
  bool span = false;  // Sources may belong to several frames.
  size_t stride = 1;  // >1 for interleaved lanes (version 2 headers).
  FecSymbols repairs;
  std::vector<bool> present;
};

RtpFecReceiver::RtpFecReceiver(uint32_t media_ssrc, uint32_t repair_ssrc,
                               uint8_t media_pt, bool allow_span,
                               bool allow_interleave)
    : media_ssrc_(media_ssrc), repair_ssrc_(repair_ssrc), media_pt_(media_pt),
      allow_span_(allow_span), allow_interleave_(allow_interleave) {}
RtpFecReceiver::~RtpFecReceiver() = default;

void RtpFecReceiver::Expire(int64_t now_ms, int64_t window_ms) {
  for (auto i = sources_.begin(); i != sources_.end();) {
    if (now_ms < i->second.arrival ||
        now_ms - i->second.arrival > window_ms)
      i = sources_.erase(i);
    else
      ++i;
  }
  for (auto i = blocks_.begin(); i != blocks_.end();) {
    if (now_ms < i->second->arrival ||
        now_ms - i->second->arrival > window_ms) {
      if (!i->second->done) ++stats_.expired_blocks;
      i = blocks_.erase(i);
    } else
      ++i;
  }
}

void RtpFecReceiver::Cache(const std::vector<uint8_t>& packet, int64_t now_ms) {
  const uint16_t seq = Read16(packet.data() + 2);
  // A duplicate must not refresh the retention deadline.
  if (sources_.count(seq)) return;
  if (sources_.size() >= 512) {
    const auto oldest = std::min_element(
        sources_.begin(), sources_.end(), [](const auto& a, const auto& b) {
          return a.second.arrival < b.second.arrival;
        });
    sources_.erase(oldest);
  }
  sources_.emplace(seq, Source{packet, now_ms});
}

FecSymbols RtpFecReceiver::AddPacket(const uint8_t* p, size_t size,
                                     int64_t now_ms, int64_t window_ms) {
  Expire(now_ms, window_ms);
  FecSymbols recovered;
  const size_t header = HeaderSize(p, size);
  if (!header || size > kFecMaxWirePacket) {
    ++stats_.rejected_packets;
    return recovered;
  }
  if ((p[1] & 127) == media_pt_ && Read32(p + 8) == media_ssrc_ &&
      size <= kFecMaxMediaPacket) {
    ++stats_.source_packets;
    Cache(std::vector<uint8_t>(p, p + size), now_ms);
    for (auto& entry : blocks_) TryDecode(*entry.second, &recovered);
  } else if ((p[1] & 127) == kRsFecPayloadType &&
             Read32(p + 8) == repair_ssrc_ && size - header >= kFecHeaderSize) {
    const uint8_t* h = p + header;
    const size_t k = h[3], r = h[4], id = h[5], symbol_size = Read16(h + 6);
    const uint8_t version = h[2], flag = h[14], stride = h[15];
    bool span = false, interleave = false;
    if (version == 1) {
      if (flag == kFecSpanFlag) {
        span = true;
        if (!allow_span_ || k == 1) {
          ++stats_.rejected_packets;
          return recovered;
        }
      } else if (flag != 0) {
        ++stats_.rejected_packets;
        return recovered;
      }
      if (stride) {
        ++stats_.rejected_packets;
        return recovered;
      }
    } else if (version == 2) {
      if (flag != kFecInterleaveFlag || !allow_interleave_ || stride < 2 ||
          stride > kFecMaxStride) {
        ++stats_.rejected_packets;
        return recovered;
      }
      interleave = true;
    } else {
      ++stats_.rejected_packets;
      return recovered;
    }
    if (h[0] != 'M' || h[1] != 'F' || !k ||
        k > kFecMaxSources || !r || r > kFecMaxRepairs || id < k ||
        id >= k + r || symbol_size < 14 ||
        symbol_size > kFecMaxMediaPacket + 2 ||
        size - header - kFecHeaderSize != symbol_size ||
        Read32(h + 8) != media_ssrc_) {
      ++stats_.rejected_packets;
      return recovered;
    }
    const Key key{Read32(p + 4), Read16(h + 12)};
    auto it = blocks_.find(key);
    if (it == blocks_.end()) {
      if (blocks_.size() >= 64) {
        auto oldest = std::min_element(
            blocks_.begin(), blocks_.end(), [](const auto& a, const auto& b) {
              return a.second->arrival < b.second->arrival;
            });
        if (!oldest->second->done) ++stats_.expired_blocks;
        blocks_.erase(oldest);
      }
      auto block = std::make_unique<Block>();
      block->timestamp = key.first;
      block->base = key.second;
      block->k = k;
      block->r = r;
      block->size = symbol_size;
      block->span = span;
      block->stride = interleave ? stride : 1;
      block->arrival = now_ms;
      block->repairs.resize(r);
      block->present.assign(r, false);
      it = blocks_.emplace(key, std::move(block)).first;
    }
    auto& b = *it->second;
    if (b.k != k || b.r != r || b.size != symbol_size || b.span != span ||
        b.stride != (interleave ? stride : 1)) {
      ++stats_.rejected_packets;
      return recovered;
    }
    if (b.done || b.present[id - k]) return recovered;
    b.repairs[id - k].assign(h + kFecHeaderSize, p + size);
    b.present[id - k] = true;
    ++stats_.repair_packets;
    TryDecode(b, &recovered);
  } else {
    ++stats_.rejected_packets;
  }
  for (const auto& packet : recovered) Cache(packet, now_ms);
  return recovered;
}

void RtpFecReceiver::TryDecode(Block& b, FecSymbols* recovered) {
  if (b.done) return;
  size_t have = 0;
  std::array<const std::vector<uint8_t>*, kFecMaxSources> present{};
  for (size_t i = 0; i < b.k; ++i) {
    const auto it = sources_.find(uint16_t(b.base + i * b.stride));
    if (it == sources_.end() ||
        ((!b.span || i + 1 == b.k) &&
         Read32(it->second.bytes.data() + 4) != b.timestamp))
      continue;
    const auto& bytes = it->second.bytes;
    if (bytes.size() + 2 > b.size) {
      b.done = true;
      ++stats_.rejected_packets;
      return;
    }
    present[i] = &bytes;
    ++have;
  }
  if (have == b.k) {
    b.done = true;
    b.repairs.clear();
    return;
  }
  const size_t repairs = std::count(b.present.begin(), b.present.end(), true);
  if (have + repairs < b.k) return;
  // Decode only once, and only when enough distinct symbols exist.
  b.done = true;
  auto& decoder = decoder_;
  if (!decoder.Reset(b.k, b.r, b.size)) {
    ++stats_.codec_errors;
    return;
  }
  std::vector<uint8_t> symbol(b.size);
  for (size_t i = 0; i < b.k; ++i) {
    if (!present[i]) continue;
    std::fill(symbol.begin(), symbol.end(), 0);
    Write16(symbol.data(), present[i]->size());
    std::copy(present[i]->begin(), present[i]->end(), symbol.begin() + 2);
    decoder.AddSymbol(i, symbol.data(), b.size);
  }
  for (size_t i = 0; i < b.r && !decoder.Complete(); ++i)
    if (b.present[i]) decoder.AddSymbol(b.k + i, b.repairs[i].data(), b.size);
  b.repairs.clear();
  if (!decoder.Complete()) {
    ++stats_.codec_errors;
    return;
  }
  FecSymbols result;
  for (size_t i = 0; i < b.k; ++i) {
    if (present[i]) continue;
    const auto& symbol = decoder.Symbols()[i];
    const size_t length = Read16(symbol.data());
    const uint8_t* p = symbol.data() + 2;
    if (length > b.size - 2 || !HeaderSize(p, length) ||
        Read32(p + 8) != media_ssrc_ ||
        ((!b.span || i + 1 == b.k) && Read32(p + 4) != b.timestamp) ||
        Read16(p + 2) != uint16_t(b.base + i * b.stride) ||
        (p[1] & 127) != media_pt_) {
      ++stats_.rejected_packets;
      return;
    }
    result.emplace_back(p, p + length);
  }
  // A span still has a known last timestamp. Every change of timestamp
  // must follow a marker, including when a boundary packet was recovered.
  if (b.span) {
    size_t index = 0;
    const uint8_t* prev = nullptr;
    bool crossed = false;
    for (size_t i = 0; i < b.k; ++i) {
      const auto* p = present[i] ? present[i]->data() : result[index++].data();
      if (prev) {
        const bool changed = Read32(prev + 4) != Read32(p + 4);
        if (changed != bool(prev[1] & 0x80)) {
          ++stats_.rejected_packets;
          return;
        }
        crossed |= changed;
      }
      prev = p;
    }
    if (!crossed) {
      ++stats_.rejected_packets;
      return;
    }
  }
  stats_.recovered_packets += result.size();
  for (auto& packet : result) recovered->push_back(std::move(packet));
}
}  // namespace minirtc
