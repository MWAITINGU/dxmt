/*
 * Copyright 2026 Feifan He for CodeWeavers
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include "d3d12_device.hpp"
#include "d3d12_profile.hpp"
#include <cstdlib>
#include <cstdio>
#include <random>
#include <vector>
#include "d3d12_device_child.hpp"
#include "Metal.hpp"
#include "com/com_pointer.hpp"
#include "com/com_object.hpp"
#include "dxgi_interfaces.h"
#include "dxmt_format.hpp"
#include "ftl.hpp"
#include "log/log.hpp"
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include "d3d10_1.h"
#include "d3d11_4.h"
#include "util_env.hpp"

namespace dxmt {

namespace {

constexpr uint64_t kSharedHandleMagic = 0xD3D1200000000000ull;
constexpr uint64_t kSharedHandleTokenMask = 0x00000FFFFFFFFFFFull;
/* The magic occupies 20 bits above the token, so the tag check has to mask with
 * 20 bits as well; masking with only the token's complement made every handle
 * fail to decode and fall through to the KMT path. */
constexpr uint64_t kSharedHandleTagMask = 0xFFFFF00000000000ull;

HANDLE
SharedHandleFromToken(uint64_t token) {
  return (HANDLE)(uintptr_t)(kSharedHandleMagic | (token & kSharedHandleTokenMask));
}

bool
TokenFromSharedHandle(HANDLE handle, uint64_t &token) {
  auto raw = (uint64_t)(uintptr_t)handle;
  if ((raw & kSharedHandleTagMask) != kSharedHandleMagic)
    return false;
  token = raw & kSharedHandleTokenMask;
  return token != 0;
}

struct SharedHandleTable {
  std::mutex mutex;
  uint64_t next_token = 1;
  std::map<uint64_t, Com<ID3D12DeviceChild>> objects;
  std::map<std::wstring, uint64_t> names;
};

SharedHandleTable &
SharedHandleTableInstance() {
  static SharedHandleTable table;
  return table;
}

} // namespace

/**
 * Name a shared resource's mach port. Same shape the d3d11 side uses, so both
 * APIs register their ports in the same bootstrap server under distinct names.
 */
void
MakeUniqueSharedName(char (&out)[54]) {
  std::random_device rd;
  std::mt19937_64 gen(rd());
  std::uniform_int_distribution<uint64_t> dis;

  uint64_t r1 = dis(gen);
  uint64_t r2 = dis(gen);

  std::snprintf(out, 54, "DXMT_shared_resource_%016llx%016llx", static_cast<unsigned long long>(r1),
                static_cast<unsigned long long>(r2));
}

namespace {

/**
 * A record of one named export, dropped in the temp directory so that another
 * process can find the resource behind an `OpenSharedHandleByName` name.
 *
 * D3D12 hands names out through NT object attributes; the Wine import dxmt
 * builds against does not expose an `OBJECT_ATTRIBUTES` lookup, so the name ->
 * export mapping is written by hand instead. The record is keyed by a hash of
 * the name and contains everything needed to rebuild the resource: its
 * description plus the bootstrap name (texture) or section name (buffer).
 */
constexpr uint32_t kSharedNameRecordMagic = 0x4e323144; /* "D12N" */
constexpr uint32_t kSharedNameRecordVersion = 1;

struct D3D12SharedNameRecord {
  uint32_t magic;
  uint32_t version;
  uint32_t api_marker;
  uint32_t dimension;
  D3D12_RESOURCE_DESC desc;
  char export_name[54];
  uint64_t created;
};

void
SharedRecordPath(const WCHAR *name, char (&out)[MAX_PATH]) {
  char temp[MAX_PATH] = {};
  if (!GetTempPathA(MAX_PATH, temp))
    temp[0] = 0;
  char dir[MAX_PATH] = {};
  std::snprintf(dir, sizeof(dir), "%sdxmt-d3d12-shared", temp);
  CreateDirectoryA(dir, nullptr);

  uint64_t hash = 1469598103934665603ull;
  for (const WCHAR *p = name; *p; p++) {
    hash ^= static_cast<uint16_t>(*p);
    hash *= 1099511628211ull;
  }
  std::snprintf(out, MAX_PATH, "%s\\%016llx.bin", dir, static_cast<unsigned long long>(hash));
}

bool
WriteSharedRecord(const WCHAR *name, MTLD3D12Resource *resource) {
  if (!name || !name[0] || !resource || !resource->shared_export_name_[0])
    return false;

  D3D12SharedNameRecord record = {};
  record.magic = kSharedNameRecordMagic;
  record.version = kSharedNameRecordVersion;
  record.api_marker = kD3D12SharedApiMarker;
  resource->GetDesc(&record.desc);
  record.dimension = record.desc.Dimension;
  memcpy(record.export_name, resource->shared_export_name_, sizeof(record.export_name));
  record.created = GetTickCount64();

  char path[MAX_PATH] = {};
  SharedRecordPath(name, path);
  HANDLE file = CreateFileA(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE)
    return false;
  DWORD written = 0;
  const bool ok = WriteFile(file, &record, sizeof(record), &written, nullptr) && written == sizeof(record);
  CloseHandle(file);
  return ok;
}

bool
ReadSharedRecord(const WCHAR *name, D3D12SharedNameRecord &record) {
  char path[MAX_PATH] = {};
  SharedRecordPath(name, path);
  HANDLE file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE)
    return false;
  DWORD read = 0;
  const bool ok = ReadFile(file, &record, sizeof(record), &read, nullptr) && read == sizeof(record);
  CloseHandle(file);
  return ok && record.magic == kSharedNameRecordMagic && record.version == kSharedNameRecordVersion &&
         record.api_marker == kD3D12SharedApiMarker;
}

} // namespace

const GUID kD3D12DeviceDownlevelUUID = {0x74eaee3f, 0x2f4b, 0x476d, {0x82, 0xba, 0x2b, 0x85, 0xcb, 0x49, 0xe3, 0x10}};

HRESULT PopulateWMTTextureInfo(WMT::Device Device, WMTTextureInfo &InfoOut, const D3D12_RESOURCE_DESC &Desc);

/**
 * \brief Drops the SamplerFeedbackMipRegion from a resource description.
 *
 * The backend has no sampler feedback support, so everything below
 * ID3D12Device8 keeps taking a plain D3D12_RESOURCE_DESC.
 */
static D3D12_RESOURCE_DESC
ConvertResourceDesc1(const D3D12_RESOURCE_DESC1 &Desc1) {
  D3D12_RESOURCE_DESC Desc = {};
  Desc.Dimension = Desc1.Dimension;
  Desc.Alignment = Desc1.Alignment;
  Desc.Width = Desc1.Width;
  Desc.Height = Desc1.Height;
  Desc.DepthOrArraySize = Desc1.DepthOrArraySize;
  Desc.MipLevels = Desc1.MipLevels;
  Desc.Format = Desc1.Format;
  Desc.SampleDesc = Desc1.SampleDesc;
  Desc.Layout = Desc1.Layout;
  return Desc;
}

/**
 * \brief Best effort D3D12_BARRIER_LAYOUT to legacy resource state mapping.
 *
 * Enhanced barriers are reported as unsupported, so this only has to cover
 * the layouts an application may still pass at resource creation, where
 * COMMON is always a legal (promoting) state.
 */
static D3D12_RESOURCE_STATES
LayoutToResourceState(D3D12_BARRIER_LAYOUT Layout) {
  switch (Layout) {
  case D3D12_BARRIER_LAYOUT_COMMON:
    // D3D12_BARRIER_LAYOUT_PRESENT is the same value as COMMON (0), so it is
    // covered here and must not get a case of its own.
    return D3D12_RESOURCE_STATE_COMMON;
  case D3D12_BARRIER_LAYOUT_RENDER_TARGET:
    return D3D12_RESOURCE_STATE_RENDER_TARGET;
  case D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE:
    return D3D12_RESOURCE_STATE_DEPTH_WRITE;
  case D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_READ:
    return D3D12_RESOURCE_STATE_DEPTH_READ;
  case D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS:
    return D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
  case D3D12_BARRIER_LAYOUT_SHADER_RESOURCE:
    return D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
  case D3D12_BARRIER_LAYOUT_COPY_SOURCE:
    return D3D12_RESOURCE_STATE_COPY_SOURCE;
  case D3D12_BARRIER_LAYOUT_COPY_DEST:
    return D3D12_RESOURCE_STATE_COPY_DEST;
  default:
    WARN("unsupported initial barrier layout ", (UINT)Layout, ", falling back to COMMON");
    return D3D12_RESOURCE_STATE_COMMON;
  }
}

/**
 * \brief Minimal ID3D12LifetimeTracker.
 *
 * Engines create a tracker so that objects with deferred destruction can be
 * routed through a device-owned queue. Every dxmt object is released through
 * its own ComObject reference count and the Metal objects it holds are
 * released with it, so there is nothing extra to keep alive: the tracker only
 * has to accept ownership and drop it. Returning E_NOTIMPL here aborted the
 * initialisation of engines that create the tracker unconditionally.
 */
class MTLD3D12LifetimeTrackerImpl : public MTLD3D12DeviceChild<ID3D12LifetimeTracker> {
public:
  MTLD3D12LifetimeTrackerImpl(MTLD3D12Device *device) : MTLD3D12DeviceChild(device) {}

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppvObject) override {
    if (!ppvObject)
      return E_POINTER;
    if (riid == IID_IUnknown || riid == __uuidof(ID3D12DeviceChild) || riid == __uuidof(ID3D12LifetimeTracker)) {
      *ppvObject = static_cast<ID3D12LifetimeTracker *>(this);
      AddRef();
      return S_OK;
    }
    *ppvObject = nullptr;
    return E_NOINTERFACE;
  }

  HRESULT STDMETHODCALLTYPE DestroyOwnedObject(ID3D12DeviceChild *object) override {
    if (object)
      object->Release();
    return S_OK;
  }
};

/**
 * \brief Minimal ID3D12ShaderCacheSession.
 *
 * The only shader cache dxmt owns is MTLBinaryArchive, which is keyed and
 * populated internally and has no blob representation the application could
 * persist. The session therefore behaves like a cold cache: StoreValue accepts
 * and drops the blob, FindValue always misses. That is a legal cache state and
 * keeps engines that pre-create a session on their fast path instead of
 * disabling pipeline caching after E_NOTIMPL.
 */
class MTLD3D12ShaderCacheSessionImpl : public MTLD3D12DeviceChild<ID3D12ShaderCacheSession> {
public:
  MTLD3D12ShaderCacheSessionImpl(MTLD3D12Device *device, const D3D12_SHADER_CACHE_SESSION_DESC &desc) :
      MTLD3D12DeviceChild(device),
      desc_(desc) {}

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppvObject) override {
    if (!ppvObject)
      return E_POINTER;
    if (riid == IID_IUnknown || riid == __uuidof(ID3D12DeviceChild) || riid == __uuidof(ID3D12ShaderCacheSession)) {
      *ppvObject = static_cast<ID3D12ShaderCacheSession *>(this);
      AddRef();
      return S_OK;
    }
    *ppvObject = nullptr;
    return E_NOINTERFACE;
  }

  HRESULT STDMETHODCALLTYPE
  FindValue(const void *key, UINT key_size, void *value, UINT *value_size) override {
    if (value_size)
      *value_size = 0;
    return E_FAIL;
  }

  HRESULT STDMETHODCALLTYPE
  StoreValue(const void *key, UINT key_size, const void *value, UINT value_size) override {
    return S_OK;
  }

  void STDMETHODCALLTYPE SetDeleteOnDestroy() override {}

  D3D12_SHADER_CACHE_SESSION_DESC *STDMETHODCALLTYPE
  GetDesc(D3D12_SHADER_CACHE_SESSION_DESC *__ret) override {
    *__ret = desc_;
    return __ret;
  }

private:
  D3D12_SHADER_CACHE_SESSION_DESC desc_;
};

class MTLD3D12DeviceImpl : public MTLD3D12Object<ComObject<MTLD3D12Device>> {
  Com<IMTLDXGIAdapter> adapter_;

  bool advertise_numa_ = false;

  dxmt::mutex residency_lock_;
  WMT::Reference<WMT::ResidencySet> residency_set_;
  std::map<uint64_t, BufferAllocation *> interval_map_;

  InternalCommandLibrary command_library;
  Com<ID3D12Resource> counter_carrier_;
  FormatCapabilityInspector format_inspector_;

  /**
   * Converts two raw statistic counter samples into a D3D12 pipeline statistics
   * delta on the GPU timeline. Null when the kernel is unavailable.
   */
  WMT::Reference<WMT::ComputePipelineState> pso_pipeline_statistics_resolve_;

  bool supports_per_command_counter_sampling_ = false;

  D3DKMT_HANDLE local_kmt_ = 0;

  /**
   * Backing for null descriptors and null root views: a block of descriptors that
   * all point at a zeroed buffer, so a shader can index it without faulting.
   */
  Rc<Buffer> null_descriptor_block_;
  Rc<Buffer> null_buffer_;
  uint64_t null_descriptor_address_ = 0;
  uint64_t null_buffer_address_ = 0;

  /**
   * PSO disk cache. `MTLBinaryArchive` is the only Metal facility that stores
   * compiled pipeline state, and it is keyed to the GPU and the OS build, so an
   * archive from another machine is rejected at open time and we fall back to a
   * fresh one. Disabled unless `DXMT_D3D12_PSO_CACHE` names a path.
   */
  static constexpr uint32_t kPipelineArchiveFlushThreshold = 64;
  static constexpr uint8_t kPipelineArchiveLookupCapacity = 4;
  WMT::Reference<WMT::BinaryArchive> pipeline_archive_;
  std::vector<WMT::Reference<WMT::BinaryArchive>> pipeline_archive_extra_;
  obj_handle_t pipeline_archive_lookup_[kPipelineArchiveLookupCapacity] = {
      NULL_OBJECT_HANDLE, NULL_OBJECT_HANDLE, NULL_OBJECT_HANDLE, NULL_OBJECT_HANDLE};
  uint8_t pipeline_archive_lookup_count_ = 0;
  /**
  Two spellings of the same file: the Win32 one is what a user sets and what the
  log should show, the Unix one is the only thing Metal can open. `MTLBinaryArchive`
  resolves a relative name against the per-user cache directory, so a bare
  `C:\...` path silently became `<cache dir>/C:\users\...` and the archive never
  existed where we looked for it.
  */
  std::string pipeline_archive_path_;
  std::string pipeline_archive_unix_path_;
  /* Lowered by `DXMT_D3D12_PSO_CACHE_FLUSH` so a two-PSO test can observe a write;
     a large library keeps the default and pays for one serialize per 64 pipelines. */
  uint32_t pipeline_archive_flush_threshold_ = kPipelineArchiveFlushThreshold;
  uint32_t pipeline_archive_write_failures_ = 0;
  uint64_t pipeline_archive_total_ = 0;
  uint32_t pipeline_archive_pending_ = 0;
  bool pipeline_archive_dirty_ = false;
  bool pipeline_archive_broken_ = false;

  D3D_FEATURE_LEVEL min_feature_level_;

public:
  MTLD3D12DeviceImpl(IMTLDXGIAdapter *adapter, D3D_FEATURE_LEVEL min_feature_level) :
      adapter_(adapter),
      command_library(adapter_->GetMTLDevice()),
      min_feature_level_(min_feature_level) {
    /* A KMT device handle is what turns a Metal texture into something another
     * process can open; without it only the in-process handle table works. */
    if (adapter_->GetLocalD3DKMT()) {
      D3DKMT_CREATEDEVICE create = {};
      create.hAdapter = adapter_->GetLocalD3DKMT();
      if (D3DKMTCreateDevice(&create))
        WARN("D3D12 device: D3DKMTCreateDevice failed, cross-process sharing stays unavailable");
      else
        local_kmt_ = create.hDevice;
    }
  }

