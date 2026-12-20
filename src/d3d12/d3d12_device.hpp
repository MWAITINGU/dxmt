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

#pragma once
#include "d3d12.h"
#include <string>
#include "d3d12_command_encoder.hpp"
#include "d3d12_descriptor_heap.hpp"
#include "dxgi1_2.h"
#include "dxgi_interfaces.h"
#include "airconv_public.h"
#include "dxmt_buffer.hpp"
#include "dxmt_command.hpp"
#include "dxmt_fence.hpp"
#include "dxmt_format.hpp"
#include "dxmt_presenter.hpp"
#include "dxmt_texture.hpp"
#include "log/log.hpp"

#define IMPLEMENT_ME                                                                                                   \
  do {                                                                                                                 \
    Logger::err(str::format(__FILE__, ":", __FUNCTION__, "(", __LINE__, ") is not implemented."));                     \
    abort();                                                                                                           \
    __builtin_unreachable();                                                                                           \
  } while (0);

/*
 * This branch implements the D3D12 surface up to ID3D12Device10 /
 * ID3D12GraphicsCommandList7, which only Wine's widl-generated d3d12.h
 * declares. The vendored mingw-directx-headers submodule used by native builds
 * stops at ID3D12Device1 / ID3D12GraphicsCommandList2, so src/meson.build only
 * adds this target to cross builds. Fail loudly instead of producing a wall of
 * "unknown type" errors if someone enables it in a native build anyway.
 */
#if !defined(__ID3D12Device10_FWD_DEFINED__)
#error "dxmt/d3d12 requires ID3D12Device10 from Wine's d3d12 headers (native builds use the vendored mingw headers, which stop at ID3D12Device1)"
#endif
#if !defined(__ID3D12GraphicsCommandList7_FWD_DEFINED__)
#error "dxmt/d3d12 requires ID3D12GraphicsCommandList7 from Wine's d3d12 headers"
#endif

namespace dxmt {

class MTLD3D12GraphicsCommandList : public ID3D12GraphicsCommandList7 {
public:
  EncoderData *entry;
  size_t encoder_count;
  size_t visibility_result_count;
};

class MTLD3D12CommandAllocator : public ID3D12CommandAllocator {
public:
  virtual HRESULT STDMETHODCALLTYPE CreateCommandList(
      UINT NodeMask, D3D12_COMMAND_LIST_TYPE Type, ID3D12PipelineState *pInitialPipelineState, REFIID riid,
      void **ppCommandList
  ) = 0;
};

class MTLD3D12CommandQueue : public ID3D12CommandQueue {
public:
  virtual HRESULT Present(Presenter *presenter, ID3D12Resource *backbuffer, HANDLE hLantecyWaitable, double after) = 0;
  /**
   * Commit with no drawable attached: used by swap chains created through
   * CreateSwapChainForComposition, which have no window to present to. The
   * command buffer still has to be committed so the frame's work reaches the GPU
   * and so the latency waitable is signalled by the completion thread.
   */
  virtual HRESULT PresentOffscreen(HANDLE hLantecyWaitable, double after) = 0;
};

/**
 * Metadata that travels with a shared resource through the KMT private data.
 * `api_marker` tells a D3D12 record apart from the D3D11 one, whose layout is
 * different (and whose open path compares the size exactly).
 */
constexpr uint32_t kD3D12SharedApiMarker = 0x44313200; /* "D12\0" */

/**
 * Generate a bootstrap-server name for a shared resource's mach port. Same shape
 * as the d3d11 helper so both APIs register under distinct, equally unique names.
 */
void MakeUniqueSharedName(char (&out)[54]);

struct D3D12SharedResourceData {
  char mach_port_name[54];
  D3D12_RESOURCE_DIMENSION dimension;
  D3D12_RESOURCE_DESC desc;
  D3DKMT_HANDLE mutex_handle;
  uint32_t api_marker;
};

class MTLD3D12Resource : public ID3D12Resource {
public:
  Rc<Texture> texture;
  Rc<Buffer> buffer;

