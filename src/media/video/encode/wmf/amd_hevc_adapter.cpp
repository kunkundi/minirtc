#include "amd_hevc_adapter.h"

#include <cfgmgr32.h>
#include <winternl.h>
#include <d3dkmthk.h>
#include <initguid.h>
#include <ntddvdeo.h>

#include <algorithm>
#include <cwchar>
#include <utility>

namespace minirtc::wmf {
namespace {
constexpr UINT kAmdVendorId = 0x1002;

// Optional activation attribute on per-device AMD MFT registrations.
constexpr GUID kMftDeviceInstanceId{
    0x556155e0, 0x8b27, 0x44ac, {0x8d, 0xbf, 0x25, 0x47, 0xb9, 0xbd, 0x71, 0x12}};

bool IsAmdEncoder(IMFActivate* activation) {
  wchar_t vendor[32]{};
  return SUCCEEDED(activation->GetString(MFT_ENUM_HARDWARE_VENDOR_ID_Attribute,
                                         vendor, ARRAYSIZE(vendor), nullptr)) &&
         _wcsicmp(vendor, L"VEN_1002") == 0;
}

struct Registration {
  ComPtr<IMFActivate> activation;
  AmdHevcPair pair;
  bool single_physical_adapter;
};

void FindRegistration(const EncoderCandidate& candidate,
                      std::vector<Registration>& registrations) {
  wchar_t instance_id[MAX_DEVICE_ID_LEN]{};
  GUID clsid{};
  auto* activation = candidate.activation.Get();
  if (FAILED(activation->GetString(kMftDeviceInstanceId, instance_id,
                                   ARRAYSIZE(instance_id), nullptr)) ||
      !instance_id[0] || FAILED(activation->GetGUID(MFT_TRANSFORM_CLSID_Attribute, &clsid)))
    return;

  // Ask PnP for this exact device's interfaces. KMT returns the corresponding
  // DXGI LUID without relying on the spelling of a registry key.
  GUID interface_class = GUID_DISPLAY_DEVICE_ARRIVAL;
  ULONG length = 0;
  if (CM_Get_Device_Interface_List_SizeW(&length, &interface_class,
          instance_id, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS || !length)
    return;
  std::vector<wchar_t> paths(length);
  if (CM_Get_Device_Interface_ListW(&interface_class, instance_id,
          paths.data(), length, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS)
    return;
  for (const wchar_t* path = paths.data(); *path; path += std::wcslen(path) + 1) {
    D3DKMT_OPENADAPTERFROMDEVICENAME opened{};
    opened.pDeviceName = path;
    if (D3DKMTOpenAdapterFromDeviceName(&opened) != 0) continue;
    D3DKMT_PHYSICAL_ADAPTER_COUNT physical{};
    D3DKMT_QUERYADAPTERINFO query{};
    query.hAdapter = opened.hAdapter;
    query.Type = KMTQAITYPE_PHYSICALADAPTERCOUNT;
    query.pPrivateDriverData = &physical;
    query.PrivateDriverDataSize = sizeof(physical);
    const bool single = D3DKMTQueryAdapterInfo(&query) == 0 && physical.Count == 1;
    D3DKMT_CLOSEADAPTER close{};
    close.hAdapter = opened.hAdapter;
    D3DKMTCloseAdapter(&close);
    const AmdHevcPair pair{clsid, opened.AdapterLuid, instance_id};
    if (std::none_of(registrations.begin(), registrations.end(),
        [&](const Registration& r) { return r.activation.Get() == activation && r.pair == pair; }))
      registrations.push_back({candidate.activation, pair, single});
  }
}
}  // namespace

void BindAmdHevcAdapters(std::vector<EncoderCandidate>& candidates) {
  std::vector<Registration> registered;
  for (const auto& candidate : candidates) {
    if (IsAmdEncoder(candidate.activation.Get())) FindRegistration(candidate, registered);
  }
  if (registered.empty()) return;

  ComPtr<IDXGIFactory1> factory;
  if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return;
  std::vector<EncoderCandidate> bindings;
  std::wstring first_instance;
  bool single_gpu = true;
  for (UINT i = 0;; ++i) {
    ComPtr<IDXGIAdapter1> adapter;
    const HRESULT hr = factory->EnumAdapters1(i, &adapter);
    if (hr == DXGI_ERROR_NOT_FOUND) break;
    if (FAILED(hr)) {
      single_gpu = false;
      break;
    }
    DXGI_ADAPTER_DESC1 desc{};
    if (FAILED(adapter->GetDesc1(&desc))) {
      single_gpu = false;
      continue;
    }
    if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
    const auto before = bindings.size();
    if (desc.VendorId == kAmdVendorId) {
      for (const auto& r : registered) {
        if (r.pair.luid.HighPart != desc.AdapterLuid.HighPart ||
            r.pair.luid.LowPart != desc.AdapterLuid.LowPart) continue;
        bindings.push_back({r.activation, adapter, r.pair});
        if (first_instance.empty()) first_instance = r.pair.instance_id;
        if (!r.single_physical_adapter || _wcsicmp(first_instance.c_str(), r.pair.instance_id.c_str()))
          single_gpu = false;
      }
    }
    if (bindings.size() == before) single_gpu = false;
  }
  if (bindings.empty()) return;

  std::vector<EncoderCandidate> ordered;
  auto next = bindings.begin();
  for (const auto& candidate : candidates) {
    if (!IsAmdEncoder(candidate.activation.Get())) ordered.push_back(candidate);
    else if (next != bindings.end()) ordered.push_back(*next++);
  }
  // One registration may have more than one usable logical adapter.
  ordered.insert(ordered.end(), next, bindings.end());
  if (single_gpu) {
    for (const auto& candidate : candidates) {
      if (std::any_of(bindings.begin(), bindings.end(), [&](const EncoderCandidate& bound) {
            return bound.activation.Get() == candidate.activation.Get();
          }))
        ordered.push_back(candidate);
    }
  }
  candidates = std::move(ordered);
}

}  // namespace minirtc::wmf