  ~MTLD3D12DeviceImpl() {
    FlushPipelineArchive();
    if (local_kmt_) {
      D3DKMT_DESTROYDEVICE destroy = {};
      destroy.hDevice = local_kmt_;
      D3DKMTDestroyDevice(&destroy);
    }
  }

  HRESULT
  Initialize() {
    WMT::Reference<WMT::Error> err;
    residency_set_ = adapter_->GetMTLDevice().newResidencySet(0, err);
    if (!residency_set_) {
      ERR("Failed to create MTLResidencySet: ", err.description().getUTF8String());
      return E_FAIL;
    }
    format_inspector_.Inspect(GetMTLDevice());

    InitPipelineArchive();
    InitNullResourceBlock();
    
    WMTDepthStencilInfo info{};
    info.depth_compare_function = WMTCompareFunctionAlways;
    default_depth_stencil_state = GetMTLDevice().newDepthStencilState(info);

    mesh_icb_supported = GetMTLDevice().supportsFamily(WMTGPUFamilyApple9);

    /**
    Apple GPUs expose only MTLCounterSamplingPointAtStageBoundary, so a sample can
    only be taken at an encoder boundary; Intel/AMD Macs sample at draw and dispatch
    boundaries, which lets a sample land exactly where D3D12 asked for it.
    */
    supports_per_command_counter_sampling_ =
        GetMTLDevice().supportsCounterSampling(WMTCounterSamplingPointDrawBoundary) ||
        GetMTLDevice().supportsCounterSampling(WMTCounterSamplingPointDispatchBoundary);

    {
      auto lib = command_library.getLibrary();
      auto fn = lib ? lib.newFunction("cs_pipeline_statistics_resolve") : WMT::Reference<WMT::Function>();
      if (fn) {
        WMT::Reference<WMT::Error> pso_err;
        pso_pipeline_statistics_resolve_ = GetMTLDevice().newComputePipelineState(fn, pso_err);
      }
      if (!pso_pipeline_statistics_resolve_)
        WARN("d3d12: cs_pipeline_statistics_resolve is unavailable, "
             "pipeline statistics will resolve to zero");
    }

    return S_OK;
  };

  WMT::Device
  GetMTLDevice() {
    return adapter_->GetMTLDevice();
  };

  D3D_FEATURE_LEVEL
  GetFeatureLevel() {
    return min_feature_level_;
  };

  HRESULT
  GetAdapter(REFIID riid, void **ppAdapter) {
    return adapter_->QueryInterface(riid, ppAdapter);
  };

  UINT STDMETHODCALLTYPE
  GetNodeCount() {
    return 1; // FIXME
  };