  /**
   * Set only for resources created with `D3D12_HEAP_FLAG_SHARED`. `shared_global_`
   * is the D3DKMT handle that `D3DKMTShareObjects` turns into an NT handle, and
   * `shared_resource_` is the KMT resource the allocation lives in.
   */
  D3DKMT_HANDLE shared_global_ = 0;
  D3DKMT_HANDLE shared_resource_ = 0;

  /**
   * How another process finds this resource: the bootstrap-server name of the
   * Metal texture's mach port, or the name of the file mapping a shared buffer
   * lives in. Empty for resources that are not shared.
   */
  char shared_export_name_[54] = {};

  virtual HRESULT STDMETHODCALLTYPE
  CreateShaderResourceView(const D3D12_SHADER_RESOURCE_VIEW_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor) = 0;

  virtual HRESULT STDMETHODCALLTYPE CreateUnorderedAccessView(
      ID3D12Resource *pCounter, const D3D12_UNORDERED_ACCESS_VIEW_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor
  ) = 0;

  virtual HRESULT STDMETHODCALLTYPE
  CreateRenderTargetView(const D3D12_RENDER_TARGET_VIEW_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor) = 0;

  virtual HRESULT STDMETHODCALLTYPE
  CreateDepthStencilView(const D3D12_DEPTH_STENCIL_VIEW_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor) = 0;

  virtual void STDMETHODCALLTYPE GetResourceTiling(
      UINT *TotalTileCount, D3D12_PACKED_MIP_INFO *PackedMipInfo, D3D12_TILE_SHAPE *StandardTileShape,
      UINT *SubresourceTilingCount, UINT FirstSubresourceTiling, D3D12_SUBRESOURCE_TILING *SubresourceTilings
  ) = 0;
};

class MTLD3D12Heap : public ID3D12Heap {
public:
  WMT::Reference<WMT::Heap> heap;
};

class MTLD3D12Fence : public ID3D12Fence1 {
public:
  Rc<Fence> fence;
};

class MTLD3D12RootSignature : public ID3D12RootSignature {
public:
  virtual UINT GetBlob(const void **ppBlob) = 0;

  virtual void AddRefPrivate() = 0;
  virtual void ReleasePrivate() = 0;

  uint32_t UploadQwords;
  uint32_t ParameterSlots;
  uint32_t const *SlotQwordOffsets;

  size_t NumStaticSamplers;
  uint64_t const *EncodedStaticSamplers;
};

class MTLD3D12CommandSignature : public ID3D12CommandSignature {
public:
  D3D12_INDIRECT_ARGUMENT_TYPE CommandType;
  UINT UpdateRootArguments : 1;
  UINT UpdateVertexBuffers : 1;
  UINT UpdateIndexBuffer   : 1;

  WMT::Reference<WMT::ComputePipelineState> resolver;

  virtual void AddRefPrivate() = 0;
  virtual void ReleasePrivate() = 0;
};

class MTLD3D12QueryHeap : public ID3D12QueryHeap {
public:
  WMT::Reference<WMT::Buffer> query_heap;
  uint64_t query_heap_address;
  size_t query_count;
  /**
   * Backs `D3D12_QUERY_TYPE_TIMESTAMP`. Null when the device exposes no
   * timestamp counter set, in which case timestamps read back as zero.
   */
  WMT::Reference<WMT::CounterSampleBuffer> counter_sample_buffer;
  uint64_t counter_sample_buffer_handle = 0;
  /**
   * Backs `D3D12_QUERY_TYPE_PIPELINE_STATISTICS`. Two samples per slot: the state
   * at BeginQuery and at EndQuery. Null when the device exposes no statistic
   * counter set, in which case the slots resolve to zero.
   */
  WMT::Reference<WMT::CounterSampleBuffer> statistic_sample_buffer;
  uint64_t statistic_sample_buffer_handle = 0;
};

class MTLD3D12PipelineState : public ID3D12PipelineState {
public:
  UINT IsComputePipelineState;

