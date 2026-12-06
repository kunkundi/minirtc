/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-04
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _AMD_HEVC_ADAPTER_H_
#define _AMD_HEVC_ADAPTER_H_

#include <dxgi.h>

#include <string>

#include "wmf/wmf_utils.h"

namespace minirtc::wmf {

struct AmdHevcPair {
  GUID clsid{};
  LUID luid{};
  std::wstring instance_id;

  bool operator==(const AmdHevcPair& other) const {
    return clsid == other.clsid && luid.HighPart == other.luid.HighPart &&
           luid.LowPart == other.luid.LowPart &&
           _wcsicmp(instance_id.c_str(), other.instance_id.c_str()) == 0;
  }
};

struct EncoderCandidate {
  ComPtr<IMFActivate> activation;
  ComPtr<IDXGIAdapter1> adapter;
  AmdHevcPair pair{};
};

// Replace AMD slots with device-specific registrations in DXGI order.
void BindAmdHevcAdapters(std::vector<EncoderCandidate>& candidates);

}  // namespace minirtc::wmf

#endif
