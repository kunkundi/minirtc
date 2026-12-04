#include "amd_hevc_adapter.h"

#include <winternl.h>
#include <d3dkmthk.h>

#include <string>
#include <string_view>

namespace minirtc::wmf {
namespace {
constexpr UINT kAmdVendorId = 0x1002;

// The per-device hardware MFT registrations carry this optional PnP instance
// string. The global registration for the same CLSID can omit it.
constexpr GUID kMftDeviceInstanceId{
    0x556155e0, 0x8b27, 0x44ac, {0x8d, 0xbf, 0x25, 0x47, 0xb9, 0xbd, 0x71, 0x12}};

std::wstring AdapterInstanceId(LUID luid) {
  D3DKMT_OPENADAPTERFROMLUID opened{};
  opened.AdapterLuid = luid;
  if (D3DKMTOpenAdapterFromLuid(&opened) != 0) return {};

  wchar_t key[512]{};
  UINT length = ARRAYSIZE(key);
  D3DKMT_QUERY_PHYSICAL_ADAPTER_PNP_KEY pnp{};
  pnp.PnPKeyType = D3DKMT_PNP_KEY_HARDWARE;
  pnp.pDest = key;
  pnp.pCchDest = &length;
  D3DKMT_QUERYADAPTERINFO query{};
  query.hAdapter = opened.hAdapter;
  query.Type = KMTQAITYPE_PHYSICALADAPTERPNPKEY;
  query.pPrivateDriverData = &pnp;
  query.PrivateDriverDataSize = sizeof(pnp);
  const auto status = D3DKMTQueryAdapterInfo(&query);
  D3DKMT_CLOSEADAPTER close{};
  close.hAdapter = opened.hAdapter;
  D3DKMTCloseAdapter(&close);
  if (status != 0 || !length || length > ARRAYSIZE(key) || key[length - 1] != L'\0')
    return {};

  // For example, ...\Enum\PCI\<hardware ID>\<instance>\Device Parameters.
  const std::wstring_view path(key, length - 1);
  constexpr std::wstring_view marker = L"\\Enum\\";
  constexpr std::wstring_view suffix = L"\\Device Parameters";
  const auto start = path.find(marker);
  const auto end = path.rfind(suffix);
  if (start == std::wstring_view::npos || end == std::wstring_view::npos ||
      end + suffix.size() != path.size() || start + marker.size() >= end)
    return {};
  return std::wstring(path.substr(start + marker.size(), end - start - marker.size()));
}
}  // namespace

bool IsAmdEncoder(IMFActivate* activation) {
  wchar_t vendor[32]{};
  return SUCCEEDED(activation->GetString(MFT_ENUM_HARDWARE_VENDOR_ID_Attribute, vendor,
                                        ARRAYSIZE(vendor), nullptr)) &&
         _wcsicmp(vendor, L"VEN_1002") == 0;
}

std::vector<AmdHevcBinding> FindAmdHevcBindings(
    IMFActivate* const* activations, UINT32 count) {
  struct RegisteredEncoder {
    IMFActivate* activation;
    std::wstring instance_id;
  };
  std::vector<RegisteredEncoder> registered;
  for (UINT32 i = 0; i < count; ++i) {
    wchar_t instance_id[256]{};
    if (IsAmdEncoder(activations[i]) &&
        SUCCEEDED(activations[i]->GetString(kMftDeviceInstanceId, instance_id,
                                            ARRAYSIZE(instance_id), nullptr)) &&
        instance_id[0] != L'\0')
      registered.push_back({activations[i], instance_id});
  }
  if (registered.empty()) return {};

  ComPtr<IDXGIFactory1> factory;
  if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return {};
  std::vector<AmdHevcBinding> bindings;
  for (UINT i = 0; bindings.size() < registered.size(); ++i) {
    ComPtr<IDXGIAdapter1> adapter;
    if (FAILED(factory->EnumAdapters1(i, &adapter))) break;
    DXGI_ADAPTER_DESC1 desc{};
    if (FAILED(adapter->GetDesc1(&desc)) || desc.VendorId != kAmdVendorId ||
        (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
      continue;
    const auto instance_id = AdapterInstanceId(desc.AdapterLuid);
    if (instance_id.empty()) continue;
    for (auto& candidate : registered) {
      if (_wcsicmp(instance_id.c_str(), candidate.instance_id.c_str()) != 0) continue;
      bindings.push_back({ComPtr<IMFActivate>(candidate.activation), adapter});
      // Hybrid systems can expose more than one logical LUID for this GPU.
      candidate.instance_id.clear();
    }
  }
  return bindings;
}

}  // namespace minirtc::wmf