  static HRESULT
  InitializeShader(D3D12_SHADER_BYTECODE Bytecode, sm50_shader_t *ppShader, struct MTL_SHADER_REFLECTION *pRefl);
};

class MTLD3D12GraphicsPipelineState : public MTLD3D12PipelineState {
public:
  uint32_t slot_mask = 0;
  enum WMTTriangleFillMode fill_mode;
  enum WMTCullMode cull_mode;
  enum WMTDepthClipMode depth_clip_mode;
  enum WMTWinding winding;
  float depth_bias;
  float scole_scale;
  float depth_bias_clamp;
  uint32_t forced_sample_count;
  bool is_geometry = 0;
  bool is_tess = 0;
  uint32_t tess_threads_per_patch;

  virtual WMT::DepthStencilState GetDepthStencilState(UINT DSVPlanar, UINT DSVReadonlyFlags) = 0;

  virtual WMT::RenderPipelineState
  GetRenderPipelineVariant(D3D12_PRIMITIVE_TOPOLOGY Topology) = 0;

  virtual void AddRefPrivate() = 0;
  virtual void ReleasePrivate() = 0;
};

class MTLD3D12ComputePipelineState : public MTLD3D12PipelineState {
public:
  WMT::Reference<WMT::ComputePipelineState> pso;
  WMTSize threadgroup_size;

  virtual void AddRefPrivate() = 0;
  virtual void ReleasePrivate() = 0;
};

class MTLD3D12Device : public ID3D12Device10 {
public:
  virtual WMT::Device GetMTLDevice() = 0;

  virtual D3D_FEATURE_LEVEL GetFeatureLevel() = 0;

  virtual HRESULT GetAdapter(REFIID riid, void **ppAdapter) = 0;

  virtual WMT::ResidencySet GetGlobalResidencySet() = 0;

  virtual HRESULT RegisterResidency(WMT::Allocation allocation) = 0;

  virtual HRESULT UnregisterResidency(WMT::Allocation allocation) = 0;

  virtual HRESULT RegisterResidencyAndVA(BufferAllocation *allocation) = 0;

  virtual HRESULT UnregisterResidencyAndVA(BufferAllocation *allocation) = 0;

  /**
   * \brief Where a null descriptor table resolves to.
   *
   * D3D12 allows `Set*RootDescriptorTable` with an empty handle and
   * `Set*RootConstantBufferView` / `ShaderResourceView` / `UnorderedAccessView`
   * with address zero. A shader that indexes address zero faults, so both are
   * redirected: the descriptor block's every 32-byte entry points at a zeroed
   * buffer, and Metal returns zero for out-of-bounds buffer reads.
   */
  virtual uint64_t GetNullDescriptorAddress() = 0;

  /** \brief The zeroed buffer every null descriptor points at. */
  virtual uint64_t GetNullBufferAddress() = 0;

  virtual BufferAllocation *LookupBufferByVA(D3D12_GPU_VIRTUAL_ADDRESS VA, uint64_t *pOffset) = 0;

  virtual InternalCommandLibrary& GetLib() = 0;

  /**
   * A 1x1 R8G8B8A8 render target owned by the device, created on first use.
   *
   * It exists for one reason: a standalone timestamp (EndQuery(TIMESTAMP) with no
   * pass open) has no work to hang a counter sample on, and on Apple silicon the
   * only reliable counter sampling point is a render pass stage boundary - an
   * empty blit or compute encoder loses the sample (measured: 3/8 runs non-zero).
   * A one-attachment pass whose load action clears and whose store action is
   * dontCare costs a few microseconds and is thrown away immediately.
   */
  virtual MTLD3D12Resource *GetCounterCarrier() = 0;

  /**
   * Built from the internal `cs_pipeline_statistics_resolve` kernel; null when the
   * kernel could not be built, in which case pipeline statistics resolve to zero.
   */
  virtual WMT::ComputePipelineState GetPipelineStatisticsResolvePSO() = 0;

  /**
   * Whether counters can be sampled at a draw or dispatch boundary, i.e. exactly at
   * the call site. Apple GPUs answer no: only stage-boundary sampling is available,
   * so a sample is pinned to the start or the end of an encoder instead.
   */
  virtual bool SupportsPerCommandCounterSampling() = 0;

