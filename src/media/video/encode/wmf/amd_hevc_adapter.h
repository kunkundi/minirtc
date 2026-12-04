#ifndef MINIRTC_AMD_HEVC_ADAPTER_H_
#define MINIRTC_AMD_HEVC_ADAPTER_H_

#include "wmf/wmf_utils.h"

#include <dxgi.h>

namespace minirtc::wmf {

struct AmdHevcBinding {
  ComPtr<IMFActivate> activation;
  ComPtr<IDXGIAdapter1> adapter;
};

bool IsAmdEncoder(IMFActivate* activation);

// Match device-specific MFTs to the same PnP instance in DXGI adapter order.
std::vector<AmdHevcBinding> FindAmdHevcBindings(
    IMFActivate* const* activations, UINT32 count);

}  // namespace minirtc::wmf
#endif
