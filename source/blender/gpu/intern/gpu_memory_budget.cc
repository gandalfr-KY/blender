/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "GPU_memory_budget.hh"

#ifdef _WIN32
#  include <bit>
#  include <cctype>
#  include <cstring>
#  include <dxgi1_4.h>
#  include <mutex>
#  include <string>
#  include <string_view>
#  include <windows.h>

#  include "GPU_platform.hh"
#endif

namespace blender {

#ifdef _WIN32

namespace {

static std::string normalize_adapter_name(std::string_view name)
{
  std::string normalized;
  bool space = false;
  for (const unsigned char character : name) {
    if (std::isspace(character)) {
      space = !normalized.empty();
      continue;
    }
    if (space) {
      normalized += ' ';
      space = false;
    }
    normalized += char(std::tolower(character));
  }
  return normalized;
}

static UINT dxgi_vendor_id(const std::string &vendor)
{
  if (vendor.find("nvidia") != std::string::npos) {
    return 0x10DE;
  }
  if (vendor == "amd" || vendor.starts_with("ati ") ||
      vendor.find("advanced micro devices") != std::string::npos)
  {
    return 0x1002;
  }
  if (vendor.find("intel") != std::string::npos) {
    return 0x8086;
  }
  if (vendor.find("microsoft") != std::string::npos) {
    return 0x1414;
  }
  return 0;
}

static bool dxgi_renderer_matches(const DXGI_ADAPTER_DESC1 &desc, const std::string &renderer)
{
  char description_utf8[sizeof(desc.Description) * 2];
  if (!WideCharToMultiByte(CP_UTF8,
                           0,
                           desc.Description,
                           -1,
                           description_utf8,
                           sizeof(description_utf8),
                           nullptr,
                           nullptr))
  {
    return false;
  }
  const std::string description = normalize_adapter_name(description_utf8);
  return !description.empty() && renderer.find(description) != std::string::npos;
}

class DXGIMemoryBudget {
  HMODULE library_ = LoadLibraryA("dxgi.dll");
  IDXGIFactory1 *factory_ = nullptr;
  IDXGIAdapter3 *adapter_ = nullptr;
  uint8_t luid_[sizeof(LUID)] = {};
  bool has_luid_ = false;
  bool adapter_selected_ = false;
  std::string vendor_;
  std::string renderer_;
  std::mutex mutex_;

  void select_adapter(Span<uint8_t> luid, std::string_view vendor, std::string_view renderer)
  {
    adapter_selected_ = true;
    if (adapter_) {
      adapter_->Release();
      adapter_ = nullptr;
    }

    has_luid_ = !luid.is_empty();
    vendor_ = vendor;
    renderer_ = renderer;
    if (has_luid_) {
      std::memcpy(luid_, luid.data(), sizeof(luid_));
    }

    const UINT vendor_id = has_luid_ ? 0 : dxgi_vendor_id(normalize_adapter_name(vendor));
    if (!has_luid_ && (vendor_id == 0 || renderer.empty())) {
      return;
    }
    const std::string renderer_name = normalize_adapter_name(renderer);
    bool found_match = false;
    IDXGIAdapter1 *candidate = nullptr;
    for (UINT index = 0; factory_->EnumAdapters1(index, &candidate) == S_OK; index++) {
      DXGI_ADAPTER_DESC1 desc = {};
      if (SUCCEEDED(candidate->GetDesc1(&desc)) && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
          (has_luid_ ? std::memcmp(luid_, &desc.AdapterLuid, sizeof(luid_)) == 0 :
                       desc.VendorId == vendor_id && dxgi_renderer_matches(desc, renderer_name)))
      {
        if (found_match) {
          if (adapter_) {
            adapter_->Release();
            adapter_ = nullptr;
          }
          candidate->Release();
          return;
        }
        found_match = true;
        candidate->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void **>(&adapter_));
      }
      candidate->Release();
      if (has_luid_ && found_match) {
        break;
      }
    }
  }

 public:
  DXGIMemoryBudget()
  {
    if (library_) {
      using CreateFactory = HRESULT(WINAPI *)(REFIID, void **);
      const auto create_factory = reinterpret_cast<CreateFactory>(
          GetProcAddress(library_, "CreateDXGIFactory1"));
      if (create_factory) {
        create_factory(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(&factory_));
      }
    }
  }

  ~DXGIMemoryBudget()
  {
    if (adapter_) {
      adapter_->Release();
    }
    if (factory_) {
      factory_->Release();
    }
    if (library_) {
      FreeLibrary(library_);
    }
  }

  GPUMemoryBudget query(Span<uint8_t> luid,
                        uint32_t node_index,
                        std::string_view vendor,
                        std::string_view renderer)
  {
    std::scoped_lock lock(mutex_);
    if (!factory_) {
      return {};
    }
    if (!adapter_selected_ || has_luid_ != !luid.is_empty() ||
        (has_luid_ && std::memcmp(luid_, luid.data(), sizeof(luid_)) != 0) ||
        (!has_luid_ && (vendor_ != vendor || renderer_ != renderer)))
    {
      select_adapter(luid, vendor, renderer);
    }

    DXGI_QUERY_VIDEO_MEMORY_INFO info = {};
    if (!adapter_ ||
        FAILED(adapter_->QueryVideoMemoryInfo(node_index, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)))
    {
      return {};
    }
    return {true,
            info.Budget,
            info.CurrentUsage,
            info.Budget > info.CurrentUsage ? info.Budget - info.CurrentUsage : 0};
  }
};

}  // namespace

#endif

GPUMemoryBudget GPU_memory_budget_query()
{
#ifdef _WIN32
  const Span<uint8_t> luid = GPU_platform_luid();
  const uint32_t node_mask = GPU_platform_luid_node_mask();
  if (!luid.is_empty() && (luid.size() != sizeof(LUID) || !std::has_single_bit(node_mask))) {
    return {};
  }

  static DXGIMemoryBudget dxgi;
  /* The public platform API exposes a mask, also used by OIDN. DXGI takes a node index. */
  if (!luid.is_empty()) {
    return dxgi.query(luid, std::countr_zero(node_mask), {}, {});
  }
  return dxgi.query(luid, 0, GPU_platform_vendor(), GPU_platform_renderer());
#else
  return {};
#endif
}

GPUMemoryBudget GPU_memory_budget_query_system()
{
#ifdef _WIN32
  MEMORYSTATUSEX info = {};
  info.dwLength = sizeof(info);
  if (GlobalMemoryStatusEx(&info)) {
    return {true, info.ullTotalPhys, info.ullTotalPhys - info.ullAvailPhys, info.ullAvailPhys};
  }
#endif
  return {};
}

}  // namespace blender