  virtual FormatCapability GetMTLPixelFormatCapability(WMTPixelFormat Format) = 0;

  /**
   * Device-wide `MTLBinaryArchive` that backs the PSO disk cache.
   *
   * Metal can persist compiled pipeline state into an archive and skip the
   * pipeline compilation on the next run, but only on the same GPU and the same
   * OS build; anything else makes the archive open fail, which is exactly the
   * two error conditions D3D12 has a dedicated code for (adapter not found,
   * driver version mismatch). Null when `DXMT_D3D12_PSO_CACHE` is unset.
   */
  /**
   * The KMT device handle this device was created on, zero when the adapter has
   * none (the shared-resource paths all need it).
   */
  virtual D3DKMT_HANDLE GetLocalD3DKMT() = 0;

  virtual WMT::Reference<WMT::BinaryArchive> GetPipelineArchive() = 0;

  /// Path the archive is kept at, empty when the cache is disabled.
  virtual std::string GetPipelineArchivePath() = 0;

  /**
   * Point a pipeline descriptor at the device archive: lookups go through it,
   * and pipelines that had to be compiled are appended to it.
   */
  virtual void AttachPipelineArchive(WMTRenderPipelineInfo &info) = 0;
  virtual void AttachPipelineArchive(WMTMeshRenderPipelineInfo &info) = 0;
  virtual void AttachPipelineArchive(WMTTileRenderPipelineInfo &info) = 0;
  virtual void AttachPipelineArchive(WMTComputePipelineInfo &info) = 0;

  /**
   * Register an archive that is only used for lookups, never for appending.
   * A pipeline library restored from a blob carries an archive of its own, and
   * that archive has to be consulted when the library rebuilds a pipeline from
   * its description.
   */
  virtual void AddPipelineArchiveLookup(WMT::Reference<WMT::BinaryArchive> archive) = 0;

  /// Account for one pipeline created with the archive attached; persists the
  /// archive once the pending counter crosses its threshold.
  virtual void NotePipelineArchiveEntry() = 0;

  /// Persist the archive now (finalizer, and after `Serialize`).
  virtual void FlushPipelineArchive() = 0;

  EventListener event_listener;

  WMT::Reference<WMT::DepthStencilState> default_depth_stencil_state;