  HRESULT
  STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) {
    if (ppvObject == nullptr)
      return E_POINTER;

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Object) || riid == __uuidof(ID3D12Device) ||
        riid == __uuidof(ID3D12Device1) || riid == __uuidof(ID3D12Device2) || riid == __uuidof(ID3D12Device3) ||
        riid == __uuidof(ID3D12Device4) || riid == __uuidof(ID3D12Device5) || riid == __uuidof(ID3D12Device6) ||
        riid == __uuidof(ID3D12Device7) || riid == __uuidof(ID3D12Device8) || riid == __uuidof(ID3D12Device9) ||
        riid == __uuidof(ID3D12Device10)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (riid == __uuidof(IDXGIDevice) || riid == __uuidof(IDXGIDevice1) || riid == __uuidof(IDXGIDevice2) ||
        riid == __uuidof(IDXGIDevice3) || riid == __uuidof(IDXGIDevice4))
      return E_NOINTERFACE;

    if (riid == __uuidof(ID3D10Device) || riid == __uuidof(ID3D10Device1))
      return E_NOINTERFACE;

    if (riid == __uuidof(ID3D11Device) || riid == __uuidof(ID3D11Device1) || riid == __uuidof(ID3D11Device2) ||
        riid == __uuidof(ID3D11Device3) || riid == __uuidof(ID3D11Device4) || riid == __uuidof(ID3D11Device5))
      return E_NOINTERFACE;

    if (riid == kD3D12DeviceDownlevelUUID)
      return E_NOINTERFACE;

    if (logQueryInterfaceError(__uuidof(ID3D12Device1), riid)) {
      WARN("D3D12Device: Unknown interface query ", str::format(riid));
    }

    return E_NOINTERFACE;
  }

  HRESULT STDMETHODCALLTYPE
  CreateCommandQueue(const D3D12_COMMAND_QUEUE_DESC *pDesc, REFIID riid, void **ppCommandQueue) {
    if (pDesc->Flags)
      WARN("CreateCommandQueue: flags ignored: ", pDesc->Flags);
    return dxmt::CreateCommandQueue(this, pDesc, riid, ppCommandQueue);
  };

  HRESULT STDMETHODCALLTYPE
  CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE Type, REFIID riid, void **ppCommandAllocator) {
    return dxmt::CreateCommandAllocator(this, Type, riid, ppCommandAllocator);
  };

  HRESULT STDMETHODCALLTYPE
  CreateGraphicsPipelineState(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *pDesc, REFIID riid, void **ppPipelineState) {
    profile::bump(profile::counters().pso_created);
    return dxmt::CreateGraphicsPipelineState(this, pDesc, riid, ppPipelineState);
  };

  HRESULT STDMETHODCALLTYPE
  CreateComputePipelineState(const D3D12_COMPUTE_PIPELINE_STATE_DESC *pDesc, REFIID riid, void **ppPipelineState) {
    profile::bump(profile::counters().pso_created);
    return dxmt::CreateComputePipelineState(this, pDesc, riid, ppPipelineState);
  };

  HRESULT STDMETHODCALLTYPE
  CreateCommandList(
      UINT NodeMask, D3D12_COMMAND_LIST_TYPE Type, ID3D12CommandAllocator *pCommandAllocator,
      ID3D12PipelineState *pInitialPipelineState, REFIID riid, void **ppCommandList
  ) {
    if (!pCommandAllocator)
      return E_INVALIDARG;
    auto allocator = static_cast<MTLD3D12CommandAllocator *>(pCommandAllocator);
    return allocator->CreateCommandList(NodeMask, Type, pInitialPipelineState, riid, ppCommandList);
  };

  HRESULT STDMETHODCALLTYPE
  CheckFeatureSupport(D3D12_FEATURE Feature, void *pFeatureData, UINT DataSize) {
    auto metal = GetMTLDevice();
    switch (Feature) {
    case D3D12_FEATURE_ARCHITECTURE: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_ARCHITECTURE))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_ARCHITECTURE *>(pFeatureData);
      if (out->NodeIndex > 0)
        return E_INVALIDARG;
      out->CacheCoherentUMA = FALSE;
      out->TileBasedRenderer = TRUE;
      out->UMA = !advertise_numa_;
      return S_OK;
    }
    case D3D12_FEATURE_ARCHITECTURE1: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_ARCHITECTURE1))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_ARCHITECTURE1 *>(pFeatureData);
      if (out->NodeIndex > 0)
        return E_INVALIDARG;
      out->CacheCoherentUMA = FALSE;
      out->TileBasedRenderer = TRUE;
      out->UMA = !advertise_numa_;
      out->IsolatedMMU = FALSE;
      return S_OK;
    }
    case D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS *>(pFeatureData);

      if (out->SampleCount == 0) {
        out->Flags = D3D12_MULTISAMPLE_QUALITY_LEVELS_FLAG_NONE;
        out->NumQualityLevels = 0;
        return E_FAIL;
      }

      if (out->Format == DXGI_FORMAT_UNKNOWN) {
        out->NumQualityLevels = out->SampleCount == 1 ? 1 : 0;
        return S_OK;
      }

      MTL_DXGI_FORMAT_DESC format_desc;
      HRESULT hr = MTLQueryDXGIFormat(metal, out->Format, format_desc);
      if (SUCCEEDED(hr) && out->SampleCount) {
        out->Flags = D3D12_MULTISAMPLE_QUALITY_LEVELS_FLAG_NONE;
        out->NumQualityLevels = metal.supportsTextureSampleCount(out->SampleCount) ? 1 : 0;
      } else {
        out->Flags = D3D12_MULTISAMPLE_QUALITY_LEVELS_FLAG_NONE;
        out->NumQualityLevels = 0;
        return E_FAIL;
      }
      return S_OK;
    }
    case D3D12_FEATURE_ROOT_SIGNATURE: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_ROOT_SIGNATURE))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_ROOT_SIGNATURE *>(pFeatureData);
      switch (out->HighestVersion) {
      default:
        return E_INVALIDARG;
      case D3D_ROOT_SIGNATURE_VERSION_1:
        out->HighestVersion = D3D_ROOT_SIGNATURE_VERSION_1;
        break;
      case D3D_ROOT_SIGNATURE_VERSION_1_1:
        out->HighestVersion = D3D_ROOT_SIGNATURE_VERSION_1_1;
        break;
      }
      return S_OK;
    }
    case D3D12_FEATURE_FEATURE_LEVELS: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_FEATURE_LEVELS))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_FEATURE_LEVELS *>(pFeatureData);
      if (!out->NumFeatureLevels)
        return E_INVALIDARG;
      D3D_FEATURE_LEVEL max_level = {};
      for (unsigned i = 0; i < out->NumFeatureLevels; i++)
        max_level = std::max(out->pFeatureLevelsRequested[i], max_level);
      // This backend advertises 12_0 so that a title which negotiates a device
      // by feature level gets past the check at all; the individual capability
      // tiers below are what tell the truth about the gaps (no sparse page
      // tables, no conservative rasterisation in Metal). Report the highest
      // level the application asked for, capped at 12_0.
      out->MaxSupportedFeatureLevel =
          std::min(max_level, D3D_FEATURE_LEVEL_12_0);
      return S_OK;
    }
    case D3D12_FEATURE_FORMAT_INFO:  {
       if (DataSize != sizeof(D3D12_FEATURE_DATA_FORMAT_INFO))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_FORMAT_INFO *>(pFeatureData);
      if (out->Format == DXGI_FORMAT_UNKNOWN) {
        out->PlaneCount = 1;
        return S_OK;
      }
      MTL_DXGI_FORMAT_DESC format_desc;
      HRESULT hr = MTLQueryDXGIFormat(metal, out->Format, format_desc);
      if (FAILED(hr))
        return E_FAIL;

      out->PlaneCount = format_desc.PlanarCount;
      return S_OK;
    }
    case D3D12_FEATURE_GPU_VIRTUAL_ADDRESS_SUPPORT: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_GPU_VIRTUAL_ADDRESS_SUPPORT))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_GPU_VIRTUAL_ADDRESS_SUPPORT *>(pFeatureData);
      out->MaxGPUVirtualAddressBitsPerProcess = 48;
      out->MaxGPUVirtualAddressBitsPerResource = 48;
      return S_OK;
    }
    case D3D12_FEATURE_SHADER_MODEL: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_SHADER_MODEL))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_SHADER_MODEL *>(pFeatureData);
      // D3D12 contract: the runtime clamps a request down to what the device
      // supports (it is an error only for a value that is not a shader model at
      // all). The old code turned every request above 6.0 into E_INVALIDARG,
      // which made engines that ask for 6.2/6.6 (Godot, UE5, most drivers'
      // capability probes) treat the device as unusable.
      //
      // What is actually claimed here, and why:
      //  * 6.2  - 16-bit types. airconv already lowers half to MSL `half`
      //           (dxbc_converter_base.cpp: half stores/loads, arithmetic
      //           widening) and to hlsl `min16float` in DXIL, so a 6.2 shader
      //           that only uses 16-bit as a storage/precision hint works.
      //  * 6.5  - DXR 1.1 is not implemented (RaytracingTier = NOT_SUPPORTED),
      //           but SM 6.5 itself is a pure compiler-version statement as
      //           long as the shader does not use ray queries; leaving it at
      //           6.2 keeps apps from compiling ray-query shaders for us.
      // Anything above is not compiled by the vendored dxcompiler/dxilconv
      // path, so it is not claimed.
      //
      // The ceiling can be lowered for debugging with DXMT_D3D12_SHADER_MODEL
      // (6.0/6.1/6.2), which is how the "does this engine really need 6.2?"
      // question was answered on Godot 4.4.
      static const unsigned max_shader_model = []() -> unsigned {
        const char *env = getenv("DXMT_D3D12_SHADER_MODEL");
        if (env && *env) {
          double v = atof(env);
          unsigned m = (unsigned)(v * 10.0 + 0.5) + 0x10; // "6.2" -> 0x62
          if (m >= D3D_SHADER_MODEL_6_0 && m <= D3D_SHADER_MODEL_6_2)
            return m;
          WARN("DXMT_D3D12_SHADER_MODEL={} ignored (only 6.0/6.1/6.2 accepted)",
               env);
        }
        return D3D_SHADER_MODEL_6_2;
      }();
      if ((unsigned)out->HighestShaderModel > 0x69u)
        return E_INVALIDARG;
      if ((unsigned)out->HighestShaderModel > max_shader_model)
        out->HighestShaderModel = (D3D_SHADER_MODEL)max_shader_model;
      return S_OK;
    }
    case D3D12_FEATURE_D3D12_OPTIONS: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS *>(pFeatureData);
      out->DoublePrecisionFloatShaderOps = FALSE;
      out->OutputMergerLogicOp = FALSE;
      out->MinPrecisionSupport = D3D12_SHADER_MIN_PRECISION_SUPPORT_16_BIT;
      // Emulated tier 1: every tile of a reserved resource is resident for the
      // lifetime of the resource (see CreateReservedResource), so mapping calls
      // are accepted and do nothing, and a tile pool saves no memory. Tier 1 is
      // what the 12_0 feature level requires, which is the reason it is claimed
      // at all.
      out->TiledResourcesTier = D3D12_TILED_RESOURCES_TIER_1;
      // Tier 3 (fully bindless) is honest here: a descriptor table range is
      // resolved in the shader as heap_base + (index - lower_bound + offset) *
      // stride with a fully dynamic index (see GetBufferDescriptor in
      // airconv/dxbc_binding_rootsig.cpp), so a shader may pick any descriptor
      // out of a shader-visible heap and unbounded ranges need no special
      // handling on this side. The descriptor heap itself is a plain Metal
      // buffer sized by the app, so it is not capped at 1M entries either.
      // Caveat, same as native D3D12: heap contents are read when the GPU runs
      // the command, so an app that overwrites descriptors between draws must
      // ring-buffer the heap.
      out->ResourceBindingTier = D3D12_RESOURCE_BINDING_TIER_3;
      out->PSSpecifiedStencilRefSupported = TRUE;
      out->TypedUAVLoadAdditionalFormats = TRUE;
      // Rasterizer-ordered views have no Metal equivalent.
      out->ROVsSupported = FALSE;
      // Claimed at tier 1 for the same reason as tiled resources: 12_0 requires
      // it. Metal has no conservative rasterisation, so a pipeline that asks for
      // it is created with the mode forced off, which can drop sub-pixel slivers
      // on polygon edges.
      out->ConservativeRasterizationTier = D3D12_CONSERVATIVE_RASTERIZATION_TIER_1;
      out->MaxGPUVirtualAddressBitsPerResource = 48;
      // Metal has no 64KB standard swizzle layout; apps must fall back to the
      // row-major footprints we report from GetCopyableFootprints.
      out->StandardSwizzle64KBSupported = FALSE;
      out->CrossNodeSharingTier = D3D12_CROSS_NODE_SHARING_TIER_NOT_SUPPORTED;
      out->CrossAdapterRowMajorTextureSupported = FALSE;
      out->VPAndRTArrayIndexFromAnyShaderFeedingRasterizerSupportedWithoutGSEmulation = TRUE;
      out->ResourceHeapTier = D3D12_RESOURCE_HEAP_TIER_2;
      return S_OK;
    }
    case D3D12_FEATURE_D3D12_OPTIONS16: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS16))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS16 *>(pFeatureData);
      out->GPUUploadHeapSupported = FALSE;    // TODO(d3d12): gpu upload heap
      out->DynamicDepthBiasSupported = FALSE; // TODO(d3d12): ID3D12GraphicsCommandList9::RSSetDepthBias
      return S_OK;
    }
    case D3D12_FEATURE_D3D12_OPTIONS17: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS17))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS17 *>(pFeatureData);
      // Metal samplers only accept normalized coordinates, and there is no
      // manual write tracking: the encoder boundary is the only place where
      // resource state transitions are materialized.
      out->NonNormalizedCoordinateSamplersSupported = FALSE;
      out->ManualWriteTrackingResourceSupported = FALSE;
      return S_OK;
    }
    case D3D12_FEATURE_D3D12_OPTIONS18: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS18))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS18 *>(pFeatureData);
      // Render passes are accepted (tier 0) and never invalidate the command
      // list, so the render pass API is usable as advertised.
      out->RenderPassesValid = TRUE;
      return S_OK;
    }
    case D3D12_FEATURE_D3D12_OPTIONS2: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS2))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS2 *>(pFeatureData);
      out->DepthBoundsTestSupported = FALSE;
      out->ProgrammableSamplePositionsTier = D3D12_PROGRAMMABLE_SAMPLE_POSITIONS_TIER_NOT_SUPPORTED;
      return S_OK;
    }
    case D3D12_FEATURE_D3D12_OPTIONS3: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS3))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS3 *>(pFeatureData);
      out->CastingFullyTypedFormatSupported = TRUE;
      out->BarycentricsSupported = FALSE;
      out->CopyQueueTimestampQueriesSupported = FALSE;
      out->ViewInstancingTier = D3D12_VIEW_INSTANCING_TIER_NOT_SUPPORTED;
      // DIRECT + BUNDLE + COPY + COMPUTE
      out->WriteBufferImmediateSupportFlags = (D3D12_COMMAND_LIST_SUPPORT_FLAGS)0xF;
      return S_OK;
    }
    case D3D12_FEATURE_D3D12_OPTIONS1: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS1))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS1 *>(pFeatureData);
      // airconv already lowers all SM6.0 wave intrinsics onto air.simd_* /
      // air.quad_shuffle* (see dxil_converter_base.cpp: EmitReadLaneAt,
      // EmitQuadOp, CreateSIMDAllAny, CreateSIMDIsFirst, CreateSIMDBallot,
      // CreateSIMDBroadcastFirst, CreateSIMDOp). Only aggregate the capability
      // here instead of forcing every title onto the non-wave fallback path.
      // 64-bit wave ops are explicitly rejected by the converter, hence
      // Int64ShaderOps stays FALSE.
      out->WaveOps = TRUE;
      // Apple GPUs execute 32 threads per SIMD-group; the exact value is also
      // queried at runtime by the shader (air: get_simdgroup_size).
      out->WaveLaneCountMin = 32;
      out->WaveLaneCountMax = 32;
      out->TotalLaneCount = 1024;
      // If CheckFeatureSupport succeeds this value will always be true.
      out->ExpandedComputeResourceStates = TRUE;
      out->Int64ShaderOps = FALSE;
      return S_OK;
    }
    case D3D12_FEATURE_D3D12_OPTIONS12: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS12))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS12 *>(pFeatureData);
      out->RelaxedFormatCastingSupported = FALSE;
      // Enhanced barriers are claimed: Barrier() is implemented (see
      // d3d12_command_list.cpp) by collapsing each group into one coarse Metal
      // memory barrier plus a pending encoder split for texture groups, which is
      // over-synchronised but never under-synchronised. Layouts are ignored for
      // the same reason legacy states already are: a Metal texture has no layout
      // to transition, attachments declare theirs through the render pass.
      // Nothing here validates barrier usage the way the D3D12 debug layer does.
      out->EnhancedBarriersSupported = TRUE;
      out->MSPrimitivesPipelineStatisticIncludesCulledPrimitives = D3D12_TRI_STATE_FALSE;
      return S_OK;
    }
    case D3D12_FEATURE_D3D12_OPTIONS4: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS4))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS4 *>(pFeatureData);
      out->MSAA64KBAlignedTextureSupported = TRUE;
      out->Native16BitShaderOpsSupported = TRUE;
      // TODO(d3d12): revise when d3d12 shared resource is implemented
      out->SharedResourceCompatibilityTier = D3D12_SHARED_RESOURCE_COMPATIBILITY_TIER_0;
      return S_OK;
    }
    case D3D12_FEATURE_D3D12_OPTIONS7: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS7))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS7 *>(pFeatureData);
      out->MeshShaderTier = D3D12_MESH_SHADER_TIER_NOT_SUPPORTED;
      out->SamplerFeedbackTier = D3D12_SAMPLER_FEEDBACK_TIER_NOT_SUPPORTED;
      return S_OK;
    }
    case D3D12_FEATURE_SHADER_CACHE: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_SHADER_CACHE))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_SHADER_CACHE *>(pFeatureData);
      out->SupportFlags =
          D3D12_SHADER_CACHE_SUPPORT_AUTOMATIC_INPROC_CACHE | D3D12_SHADER_CACHE_SUPPORT_AUTOMATIC_DISK_CACHE;
      return S_OK;
    }
    case D3D12_FEATURE_FORMAT_SUPPORT: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_FORMAT_SUPPORT))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_FORMAT_SUPPORT *>(pFeatureData);

      if (out->Format == DXGI_FORMAT_UNKNOWN) {
        out->Support1 = D3D12_FORMAT_SUPPORT1_BUFFER;
        out->Support2 = {};
        return S_OK;
      }

      MTL_DXGI_FORMAT_DESC metal_format;
      if (FAILED(MTLQueryDXGIFormat(GetMTLDevice(), out->Format, metal_format))) {
        // Metal has no equivalent pixel format at all, so nothing can be done
        // with a resource in this format.
        out->Support1 = D3D12_FORMAT_SUPPORT1_NONE;
        out->Support2 = D3D12_FORMAT_SUPPORT2_NONE;
        return S_OK;
      }

      // Mirrors d3d11 CheckFormatSupport so that both frontends answer the same
      // way, and only adds the bits D3D12 has on top of D3D11.
      D3D12_FORMAT_SUPPORT1 support1 = D3D12_FORMAT_SUPPORT1_NONE;
      D3D12_FORMAT_SUPPORT2 support2 = D3D12_FORMAT_SUPPORT2_NONE;

      if (metal_format.PixelFormat) {
        // Every graphics and compute kernel can read or sample a texture with
        // any pixel format.
        support1 |= D3D12_FORMAT_SUPPORT1_SHADER_LOAD | D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE |
                    D3D12_FORMAT_SUPPORT1_SHADER_GATHER | D3D12_FORMAT_SUPPORT1_MULTISAMPLE_LOAD |
                    D3D12_FORMAT_SUPPORT1_TEXTURE1D | D3D12_FORMAT_SUPPORT1_TEXTURE2D |
                    D3D12_FORMAT_SUPPORT1_TEXTURE3D | D3D12_FORMAT_SUPPORT1_TEXTURECUBE |
                    D3D12_FORMAT_SUPPORT1_MIP | D3D12_FORMAT_SUPPORT1_CAST_WITHIN_BIT_LAYOUT |
                    D3D12_FORMAT_SUPPORT1_BACK_BUFFER_CAST;

        if (!(metal_format.Flag &
              (MTL_DXGI_FORMAT_BC | MTL_DXGI_FORMAT_DEPTH_PLANER | MTL_DXGI_FORMAT_STENCIL_PLANER)))
          support1 |= D3D12_FORMAT_SUPPORT1_BUFFER;

        if (metal_format.Flag & MTL_DXGI_FORMAT_BACKBUFFER)
          support1 |= D3D12_FORMAT_SUPPORT1_DISPLAY;
      }

      if (metal_format.AttributeFormat)
        support1 |= D3D12_FORMAT_SUPPORT1_IA_VERTEX_BUFFER;

      if (metal_format.PixelFormat == WMTPixelFormatR32Uint || metal_format.PixelFormat == WMTPixelFormatR16Uint)
        support1 |= D3D12_FORMAT_SUPPORT1_IA_INDEX_BUFFER;

      switch (out->Format) {
      case DXGI_FORMAT_R32_FLOAT:
      case DXGI_FORMAT_R32_UINT:
      case DXGI_FORMAT_R32_SINT:
      case DXGI_FORMAT_R32G32_FLOAT:
      case DXGI_FORMAT_R32G32_UINT:
      case DXGI_FORMAT_R32G32_SINT:
      case DXGI_FORMAT_R32G32B32_FLOAT:
      case DXGI_FORMAT_R32G32B32_UINT:
      case DXGI_FORMAT_R32G32B32_SINT:
      case DXGI_FORMAT_R32G32B32A32_FLOAT:
      case DXGI_FORMAT_R32G32B32A32_UINT:
      case DXGI_FORMAT_R32G32B32A32_SINT:
        support1 |= D3D12_FORMAT_SUPPORT1_SO_BUFFER;
        break;
      default:
        break;
      }

      auto capability = GetMTLPixelFormatCapability(metal_format.PixelFormat);

      if (any_bit_set(capability & FormatCapability::Color))
        support1 |= D3D12_FORMAT_SUPPORT1_RENDER_TARGET;

      if (any_bit_set(capability & FormatCapability::Blend))
        support1 |= D3D12_FORMAT_SUPPORT1_BLENDABLE;

      if (any_bit_set(capability & FormatCapability::DepthStencil))
        support1 |= D3D12_FORMAT_SUPPORT1_DEPTH_STENCIL | D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE_COMPARISON |
                    D3D12_FORMAT_SUPPORT1_SHADER_GATHER_COMPARISON;

      if (any_bit_set(capability & FormatCapability::MSAA))
        support1 |= D3D12_FORMAT_SUPPORT1_MULTISAMPLE_RENDERTARGET;

      if (any_bit_set(capability & FormatCapability::Resolve))
        support1 |= D3D12_FORMAT_SUPPORT1_MULTISAMPLE_RESOLVE;

      if (any_bit_set(capability & FormatCapability::Write)) {
        support1 |= D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW;
        support2 |= D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD | D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE;
      }

      if (any_bit_set(capability & FormatCapability::Atomic))
        support2 |= D3D12_FORMAT_SUPPORT2_UAV_ATOMIC_ADD | D3D12_FORMAT_SUPPORT2_UAV_ATOMIC_BITWISE_OPS |
                    D3D12_FORMAT_SUPPORT2_UAV_ATOMIC_COMPARE_STORE_OR_COMPARE_EXCHANGE |
                    D3D12_FORMAT_SUPPORT2_UAV_ATOMIC_EXCHANGE | D3D12_FORMAT_SUPPORT2_UAV_ATOMIC_SIGNED_MIN_OR_MAX |
                    D3D12_FORMAT_SUPPORT2_UAV_ATOMIC_UNSIGNED_MIN_OR_MAX;

      out->Support1 = support1;
      out->Support2 = support2;
      return S_OK;
    }
    case D3D12_FEATURE_D3D12_OPTIONS5: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS5))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS5 *>(pFeatureData);
      out->SRVOnlyTiledResourceTier3 = FALSE;
      out->RenderPassesTier = D3D12_RENDER_PASS_TIER_0;
      out->RaytracingTier = D3D12_RAYTRACING_TIER_NOT_SUPPORTED;
      return S_OK;
    }
    case D3D12_FEATURE_D3D12_OPTIONS6: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS6))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS6 *>(pFeatureData);
      out->AdditionalShadingRatesSupported = FALSE;
      out->PerPrimitiveShadingRateSupportedWithViewportIndexing = FALSE;
      // Variable rate shading is not claimed, and this is a hardware statement
      // rather than a missing feature on our side:
      //  * Metal exposes no per-draw or per-primitive shading rate at all. The
      //    only related object is MTLRasterizationRateMap, and it is fixed when
      //    the render pass descriptor is built (MTLRenderPassDescriptor
      //    .rasterizationRateMap), i.e. per *pass*, not per draw — and Apple
      //    silicon builds those maps for foveation, with the rate grid quantised
      //    to sample counts, not to D3D12's 4 shading rates.
      //  * D3D12's TIER_1 needs the rate to change between draws inside one pass,
      //    which would force a render pass per draw and cost more than the VRS
      //    saves. TIER_2 needs a per-tile SRV image, which has no Metal analogue
      //    at all.
      // Claiming a tier here would make engines divide their own shading rate
      // logic by zero, so RSSetShadingRate below accepts the call and logs once.
      out->VariableShadingRateTier = D3D12_VARIABLE_SHADING_RATE_TIER_NOT_SUPPORTED;
      out->ShadingRateImageTileSize = 0;
      out->BackgroundProcessingSupported = FALSE;
      return S_OK;
    }
    case D3D12_FEATURE_D3D12_OPTIONS8: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS8))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS8 *>(pFeatureData);
      out->UnalignedBlockTexturesSupported = FALSE;
      return S_OK;
    }
    case D3D12_FEATURE_D3D12_OPTIONS9: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS9))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS9 *>(pFeatureData);
      out->MeshShaderPipelineStatsSupported = FALSE;
      out->MeshShaderSupportsFullRangeRenderTargetArrayIndex = FALSE;
      out->AtomicInt64OnTypedResourceSupported = FALSE;
      out->AtomicInt64OnGroupSharedSupported = FALSE;
      out->DerivativesInMeshAndAmplificationShadersSupported = FALSE;
      out->WaveMMATier = D3D12_WAVE_MMA_TIER_NOT_SUPPORTED;
      return S_OK;
    }
    case D3D12_FEATURE_D3D12_OPTIONS10: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS10))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS10 *>(pFeatureData);
      out->VariableRateShadingSumCombinerSupported = FALSE;
      out->MeshShaderPerPrimitiveShadingRateSupported = FALSE;
      return S_OK;
    }
    case D3D12_FEATURE_D3D12_OPTIONS11: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS11))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS11 *>(pFeatureData);
      out->AtomicInt64OnDescriptorHeapResourceSupported = FALSE;
      return S_OK;
    }
    case D3D12_FEATURE_D3D12_OPTIONS13: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS13))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS13 *>(pFeatureData);
      out->UnrestrictedBufferTextureCopyPitchSupported = FALSE;
      out->UnrestrictedVertexElementAlignmentSupported = FALSE;
      out->InvertedViewportHeightFlipsYSupported = FALSE;
      out->InvertedViewportDepthFlipsZSupported = FALSE;
      out->TextureCopyBetweenDimensionsSupported = FALSE;
      out->AlphaBlendFactorSupported = FALSE;
      return S_OK;
    }
    case D3D12_FEATURE_D3D12_OPTIONS14: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS14))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS14 *>(pFeatureData);
      out->AdvancedTextureOpsSupported = FALSE;
      // Writeable MSAA: Metal cannot bind a multisample texture as a UAV, so an
      // MSAA resource that asks for ALLOW_UNORDERED_ACCESS is created without
      // ShaderWrite (d3d12_texture.cpp strips it with a one-time warning) and
      // UAV clears/writes against it land nowhere. Creation succeeds, which is
      // what titles that only *declare* the flag need; a title that actually
      // reads those writes gets stale data.
      out->WriteableMSAATexturesSupported = TRUE;
      // The per-face half of this flag is real: FrontFace/BackFace read and write
      // masks are translated into separate Metal front/back stencil descriptors
      // (d3d12_pipeline_graphics.cpp). The other half, OMSetFrontAndBackStencilRef,
      // lives on ID3D12GraphicsCommandList8 which this build does not expose (see
      // the header note in d3d12_device.hpp), so per-face *reference values* stay
      // unreachable; engines that need them query for CL8 first.
      out->IndependentFrontAndBackStencilRefMaskSupported = TRUE;
      return S_OK;
    }
    case D3D12_FEATURE_D3D12_OPTIONS15: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS15))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS15 *>(pFeatureData);
      out->TriangleFanSupported = FALSE;
      out->DynamicIndexBufferStripCutSupported = FALSE;
      return S_OK;
    }
    case D3D12_FEATURE_EXISTING_HEAPS: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_EXISTING_HEAPS))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_EXISTING_HEAPS *>(pFeatureData);
      out->Supported = FALSE;
      return S_OK;
    }
    case D3D12_FEATURE_CROSS_NODE: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_CROSS_NODE))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_CROSS_NODE *>(pFeatureData);
      out->SharingTier = D3D12_CROSS_NODE_SHARING_TIER_NOT_SUPPORTED;
      out->AtomicShaderInstructions = FALSE;
      return S_OK;
    }
    case D3D12_FEATURE_DISPLAYABLE: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_DISPLAYABLE))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_DISPLAYABLE *>(pFeatureData);
      out->DisplayableTexture = FALSE;
      // TODO(d3d12): revise when shared resources are implemented
      out->SharedResourceCompatibilityTier = D3D12_SHARED_RESOURCE_COMPATIBILITY_TIER_0;
      return S_OK;
    }
    case D3D12_FEATURE_COMMAND_QUEUE_PRIORITY: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_COMMAND_QUEUE_PRIORITY))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_COMMAND_QUEUE_PRIORITY *>(pFeatureData);
      // Metal command queues do not expose D3D-style priorities
      out->Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
      out->PriorityForTypeIsSupported = FALSE;
      return S_OK;
    }
    case D3D12_FEATURE_PROTECTED_RESOURCE_SESSION_SUPPORT: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_PROTECTED_RESOURCE_SESSION_SUPPORT))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_PROTECTED_RESOURCE_SESSION_SUPPORT *>(pFeatureData);
      out->Support = D3D12_PROTECTED_RESOURCE_SESSION_SUPPORT_FLAG_NONE;
      return S_OK;
    }
    case D3D12_FEATURE_PROTECTED_RESOURCE_SESSION_TYPE_COUNT: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_PROTECTED_RESOURCE_SESSION_TYPE_COUNT))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_PROTECTED_RESOURCE_SESSION_TYPE_COUNT *>(pFeatureData);
      if (out->NodeIndex > 0)
        return E_INVALIDARG;
      // No protected resource session is implemented, so there is no type.
      out->Count = 0;
      return S_OK;
    }
    case D3D12_FEATURE_PROTECTED_RESOURCE_SESSION_TYPES: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_PROTECTED_RESOURCE_SESSION_TYPES))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_PROTECTED_RESOURCE_SESSION_TYPES *>(pFeatureData);
      if (out->NodeIndex > 0)
        return E_INVALIDARG;
      // The count must be zero on entry (the caller sizes the array from
      // PROTECTED_RESOURCE_SESSION_TYPE_COUNT); anything else is a driver
      // mismatch, not a supported configuration.
      if (out->Count != 0)
        return E_INVALIDARG;
      return S_OK;
    }
    case D3D12_FEATURE_SERIALIZATION: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_SERIALIZATION))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_SERIALIZATION *>(pFeatureData);
      if (out->NodeIndex > 0)
        return E_INVALIDARG;
      out->HeapSerializationTier = D3D12_HEAP_SERIALIZATION_TIER_0;
      return S_OK;
    }
    case D3D12_FEATURE_QUERY_META_COMMAND: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_QUERY_META_COMMAND))
        return E_INVALIDARG;
      // No meta command is implemented, which is what a real driver reports
      // for an unrecognized command id.
      return E_INVALIDARG;
    }
    default:
      break;
    }
    // An unknown feature enum is a caller bug, and D3D expects E_INVALIDARG
    // for it. E_NOTIMPL here used to be treated as a fatal initialisation
    // failure by several engines even though it only meant "newer than us".
    WARN("CheckFeatureSupport: unknown feature ", Feature);
    return E_INVALIDARG;
  };

  HRESULT STDMETHODCALLTYPE
  SetBackgroundProcessingMode(
      D3D12_BACKGROUND_PROCESSING_MODE Mode, D3D12_MEASUREMENTS_ACTION MeasurementsAction,
      HANDLE hEventToSignalUponCompletion, WINBOOL *pbFurtherMeasurementsDesired
  ) {
    // There is no background shader compilation to throttle or measure, so
    // every request completes immediately and no more measurements are wanted.
    if (pbFurtherMeasurementsDesired)
      *pbFurtherMeasurementsDesired = FALSE;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE
  AddToStateObject(
      const D3D12_STATE_OBJECT_DESC *pAddition, ID3D12StateObject *pStateObjectToGrowFrom, REFIID riid,
      void **ppNewStateObject
  ) {
    WARN("AddToStateObject: state objects are not supported");
    return E_NOTIMPL;
  }

  HRESULT STDMETHODCALLTYPE
  CreateProtectedResourceSession1(
      const D3D12_PROTECTED_RESOURCE_SESSION_DESC1 *pDesc, REFIID riid, void **ppSession
  ) {
    WARN("CreateProtectedResourceSession1: protected resources are not supported");
    return E_NOTIMPL;
  }

  HRESULT STDMETHODCALLTYPE
  CreateDescriptorHeap(const D3D12_DESCRIPTOR_HEAP_DESC *pDesc, REFIID riid, void **ppDescriptorHeap) {
    return dxmt::CreateDescriptorHeap(this, pDesc, riid, ppDescriptorHeap);
  };

  UINT STDMETHODCALLTYPE
  GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE DescriptorHeapType) {
    switch (DescriptorHeapType) {
    case D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV:
    case D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER:
    case D3D12_DESCRIPTOR_HEAP_TYPE_RTV:
    case D3D12_DESCRIPTOR_HEAP_TYPE_DSV:
      return 32;
    default:
      break;
    }
    return 0;
  };

  HRESULT STDMETHODCALLTYPE
  CreateRootSignature(
      UINT NodeMask, const void *pBytecode, SIZE_T BytecodeLength, REFIID riid, void **ppRootSignature
  ) {
    return dxmt::CreateRootSignature(this, NodeMask, pBytecode, BytecodeLength, riid, ppRootSignature);
  };

  void STDMETHODCALLTYPE
  CreateConstantBufferView(const D3D12_CONSTANT_BUFFER_VIEW_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor) {
    auto [Heap, Index] = GetShaderVisibleDescriptorHeap(this, Descriptor);
    if (pDesc)
      Heap->AddConstantBufferView(Index, pDesc->BufferLocation, pDesc->SizeInBytes);
    else
      Heap->AddConstantBufferView(Index, 0, 0);
  };

  void STDMETHODCALLTYPE
  CreateShaderResourceView(
      ID3D12Resource *pResource, const D3D12_SHADER_RESOURCE_VIEW_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor
  ) {
    if (!pResource) {
      auto [Heap, Index] = GetShaderVisibleDescriptorHeap(this, Descriptor);
      Heap->AddShaderResourceView(Index, pDesc);
      return;
    }
    auto d3d12res = static_cast<MTLD3D12Resource *>(pResource);
    d3d12res->CreateShaderResourceView(pDesc, Descriptor);
  };

  void STDMETHODCALLTYPE
  CreateUnorderedAccessView(
      ID3D12Resource *pResource, ID3D12Resource *pCounter, const D3D12_UNORDERED_ACCESS_VIEW_DESC *pDesc,
      D3D12_CPU_DESCRIPTOR_HANDLE Descriptor
  ) {
    if (!pResource) {
      auto [Heap, Index] = GetShaderVisibleDescriptorHeap(this, Descriptor);
      Heap->AddUnorderedAccessView(Index, pDesc);
      return;
    }
    auto d3d12res = static_cast<MTLD3D12Resource *>(pResource);
    d3d12res->CreateUnorderedAccessView(pCounter, pDesc, Descriptor);
  };

  void STDMETHODCALLTYPE
  CreateRenderTargetView(
      ID3D12Resource *pResource, const D3D12_RENDER_TARGET_VIEW_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor
  ) {
    if (!pResource) {
      auto [Heap, Index] = GetRenderTargetHeap(this, Descriptor);
      Heap->AddRenderTarget(Index, nullptr);
      return;
    }
    auto d3d12res = static_cast<MTLD3D12Resource *>(pResource);
    d3d12res->CreateRenderTargetView(pDesc, Descriptor);
  };

  void STDMETHODCALLTYPE
  CreateDepthStencilView(
      ID3D12Resource *pResource, const D3D12_DEPTH_STENCIL_VIEW_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor
  ) {
    if (!pResource) {
      auto [Heap, Index] = GetRenderTargetHeap(this, Descriptor);
      Heap->AddRenderTarget(Index, nullptr);
      return;
    }
    auto d3d12res = static_cast<MTLD3D12Resource *>(pResource);
    d3d12res->CreateDepthStencilView(pDesc, Descriptor);
  };

  void STDMETHODCALLTYPE
  CreateSampler(const D3D12_SAMPLER_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor) {
    auto [Heap, Index] = GetSamplerDescriptorHeap(this, Descriptor);
    Heap->AddSampler(Index, pDesc);
  };

  void STDMETHODCALLTYPE
  CopyDescriptors(
      UINT DstDescriptorRangeCount, const D3D12_CPU_DESCRIPTOR_HANDLE *DstDescriptorRangeOffsets,
      const UINT *DstDescriptorRangeSizes, UINT SrcDescriptorRangeCount,
      const D3D12_CPU_DESCRIPTOR_HANDLE *SrcDescriptorRangeOffsets, const UINT *SrcDescriptorRangeSizes,
      D3D12_DESCRIPTOR_HEAP_TYPE DescriptorHeapType
  ) {
    unsigned int dst_range_idx, dst_idx, src_range_idx, src_idx;
    unsigned int dst_range_size, src_range_size, copy_count;

    dst_range_idx = dst_idx = 0;
    src_range_idx = src_idx = 0;
    while (dst_range_idx < DstDescriptorRangeCount && src_range_idx < SrcDescriptorRangeCount) {
      dst_range_size = DstDescriptorRangeSizes ? DstDescriptorRangeSizes[dst_range_idx] : 1;
      src_range_size = SrcDescriptorRangeSizes ? SrcDescriptorRangeSizes[src_range_idx] : 1;

      copy_count = std::min(dst_range_size - dst_idx, src_range_size - src_idx);

      switch (DescriptorHeapType) {
      case D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV: {
        auto [DstRangeHeap, DstRangeIndex] =
            GetShaderVisibleDescriptorHeap(this, DstDescriptorRangeOffsets[dst_range_idx]);
        auto [SrcRangeHeap, SrcRangeIndex] =
            GetShaderVisibleDescriptorHeap(this, SrcDescriptorRangeOffsets[src_range_idx]);
        SrcRangeHeap->CopyDescriptors(SrcRangeIndex + src_idx, DstRangeHeap, DstRangeIndex + dst_idx, copy_count);
        break;
      }

      case D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER: {
        auto [DstRangeHeap, DstRangeIndex] = GetSamplerDescriptorHeap(this, DstDescriptorRangeOffsets[dst_range_idx]);
        auto [SrcRangeHeap, SrcRangeIndex] = GetSamplerDescriptorHeap(this, SrcDescriptorRangeOffsets[src_range_idx]);
        SrcRangeHeap->CopyDescriptors(SrcRangeIndex + src_idx, DstRangeHeap, DstRangeIndex + dst_idx, copy_count);
        break;
      }
      case D3D12_DESCRIPTOR_HEAP_TYPE_RTV:
      case D3D12_DESCRIPTOR_HEAP_TYPE_DSV: {
        auto [DstRangeHeap, DstRangeIndex] = GetRenderTargetHeap(this, DstDescriptorRangeOffsets[dst_range_idx]);
        auto [SrcRangeHeap, SrcRangeIndex] = GetRenderTargetHeap(this, SrcDescriptorRangeOffsets[src_range_idx]);
        SrcRangeHeap->CopyDescriptors(SrcRangeIndex + src_idx, DstRangeHeap, DstRangeIndex + dst_idx, copy_count);
        break;
      }
      default:
        return;
      }

      dst_idx += copy_count;
      src_idx += copy_count;

      if (dst_idx >= dst_range_size) {
        ++dst_range_idx;
        dst_idx = 0;
      }
      if (src_idx >= src_range_size) {
        ++src_range_idx;
        src_idx = 0;
      }
    }
  };

  void STDMETHODCALLTYPE
  CopyDescriptorsSimple(
      UINT DescriptorCount, const D3D12_CPU_DESCRIPTOR_HANDLE DstDescriptorRangeOffset,
      const D3D12_CPU_DESCRIPTOR_HANDLE SrcDescriptorRangeOffset, D3D12_DESCRIPTOR_HEAP_TYPE DescriptorHeapType
  ) {
    CopyDescriptors(
        1, &DstDescriptorRangeOffset, &DescriptorCount, 1, &SrcDescriptorRangeOffset, &DescriptorCount,
        DescriptorHeapType
    );
  };

  D3D12_RESOURCE_ALLOCATION_INFO *STDMETHODCALLTYPE
  GetResourceAllocationInfo(
      D3D12_RESOURCE_ALLOCATION_INFO *__ret, UINT VisibleMask, UINT ResourceDestCount, const D3D12_RESOURCE_DESC *pDescs
  ) {
    return GetResourceAllocationInfo1(__ret, VisibleMask, ResourceDestCount, pDescs, nullptr);
  };

  D3D12_HEAP_PROPERTIES *STDMETHODCALLTYPE
  GetCustomHeapProperties(D3D12_HEAP_PROPERTIES *__ret, UINT NodeMask, D3D12_HEAP_TYPE HeapType) {
    __ret->Type = D3D12_HEAP_TYPE_CUSTOM;
    __ret->CreationNodeMask = 1;
    __ret->VisibleNodeMask = 1;
    switch (HeapType) {
    case D3D12_HEAP_TYPE_DEFAULT:
      __ret->CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE;
      __ret->MemoryPoolPreference = advertise_numa_ ? D3D12_MEMORY_POOL_L1 : D3D12_MEMORY_POOL_L0;
      break;
    case D3D12_HEAP_TYPE_UPLOAD:
      __ret->CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE;
      __ret->MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
      break;
    case D3D12_HEAP_TYPE_READBACK:
      __ret->CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
      __ret->MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
      break;
    default:
      E_INVALIDARG;
    }

    return __ret;
  };

  HRESULT STDMETHODCALLTYPE
  CreateCommittedResource(
      const D3D12_HEAP_PROPERTIES *pHeapProps, D3D12_HEAP_FLAGS HeapFlags, const D3D12_RESOURCE_DESC *pDesc,
      D3D12_RESOURCE_STATES InitialState, const D3D12_CLEAR_VALUE *OptimizedClearValue, REFIID riid, void **ppResource
  ) {
    InitReturnPtr(ppResource);
    HRESULT hr = S_OK;
    hr = ValidateHeapProperties(pHeapProps, HeapFlags, advertise_numa_);
    if (FAILED(hr))
      return hr;
    hr = ValidateResourceDescs(pDesc, pHeapProps);
    if (FAILED(hr))
      return hr;
    hr = ValidateResourceStates(InitialState, pHeapProps);
    if (FAILED(hr))
      return hr;
    switch (pDesc->Dimension) {
    case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
    case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
    case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
      return CreateCommittedTexture(
          this, pHeapProps, HeapFlags, pDesc, InitialState, OptimizedClearValue, riid, ppResource
      );
    case D3D12_RESOURCE_DIMENSION_BUFFER:
      return CreateCommittedBuffer(
          this, pHeapProps, HeapFlags, pDesc, InitialState, OptimizedClearValue, riid, ppResource
      );
    default:
      break;
    }
    return E_INVALIDARG;
  };

  HRESULT STDMETHODCALLTYPE
  CreateHeap(const D3D12_HEAP_DESC *pDesc, REFIID riid, void **ppHeap) {
    HRESULT hr = S_OK;
    hr = ValidateHeapProperties(&pDesc->Properties, pDesc->Flags, advertise_numa_);
    if (FAILED(hr))
      return hr;
    return dxmt::CreateHeap(this, pDesc, riid, ppHeap);
  };

  HRESULT STDMETHODCALLTYPE
  CreatePlacedResource(
      ID3D12Heap *pHeap, UINT64 Offset, const D3D12_RESOURCE_DESC *pDesc, D3D12_RESOURCE_STATES InitialState,
      const D3D12_CLEAR_VALUE *OptimizedClearValue, REFIID riid, void **ppResource
  ) {
    InitReturnPtr(ppResource);
    if (!pHeap)
      return E_INVALIDARG;
    auto d3d12heap = static_cast<MTLD3D12Heap *>(pHeap);
    auto heap_desc = d3d12heap->GetDesc();
    HRESULT hr = S_OK;
    hr = ValidateHeapProperties(&heap_desc.Properties, heap_desc.Flags, advertise_numa_);
    if (FAILED(hr))
      return hr;
    hr = ValidateResourceDescs(pDesc, &heap_desc.Properties);
    if (FAILED(hr))
      return hr;
    hr = ValidateResourceStates(InitialState, &heap_desc.Properties);
    if (FAILED(hr))
      return hr;
    switch (pDesc->Dimension) {
    case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
    case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
    case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
      return CreatePlacedTexture(this, d3d12heap, Offset, pDesc, InitialState, OptimizedClearValue, riid, ppResource);
    case D3D12_RESOURCE_DIMENSION_BUFFER:
      return CreatePlacedBuffer(this, d3d12heap, Offset, pDesc, InitialState, OptimizedClearValue, riid, ppResource);
    default:
      break;
    }
    return E_INVALIDARG;
  };

  HRESULT STDMETHODCALLTYPE
  CreateReservedResource(
      const D3D12_RESOURCE_DESC *pDesc, D3D12_RESOURCE_STATES InitialState,
      const D3D12_CLEAR_VALUE *OptimizedClearValue, REFIID riid, void **resource
  ) {
    // Tiled resources are emulated as fully resident: there is no page table,
    // so a reserved resource is allocated as a committed one and every tile is
    // mapped from the start. UpdateTileMappings is accepted and does nothing,
    // and CopyTiles cannot be used as a tile-pool save/restore channel.
    if (pDesc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
      // Reserved buffers are illegal in D3D12 itself.
      InitReturnPtr(resource);
      return E_INVALIDARG;
    }
    D3D12_HEAP_PROPERTIES heap = {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap.CreationNodeMask = 1;
    heap.VisibleNodeMask = 1;
    return CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, pDesc, InitialState, OptimizedClearValue,
                                   riid, resource);
  };

  /* ---------- ID3D12Device8 ---------- */

  D3D12_RESOURCE_ALLOCATION_INFO *STDMETHODCALLTYPE
  GetResourceAllocationInfo2(
      D3D12_RESOURCE_ALLOCATION_INFO *__ret, UINT VisibleMask, UINT NumResourceDescs,
      const D3D12_RESOURCE_DESC1 *pResourceDescs, D3D12_RESOURCE_ALLOCATION_INFO1 *pResourceAllocationInfo1
  ) {
    if (!NumResourceDescs) {
      *__ret = {};
      return __ret;
    }
    // The only difference to GetResourceAllocationInfo1 is the descriptor
    // type: D3D12_RESOURCE_DESC1 carries SamplerFeedbackMipRegion, which the
    // backend has no use for. Convert first so both entry points agree on
    // alignment, size and the per-resource offsets in
    // pResourceAllocationInfo1.
    std::vector<D3D12_RESOURCE_DESC> descs(NumResourceDescs);
    for (UINT i = 0; i < NumResourceDescs; i++)
      descs[i] = ConvertResourceDesc1(pResourceDescs[i]);
    return GetResourceAllocationInfo1(
        __ret, VisibleMask, NumResourceDescs, descs.data(), pResourceAllocationInfo1
    );
  }

  HRESULT STDMETHODCALLTYPE
  CreateCommittedResource2(
      const D3D12_HEAP_PROPERTIES *pHeapProperties, D3D12_HEAP_FLAGS HeapFlags, const D3D12_RESOURCE_DESC1 *pDesc,
      D3D12_RESOURCE_STATES InitialResourceState, const D3D12_CLEAR_VALUE *pOptimizedClearValue,
      ID3D12ProtectedResourceSession *pProtectedSession, REFIID riidResource, void **ppvResource
  ) {
    if (pProtectedSession)
      WARN("CreateCommittedResource2: protected resources are not supported, ignoring the session");
    auto desc = ConvertResourceDesc1(*pDesc);
    return CreateCommittedResource(
        pHeapProperties, HeapFlags, &desc, InitialResourceState, pOptimizedClearValue, riidResource, ppvResource
    );
  }

  HRESULT STDMETHODCALLTYPE
  CreatePlacedResource1(
      ID3D12Heap *pHeap, UINT64 HeapOffset, const D3D12_RESOURCE_DESC1 *pDesc, D3D12_RESOURCE_STATES InitialState,
      const D3D12_CLEAR_VALUE *pOptimizedClearValue, REFIID riid, void **ppvResource
  ) {
    auto desc = ConvertResourceDesc1(*pDesc);
    return CreatePlacedResource(pHeap, HeapOffset, &desc, InitialState, pOptimizedClearValue, riid, ppvResource);
  }

  void STDMETHODCALLTYPE CreateSamplerFeedbackUnorderedAccessView(
      ID3D12Resource *pTargetedResource, ID3D12Resource *pFeedbackResource, D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor
  ) {
    WARN("CreateSamplerFeedbackUnorderedAccessView: sampler feedback is not supported, ignoring");
  }

  void STDMETHODCALLTYPE GetCopyableFootprints1(
      const D3D12_RESOURCE_DESC1 *pResourceDesc, UINT FirstSubresource, UINT NumSubresources, UINT64 BaseOffset,
      D3D12_PLACED_SUBRESOURCE_FOOTPRINT *pLayouts, UINT *pNumRows, UINT64 *pRowSizeInBytes, UINT64 *pTotalBytes
  ) {
    auto desc = ConvertResourceDesc1(*pResourceDesc);
    GetCopyableFootprints(
        &desc, FirstSubresource, NumSubresources, BaseOffset, pLayouts, pNumRows, pRowSizeInBytes, pTotalBytes
    );
  }

  /* ---------- ID3D12Device9 ---------- */

  HRESULT STDMETHODCALLTYPE
  CreateShaderCacheSession(const D3D12_SHADER_CACHE_SESSION_DESC *pDesc, REFIID riid, void **ppvSession) {
    InitReturnPtr(ppvSession);
    if (!pDesc)
      return E_INVALIDARG;
    auto session = Com(new MTLD3D12ShaderCacheSessionImpl(this, *pDesc));
    return session->QueryInterface(riid, ppvSession);
  }

  HRESULT STDMETHODCALLTYPE
  ShaderCacheControl(D3D12_SHADER_CACHE_KIND_FLAGS Kinds, D3D12_SHADER_CACHE_CONTROL_FLAGS Control) {
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE
  CreateCommandQueue1(const D3D12_COMMAND_QUEUE_DESC *pDesc, REFIID CreatorID, REFIID riid, void **ppCommandQueue) {
    return CreateCommandQueue(pDesc, riid, ppCommandQueue);
  }

  /* ---------- ID3D12Device10 ---------- */

  HRESULT STDMETHODCALLTYPE
  CreateCommittedResource3(
      const D3D12_HEAP_PROPERTIES *pHeapProperties, D3D12_HEAP_FLAGS HeapFlags, const D3D12_RESOURCE_DESC1 *pDesc,
      D3D12_BARRIER_LAYOUT InitialLayout, const D3D12_CLEAR_VALUE *pOptimizedClearValue,
      ID3D12ProtectedResourceSession *pProtectedSession, UINT32 NumCastableFormats, DXGI_FORMAT *pCastableFormats,
      REFIID riidResource, void **ppvResource
  ) {
    if (pProtectedSession)
      WARN("CreateCommittedResource3: protected resources are not supported, ignoring the session");
    if (NumCastableFormats)
      WARN("CreateCommittedResource3: castable formats are not supported, ignoring");
    auto desc = ConvertResourceDesc1(*pDesc);
    return CreateCommittedResource(
        pHeapProperties, HeapFlags, &desc, LayoutToResourceState(InitialLayout), pOptimizedClearValue, riidResource,
        ppvResource
    );
  }

  HRESULT STDMETHODCALLTYPE
  CreatePlacedResource2(
      ID3D12Heap *pHeap, UINT64 HeapOffset, const D3D12_RESOURCE_DESC1 *pDesc, D3D12_BARRIER_LAYOUT InitialLayout,
      const D3D12_CLEAR_VALUE *pOptimizedClearValue, UINT32 NumCastableFormats, DXGI_FORMAT *pCastableFormats,
      REFIID riid, void **ppvResource
  ) {
    if (NumCastableFormats)
      WARN("CreatePlacedResource2: castable formats are not supported, ignoring");
    auto desc = ConvertResourceDesc1(*pDesc);
    return CreatePlacedResource(
        pHeap, HeapOffset, &desc, LayoutToResourceState(InitialLayout), pOptimizedClearValue, riid, ppvResource
    );
  }

  HRESULT STDMETHODCALLTYPE
  CreateReservedResource2(
      const D3D12_RESOURCE_DESC *pDesc, D3D12_BARRIER_LAYOUT InitialLayout,
      const D3D12_CLEAR_VALUE *pOptimizedClearValue, ID3D12ProtectedResourceSession *pProtectedSession,
      UINT32 NumCastableFormats, DXGI_FORMAT *pCastableFormats, REFIID riid, void **ppvResource
  ) {
    // Same emulation as CreateReservedResource.
    return CreateReservedResource(pDesc, LayoutToResourceState(InitialLayout), pOptimizedClearValue, riid, ppvResource);
  }

  /**
   * \brief Process-wide table behind `CreateSharedHandle` / `OpenSharedHandle`.
   *
   * A Metal resource cannot be handed to another process the way a D3D12 shared
   * handle can, but the dominant use of the API inside one process is to obtain a
   * second reference to a resource, a heap or a fence (D3D11On12 interop, engines
   * that share a swap chain image between devices). Keeping a strong reference in a
   * table and handing back a synthetic handle covers that case exactly.
   *
   * The handle value carries a magic in the high bits so that a stray `CloseHandle`
   * cannot hit a real kernel object, and `OpenSharedHandle` rejects anything that
   * does not match.
   */
  HRESULT STDMETHODCALLTYPE
  CreateSharedHandle(
      ID3D12DeviceChild *object, const SECURITY_ATTRIBUTES *attributes, DWORD access, const WCHAR *name, HANDLE *handle
  ) {
    if (!handle)
      return E_POINTER;
    *handle = nullptr;
    if (!object)
      return E_INVALIDARG;

    /* A resource created with D3D12_HEAP_FLAG_SHARED has a real KMT allocation
     * behind it, so it can be handed out as a genuine NT handle that another
     * process opens through OpenSharedHandle. Anything else stays in the
     * in-process table below. */
    if (auto *resource = dynamic_cast<MTLD3D12Resource *>(object); resource && resource->shared_global_) {
      OBJECT_ATTRIBUTES object_attributes = {};
      object_attributes.Length = sizeof(object_attributes);
      object_attributes.SecurityDescriptor = const_cast<SECURITY_ATTRIBUTES *>(attributes);

      WCHAR buffer[MAX_PATH];
      UNICODE_STRING name_str = {};
      if (name) {
        DWORD session = 0;
        ProcessIdToSessionId(GetCurrentProcessId(), &session);
        const int prefix = swprintf(buffer, MAX_PATH, L"\\Sessions\\%u\\BaseNamedObjects\\", session);
        const DWORD name_len = wcslen(name);
        memcpy(buffer + prefix, name, (name_len + 1) * sizeof(WCHAR));
        name_str.Length = (prefix + name_len) * sizeof(WCHAR);
        name_str.MaximumLength = name_str.Length + sizeof(WCHAR);
        name_str.Buffer = buffer;
        object_attributes.ObjectName = &name_str;
        object_attributes.Attributes = OBJ_CASE_INSENSITIVE;
      }

      D3DKMT_HANDLE kmt_object = resource->shared_global_;
      if (!D3DKMTShareObjects(1, &kmt_object, &object_attributes, access, handle)) {
        WriteSharedRecord(name, resource);
        return S_OK;
      }
      /**
      Wine exposes no schannel object for a Metal allocation, so on macOS the KMT
      route fails even though the resource itself is perfectly shareable. Fall
      through to the in-process table: the mach port registered in the bootstrap
      server plus the by-name record is what actually carries the resource to
      another process, and this handle only has to resolve in this one.
      */
      WARN("CreateSharedHandle: D3DKMTShareObjects unavailable, using the name-based export");
      *handle = nullptr;
    }

    auto entry = Com<ID3D12DeviceChild>::queryFrom(object);
    if (!entry)
      return E_INVALIDARG;

    auto &table = SharedHandleTableInstance();
    std::lock_guard<std::mutex> lock(table.mutex);
    auto token = table.next_token++;
    table.objects.emplace(token, std::move(entry));
    if (name) {
      table.names[name] = token;
      WriteSharedRecord(name, dynamic_cast<MTLD3D12Resource *>(object));
    }
    *handle = SharedHandleFromToken(token);
    return S_OK;
  };

  HRESULT STDMETHODCALLTYPE
  OpenSharedHandle(HANDLE handle, REFIID riid, void **object) {
    if (!object)
      return E_POINTER;
    *object = nullptr;

    uint64_t token;
    if (TokenFromSharedHandle(handle, token)) {
      auto &table = SharedHandleTableInstance();
      std::lock_guard<std::mutex> lock(table.mutex);
      auto it = table.objects.find(token);
      if (it == table.objects.end())
        return E_INVALIDARG;
      return it->second->QueryInterface(riid, object);
    }

    if (!local_kmt_ || !handle)
      return E_INVALIDARG;

    D3D12SharedResourceData runtime = {};
    D3DKMT_QUERYRESOURCEINFO query = {};
    query.hDevice = local_kmt_;
    query.hGlobalShare = reinterpret_cast<uintptr_t>(handle);
    query.pPrivateRuntimeData = &runtime;
    query.PrivateRuntimeDataSize = sizeof(runtime);
    if (D3DKMTQueryResourceInfo(&query))
      return E_INVALIDARG;
    if (query.PrivateRuntimeDataSize != sizeof(runtime) || runtime.api_marker != kD3D12SharedApiMarker) {
      WARN("OpenSharedHandle: handle does not describe a D3D12 shared resource");
      return E_INVALIDARG;
    }
    if (runtime.dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
      /* Buffers travel as a file mapping and are opened by name; a KMT global
       * handle for one has no Metal equivalent to import. */
      WARN("OpenSharedHandle: shared buffers can only be opened by name");
      return E_INVALIDARG;
    }

    D3DDDI_OPENALLOCATIONINFO2 allocation = {};
    D3DKMT_OPENRESOURCE open = {};
    open.hDevice = local_kmt_;
    open.hGlobalShare = reinterpret_cast<uintptr_t>(handle);
    open.NumAllocations = 1;
    open.pOpenAllocationInfo2 = &allocation;
    open.pPrivateRuntimeData = &runtime;
    open.PrivateRuntimeDataSize = query.PrivateRuntimeDataSize;
    if (D3DKMTOpenResource2(&open)) {
      WARN("OpenSharedHandle: D3DKMTOpenResource2 failed");
      return E_INVALIDARG;
    }

    mach_port_t port = 0;
    if (!WMTBootstrapLookUp(runtime.mach_port_name, &port)) {
      WARN("OpenSharedHandle: bootstrap lookup failed for ", runtime.mach_port_name);
      return E_INVALIDARG;
    }

    return CreateSharedTexture(
        this, &runtime.desc, port, open.hResource, runtime.mach_port_name, riid, object
    );
  };

  HRESULT STDMETHODCALLTYPE
  OpenSharedHandleByName(const WCHAR *name, DWORD access, HANDLE *handle) {
    if (!handle)
      return E_POINTER;
    *handle = nullptr;
    if (!name)
      return E_INVALIDARG;

    {
      auto &table = SharedHandleTableInstance();
      std::lock_guard<std::mutex> lock(table.mutex);
      auto it = table.names.find(name);
      if (it != table.names.end()) {
        *handle = SharedHandleFromToken(it->second);
        return S_OK;
      }
    }

    /* Another process published this name. Read the record it left behind,
     * rebuild the resource on this side, and hand back a local handle that
     * OpenSharedHandle can resolve. */
    D3D12SharedNameRecord record = {};
    if (!ReadSharedRecord(name, record)) {
      WARN("OpenSharedHandleByName: no export record for this name");
      return E_INVALIDARG;
    }

    Com<ID3D12Resource> resource;
    if (record.dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
      HANDLE mapping = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, record.export_name);
      if (!mapping) {
        WARN("OpenSharedHandleByName: OpenFileMapping failed for ", record.export_name);
        return E_INVALIDARG;
      }
      const UINT64 size = (record.desc.Width + DXMT_PAGE_SIZE - 1) / DXMT_PAGE_SIZE * DXMT_PAGE_SIZE;
      void *view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, size);
      if (!view) {
        CloseHandle(mapping);
        return E_INVALIDARG;
      }
      HRESULT hr = CreateSharedBuffer(
          this, &record.desc, view, mapping, __uuidof(ID3D12Resource), (void **)&resource
      );
      if (FAILED(hr))
        return hr;
    } else {
      mach_port_t port = 0;
      if (!WMTBootstrapLookUp(record.export_name, &port)) {
        WARN("OpenSharedHandleByName: bootstrap lookup failed for ", record.export_name);
        return E_INVALIDARG;
      }
      HRESULT hr = CreateSharedTexture(
          this, &record.desc, port, 0, record.export_name, __uuidof(ID3D12Resource), (void **)&resource
      );
      if (FAILED(hr))
        return hr;
    }

    auto shareable = Com<ID3D12DeviceChild>::queryFrom(resource.ptr());
    if (!shareable)
      return E_INVALIDARG;

    auto &table = SharedHandleTableInstance();
    std::lock_guard<std::mutex> lock(table.mutex);
    auto token = table.next_token++;
    table.objects.emplace(token, std::move(shareable));
    table.names[name] = token;
    *handle = SharedHandleFromToken(token);
    return S_OK;
  };

  HRESULT STDMETHODCALLTYPE
  MakeResident(UINT ObjectCount, ID3D12Pageable *const *objects) {
    return S_OK;
  };

  HRESULT STDMETHODCALLTYPE
  Evict(UINT ObjectCount, ID3D12Pageable *const *objects) {
    // MakeResident/Evict are residency hints. Everything dxmt allocates stays
    // resident (Metal owns the residency set), so both directions succeed
    // without touching the object. E_NOTIMPL here made engines abort their
    // budget trimming loop.
    return S_OK;
  };

  HRESULT STDMETHODCALLTYPE
  CreateFence(UINT64 InitialValue, D3D12_FENCE_FLAGS Flags, REFIID riid, void **ppFence) {
    return dxmt::CreateFence(this, InitialValue, Flags, riid, ppFence);
  };

  HRESULT STDMETHODCALLTYPE
  GetDeviceRemovedReason() {
    return S_OK;
  };

  void STDMETHODCALLTYPE GetCopyableFootprints(
      const D3D12_RESOURCE_DESC *pDesc, UINT FirstSubresource, UINT SubresourceCount, UINT64 BaseOffset,
      D3D12_PLACED_SUBRESOURCE_FOOTPRINT *pLayouts, UINT *pNumRows, UINT64 *pRowSizeInBytes, UINT64 *pTotalBytes
  ) {
    UINT64 TotalBytes = 0;
    UINT64 Offset = 0;
    UINT BlockWidth = 1;
    do {
      if (!pDesc)
        break;

      UINT PlaneCount = 1;
      UINT PerPlaneSubresources = DecomposeSubresource(*pDesc, 0);
      DXGI_FORMAT PlaneFormats[2] = {};
      UINT PlaneBytesPerTexel[2] = {};

      MTL_DXGI_FORMAT_DESC FormatDesc;

      if (pDesc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        if (pDesc->Format != DXGI_FORMAT_UNKNOWN)
          break;
        PlaneFormats[0] = DXGI_FORMAT_UNKNOWN;
        PlaneBytesPerTexel[0] = 1;
      } else {
        if (FAILED(MTLQueryDXGIFormat(GetMTLDevice(), pDesc->Format, FormatDesc)))
          break;

        if (pDesc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D && pDesc->Height != 1)
          break;

        /* A BC "texel" is a 4x4 block: the row is counted in blocks and each
           block is 8 or 16 bytes, which MTL_DXGI_FORMAT_DESC carries separately
           from BytesPerTexel (zero for BC, since there is no single texel). */
        if (FormatDesc.Flag & MTL_DXGI_FORMAT_BC) {
          BlockWidth = 4;
          FormatDesc.BytesPerTexel = FormatDesc.BlockSize;
        }

        if (FormatDesc.PlanarCount > 1) {
          assert(FormatDesc.Flag & (MTL_DXGI_FORMAT_DEPTH_PLANER | MTL_DXGI_FORMAT_STENCIL_PLANER));
          PlaneCount = FormatDesc.PlanarCount;
          PlaneFormats[0] = DXGI_FORMAT_R32_TYPELESS;
          PlaneBytesPerTexel[0] = 4;
          PlaneFormats[1] = DXGI_FORMAT_R8_TYPELESS;
          PlaneBytesPerTexel[1] = 1;
        } else {
          PlaneFormats[0] = pDesc->Format;
          PlaneBytesPerTexel[0] = FormatDesc.BytesPerTexel;
          if (PlaneBytesPerTexel[0] == 0) {
            // Format has no known texel size, so no footprint can be computed.
            ERR("GetCopyableFootprints: unknown texel size for format ", pDesc->Format);
            if (pTotalBytes)
              *pTotalBytes = 0;
            return;
          }
        }
      }

      if (pDesc->Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D)
        PerPlaneSubresources *= pDesc->DepthOrArraySize;

      if (FirstSubresource >= PerPlaneSubresources * PlaneCount ||
          SubresourceCount > PerPlaneSubresources * PlaneCount - FirstSubresource) {
        WARN("GetCopyableFootprints: subresource is out of range");
        break;
      }

      for (unsigned i = 0; i < SubresourceCount; i++) {
        auto Subresource = FirstSubresource + i;
        auto Plane = 0u, MipLevel = 0u;
        DecomposeSubresource(*pDesc, Subresource, &MipLevel, NULL, &Plane);
        auto Extent = GetResourceExtent(*pDesc, MipLevel);
        auto Width = align(Extent.right, BlockWidth);
        auto Height = align(Extent.bottom, BlockWidth);
        auto RowCount = Height / BlockWidth;
        auto Depth = Extent.back;
        auto RowSize = (Width / BlockWidth) * PlaneBytesPerTexel[Plane];
        auto RowPitch = align(RowSize, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT * PlaneCount);
        if (pLayouts) {
          pLayouts[i].Offset = BaseOffset + Offset;
          pLayouts[i].Footprint.Format = PlaneFormats[Plane];
          pLayouts[i].Footprint.Width = Width;
          pLayouts[i].Footprint.Height = Height;
          pLayouts[i].Footprint.Depth = Depth;
          pLayouts[i].Footprint.RowPitch = RowPitch;
        }
        if (pNumRows)
          pNumRows[i] = RowCount;
        if (pRowSizeInBytes)
          pRowSizeInBytes[i] = RowSize;

        auto SubresourceSize = RowPitch * (RowCount - 1) + RowSize;
        SubresourceSize =
            align(SubresourceSize, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT * PlaneCount) * (Depth - 1) + SubresourceSize;

        TotalBytes = Offset + SubresourceSize;
        Offset = align(TotalBytes, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
      }
      if (pTotalBytes)
        *pTotalBytes = TotalBytes;
      return;
    } while (0);
    for (unsigned i = 0; i < SubresourceCount; i++) {
      if (pLayouts) {
        pLayouts[i].Offset = ~0ull;
        pLayouts[i].Footprint.Format = ~(DXGI_FORMAT)0u;
        pLayouts[i].Footprint.Width = ~0u;
        pLayouts[i].Footprint.Height = ~0u;
        pLayouts[i].Footprint.Depth = ~0u;
        pLayouts[i].Footprint.RowPitch = ~0u;
      }
      if (pNumRows)
        pNumRows[i] = ~0u;
      if (pRowSizeInBytes)
        pRowSizeInBytes[i] = ~0ull;
    }
    if (pTotalBytes)
      *pTotalBytes = UINT64_MAX;
  };

  HRESULT STDMETHODCALLTYPE
  CreateQueryHeap(const D3D12_QUERY_HEAP_DESC *pDesc, REFIID riid, void **ppHeap) {
    return dxmt::CreateQueryHeap(this, pDesc, riid, ppHeap);
  };

  HRESULT STDMETHODCALLTYPE
  SetStablePowerState(WINBOOL Enable) {
    // Apple silicon has no fixed-clock mode; accepting the request keeps tools and
    // profiling helpers that gate on it from bailing out.
    if (Enable)
      DEBUG("SetStablePowerState: fixed clocks are not exposed on this device, ignoring");
    return S_OK;
  };

  HRESULT STDMETHODCALLTYPE
  CreateCommandSignature(
      const D3D12_COMMAND_SIGNATURE_DESC *pDesc, ID3D12RootSignature *pRootSignature, REFIID riid,
      void **ppCommandSignature
  ) {
    return dxmt::CreateCommandSignature(this, pDesc, pRootSignature, riid, ppCommandSignature);
  };

  void STDMETHODCALLTYPE GetResourceTiling(
      ID3D12Resource *pResource, UINT *pTotalTileCount, D3D12_PACKED_MIP_INFO *pPackedMipInfo,
      D3D12_TILE_SHAPE *pStandardTileShape, UINT *pNumSubresourceTilings, UINT FirstSubresourceTiling,
      D3D12_SUBRESOURCE_TILING *pSubresourceTilings
  ) {
    // Tiled resources are emulated -- every tile is resident -- but an
    // application still calls this to size its tile pool, so derive a
    // self-consistent 64KB geometry from the format rather than reporting
    // zeroes. The shape here is not bit-identical to what a hardware driver
    // reports for the same format; it is only required to cover the whole
    // resource with 64KB tiles, which is what a pool allocation depends on.
    if (!pResource)
      return;

    D3D12_RESOURCE_DESC desc = pResource->GetDesc();

    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
      UINT tiles = (UINT)((desc.Width + 65535ull) / 65536ull);
      if (pTotalTileCount)
        *pTotalTileCount = tiles;
      if (pPackedMipInfo)
        *pPackedMipInfo = {};
      if (pStandardTileShape)
        *pStandardTileShape = {65536, 1, 1};
      if (pNumSubresourceTilings) {
        if (*pNumSubresourceTilings && pSubresourceTilings) {
          pSubresourceTilings[0].WidthInTiles = tiles;
          pSubresourceTilings[0].HeightInTiles = 1;
          pSubresourceTilings[0].DepthInTiles = 1;
          pSubresourceTilings[0].StartTileIndexInOverallResource = 0;
          *pNumSubresourceTilings = 1;
        } else {
          *pNumSubresourceTilings = 0;
        }
      }
      return;
    }

    UINT bits_per_texel = 32;
    MTL_DXGI_FORMAT_DESC fmt = {};
    auto metal = GetMTLDevice();
    if (SUCCEEDED(MTLQueryDXGIFormat(metal, desc.Format, fmt)) && fmt.BytesPerTexel) {
      bool block_compressed = desc.Format >= DXGI_FORMAT_BC1_TYPELESS && desc.Format <= DXGI_FORMAT_BC7_UNORM_SRGB;
      bits_per_texel = block_compressed ? (UINT)(fmt.BytesPerTexel * 8u / 16u) : (UINT)(fmt.BytesPerTexel * 8u);
      if (!bits_per_texel)
        bits_per_texel = 1;
    }

    /* 64KB per tile, 64 texel rows tall, width follows from the format so the
     * row pitch stays a multiple of 256 bytes. */
    D3D12_TILE_SHAPE shape = {};
    shape.WidthInTexels = 8192u / bits_per_texel;
    if (!shape.WidthInTexels)
      shape.WidthInTexels = 1;
    shape.HeightInTexels = 64;
    shape.DepthInTexels = 1;

    const UINT mips = desc.MipLevels ? desc.MipLevels : 1;
    const UINT slices =
        desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1u : (desc.DepthOrArraySize ? desc.DepthOrArraySize : 1u);

    std::vector<D3D12_SUBRESOURCE_TILING> tilings;
    tilings.reserve((size_t)mips * slices);
    UINT total = 0;
    for (UINT slice = 0; slice < slices; slice++) {
      for (UINT mip = 0; mip < mips; mip++) {
        UINT w = (UINT)std::max<uint64_t>(1ull, desc.Width >> mip);
        UINT h = 1;
        UINT d = 1;
        if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D)
          h = std::max<UINT>(1u, desc.Height >> mip);
        if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
          d = std::max<UINT>(1u, desc.DepthOrArraySize >> mip);
        D3D12_SUBRESOURCE_TILING t = {};
        t.WidthInTiles = (w + shape.WidthInTexels - 1) / shape.WidthInTexels;
        t.HeightInTiles = (UINT16)((h + shape.HeightInTexels - 1) / shape.HeightInTexels);
        t.DepthInTiles = (UINT16)d;
        t.StartTileIndexInOverallResource = total;
        total += t.WidthInTiles * t.HeightInTiles * t.DepthInTiles;
        tilings.push_back(t);
      }
    }

    if (pTotalTileCount)
      *pTotalTileCount = total;
    if (pPackedMipInfo)
      *pPackedMipInfo = {};
    if (pStandardTileShape)
      *pStandardTileShape = shape;
    if (pNumSubresourceTilings) {
      UINT requested = *pNumSubresourceTilings;
      UINT available = (UINT)tilings.size();
      UINT count = 0;
      if (requested && FirstSubresourceTiling < available) {
        count = std::min(requested, available - FirstSubresourceTiling);
        if (pSubresourceTilings) {
          for (UINT i = 0; i < count; i++)
            pSubresourceTilings[i] = tilings[FirstSubresourceTiling + i];
        } else {
          count = 0;
        }
      }
      *pNumSubresourceTilings = count;
    }
  };

  LUID *STDMETHODCALLTYPE
  GetAdapterLuid(LUID *ret) {
    *ret = std::bit_cast<LUID>(__builtin_bswap64(adapter_->GetMTLDevice().registryID()));
    return ret;
  }

  HRESULT STDMETHODCALLTYPE
  CreatePipelineLibrary(const void *blob, SIZE_T blob_size, REFIID iid, void **lib) {
    return dxmt::CreatePipelineLibrary(this, blob, blob_size, iid, lib);
  };

  HRESULT STDMETHODCALLTYPE
  SetEventOnMultipleFenceCompletion(
      ID3D12Fence *const *pFences, const UINT64 *pValues, UINT FenceCount, D3D12_MULTIPLE_FENCE_WAIT_FLAGS Flags,
      HANDLE hEvent
  ) {
    if (!hEvent || !pFences || !pValues || !FenceCount)
      return E_INVALIDARG;

    if (FenceCount == 1)
      return pFences[0]->SetEventOnCompletion(pValues[0], hEvent);

    /**
    D3D12 waits on several fences at once; Metal has one fence per command queue and
    no combined wait. Each fence therefore gets its own manual-reset event, and a
    helper thread bridges them onto the caller's event. The wait cannot be expressed
    in terms of the caller's handle directly because the number of waits is only
    known at call time and `WaitForMultipleObjects` needs a fixed array it does not own.
    */
    auto events = std::make_unique<HANDLE[]>(FenceCount);
    for (UINT i = 0; i < FenceCount; i++) {
      events[i] = CreateEventW(nullptr, TRUE, FALSE, nullptr);
      if (!events[i]) {
        for (UINT j = 0; j < i; j++)
          CloseHandle(events[j]);
        return E_FAIL;
      }
    }

    for (UINT i = 0; i < FenceCount; i++) {
      auto hr = pFences[i]->SetEventOnCompletion(pValues[i], events[i]);
      if (FAILED(hr)) {
        for (UINT j = 0; j < FenceCount; j++)
          CloseHandle(events[j]);
        return hr;
      }
    }

    BOOL wait_all = (Flags & D3D12_MULTIPLE_FENCE_WAIT_FLAG_ANY) ? FALSE : TRUE;
    std::thread(
        [events = std::move(events), FenceCount, wait_all, hEvent]() {
          auto result = WaitForMultipleObjects(FenceCount, events.get(), wait_all, INFINITE);
          if (result != WAIT_FAILED)
            SetEvent(hEvent);
          for (UINT i = 0; i < FenceCount; i++)
            CloseHandle(events[i]);
        }
    ).detach();
    return S_OK;
  };

  HRESULT STDMETHODCALLTYPE
  SetResidencyPriority(UINT ObjectCount, ID3D12Pageable *const *pObjects, const D3D12_RESIDENCY_PRIORITY *pPriorities) {
    /**
    Metal residency sets are all-or-nothing membership without per-object priority,
    and this backend keeps every created resource resident through the device-wide
    residency set, so the requested priorities are already satisfied.
    */
    return S_OK;
  };

  HRESULT STDMETHODCALLTYPE
  CreatePipelineState(const D3D12_PIPELINE_STATE_STREAM_DESC *pDesc, REFIID riid, void **ppPipelineState) {
    const char *stream_start = reinterpret_cast<const char *>(pDesc->pPipelineStateSubobjectStream);
    const char *stream_end = stream_start + pDesc->SizeInBytes;

    D3D12_COMPUTE_PIPELINE_STATE_DESC desc_cs{};
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc_graphics{};
    {
      desc_graphics.DepthStencilState.DepthEnable = TRUE;
      desc_graphics.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
      desc_graphics.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
      desc_graphics.DepthStencilState.FrontFace.StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
      desc_graphics.DepthStencilState.FrontFace.StencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
      desc_graphics.DepthStencilState.FrontFace.StencilPassOp = D3D12_STENCIL_OP_KEEP;
      desc_graphics.DepthStencilState.FrontFace.StencilFailOp = D3D12_STENCIL_OP_KEEP;
      desc_graphics.DepthStencilState.BackFace = desc_graphics.DepthStencilState.FrontFace;
      desc_graphics.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
      desc_graphics.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
      desc_graphics.RasterizerState.DepthClipEnable = TRUE;
      desc_graphics.RasterizerState.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;
      desc_graphics.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
      desc_graphics.SampleDesc.Count = 1;
      desc_graphics.SampleDesc.Quality = 0;
      desc_graphics.SampleMask = D3D12_DEFAULT_SAMPLE_MASK;
    }

    uint32_t defined_type = 0;
    /* Engines emit the full subobject set and leave irrelevant stages null (Godot
       sends VS/AS/MS subobjects inside compute pipelines). Presence is therefore
       not the discriminator; a non-null bytecode is. */
    bool has_incompatible_shader = false;

    while (stream_start < stream_end) {
      if (stream_start + sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE) > stream_end) {
        ERR("CreatePipelineState: invalid stream");
        return E_INVALIDARG;
      }
      auto type = *reinterpret_cast<const D3D12_PIPELINE_STATE_SUBOBJECT_TYPE *>(stream_start);

      if (defined_type & (1 << type)) {
        ERR("CreatePipelineState: duplicated subobejct type ", type);
        return E_INVALIDARG;
      }
      defined_type |= (1 << type);

#define GET_STREAM_DATA(data_type)                                                                                     \
  using subobject_t = struct {                                                                                         \
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type;                                                                          \
    data_type data;                                                                                                    \
  };                                                                                                                   \
  auto subobject = reinterpret_cast<subobject_t const *>(stream_start);                                                \
  if (stream_start + sizeof(*subobject) > stream_end) {                                                                \
    ERR("CreatePipelineState: invalid stream");                                                                        \
    return E_INVALIDARG;                                                                                               \
  }                                                                                                                    \
  stream_start += align(sizeof(*subobject), sizeof(void *));

      switch (type) {
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE: {
        GET_STREAM_DATA(ID3D12RootSignature *);
        desc_cs.pRootSignature = subobject->data;
        desc_graphics.pRootSignature = subobject->data;
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS: {
        GET_STREAM_DATA(D3D12_SHADER_BYTECODE);
        desc_graphics.VS = subobject->data;
        has_incompatible_shader |= subobject->data.pShaderBytecode != nullptr;
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS: {
        GET_STREAM_DATA(D3D12_SHADER_BYTECODE);
        desc_graphics.PS = subobject->data;
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS: {
        GET_STREAM_DATA(D3D12_SHADER_BYTECODE);
        desc_graphics.DS = subobject->data;
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS: {
        GET_STREAM_DATA(D3D12_SHADER_BYTECODE);
        desc_graphics.HS = subobject->data;
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS: {
        GET_STREAM_DATA(D3D12_SHADER_BYTECODE);
        desc_graphics.GS = subobject->data;
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS: {
        GET_STREAM_DATA(D3D12_SHADER_BYTECODE);
        desc_cs.CS = subobject->data;
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT: {
        GET_STREAM_DATA(D3D12_STREAM_OUTPUT_DESC);
        desc_graphics.StreamOutput = subobject->data;
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND: {
        GET_STREAM_DATA(D3D12_BLEND_DESC);
        desc_graphics.BlendState = subobject->data;
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK: {
        GET_STREAM_DATA(UINT);
        desc_graphics.SampleMask = subobject->data;
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER: {
        GET_STREAM_DATA(D3D12_RASTERIZER_DESC);
        desc_graphics.RasterizerState = subobject->data;
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL: {
        GET_STREAM_DATA(D3D12_DEPTH_STENCIL_DESC);
        desc_graphics.DepthStencilState = subobject->data;
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT: {
        GET_STREAM_DATA(D3D12_INPUT_LAYOUT_DESC);
        desc_graphics.InputLayout = subobject->data;
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE: {
        GET_STREAM_DATA(D3D12_INDEX_BUFFER_STRIP_CUT_VALUE);
        desc_graphics.IBStripCutValue = subobject->data;
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY: {
        GET_STREAM_DATA(D3D12_PRIMITIVE_TOPOLOGY_TYPE);
        desc_graphics.PrimitiveTopologyType = subobject->data;
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS: {
        GET_STREAM_DATA(D3D12_RT_FORMAT_ARRAY);
        memcpy(desc_graphics.RTVFormats, subobject->data.RTFormats, sizeof(desc_graphics.RTVFormats));
        desc_graphics.NumRenderTargets = subobject->data.NumRenderTargets;
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT: {
        GET_STREAM_DATA(DXGI_FORMAT);
        desc_graphics.DSVFormat = subobject->data;
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC: {
        GET_STREAM_DATA(DXGI_SAMPLE_DESC);
        desc_graphics.SampleDesc = subobject->data;
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK: {
        GET_STREAM_DATA(UINT);
        desc_graphics.NodeMask = subobject->data;
        desc_cs.NodeMask = subobject->data;
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO: {
        GET_STREAM_DATA(D3D12_CACHED_PIPELINE_STATE);
        desc_graphics.CachedPSO = subobject->data;
        desc_cs.CachedPSO = subobject->data;
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS: {
        GET_STREAM_DATA(D3D12_PIPELINE_STATE_FLAGS);
        desc_graphics.Flags = subobject->data;
        desc_cs.Flags = subobject->data;
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1: {
        GET_STREAM_DATA(D3D12_DEPTH_STENCIL_DESC1);
        desc_graphics.DepthStencilState.StencilEnable = subobject->data.StencilEnable;
        desc_graphics.DepthStencilState.DepthEnable = subobject->data.DepthEnable;
        desc_graphics.DepthStencilState.DepthFunc = subobject->data.DepthFunc;
        desc_graphics.DepthStencilState.DepthWriteMask = subobject->data.DepthWriteMask;
        desc_graphics.DepthStencilState.StencilWriteMask = subobject->data.StencilWriteMask;
        desc_graphics.DepthStencilState.StencilReadMask = subobject->data.StencilReadMask;
        desc_graphics.DepthStencilState.BackFace = subobject->data.BackFace;
        desc_graphics.DepthStencilState.FrontFace = subobject->data.FrontFace;
        if (subobject->data.DepthBoundsTestEnable) {
          WARN("CreatePipelineState: ignore DepthBoundsTestEnable");
        }
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING: {
        GET_STREAM_DATA(D3D12_VIEW_INSTANCING_DESC);
        if (subobject->data.Flags) {
          WARN("CreatePipelineState: ignore ViewInstancing");
        }
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS: {
        GET_STREAM_DATA(D3D12_SHADER_BYTECODE);
        if (subobject->data.pShaderBytecode) {
          ERR("CreatePipelineState: unsupported AS");
          return E_NOTIMPL;
        }
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS: {
        GET_STREAM_DATA(D3D12_SHADER_BYTECODE);
        if (subobject->data.pShaderBytecode) {
          ERR("CreatePipelineState: unsupported MS");
          return E_NOTIMPL;
        }
        break;
      }
      default:
        ERR("CreatePipelineState: unhandled subobject type ", type);
        return E_INVALIDARG;
      }
    }

    if (desc_cs.CS.pShaderBytecode) {
      if (has_incompatible_shader) {
        ERR("CreatePipelineState: invalid compute pipeline state stream");
        return E_INVALIDARG;
      }
      return CreateComputePipelineState(&desc_cs, riid, ppPipelineState);
    }

    return CreateGraphicsPipelineState(&desc_graphics, riid, ppPipelineState);
  }

  HRESULT STDMETHODCALLTYPE
  OpenExistingHeapFromAddress(const void *pAddress, REFIID riid, void **ppHeap) {
    return E_NOTIMPL;
  }

  HRESULT STDMETHODCALLTYPE
  OpenExistingHeapFromFileMapping(HANDLE hFileMapping, REFIID riid, void **ppHeap) {
    return E_NOTIMPL;
  }

  HRESULT STDMETHODCALLTYPE
  EnqueueMakeResident(
      D3D12_RESIDENCY_FLAGS Flags, UINT NumObjects, ID3D12Pageable *const *ppObjects, ID3D12Fence *pFence,
      UINT64 FenceValue
  ) {
    // The whole allocation is always resident, so the operation completes as
    // soon as it is enqueued. The fence still has to be signalled, otherwise
    // callers that wait on it never make progress.
    if (pFence)
      return pFence->Signal(FenceValue);
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE
  CreateCommandList1(
      UINT NodeMask, D3D12_COMMAND_LIST_TYPE Type, D3D12_COMMAND_LIST_FLAGS Flags, REFIID riid, void **ppCommandList
  ) {
    InitReturnPtr(ppCommandList);
    if (Flags != D3D12_COMMAND_LIST_FLAG_NONE)
      WARN("CreateCommandList1: command list flag ", Flags, " is not supported, ignoring");
    // X1 is the "closed, no initial PSO" flavour: the device allocates an
    // allocator itself and hands back a list already in the closed state.
    Com<ID3D12CommandAllocator> allocator;
    HRESULT hr = CreateCommandAllocator(Type, __uuidof(ID3D12CommandAllocator), (void **)&allocator);
    if (FAILED(hr))
      return hr;
    hr = CreateCommandList(NodeMask, Type, allocator.ptr(), nullptr, riid, ppCommandList);
    if (FAILED(hr))
      return hr;
    static_cast<ID3D12GraphicsCommandList *>(*ppCommandList)->Close();
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE
  CreateProtectedResourceSession(const D3D12_PROTECTED_RESOURCE_SESSION_DESC *pDesc, REFIID riid, void **ppSession) {
    return E_NOTIMPL;
  }

  HRESULT STDMETHODCALLTYPE
  CreateCommittedResource1(
      const D3D12_HEAP_PROPERTIES *pHeapProps, D3D12_HEAP_FLAGS HeapFlags, const D3D12_RESOURCE_DESC *pDesc,
      D3D12_RESOURCE_STATES InitialState, const D3D12_CLEAR_VALUE *OptimizedClearValue,
      ID3D12ProtectedResourceSession *pSession, REFIID riid, void **ppResource
  ) {
    // Protected resources are reported as unsupported, and callers that still
    // pass a session get the unprotected path rather than a failed creation:
    // content protection has no Metal equivalent anyway.
    if (pSession)
      WARN("CreateCommittedResource1: protected resources are not supported, ignoring the session");
    return CreateCommittedResource(
        pHeapProps, HeapFlags, pDesc, InitialState, OptimizedClearValue, riid, ppResource
    );
  }

  HRESULT STDMETHODCALLTYPE
  CreateHeap1(const D3D12_HEAP_DESC *pDesc, ID3D12ProtectedResourceSession *pSession, REFIID riid, void **ppHeap) {
    InitReturnPtr(ppHeap);
    if (pSession)
      WARN("CreateHeap1: protected resources are not supported, ignoring the session");
    return CreateHeap(pDesc, riid, ppHeap);
  }

  HRESULT STDMETHODCALLTYPE
  CreateReservedResource1(
      const D3D12_RESOURCE_DESC *pDesc, D3D12_RESOURCE_STATES InitialState,
      const D3D12_CLEAR_VALUE *OptimizedClearValue, ID3D12ProtectedResourceSession *pSession, REFIID riid,
      void **ppResource
  ) {
    if (pSession)
      WARN("CreateReservedResource1: protected resources are not supported, ignoring the session");
    return CreateReservedResource(pDesc, InitialState, OptimizedClearValue, riid, ppResource);
  }

  D3D12_RESOURCE_ALLOCATION_INFO *STDMETHODCALLTYPE
  GetResourceAllocationInfo1(
      D3D12_RESOURCE_ALLOCATION_INFO *__ret, UINT VisibleMask, UINT ResourceDestCount,
      const D3D12_RESOURCE_DESC *pDescs, D3D12_RESOURCE_ALLOCATION_INFO1 *pAllocationInfos
  ) {
    D3D12_RESOURCE_ALLOCATION_INFO1 resource_info;
    bool has_msaa_resource = false;

    __ret->SizeInBytes = 0;
    __ret->Alignment = 1;

    for (unsigned i = 0; i < ResourceDestCount; i++) {
      const D3D12_RESOURCE_DESC *desc = &pDescs[i];
      has_msaa_resource |= desc->SampleDesc.Count > 1;

      if (desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        if (desc->Alignment && desc->Alignment != D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT) {
          DEBUG("GetResourceAllocationInfo: invalid alignment ", desc->Alignment, " for buffer resource.\n");
          goto invalid;
        }
        resource_info.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        auto size_and_align = GetMTLDevice().heapBufferSizeAndAlign(desc->Width, {});
        resource_info.SizeInBytes = size_and_align.size;
      } else {
        WMTTextureInfo texture_info;
        if (FAILED(PopulateWMTTextureInfo(GetMTLDevice(), texture_info, *desc))) {
          DEBUG("GetResourceAllocationInfo: invalid texture descriptor\n");
          goto invalid;
        }
        auto size_and_align = GetMTLDevice().heapTextureSizeAndAlign(texture_info);
        resource_info.SizeInBytes = size_and_align.size;
        resource_info.Alignment = size_and_align.align;
        auto requested_alignment = desc->Alignment              ? desc->Alignment
                                   : desc->SampleDesc.Count > 1 ? D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT
                                                                : D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        resource_info.Alignment = std::max(resource_info.Alignment, requested_alignment);
      }

      resource_info.SizeInBytes = align(resource_info.SizeInBytes, resource_info.Alignment);
      resource_info.Offset = align(__ret->SizeInBytes, resource_info.Alignment);

      if (pAllocationInfos)
        pAllocationInfos[i] = resource_info;

      __ret->SizeInBytes = resource_info.Offset + resource_info.SizeInBytes;
      __ret->Alignment = std::max(__ret->Alignment, resource_info.Alignment);
    }

    __ret->SizeInBytes = align(__ret->SizeInBytes, __ret->Alignment);
    return __ret;

  invalid:

    __ret->SizeInBytes = ~(uint64_t)0;
    __ret->Alignment = has_msaa_resource ? D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT
                                         : D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    return __ret;
  }

  HRESULT STDMETHODCALLTYPE
  CreateLifetimeTracker(ID3D12LifetimeOwner *pOwner, REFIID riid, void **ppTracker) {
    InitReturnPtr(ppTracker);
    // pOwner is only notified when a tracked state object changes lifetime
    // state, which requires DXR state objects; accepting and dropping the
    // callback is the same thing a driver without raytracing does.
    auto tracker = Com(new MTLD3D12LifetimeTrackerImpl(this));
    return tracker->QueryInterface(riid, ppTracker);
  }

  void STDMETHODCALLTYPE
  RemoveDevice() {}

  HRESULT STDMETHODCALLTYPE
  EnumerateMetaCommands(UINT *pCount, D3D12_META_COMMAND_DESC *pDescs) {
    *pCount = 0;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE
  EnumerateMetaCommandParameters(
      REFGUID id, D3D12_META_COMMAND_PARAMETER_STAGE Stage, UINT *pTotalSizeInBytes, UINT *pParameterCount,
      D3D12_META_COMMAND_PARAMETER_DESC *pParameterDescs
  ) {
    return E_NOTIMPL;
  }

  HRESULT STDMETHODCALLTYPE
  CreateMetaCommand(
      REFGUID id, UINT NodeMask, const void *pCreationParameters, SIZE_T SizeInBytes, REFIID riid, void **ppCommand
  ) {
    return DXGI_ERROR_UNSUPPORTED;
  }

  HRESULT STDMETHODCALLTYPE
  CreateStateObject(const D3D12_STATE_OBJECT_DESC *pDesc, REFIID riid, void **ppStateObject) {
    return E_NOTIMPL;
  }

  void STDMETHODCALLTYPE
  GetRaytracingAccelerationStructurePrebuildInfo(
      const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS *pDesc,
      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO *pInfo
  ) {}

  D3D12_DRIVER_MATCHING_IDENTIFIER_STATUS STDMETHODCALLTYPE
  CheckDriverMatchingIdentifier(
      D3D12_SERIALIZED_DATA_TYPE Type, const D3D12_SERIALIZED_DATA_DRIVER_MATCHING_IDENTIFIER *pIdentifier
  ) {
    return D3D12_DRIVER_MATCHING_IDENTIFIER_UNRECOGNIZED;
  }

  WMT::ResidencySet
  GetGlobalResidencySet() {
    return residency_set_;
  };

  HRESULT
  RegisterResidency(WMT::Allocation allocation) {
    std::unique_lock<dxmt::mutex> lock(residency_lock_);
    residency_set_.addAllocations(&allocation, 1);
    residency_set_.commit();
    return S_OK;
  }

  HRESULT
  UnregisterResidency(WMT::Allocation allocation) {
    std::unique_lock<dxmt::mutex> lock(residency_lock_);
    residency_set_.removeAllocations(&allocation, 1);
    residency_set_.commit();
    return S_OK;
  }

  HRESULT
  RegisterResidencyAndVA(BufferAllocation *allocation) {
    std::unique_lock<dxmt::mutex> lock(residency_lock_);
    interval_map_.emplace(allocation->gpuAddress(), allocation);
    if (allocation->flags().test(BufferAllocationFlag::AllocatedOnHeap))
      return S_OK;
    auto buffer = allocation->buffer();
    residency_set_.addAllocations(&buffer, 1);
    residency_set_.commit();
    return S_OK;
  }

  HRESULT
  UnregisterResidencyAndVA(BufferAllocation *allocation) {
    std::unique_lock<dxmt::mutex> lock(residency_lock_);
    interval_map_.erase(allocation->gpuAddress());
    if (allocation->flags().test(BufferAllocationFlag::AllocatedOnHeap))
      return S_OK;
    auto buffer = allocation->buffer();
    residency_set_.removeAllocations(&buffer, 1);
    residency_set_.commit();
    return S_OK;
  }

  BufferAllocation *
  LookupBufferByVA(D3D12_GPU_VIRTUAL_ADDRESS VA, uint64_t *pOffset) {
    std::unique_lock<dxmt::mutex> lock(residency_lock_);
    auto iter = interval_map_.upper_bound(VA);
    if (iter == interval_map_.begin()) {
      *pOffset = 0;
      return {};
    }
    --iter;
    *pOffset = VA - iter->first;
    return iter->second;
  }

  InternalCommandLibrary &
  GetLib() {
    return command_library;
  }

  MTLD3D12Resource *
  GetCounterCarrier() override {
    if (counter_carrier_)
      return reinterpret_cast<MTLD3D12Resource *>(counter_carrier_.ptr());
    D3D12_HEAP_PROPERTIES heap_props = {};
    heap_props.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap_props.CreationNodeMask = 1;
    heap_props.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = 1;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    HRESULT hr = CreateCommittedResource(
        &heap_props, D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES, &desc,
        D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&counter_carrier_)
    );
    if (FAILED(hr))
      return nullptr;
    return reinterpret_cast<MTLD3D12Resource *>(counter_carrier_.ptr());
  }

  WMT::ComputePipelineState
  GetPipelineStatisticsResolvePSO() override {
    return pso_pipeline_statistics_resolve_;
  }

  bool
  SupportsPerCommandCounterSampling() override {
    return supports_per_command_counter_sampling_;
  }

  virtual FormatCapability
  GetMTLPixelFormatCapability(WMTPixelFormat Format) final {
    Format = ORIGINAL_FORMAT(Format);
    if (!format_inspector_.textureCapabilities.contains(Format))
      return FormatCapability(0);
    return format_inspector_.textureCapabilities.at(Format);
  };

  /**
   * \brief Build the block that a null descriptor table or null root view uses.
   *
   * 4096 bytes of descriptors, every entry pointing at a 4096-byte zeroed
   * buffer. Metal returns zero for out-of-bounds buffer reads, so binding a null
   * resource yields zeros instead of a fault, which is the closest thing to the
   * D3D12 "null resource" contract this backend can offer.
   */
  void
  InitNullResourceBlock() {
    constexpr uint64_t kBlockSize = 4096;
    auto metal_device = GetMTLDevice();
    Flags<BufferAllocationFlag> flags;

    null_buffer_ = new Buffer(kBlockSize, metal_device);
    null_buffer_->rename(null_buffer_->allocate(flags));
    null_buffer_address_ = null_buffer_->current()->gpuAddress();
    RegisterResidencyAndVA(null_buffer_->current());
    memset(null_buffer_->current()->mappedMemory(0), 0, kBlockSize);

    null_descriptor_block_ = new Buffer(kBlockSize, metal_device);
    null_descriptor_block_->rename(null_descriptor_block_->allocate(flags));
    null_descriptor_address_ = null_descriptor_block_->current()->gpuAddress();
    RegisterResidencyAndVA(null_descriptor_block_->current());

    auto *entries = reinterpret_cast<uint64_t *>(null_descriptor_block_->current()->mappedMemory(0));
    const auto count = kBlockSize / 32;
    for (unsigned i = 0; i < count; i++) {
      entries[i * 4 + 0] = null_buffer_address_; /* resource pointer */
      entries[i * 4 + 1] = 0;                    /* metadata */
      entries[i * 4 + 2] = 0;                    /* counter pointer */
      entries[i * 4 + 3] = 0;
    }
  }

  uint64_t
  GetNullDescriptorAddress() override {
    return null_descriptor_address_;
  }

  uint64_t
  GetNullBufferAddress() override {
    return null_buffer_address_;
  }

  D3DKMT_HANDLE
  GetLocalD3DKMT() override {
    return local_kmt_;
  }

  WMT::Reference<WMT::BinaryArchive>
  GetPipelineArchive() override {
    return pipeline_archive_;
  }

  std::string
  GetPipelineArchivePath() override {
    return pipeline_archive_path_;
  }

  /// Shared body of the four AttachPipelineArchive overloads: every pipeline
  /// descriptor family carries the same two archive fields.
  template <typename InfoT>
  void
  AttachArchive(InfoT &info) {
    if (!pipeline_archive_lookup_count_)
      return;
    info.binary_archives_for_lookup.set(pipeline_archive_lookup_);
    info.num_binary_archives_for_lookup = pipeline_archive_lookup_count_;
    if (pipeline_archive_)
      info.binary_archive_for_serialization = pipeline_archive_.handle;
  }

  void
  AttachPipelineArchive(WMTRenderPipelineInfo &info) override {
    AttachArchive(info);
  }

  void
  AttachPipelineArchive(WMTMeshRenderPipelineInfo &info) override {
    AttachArchive(info);
  }

  void
  AttachPipelineArchive(WMTTileRenderPipelineInfo &info) override {
    AttachArchive(info);
  }

  void
  AttachPipelineArchive(WMTComputePipelineInfo &info) override {
    AttachArchive(info);
  }

  void
  AddPipelineArchiveLookup(WMT::Reference<WMT::BinaryArchive> archive) override {
    if (!archive)
      return;
    for (auto &existing : pipeline_archive_extra_) {
      if (existing.handle == archive.handle)
        return;
    }
    if (pipeline_archive_extra_.size() + 1 >= kPipelineArchiveLookupCapacity) {
      WARN("D3D12 PSO archive: lookup list is full, ignoring an additional archive");
      return;
    }
    pipeline_archive_extra_.push_back(std::move(archive));
    BuildPipelineArchiveLookup();
  }

  /// Rebuild the flat handle array Metal expects from the device archive and
  /// the extra lookup-only archives.
  void
  BuildPipelineArchiveLookup() {
    uint8_t count = 0;
    if (pipeline_archive_)
      pipeline_archive_lookup_[count++] = pipeline_archive_.handle;
    for (auto &extra : pipeline_archive_extra_) {
      if (count >= kPipelineArchiveLookupCapacity)
        break;
      pipeline_archive_lookup_[count++] = extra.handle;
    }
    pipeline_archive_lookup_count_ = count;
  }

  void
  NotePipelineArchiveEntry() override {
    if (!pipeline_archive_ || pipeline_archive_path_.empty() || pipeline_archive_broken_)
      return;
    pipeline_archive_dirty_ = true;
    pipeline_archive_total_++;
    if (++pipeline_archive_pending_ < pipeline_archive_flush_threshold_)
      return;
    pipeline_archive_pending_ = 0;
    FlushPipelineArchive();
  }

  void
  FlushPipelineArchive() override {
    if (!pipeline_archive_ || pipeline_archive_unix_path_.empty() || pipeline_archive_broken_ ||
        !pipeline_archive_dirty_)
      return;
    /**
    Serialized straight to the target. An earlier version wrote a temporary file
    and renamed it into place, which crashed the Metal driver: `MTLBinaryArchive`
    does its own file juggling around the target URL, so a second serialize to a
    sibling URL was observed to fail with "file does not exist" and then take the
    process down. A half-written archive is harmless instead: Metal rejects it at
    open time and the next run starts a fresh one.
    */
    WMT::Reference<WMT::Error> err;
    pipeline_archive_.serialize(pipeline_archive_unix_path_.c_str(), err);
    if (err) {
      WARN("D3D12 PSO archive: writing ", pipeline_archive_path_,
           " failed: ", err.description().getUTF8String(), "; retrying on the next flush");
      if (++pipeline_archive_write_failures_ >= 3) {
        WARN("D3D12 PSO archive: giving up on ", pipeline_archive_path_, " for this session");
        pipeline_archive_broken_ = true;
      }
      return;
    }
    pipeline_archive_write_failures_ = 0;
    pipeline_archive_dirty_ = false;
    DEBUG("D3D12 PSO archive: wrote ", pipeline_archive_total_, " pipelines to ", pipeline_archive_path_);
  }

  void
  InitPipelineArchive() {
    /* On by default: a title that creates thousands of pipeline states pays for
       every one of them on the first run and none of them afterwards, and the
       archive rejects itself when the GPU or OS build changes. `=0` turns it
       off, any other value relocates the file. */
    std::string path_storage;
    if (const char *configured = getenv("DXMT_D3D12_PSO_CACHE"); configured && *configured) {
      if (std::string_view(configured) == "0") {
        DEBUG("D3D12 PSO archive: disabled by DXMT_D3D12_PSO_CACHE=0");
        return;
      }
      path_storage = configured;
    } else {
      char local_app_data[MAX_PATH] = {};
      DWORD length = GetEnvironmentVariableA("LOCALAPPDATA", local_app_data, sizeof(local_app_data));
      if (!length || length >= sizeof(local_app_data)) {
        DEBUG("D3D12 PSO archive: disabled, no %LOCALAPPDATA% (set DXMT_D3D12_PSO_CACHE to enable)");
        return;
      }
      CreateDirectoryA((std::string(local_app_data) + "\\dxmt").c_str(), nullptr);
      path_storage = std::string(local_app_data) + "\\dxmt\\d3d12-pso-archive.bin";
    }
    const char *path = path_storage.c_str();

    /**
    Metal sees a Unix path. `wine_get_unix_file_name` is the only way to get one
    from the Win32 spelling the caller configured; if it is unavailable (a Wine
    build without the export) fall back to a bare name, which Metal resolves
    inside the per-user cache directory - same locality, just not where a user
    would look for it.
    */
    std::string unix_path = env::getUnixPath(path_storage);
    const bool absolute = !unix_path.empty() && unix_path[0] == '/';
    if (!absolute) {
      DEBUG("D3D12 PSO archive: no Unix path for ", path_storage,
            " (wine_get_unix_file_name unavailable), keeping the archive inside Metal's cache directory");
      unix_path = "dxmt-d3d12-pso-archive.bin";
    }

    /* Only claim "the archive was rejected" when there was an archive to reject;
       on a first run the file simply does not exist yet. */
    const bool existed = absolute && GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES;

    WMT::Reference<WMT::Error> err;
    if (existed) {
      pipeline_archive_ = GetMTLDevice().newBinaryArchive(unix_path.c_str(), err);
      if (pipeline_archive_)
        DEBUG("D3D12 PSO archive: opened existing archive ", path);
    }
    if (!pipeline_archive_) {
      if (existed) {
        if (err)
          WARN("D3D12 PSO archive: ", path, " was rejected (", err.description().getUTF8String(),
               "), which is what a GPU or OS change looks like; starting a fresh archive");
        else
          WARN("D3D12 PSO archive: ", path, " was rejected; starting a fresh archive");
      }
      WMT::Reference<WMT::Error> create_err;
      pipeline_archive_ = GetMTLDevice().newBinaryArchive(nullptr, create_err);
      if (!pipeline_archive_) {
        ERR("D3D12 PSO archive: cannot create an archive: ",
            create_err ? create_err.description().getUTF8String() : "unknown error");
        return;
      }
      DEBUG("D3D12 PSO archive: created a new archive for ", path);
    }

    pipeline_archive_path_ = path;
    pipeline_archive_unix_path_ = unix_path;
    if (const char *flush = getenv("DXMT_D3D12_PSO_CACHE_FLUSH"); flush && *flush) {
      long value = strtol(flush, nullptr, 10);
      if (value > 0)
        pipeline_archive_flush_threshold_ = static_cast<uint32_t>(value);
    }
    BuildPipelineArchiveLookup();
  }
};

HRESULT
CreateD3D12Device(IMTLDXGIAdapter *pAdapter, D3D_FEATURE_LEVEL MinimumFeatueLevel, const IID &riid, void **ppDevice) {
  auto device = Com(new MTLD3D12DeviceImpl(pAdapter, MinimumFeatueLevel));
  HRESULT hr = device->Initialize();
  if (FAILED(hr))
    return hr;
  return device->QueryInterface(riid, ppDevice);
};

} // namespace dxmt