  bool mesh_icb_supported;
};

HRESULT
CreateD3D12Device(IMTLDXGIAdapter *pAdapter, D3D_FEATURE_LEVEL MinimumFeatueLevel, REFIID riid, void **ppDevice);

HRESULT
CreateCommandQueue(MTLD3D12Device *pDevice, const D3D12_COMMAND_QUEUE_DESC *pDesc, REFIID riid, void **ppCommandQueue);

HRESULT
CreateCommandAllocator(MTLD3D12Device *pDevice, D3D12_COMMAND_LIST_TYPE Type, REFIID riid, void **ppCommandAllocator);

HRESULT
CreateDescriptorHeap(
    MTLD3D12Device *pDevice, const D3D12_DESCRIPTOR_HEAP_DESC *pDesc, REFIID riid, void **ppDescriptorHeap
);

HRESULT
CreateQueryHeap(MTLD3D12Device *pDevice, const D3D12_QUERY_HEAP_DESC *pDesc, REFIID riid, void **ppQueryHeap);

HRESULT CreatePipelineLibrary(
    MTLD3D12Device *pDevice, const void *pBlob, SIZE_T blob_size, REFIID riid, void **ppPipelineLibrary
);

HRESULT CreateCommittedTexture(
    MTLD3D12Device *pDevice, const D3D12_HEAP_PROPERTIES *pHeapProps, D3D12_HEAP_FLAGS HeapFlags,
    const D3D12_RESOURCE_DESC *pDesc, D3D12_RESOURCE_STATES InitialState, const D3D12_CLEAR_VALUE *OptimizedClearValue,
    REFIID riid, void **ppResource
);

HRESULT
CreatePlacedTexture(
    MTLD3D12Device *pDevice, MTLD3D12Heap *pHeap, UINT64 HeapOffset, const D3D12_RESOURCE_DESC *pDesc,
    D3D12_RESOURCE_STATES InitialState, const D3D12_CLEAR_VALUE *OptimizedClearValue, REFIID riid, void **ppResource
);

/**
 * Wrap a shared texture that another process exported: `port` is the mach port
 * looked up in the bootstrap server and `shared_resource` the KMT resource that
 * was opened for it.
 */
HRESULT
CreateSharedTexture(
    MTLD3D12Device *pDevice, const D3D12_RESOURCE_DESC *pDesc, mach_port_t port, D3DKMT_HANDLE shared_resource,
    const char *export_name, REFIID riid, void **ppResource
);

/**
 * Wrap a buffer another process exported. Metal has no shared buffer, so both
 * sides map the same named section and wrap it in place; `view` is that mapping
 * and `mapping` the handle the object closes when it goes away.
 */
HRESULT
CreateSharedBuffer(
    MTLD3D12Device *pDevice, const D3D12_RESOURCE_DESC *pDesc, void *view, void *mapping, REFIID riid,
    void **ppResource
);

HRESULT CreateCommittedBuffer(
    MTLD3D12Device *pDevice, const D3D12_HEAP_PROPERTIES *pHeapProps, D3D12_HEAP_FLAGS HeapFlags,
    const D3D12_RESOURCE_DESC *pDesc, D3D12_RESOURCE_STATES InitialState, const D3D12_CLEAR_VALUE *OptimizedClearValue,
    REFIID riid, void **ppResource
);

HRESULT
CreatePlacedBuffer(
    MTLD3D12Device *pDevice, MTLD3D12Heap *pHeap, UINT64 HeapOffset, const D3D12_RESOURCE_DESC *pDesc,
    D3D12_RESOURCE_STATES InitialState, const D3D12_CLEAR_VALUE *OptimizedClearValue, REFIID riid, void **ppResource
);

HRESULT
CreateHeap(MTLD3D12Device *pDevice, const D3D12_HEAP_DESC *pDesc, REFIID riid, void **ppHeap);

HRESULT
CreateRootSignature(
    MTLD3D12Device *pDevice, UINT NodeMask, const void *pBytecode, SIZE_T BytecodeLength, REFIID riid,
    void **ppRootSignature
);

HRESULT
CreateCommandSignature(
    MTLD3D12Device *pDevice, const D3D12_COMMAND_SIGNATURE_DESC *pDesc, ID3D12RootSignature *pRootSignature,
    REFIID riid, void **ppCommandSignature
);

HRESULT
CreateGraphicsPipelineState(
    MTLD3D12Device *pDevice, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *pDesc, REFIID riid, void **ppPipelineState
);

HRESULT
CreateComputePipelineState(
    MTLD3D12Device *pDevice, const D3D12_COMPUTE_PIPELINE_STATE_DESC *pDesc, REFIID riid, void **ppPipelineState
);

HRESULT
CreateSwapChain(
    IDXGIFactory1 *pFactory, MTLD3D12Device *pDevice, MTLD3D12CommandQueue *pQueue, HWND hWnd,
    const DXGI_SWAP_CHAIN_DESC1 *pDesc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *pFullscreenDesc,
    IDXGISwapChain1 **ppSwapChain
);

HRESULT
CreateFence(MTLD3D12Device *pDevice, UINT64 InitialValue, D3D12_FENCE_FLAGS Flags, REFIID riid, void **ppFence);

void PopulateWMTSamplerInfo(WMT::Device Device, WMTSamplerInfo &InfoOut, D3D12_STATIC_SAMPLER_DESC const &Desc);

void PopulateWMTSamplerInfo(WMT::Device Device, WMTSamplerInfo &InfoOut, D3D12_SAMPLER_DESC const &Desc);

inline std::tuple<MTLD3D12RenderTargetDescriptorHeap *, UINT>
GetRenderTargetHeap(MTLD3D12Device *pDevice, D3D12_CPU_DESCRIPTOR_HANDLE Handle) {
#ifdef DXMT_USE_EMBEDDED_HEAP_POINTER
  EMBEDDED_DESCRIPTOR_HANDLE impl(Handle);
  return {impl.extract<MTLD3D12RenderTargetDescriptorHeap>(), (UINT)impl.Descriptor};
#else
  IMPLEMENT_ME
  return {};
#endif
}

inline D3D12_CPU_DESCRIPTOR_HANDLE
GetRenderTargetDescriptor(MTLD3D12RenderTargetDescriptorHeap *pHeap, UINT Index) {
#ifdef DXMT_USE_EMBEDDED_HEAP_POINTER
  return EMBEDDED_DESCRIPTOR_HANDLE(pHeap, Index);
#else
  IMPLEMENT_ME
  return {};
#endif
}

inline std::tuple<MTLD3D12DescriptorHeap *, UINT>
GetShaderVisibleDescriptorHeap(MTLD3D12Device *pDevice, D3D12_CPU_DESCRIPTOR_HANDLE Handle) {
#ifdef DXMT_USE_EMBEDDED_HEAP_POINTER
  EMBEDDED_DESCRIPTOR_HANDLE impl(Handle);
  return {impl.extract<MTLD3D12DescriptorHeap>(), (UINT)impl.Descriptor};
#else
  IMPLEMENT_ME
  return {};
#endif
}

inline D3D12_CPU_DESCRIPTOR_HANDLE
GetShaderVisibleDescriptor(MTLD3D12DescriptorHeap *pHeap, UINT Index) {
#ifdef DXMT_USE_EMBEDDED_HEAP_POINTER
  return EMBEDDED_DESCRIPTOR_HANDLE(pHeap, Index);
#else
  IMPLEMENT_ME
  return {};
#endif
  //
}

inline std::tuple<MTLD3D12SamplerDescriptorHeap *, UINT>
GetSamplerDescriptorHeap(MTLD3D12Device *pDevice, D3D12_CPU_DESCRIPTOR_HANDLE Handle) {
#ifdef DXMT_USE_EMBEDDED_HEAP_POINTER
  EMBEDDED_DESCRIPTOR_HANDLE impl(Handle);
  return {impl.extract<MTLD3D12SamplerDescriptorHeap>(), (UINT)impl.Descriptor};
#else
  IMPLEMENT_ME
  return {};
#endif
}

inline D3D12_CPU_DESCRIPTOR_HANDLE
GetSamplerDescriptor(MTLD3D12SamplerDescriptorHeap *pHeap, UINT Index) {
#ifdef DXMT_USE_EMBEDDED_HEAP_POINTER
  return EMBEDDED_DESCRIPTOR_HANDLE(pHeap, Index);
#else
  IMPLEMENT_ME
  return {};
#endif
}

template <typename VIEW_DESC>
HRESULT ExtractEntireResourceViewDescription(const D3D12_RESOURCE_DESC &ResourceDesc, VIEW_DESC *pViewDescOut);

constexpr auto kDefaultShader4Component = 0b1'011'010'001'000;

HRESULT ValidateResourceStates(D3D12_RESOURCE_STATES State, const D3D12_HEAP_PROPERTIES *pHeapProps);

HRESULT ValidateResourceDescs(const D3D12_RESOURCE_DESC *pDesc, const D3D12_HEAP_PROPERTIES *pHeapProps);

HRESULT ValidateHeapProperties(const D3D12_HEAP_PROPERTIES *pHeapProps, D3D12_HEAP_FLAGS Flags, bool AdapterIsNUMA);

D3D12_BOX GetResourceExtent(const D3D12_RESOURCE_DESC &Desc, UINT MipSlice);

UINT DecomposeSubresource(
    const D3D12_RESOURCE_DESC &Desc, UINT Subresource = 0, UINT *pMipSlice = NULL, UINT *pArraySlice = NULL,
    UINT *pPlaneSlice = NULL
);

bool IsCpuVisibleHeap(const D3D12_HEAP_PROPERTIES *pHeapProps);

bool IsD3D12BoxInBounds(D3D12_BOX &box, D3D12_BOX &bounds);

} // namespace dxmt