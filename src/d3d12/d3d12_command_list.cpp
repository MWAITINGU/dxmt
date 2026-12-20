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

#include "d3d12_command_allocator.hpp"
#include "d3d12_occlusion_query.hpp"
#include "d3d12_profile.hpp"
#include "com/com_pointer.hpp"
#include "dxmt_format.hpp"
#include "dxmt_occlusion_query.hpp"
#include <cstring>
#include <string>
#include <vector>

namespace dxmt {

enum class DirtyState {
  VertexBuffer,
  GraphicsRootArguments,
  GraphicsRootSignature,
  Viewport,
  ScissorRect,
  ComputeRootArguments,
  ComputeRootSignature,
  BlendFactor,
  StencilRef,
  GraphicsPipelineState,
  ComputePipelineState,
  Topology,
};

enum class DrawCallStatus {
  Invalid,
  Ordinary,
  Geometry,
  Tessellation,
};

inline bool
to_metal_primitive_type(D3D12_PRIMITIVE_TOPOLOGY topo, WMTPrimitiveType &primitive, uint32_t &control_point_num) {
  control_point_num = 0;
  switch (topo) {
  case D3D_PRIMITIVE_TOPOLOGY_POINTLIST:
    primitive = WMTPrimitiveTypePoint;
    break;
  case D3D_PRIMITIVE_TOPOLOGY_LINELIST:
    primitive = WMTPrimitiveTypeLine;
    break;
  case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP:
    primitive = WMTPrimitiveTypeLineStrip;
    break;
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST:
    primitive = WMTPrimitiveTypeTriangle;
    break;
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP:
    primitive = WMTPrimitiveTypeTriangleStrip;
    break;
  case D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ:
  case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ:
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ:
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ:
    // geometry
    primitive = WMTPrimitiveTypePoint;
    break;
  case D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_2_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_4_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_5_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_6_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_7_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_8_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_9_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_10_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_11_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_12_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_13_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_14_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_15_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_16_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_17_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_18_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_19_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_20_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_21_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_22_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_23_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_24_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_25_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_26_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_27_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_28_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_29_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_30_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_31_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_32_CONTROL_POINT_PATCHLIST:
    primitive = WMTPrimitiveTypePoint;
    control_point_num = topo - 32;
    break;
  default:
    return false;
  }
  return true;
}

inline std::pair<uint32_t, uint32_t>
get_gs_vertex_count(D3D12_PRIMITIVE_TOPOLOGY primitive) {
  switch (primitive) {
  case D3D_PRIMITIVE_TOPOLOGY_POINTLIST:
    return {32, 32};
  case D3D_PRIMITIVE_TOPOLOGY_LINELIST:
    return {32, 32};
  case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP:
    return {32, 31};
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST:
    return {30, 30};
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP:
    return {32, 30};
  case D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ:
    return {32, 32};
  case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ:
    return {32, 29};
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ:
    return {30, 30};
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ:
    return {32, 28};
  case D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST:
    return {32, 32};
  case D3D_PRIMITIVE_TOPOLOGY_2_CONTROL_POINT_PATCHLIST:
    return {32, 32};
  case D3D_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST:
    return {30, 30};
  case D3D_PRIMITIVE_TOPOLOGY_4_CONTROL_POINT_PATCHLIST:
    return {32, 32};
  case D3D_PRIMITIVE_TOPOLOGY_5_CONTROL_POINT_PATCHLIST:
    return {30, 30};
  case D3D_PRIMITIVE_TOPOLOGY_6_CONTROL_POINT_PATCHLIST:
    return {30, 30};
  case D3D_PRIMITIVE_TOPOLOGY_7_CONTROL_POINT_PATCHLIST:
    return {28, 28};
  case D3D_PRIMITIVE_TOPOLOGY_8_CONTROL_POINT_PATCHLIST:
    return {32, 32};
  case D3D_PRIMITIVE_TOPOLOGY_9_CONTROL_POINT_PATCHLIST:
    return {27, 27};
  case D3D_PRIMITIVE_TOPOLOGY_10_CONTROL_POINT_PATCHLIST:
    return {30, 30};
  case D3D_PRIMITIVE_TOPOLOGY_11_CONTROL_POINT_PATCHLIST:
    return {22, 22};
  case D3D_PRIMITIVE_TOPOLOGY_12_CONTROL_POINT_PATCHLIST:
    return {24, 24};
  case D3D_PRIMITIVE_TOPOLOGY_13_CONTROL_POINT_PATCHLIST:
    return {26, 26};
  case D3D_PRIMITIVE_TOPOLOGY_14_CONTROL_POINT_PATCHLIST:
    return {28, 28};
  case D3D_PRIMITIVE_TOPOLOGY_15_CONTROL_POINT_PATCHLIST:
    return {30, 30};
  case D3D_PRIMITIVE_TOPOLOGY_16_CONTROL_POINT_PATCHLIST:
    return {32, 32};
  case D3D_PRIMITIVE_TOPOLOGY_17_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_18_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_19_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_20_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_21_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_22_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_23_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_24_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_25_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_26_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_27_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_28_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_29_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_30_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_31_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_32_CONTROL_POINT_PATCHLIST:
    return {
        uint32_t(primitive) - uint32_t(D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST) + 1,
        uint32_t(primitive) - uint32_t(D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST) + 1
    };
  default:
    break;
  }
  return {}; // unreachable
}

// `Graphics`CommandList is a really confusing name
class MTLD3D12GraphicsCommandListImpl : public MTLD3D12DeviceChild<MTLD3D12GraphicsCommandList> {

  /**
   * \brief Marker kind, mirroring the three D3D12 entry points.
   */
  enum class DebugMarkerKind : uint8_t { Signpost, Push, Pop };

  Com<MTLD3D12CommandAllocatorImpl, false> allocator_;

  EncoderType list_current_encoder_type_ = EncoderType::Null;

  /**
   * A barrier was recorded since the last work command.
   *
   * Every dxmt resource is allocated hazard-untracked, and Metal keeps render
   * target contents in tile memory until the encoder ends. There is therefore
   * exactly one place where a write becomes visible to a later read: an encoder
   * boundary, where the queue's fence serializes the two sides. D3D12 code
   * routinely writes a texture and reads it back inside what would be one Metal
   * pass, so the pass has to be split; doing it lazily (on the next draw,
   * dispatch or blit) keeps runs of back-to-back barriers free.
   */
  bool barrier_pending_ = false;

  /* state */

  Flags<DirtyState> dirty_state_;

  std::array<D3D12_VERTEX_BUFFER_VIEW, D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> vertex_buffers_;

  uint64_t index_buffer_address;
  WMT::Buffer index_buffer;
  WMTIndexType index_type;
  uint64_t index_offset;

  UINT num_rtvs;
  D3D12_CPU_DESCRIPTOR_HANDLE rtvs[8];
  D3D12_CPU_DESCRIPTOR_HANDLE dsv;

  /**
  `BeginRenderPass` states per attachment whether the contents may be thrown away
  when the pass ends. Metal expresses that as a store action, which is only known
  for certain once `EndRenderPass` is reached, so the flags are kept here and
  applied to the encoder that is still open at that point.
  */
  uint8_t render_pass_discard_rtv_mask = 0;
  bool render_pass_discard_dsv = false;

  D3D12_PRIMITIVE_TOPOLOGY topology_;

  UINT num_viewports;
  D3D12_VIEWPORT
  viewports[D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {{}};

  UINT num_scissors;
  D3D12_RECT
  scissors[D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {{}};

  Com<MTLD3D12GraphicsPipelineState, false> pso_graphics_;
  Com<MTLD3D12RootSignature, false> rootsig_graphics_;
  uint64_t rootarg_graphics_staging_[64];

  Com<MTLD3D12ComputePipelineState, false> pso_compute_;
  Com<MTLD3D12RootSignature, false> rootsig_compute_;
  uint64_t rootarg_compute_staging_[64];

  FLOAT blend_factor_[4];
  UINT8 stencil_ref_;

  bool cmdlist_valid_ = true;

  /* Markers issued before any encoder exists, replayed on encoder start. */
  std::vector<std::pair<DebugMarkerKind, std::string>> pending_debug_markers_;

  /* Counter samples requested between passes, replayed on encoder start. */
  std::vector<std::pair<uint64_t, uint32_t>> pending_counter_samples_;

  /* Warn only once about pipeline statistics reporting zeros. */
  bool warned_pipeline_statistics_ = false;

  VisibilityResultOffsetBumpState vro_state_;
  CommandListOcclusionQueryState occlusion_query_state_;

public:
  MTLD3D12GraphicsCommandListImpl(MTLD3D12Device *pDevice) : MTLD3D12DeviceChild<MTLD3D12GraphicsCommandList>(pDevice) {}

  ~MTLD3D12GraphicsCommandListImpl() {}

  void
  ResetState(ID3D12PipelineState *pInitialPipelineState) {
    pending_debug_markers_.clear();
    pending_counter_samples_.clear();
    pso_graphics_ = nullptr;
    pso_compute_ = nullptr;
    if (auto pso = static_cast<MTLD3D12PipelineState *>(pInitialPipelineState)) {
      if (!pso->IsComputePipelineState)
        pso_graphics_ = static_cast<MTLD3D12GraphicsPipelineState *>(pInitialPipelineState);
      else
        pso_compute_ = static_cast<MTLD3D12ComputePipelineState *>(pInitialPipelineState);
    }

    num_rtvs = {};
    memset(rtvs, 0, sizeof(rtvs));
    dsv = {};

    topology_ = {};

    num_viewports = {};
    memset(viewports, 0, sizeof(viewports));

    num_scissors = {};
    memset(scissors, 0, sizeof(scissors));

    blend_factor_[0] = 1.0f;
    blend_factor_[1] = 1.0f;
    blend_factor_[2] = 1.0f;
    blend_factor_[3] = 1.0f;
    stencil_ref_ = 0;

    rootsig_graphics_ = nullptr;
    memset(rootarg_graphics_staging_, 0, sizeof(rootarg_graphics_staging_));

    rootsig_compute_ = nullptr;
    memset(rootarg_compute_staging_, 0, sizeof(rootarg_compute_staging_));

    barrier_pending_ = false;

    memset(vertex_buffers_.data(), 0, sizeof(vertex_buffers_));

    render_pass_discard_rtv_mask = 0;
    render_pass_discard_dsv = false;

    index_buffer_address = 0;
    index_buffer = {};
    index_type = {};
    index_offset = 0;

    dirty_state_.clrAll();
  }

  HRESULT
  Initialize(ID3D12CommandAllocator *pAllocator, ID3D12PipelineState *pInitialPipelineState) {
    auto allocator = static_cast<MTLD3D12CommandAllocatorImpl *>(pAllocator);

    if (allocator_ != allocator)
      allocator_ = allocator;

    ResetState(pInitialPipelineState);

    encoder_count = std::numeric_limits<size_t>::max();
    visibility_result_count = 0;
    return allocator_->StartRecord(&entry);
  }

  HRESULT
  STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) {
    if (ppvObject == nullptr)
      return E_POINTER;

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Object) || riid == __uuidof(ID3D12DeviceChild) ||
        riid == __uuidof(ID3D12CommandList) || riid == __uuidof(ID3D12GraphicsCommandList) ||
        riid == __uuidof(ID3D12GraphicsCommandList1) || riid == __uuidof(ID3D12GraphicsCommandList2) ||
        riid == __uuidof(ID3D12GraphicsCommandList3) || riid == __uuidof(ID3D12GraphicsCommandList4) ||
        riid == __uuidof(ID3D12GraphicsCommandList5) || riid == __uuidof(ID3D12GraphicsCommandList6) ||
        riid == __uuidof(ID3D12GraphicsCommandList7)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (logQueryInterfaceError(__uuidof(ID3D12GraphicsCommandList), riid)) {
      WARN("D3D12GraphicsCommandList: Unknown interface query ", str::format(riid));
    }

    return E_NOINTERFACE;
  }

  D3D12_COMMAND_LIST_TYPE STDMETHODCALLTYPE
  GetType() {
    return D3D12_COMMAND_LIST_TYPE_DIRECT;
  }

  HRESULT STDMETHODCALLTYPE
  Close() {
    if (encoder_count < std::numeric_limits<size_t>::max())
      return E_FAIL; // the command list has already been closed

    if (!occlusion_query_state_.Flush([this](auto info) { ResolveOcclusionQueryData(info); })) {
      ERR("D3D12CommandList::Close(): exists outstanding `BeginQuery()` of occlusion queries");
      cmdlist_valid_ = false;
    }

    EndCommandListPass();
    visibility_result_count = vro_state_.reset();
    HRESULT hr = allocator_->EndRecord(&encoder_count);
    if (!cmdlist_valid_)
      return E_FAIL;
    return hr;
  };

  HRESULT STDMETHODCALLTYPE
  Reset(ID3D12CommandAllocator *pAllocator, ID3D12PipelineState *pInitialState) {
    if (encoder_count == std::numeric_limits<size_t>::max())
      return E_FAIL; // still recording
    if (!cmdlist_valid_)
      return E_FAIL;
    return Initialize(pAllocator, pInitialState);
  };

  void STDMETHODCALLTYPE
  ClearState(ID3D12PipelineState *pPipelineState) {
    EndCommandListPass();
    ResetState(pPipelineState);
  };

  void
  EndCommandListPass() {
    assert((list_current_encoder_type_ == EncoderType::Null) ^ !!allocator_->encoder_current);
    assert(!allocator_->encoder_current || allocator_->encoder_current->type == list_current_encoder_type_);

    if (list_current_encoder_type_ != EncoderType::Null) {
      if (list_current_encoder_type_ == EncoderType::Render)
        vro_state_.endEncoder();
      list_current_encoder_type_ = EncoderType::Null;
      allocator_->InvalidateCurrentPass();
    }
  }

  /**
   * \brief Split the open pass if a barrier asked for it.
   *
   * Called right before the command that will observe what the barrier made
   * visible, not at the barrier itself.
   */
  void
  FlushBarrierPending() {
    if (!barrier_pending_)
      return;
    barrier_pending_ = false;
    if (list_current_encoder_type_ != EncoderType::Null)
      EndCommandListPass();
  }

  template <typename EncoderDataType>
  EncoderDataType *
  StartCommandListPass() {
    if (list_current_encoder_type_ != EncoderType::Null)
      EndCommandListPass();
    auto encoder = allocator_->AllocatePass<EncoderDataType>();
    list_current_encoder_type_ = encoder->type;
    if (list_current_encoder_type_ == EncoderType::Render)
      vro_state_.beginEncoder();
    FlushPendingDebugMarkers();
    FlushPendingCounterSamples();
    return encoder;
  }

  /**
   * \brief Append a debug marker to the command stream.
   *
   * Markers live on the Metal command buffer, not on an encoder, but the
   * command list has no command buffer of its own: recording is replayed by the
   * queue when the list is submitted. The marker therefore has to travel in one
   * of the encoder streams. If no render or compute encoder is open yet the
   * marker is queued and replayed as soon as one starts, which is what an
   * application expects from `BeginEvent` issued before its first draw.
   */
  void
  EmitDebugMarkerCommand(DebugMarkerKind kind, const char *label, bool allow_defer) {
    auto current = allocator_->encoder_current;
    EncoderType type = current ? current->type : EncoderType::Null;
    if (type == EncoderType::Render) {
      auto &cmd = allocator_->EncodeRenderCommand<wmtcmd_debug_marker>();
      ::memset(&cmd, 0, sizeof(cmd));
      cmd.type = kind == DebugMarkerKind::Signpost   ? WMTRenderCommandInsertDebugSignpost
                 : kind == DebugMarkerKind::Push     ? WMTRenderCommandPushDebugGroup
                                                     : WMTRenderCommandPopDebugGroup;
      if (label) {
        size_t length = ::strlen(label);
        if (length >= sizeof(cmd.label))
          length = sizeof(cmd.label) - 1;
        ::memcpy(cmd.label, label, length);
      }
      return;
    }
    if (type == EncoderType::Compute) {
      auto &cmd = allocator_->EncodeComputeCommand<wmtcmd_debug_marker>();
      ::memset(&cmd, 0, sizeof(cmd));
      cmd.type = kind == DebugMarkerKind::Signpost  ? WMTComputeCommandInsertDebugSignpost
                 : kind == DebugMarkerKind::Push    ? WMTComputeCommandPushDebugGroup
                                                    : WMTComputeCommandPopDebugGroup;
      if (label) {
        size_t length = ::strlen(label);
        if (length >= sizeof(cmd.label))
          length = sizeof(cmd.label) - 1;
        ::memcpy(cmd.label, label, length);
      }
      return;
    }
    if (!allow_defer) {
      WARN("debug marker dropped: no render or compute encoder is recording");
      return;
    }
    pending_debug_markers_.emplace_back(kind, label ? std::string(label) : std::string());
  }

  /**
   * \brief Link a foreign command chain onto the tail of this encoder's chain.
   *
   * Both chains live in command-allocator CPU heaps, which stay valid for as long
   * as the owning allocator is not reset, so a bundle can be replayed by pointer
   * instead of copying its commands.
   */
  static void
  SpliceCommandHead(wmtcmd_base *&tail, void *head_ptr) {
    if (!head_ptr)
      return;
    auto head = static_cast<wmtcmd_base *>(head_ptr);
    tail->next.set(head);
    auto node = head;
    while (node->next.ptr)
      node = static_cast<wmtcmd_base *>(node->next.ptr);
    tail = node;
  }

  /**
   * \brief Insert a conservative memory barrier into the open pass.
   *
   * Metal tracks hazards for resources created without
   * `MTLResourceHazardTrackingModeUntracked`, so most D3D12 barriers are already
   * implied. What is not implied is UAV visibility ordering across encoders, which
   * is what this barrier covers: it is deliberately coarse (buffers + textures,
   * all stages) because the fine-grained mapping is still unverified.
   */
  void
  EmitMemoryBarrier() {
    auto current = allocator_->encoder_current;
    if (!current)
      return;
    const auto scope = (WMTBarrierScope)(WMTBarrierScopeBuffers | WMTBarrierScopeTextures);
    if (current->type == EncoderType::Render) {
      auto &cmd = allocator_->EncodeRenderCommand<wmtcmd_render_memory_barrier>();
      ::memset(&cmd, 0, sizeof(cmd));
      cmd.type = WMTRenderCommandMemoryBarrier;
      cmd.scope = scope;
      cmd.stages_before = (WMTRenderStages)(WMTRenderStagePreRaster | WMTRenderStageFragment);
      cmd.stages_after = (WMTRenderStages)(WMTRenderStagePreRaster | WMTRenderStageFragment);
    } else if (current->type == EncoderType::Compute) {
      auto &cmd = allocator_->EncodeComputeCommand<wmtcmd_compute_memory_barrier>();
      ::memset(&cmd, 0, sizeof(cmd));
      cmd.type = WMTComputeCommandMemoryBarrier;
      cmd.scope = scope;
    }
  }

  /**
   * \brief Record a counter sample into the encoder stream.
   *
   * Where the GPU samples at draw/dispatch boundaries the sample is encoded at the
   * call site. Apple GPUs only sample at stage boundaries, so the sample is instead
   * pinned to the encoder start (`at_pass_end == false`) or end (`at_pass_end`), and
   * the caller ends the pass right after an end sample so the boundary lands where
   * the query was recorded. Counters are also only reported for buffers attached to
   * the pass, so the buffer is recorded on the encoder either way.
   */
  void
  EmitCounterSample(uint64_t sample_buffer, uint32_t index, bool at_pass_end = false, bool allow_defer = true) {
    if (!sample_buffer)
      return;
    auto current = allocator_->encoder_current;
    EncoderType type = current ? current->type : EncoderType::Null;
    if (type == EncoderType::Render || type == EncoderType::Compute) {
      if (!device_->SupportsPerCommandCounterSampling()) {
        current->NoteCounterSampleBoundary(sample_buffer, index, at_pass_end);
        return;
      }
      current->NoteCounterSampleBuffer(sample_buffer);
      if (type == EncoderType::Render) {
        auto &cmd = allocator_->EncodeRenderCommand<wmtcmd_sample_counters>();
        ::memset(&cmd, 0, sizeof(cmd));
        cmd.type = WMTRenderCommandSampleCounters;
        cmd.sample_buffer = sample_buffer;
        cmd.sample_index = index;
      } else {
        auto &cmd = allocator_->EncodeComputeCommand<wmtcmd_sample_counters>();
        ::memset(&cmd, 0, sizeof(cmd));
        cmd.type = WMTComputeCommandSampleCounters;
        cmd.sample_buffer = sample_buffer;
        cmd.sample_index = index;
      }
      return;
    }
    if (type == EncoderType::Blit) {
      /* A blit pass has no per-command sampling on any Mac, only encoder boundaries. */
      current->NoteCounterSampleBoundary(sample_buffer, index, at_pass_end);
      return;
    }
    if (allow_defer)
      pending_counter_samples_.emplace_back(sample_buffer, index);
  }

  /**
   * \brief Finish the current pass so a boundary sample lands here.
   *
   * Only used on devices without per-command sampling. Ending the pass is what makes
   * the sample meaningful: the value is taken as the encoder completes, i.e. right
   * after the work the query covers.
   */
  void
  ClosePassForCounterSample() {
    /**
    A blit pass can only sample at an encoder boundary on every Mac, so it has to
    be ended for the value to land even on a GPU that offers per-command sampling
    elsewhere.
    */
    if (list_current_encoder_type_ == EncoderType::Blit) {
      EndCommandListPass();
      return;
    }
    if (device_->SupportsPerCommandCounterSampling())
      return;
    /**
    Ending the pass is what gives the sample a meaning: the value is taken as the
    encoder finishes. Every pass type restores its state when the next command opens a
    new one, so splitting here is safe.
    */
    if (list_current_encoder_type_ != EncoderType::Null)
      EndCommandListPass();
  }

  void
  FlushPendingCounterSamples() {
    if (pending_counter_samples_.empty())
      return;
    auto current = allocator_->encoder_current;
    if (!current || (current->type != EncoderType::Render && current->type != EncoderType::Compute &&
                     current->type != EncoderType::Blit))
      return;
    auto pending = std::move(pending_counter_samples_);
    pending_counter_samples_.clear();
    for (auto &sample : pending)
      EmitCounterSample(sample.first, sample.second, false, false);
  }

  void
  FlushPendingDebugMarkers() {
    if (pending_debug_markers_.empty())
      return;
    auto current = allocator_->encoder_current;
    if (!current || (current->type != EncoderType::Render && current->type != EncoderType::Compute))
      return;
    auto pending = std::move(pending_debug_markers_);
    pending_debug_markers_.clear();
    for (auto &marker : pending)
      EmitDebugMarkerCommand(marker.first, marker.second.c_str(), false);
  }

  std::tuple<uint64_t, uint64_t>
  PopulateVertexBufferTable(uint32_t Count) {
    auto slot_mask = pso_graphics_ ? pso_graphics_->slot_mask : 0;
    if (!slot_mask)
      return {0, 0};
    uint32_t max_slot = 32 - __builtin_clz(slot_mask);
    struct VERTEX_BUFFER_ENTRY {
      uint64_t buffer_handle;
      uint32_t stride;
      uint32_t length;
    };
    auto stride = align(sizeof(VERTEX_BUFFER_ENTRY) * max_slot, 16);

    auto [mapped, offset] = allocator_->AllocateGPUHeap(stride * Count, 16);

    for (unsigned i = 0; i < Count; i++) {
      VERTEX_BUFFER_ENTRY *entries = (VERTEX_BUFFER_ENTRY *)(reinterpret_cast<char *>(mapped) + i * stride);
      for (unsigned slot = 0, index = 0; slot < max_slot; slot++) {
        if (!(slot_mask & (1 << slot)))
          continue;
        auto &state = vertex_buffers_[slot];
        entries[index].buffer_handle = state.BufferLocation;
        entries[index].stride = state.StrideInBytes;
        entries[index++].length = state.SizeInBytes;
      };
    }

    return {offset, stride};
  }

  DrawCallStatus
  PreDraw(bool SkipResourceBinding = false) {
    FlushBarrierPending();
    if (list_current_encoder_type_ != EncoderType::Render) {

      auto render = StartCommandListPass<RenderEncoderData>();
      render->render_target_count = num_rtvs;

      unsigned render_target_width = 16384, render_target_height = 16384, render_target_array_length = 0;

      unsigned effective_rtvs = 0;
      for (unsigned i = 0; i < num_rtvs; i++) {
        if (!rtvs[i].ptr)
          continue;
        effective_rtvs++;
        auto [Heap, Index] = GetRenderTargetHeap(device_, rtvs[i]);
        auto AttachmentDesc = Heap->GetRenderTarget(Index);
        if (!AttachmentDesc.Texture)
          continue;
        auto &rt = render->colors[i];
        rt.attachment = AttachmentDesc.Texture->view(AttachmentDesc.View);
        rt.depth_plane = AttachmentDesc.DepthPlane;
        rt.load_action = WMTLoadActionLoad;
        rt.store_action = WMTStoreActionStore;
        render_target_width = std::min(render_target_width, AttachmentDesc.Width);
        render_target_height = std::min(render_target_height, AttachmentDesc.Height);
        render_target_array_length = std::max(render_target_array_length, AttachmentDesc.RenderTargetArrayLength);
      }
      while (dsv.ptr) {
        effective_rtvs++;
        auto [Heap, Index] = GetRenderTargetHeap(device_, dsv);
        auto AttachmentDesc = Heap->GetRenderTarget(Index);
        if (!AttachmentDesc.Texture)
          continue;
        auto dsv_planar_flags = DepthStencilPlanarFlags(AttachmentDesc.Texture->pixelFormat(AttachmentDesc.View));
        if (dsv_planar_flags & 1) {
          auto &rt = render->depth;
          rt.attachment = AttachmentDesc.Texture->view(AttachmentDesc.View);
          rt.depth_plane = 0; // DSV cannot be 3D
          rt.load_action = WMTLoadActionLoad;
          rt.store_action = WMTStoreActionStore;
        }
        if (dsv_planar_flags & 2) {
          auto &rt = render->stencil;
          rt.attachment = AttachmentDesc.Texture->view(AttachmentDesc.View);
          rt.depth_plane = 0; // DSV cannot be 3D
          rt.load_action = WMTLoadActionLoad;
          rt.store_action = WMTStoreActionStore;
        }
        render->dsv_planar_flags = dsv_planar_flags;
        render->dsv_readonly_flags = AttachmentDesc.Flags;
        render_target_width = std::min(render_target_width, AttachmentDesc.Width);
        render_target_height = std::min(render_target_height, AttachmentDesc.Height);
        render_target_array_length = std::max(render_target_array_length, AttachmentDesc.RenderTargetArrayLength);
        break;
      }
      render->render_target_width = render_target_width;
      render->render_target_height = render_target_height;
      render->render_target_array_length = render_target_array_length;
      if (effective_rtvs == 0) {
        render->default_raster_sample_count = pso_graphics_ ? std::max(1u, pso_graphics_->forced_sample_count) : 1u;
      }

      dirty_state_.set(DirtyState::VertexBuffer, DirtyState::GraphicsRootArguments, DirtyState::GraphicsRootSignature);
      dirty_state_.set(DirtyState::Viewport, DirtyState::ScissorRect);
      dirty_state_.set(DirtyState::BlendFactor, DirtyState::StencilRef);
      dirty_state_.set(DirtyState::Topology);
      dirty_state_.set(DirtyState::GraphicsPipelineState);
    }

    if (!pso_graphics_)
      return DrawCallStatus::Invalid;

    if (pso_graphics_->is_geometry && dirty_state_.test(DirtyState::Topology)) {
      dirty_state_.set(DirtyState::GraphicsPipelineState);
      dirty_state_.clr(DirtyState::Topology);
    }

    if (dirty_state_.test(DirtyState::GraphicsPipelineState)) {
      auto &cmd_setpso = allocator_->EncodeRenderCommand<wmtcmd_render_setpso>();
      cmd_setpso.type = WMTRenderCommandSetPSO;
      cmd_setpso.pso = pso_graphics_->GetRenderPipelineVariant(topology_);

      auto &cmd_setdsso = allocator_->EncodeRenderCommand<wmtcmd_render_setdepthstencilstate>();
      cmd_setdsso.type = WMTRenderCommandSetDepthStencilState;
      cmd_setdsso.depth_stencil_state = pso_graphics_->GetDepthStencilState(
        static_cast<RenderEncoderData *>(allocator_->encoder_current)->dsv_planar_flags,
        static_cast<RenderEncoderData *>(allocator_->encoder_current)->dsv_readonly_flags
      );

      auto &cmd_setrs = allocator_->EncodeRenderCommand<wmtcmd_render_setrasterizerstate>();
      cmd_setrs.type = WMTRenderCommandSetRasterizerState;
      cmd_setrs.cull_mode = pso_graphics_->cull_mode;
      cmd_setrs.depth_clip_mode = pso_graphics_->depth_clip_mode;
      cmd_setrs.fill_mode = pso_graphics_->fill_mode;
      cmd_setrs.depth_bias = pso_graphics_->depth_bias;
      cmd_setrs.depth_bias_clamp = pso_graphics_->depth_bias_clamp;
      cmd_setrs.scole_scale = pso_graphics_->scole_scale;
      cmd_setrs.winding = pso_graphics_->winding;

      dirty_state_.clr(DirtyState::GraphicsPipelineState);
    }

    auto status = pso_graphics_->is_geometry ? DrawCallStatus::Geometry
                  : pso_graphics_->is_tess   ? DrawCallStatus::Tessellation
                                             : DrawCallStatus::Ordinary;

    if (dirty_state_.test(DirtyState::VertexBuffer)) {
      auto [Offset, Stride] = PopulateVertexBufferTable(1);
      if (Stride) {
        auto &cmd_vsvb = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
        cmd_vsvb.type = WMTRenderCommandSetVertexBuffer;
        cmd_vsvb.buffer = allocator_->gpu_heap_buffer_;
        cmd_vsvb.offset = Offset;
        cmd_vsvb.index = SM50_BINDING_INDEX_VERTEX_BUFFER;
        auto &cmd_osvb = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
        cmd_osvb.type = WMTRenderCommandSetObjectBuffer;
        cmd_osvb.buffer = allocator_->gpu_heap_buffer_;
        cmd_osvb.offset = Offset;
        cmd_osvb.index = SM50_BINDING_INDEX_VERTEX_BUFFER;
      }
      dirty_state_.clr(DirtyState::VertexBuffer);
    }

    if (dirty_state_.test(DirtyState::GraphicsRootArguments) && !SkipResourceBinding) {
      if (rootsig_graphics_) {
        auto Offset = EncodeRootArgument(rootsig_graphics_.ptr(), rootarg_graphics_staging_);
        auto &cmd_vsargbuf = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
        cmd_vsargbuf.type = WMTRenderCommandSetVertexBuffer;
        cmd_vsargbuf.buffer = allocator_->gpu_heap_buffer_;
        cmd_vsargbuf.offset = Offset;
        cmd_vsargbuf.index = SM50_BINDING_INDEX_ROOT_ARGUMENTS;
        auto &cmd_fsargbuf = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
        cmd_fsargbuf.type = WMTRenderCommandSetFragmentBuffer;
        cmd_fsargbuf.buffer = allocator_->gpu_heap_buffer_;
        cmd_fsargbuf.offset = Offset;
        cmd_fsargbuf.index = SM50_BINDING_INDEX_ROOT_ARGUMENTS;
        auto &cmd_osargbuf = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
        cmd_osargbuf.type = WMTRenderCommandSetObjectBuffer;
        cmd_osargbuf.buffer = allocator_->gpu_heap_buffer_;
        cmd_osargbuf.offset = Offset;
        cmd_osargbuf.index = SM50_BINDING_INDEX_ROOT_ARGUMENTS;
        auto &cmd_msargbuf = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
        cmd_msargbuf.type = WMTRenderCommandSetMeshBuffer;
        cmd_msargbuf.buffer = allocator_->gpu_heap_buffer_;
        cmd_msargbuf.offset = Offset;
        cmd_msargbuf.index = SM50_BINDING_INDEX_ROOT_ARGUMENTS;
      }
      dirty_state_.clr(DirtyState::GraphicsRootArguments);
    }

    if (dirty_state_.test(DirtyState::GraphicsRootSignature) && !SkipResourceBinding) {
      if (rootsig_graphics_) {
        auto Offset = EncodeStaticSamplers(rootsig_graphics_.ptr());
        auto &cmd_vsargbuf = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
        cmd_vsargbuf.type = WMTRenderCommandSetVertexBuffer;
        cmd_vsargbuf.buffer = allocator_->gpu_heap_buffer_;
        cmd_vsargbuf.offset = Offset;
        cmd_vsargbuf.index = SM50_BINDING_INDEX_STATIC_SAMPLERS;
        auto &cmd_fsargbuf = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
        cmd_fsargbuf.type = WMTRenderCommandSetFragmentBuffer;
        cmd_fsargbuf.buffer = allocator_->gpu_heap_buffer_;
        cmd_fsargbuf.offset = Offset;
        cmd_fsargbuf.index = SM50_BINDING_INDEX_STATIC_SAMPLERS;
        auto &cmd_osargbuf = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
        cmd_osargbuf.type = WMTRenderCommandSetObjectBuffer;
        cmd_osargbuf.buffer = allocator_->gpu_heap_buffer_;
        cmd_osargbuf.offset = Offset;
        cmd_osargbuf.index = SM50_BINDING_INDEX_STATIC_SAMPLERS;
        auto &cmd_msargbuf = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
        cmd_msargbuf.type = WMTRenderCommandSetMeshBuffer;
        cmd_msargbuf.buffer = allocator_->gpu_heap_buffer_;
        cmd_msargbuf.offset = Offset;
        cmd_msargbuf.index = SM50_BINDING_INDEX_STATIC_SAMPLERS;
      }
      dirty_state_.clr(DirtyState::GraphicsRootSignature);
    }

    if (dirty_state_.test(DirtyState::Viewport)) {
      auto metal_viewport = allocator_->AllocateCommandData<WMTViewport>(num_viewports);
      for (auto i = 0u; i < num_viewports; i++) {
        auto &viewport = viewports[i];
        metal_viewport[i] = {viewport.TopLeftX, viewport.TopLeftY, viewport.Width,
                             viewport.Height,   viewport.MinDepth, viewport.MaxDepth};
      }
      auto &cmd = allocator_->EncodeRenderCommand<wmtcmd_render_setviewports>();
      cmd.type = WMTRenderCommandSetViewports;
      cmd.viewports.set(metal_viewport);
      cmd.viewport_count = num_viewports;
      dirty_state_.clr(DirtyState::Viewport);
    }

    if (dirty_state_.test(DirtyState::ScissorRect)) {
      auto metal_scissors = allocator_->AllocateCommandData<WMTScissorRect>(num_viewports /* yes */);
      for (auto i = 0u; i < num_viewports; i++) {
        if (i < num_scissors) {
          auto &d3d_rect = scissors[i];
          LONG left = std::clamp(d3d_rect.left, (LONG)0, (LONG)16384);
          LONG top = std::clamp(d3d_rect.top, (LONG)0, (LONG)16384);
          LONG right = std::clamp(d3d_rect.right, left, (LONG)16384);
          LONG bottom = std::clamp(d3d_rect.bottom, top, (LONG)16384);
          metal_scissors[i] = {uint32_t(left), uint32_t(top), uint32_t(right - left), uint32_t(bottom - top)};
        } else {
          metal_scissors[i] = {0, 0, 16384, 16384};
        }
      }
      auto &cmd = allocator_->EncodeRenderCommand<wmtcmd_render_setscissorrects>();
      cmd.type = WMTRenderCommandSetScissorRects;
      cmd.scissor_rects.set(metal_scissors);
      cmd.rect_count = num_viewports;
      dirty_state_.clr(DirtyState::ScissorRect);
    }

    if (dirty_state_.test(DirtyState::BlendFactor)) {
      auto &cmd = allocator_->EncodeRenderCommand<wmtcmd_render_setblendcolor>();
      cmd.type = WMTRenderCommandSetBlendFactor;
      cmd.red = blend_factor_[0];
      cmd.green = blend_factor_[1];
      cmd.blue = blend_factor_[2];
      cmd.alpha = blend_factor_[3];
      dirty_state_.clr(DirtyState::BlendFactor);
    }

    if (dirty_state_.test(DirtyState::StencilRef)) {
      auto &cmd = allocator_->EncodeRenderCommand<wmtcmd_render_setstencilref>();
      cmd.type = WMTRenderCommandSetStencilRef;
      cmd.stencil_ref = stencil_ref_;
      dirty_state_.clr(DirtyState::StencilRef);
    }

    return status;
  }

  struct DXMT_DRAW_DYNAMIC_IB_ARGUMENTS {
    UINT VertexOrIndexCountPerInstance;
    UINT InstanceCount;
    UINT StartVertexOrIndexLocation;
    INT BaseVertexLocation;
    UINT StartInstanceLocation;
    DXGI_FORMAT IndexFormat;
    D3D12_GPU_VIRTUAL_ADDRESS IndexBuffer;
  };

  void STDMETHODCALLTYPE
  DrawInstanced(UINT VertexCountPerInstance, UINT InstanceCount, UINT StartVertexLocation, UINT StartInstanceLocation) {
    if(!VertexCountPerInstance || !InstanceCount)
      return;
    WMTPrimitiveType primitive_type;
    uint32_t cp_count;
    if (!to_metal_primitive_type(topology_, primitive_type, cp_count))
      return;
    DrawCallStatus status = PreDraw();
    if (status == DrawCallStatus::Invalid)
      return;
    profile::bump(profile::counters().draws);

    BumpVisibilityResultOffset();
    if (status == DrawCallStatus::Geometry) {
      auto [Ptr, Offset] = allocator_->AllocateGPUHeap(sizeof(DXMT_DRAW_DYNAMIC_IB_ARGUMENTS), 32);
      DXMT_DRAW_DYNAMIC_IB_ARGUMENTS *draw_argument = reinterpret_cast<DXMT_DRAW_DYNAMIC_IB_ARGUMENTS *>(Ptr);
      draw_argument->StartVertexOrIndexLocation = StartVertexLocation;
      draw_argument->VertexOrIndexCountPerInstance = VertexCountPerInstance;
      draw_argument->InstanceCount = InstanceCount;
      draw_argument->StartInstanceLocation = StartInstanceLocation;
      draw_argument->BaseVertexLocation = 0;
      draw_argument->IndexFormat = DXGI_FORMAT_UNKNOWN;
      draw_argument->IndexBuffer = 0;

      auto [vertex_per_warp, vertex_increment_per_wrap] = get_gs_vertex_count(topology_);
      auto warp_count = (VertexCountPerInstance - 1) / vertex_increment_per_wrap + 1;

      auto &cmd_update_draw_args = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
      cmd_update_draw_args.type = WMTRenderCommandSetObjectBuffer;
      cmd_update_draw_args.buffer = allocator_->gpu_heap_buffer_;
      cmd_update_draw_args.offset = Offset;
      cmd_update_draw_args.index = SM50_BINDING_INDEX_DRAW_ARGUMENTS;

      auto &cmd = allocator_->EncodeRenderCommand<wmtcmd_render_draw_meshthreadgroups>();
      cmd.type = WMTRenderCommandDrawMeshThreadgroups;
      cmd.threadgroup_per_grid = {warp_count, InstanceCount, 1};
      cmd.object_threadgroup_size = {vertex_per_warp, 1, 1};
      cmd.mesh_threadgroup_size = {1, 1, 1};
      return;
    }

    if (status == DrawCallStatus::Tessellation) {
      auto [Ptr, Offset] = allocator_->AllocateGPUHeap(sizeof(DXMT_DRAW_DYNAMIC_IB_ARGUMENTS), 32);
      DXMT_DRAW_DYNAMIC_IB_ARGUMENTS *draw_argument = reinterpret_cast<DXMT_DRAW_DYNAMIC_IB_ARGUMENTS *>(Ptr);
      draw_argument->StartVertexOrIndexLocation = StartVertexLocation;
      draw_argument->VertexOrIndexCountPerInstance = VertexCountPerInstance;
      draw_argument->InstanceCount = InstanceCount;
      draw_argument->StartInstanceLocation = StartInstanceLocation;
      draw_argument->BaseVertexLocation = 0;
      draw_argument->IndexFormat = DXGI_FORMAT_UNKNOWN;
      draw_argument->IndexBuffer = 0;

      auto PatchCountPerInstance = VertexCountPerInstance / cp_count;
      auto PatchPerGroup = 32 / pso_graphics_->tess_threads_per_patch;
      auto ThreadsPerPatch = pso_graphics_->tess_threads_per_patch;
      auto PatchPerObjectInstance = (PatchCountPerInstance - 1) / PatchPerGroup + 1;

      auto &cmd_update_draw_args = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
      cmd_update_draw_args.type = WMTRenderCommandSetObjectBuffer;
      cmd_update_draw_args.buffer = allocator_->gpu_heap_buffer_;
      cmd_update_draw_args.offset = Offset;
      cmd_update_draw_args.index = SM50_BINDING_INDEX_DRAW_ARGUMENTS;

      auto &cmd = allocator_->EncodeRenderCommand<wmtcmd_render_draw_meshthreadgroups>();
      cmd.type = WMTRenderCommandDrawMeshThreadgroups;
      cmd.threadgroup_per_grid = {PatchPerObjectInstance, InstanceCount, 1};
      cmd.object_threadgroup_size = {ThreadsPerPatch, PatchPerGroup, 1};
      cmd.mesh_threadgroup_size = {32, 1, 1};
      return;
    }

    auto &cmd_draw = allocator_->EncodeRenderCommand<wmtcmd_render_draw>();
    cmd_draw.type = WMTRenderCommandDraw;
    cmd_draw.primitive_type = primitive_type;
    cmd_draw.base_instance = StartInstanceLocation;
    cmd_draw.instance_count = InstanceCount;
    cmd_draw.vertex_start = StartVertexLocation;
    cmd_draw.vertex_count = VertexCountPerInstance;
  };

  void STDMETHODCALLTYPE
  DrawIndexedInstanced(
      UINT IndexCountPerInstance, UINT InstanceCount, UINT StartVertexLocation, INT BaseVertexLocation,
      UINT StartInstanceLocation
  ) {
    if(!IndexCountPerInstance || !InstanceCount)
      return;
    WMTPrimitiveType primitive_type;
    uint32_t cp_count;
    if (!to_metal_primitive_type(topology_, primitive_type, cp_count))
      return;
    DrawCallStatus status = PreDraw();
    if (status == DrawCallStatus::Invalid)
      return;
    profile::bump(profile::counters().draws);

    BumpVisibilityResultOffset();
    if (status == DrawCallStatus::Geometry) {
      auto [Ptr, Offset] = allocator_->AllocateGPUHeap(sizeof(DXMT_DRAW_DYNAMIC_IB_ARGUMENTS), 32);
      DXMT_DRAW_DYNAMIC_IB_ARGUMENTS *draw_argument = reinterpret_cast<DXMT_DRAW_DYNAMIC_IB_ARGUMENTS *>(Ptr);
      draw_argument->VertexOrIndexCountPerInstance = IndexCountPerInstance;
      draw_argument->InstanceCount = InstanceCount;
      draw_argument->StartVertexOrIndexLocation = StartVertexLocation;
      draw_argument->BaseVertexLocation = BaseVertexLocation;
      draw_argument->StartInstanceLocation = StartInstanceLocation;
      draw_argument->IndexFormat = index_type == WMTIndexTypeUInt16 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT;
      draw_argument->IndexBuffer = index_buffer_address;

      auto [vertex_per_warp, vertex_increment_per_wrap] = get_gs_vertex_count(topology_);
      auto warp_count = (IndexCountPerInstance - 1) / vertex_increment_per_wrap + 1;

      auto &cmd_update_draw_args = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
      cmd_update_draw_args.type = WMTRenderCommandSetObjectBuffer;
      cmd_update_draw_args.buffer = allocator_->gpu_heap_buffer_;
      cmd_update_draw_args.offset = Offset;
      cmd_update_draw_args.index = SM50_BINDING_INDEX_DRAW_ARGUMENTS;

      auto &cmd = allocator_->EncodeRenderCommand<wmtcmd_render_draw_meshthreadgroups>();
      cmd.type = WMTRenderCommandDrawMeshThreadgroups;
      cmd.threadgroup_per_grid = {warp_count, InstanceCount, 1};
      cmd.object_threadgroup_size = {vertex_per_warp, 1, 1};
      cmd.mesh_threadgroup_size = {1, 1, 1};
      return;
    }

    if (status == DrawCallStatus::Tessellation) {
      auto [Ptr, Offset] = allocator_->AllocateGPUHeap(sizeof(DXMT_DRAW_DYNAMIC_IB_ARGUMENTS), 64);
      DXMT_DRAW_DYNAMIC_IB_ARGUMENTS *draw_argument = reinterpret_cast<DXMT_DRAW_DYNAMIC_IB_ARGUMENTS *>(Ptr);
      draw_argument->VertexOrIndexCountPerInstance = IndexCountPerInstance;
      draw_argument->InstanceCount = InstanceCount;
      draw_argument->StartVertexOrIndexLocation = StartVertexLocation;
      draw_argument->BaseVertexLocation = BaseVertexLocation;
      draw_argument->StartInstanceLocation = StartInstanceLocation;
      draw_argument->IndexFormat = index_type == WMTIndexTypeUInt16 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT;
      draw_argument->IndexBuffer = index_buffer_address;

      auto PatchCountPerInstance = IndexCountPerInstance / cp_count;
      auto PatchPerGroup = 32 / pso_graphics_->tess_threads_per_patch;
      auto ThreadsPerPatch = pso_graphics_->tess_threads_per_patch;
      auto PatchPerObjectInstance = (PatchCountPerInstance - 1) / PatchPerGroup + 1;

      auto &cmd_update_draw_args = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
      cmd_update_draw_args.type = WMTRenderCommandSetObjectBuffer;
      cmd_update_draw_args.buffer = allocator_->gpu_heap_buffer_;
      cmd_update_draw_args.offset = Offset;
      cmd_update_draw_args.index = SM50_BINDING_INDEX_DRAW_ARGUMENTS;

      auto &cmd = allocator_->EncodeRenderCommand<wmtcmd_render_draw_meshthreadgroups>();
      cmd.type = WMTRenderCommandDrawMeshThreadgroups;
      cmd.threadgroup_per_grid = {PatchPerObjectInstance, InstanceCount, 1};
      cmd.object_threadgroup_size = {ThreadsPerPatch, PatchPerGroup, 1};
      cmd.mesh_threadgroup_size = {32, 1, 1};
      return;
    }

    auto &cmd_draw = allocator_->EncodeRenderCommand<wmtcmd_render_draw_indexed>();
    cmd_draw.type = WMTRenderCommandDrawIndexed;
    cmd_draw.primitive_type = primitive_type;
    cmd_draw.index_type = index_type;
    cmd_draw.index_count = IndexCountPerInstance;
    cmd_draw.index_buffer = index_buffer;
    cmd_draw.index_buffer_offset = index_offset + StartVertexLocation * (index_type == WMTIndexTypeUInt32 ? 4 : 2);
    cmd_draw.instance_count = InstanceCount;
    cmd_draw.base_vertex = BaseVertexLocation;
    cmd_draw.base_instance = StartInstanceLocation;
  };

  uint64_t
  EncodeRootArgument(MTLD3D12RootSignature *pRootSig, uint64_t const pStaging[64], UINT Count = 1) {
    auto [Ptr, Offset] = allocator_->AllocateGPUHeap(sizeof(uint64_t) * pRootSig->UploadQwords * Count, 64);
    for (unsigned i = 0; i < Count; i++)
      memcpy(
          reinterpret_cast<uint64_t *>(Ptr) + i * pRootSig->UploadQwords, pStaging,
          pRootSig->UploadQwords * sizeof(uint64_t)
      );
    return Offset;
  }

  uint64_t
  EncodeStaticSamplers(MTLD3D12RootSignature *pRootSig) {
    auto static_sampler_encode_size = sizeof(uint64_t) * pRootSig->NumStaticSamplers * 4;
    auto [Ptr, Offset] = allocator_->AllocateGPUHeap(static_sampler_encode_size, 64);
    memcpy(Ptr, pRootSig->EncodedStaticSamplers, static_sampler_encode_size);
    return Offset;
  }

  bool
  PreDispatch(bool SkipResourceBinding = false) {
    FlushBarrierPending();
    if (list_current_encoder_type_ != EncoderType::Compute) {
      StartCommandListPass<ComputeEncoderData>();
      dirty_state_.set(DirtyState::ComputeRootArguments, DirtyState::ComputeRootSignature);
      dirty_state_.set(DirtyState::ComputePipelineState);
    }

    if (!pso_compute_)
        return false;

    if (dirty_state_.test(DirtyState::ComputePipelineState)) {
      auto &cmd_setpso = allocator_->EncodeComputeCommand<wmtcmd_compute_setpso>();
      cmd_setpso.type = WMTComputeCommandSetPSO;
      cmd_setpso.pso = pso_compute_->pso;
      cmd_setpso.threadgroup_size = pso_compute_->threadgroup_size;
      dirty_state_.clr(DirtyState::ComputePipelineState);
    }

    if (dirty_state_.test(DirtyState::ComputeRootArguments) && !SkipResourceBinding) {
      if (rootsig_compute_) {
        auto Offset = EncodeRootArgument(rootsig_compute_.ptr(), rootarg_compute_staging_);
        auto &cmd_argbuf = allocator_->EncodeComputeCommand<wmtcmd_compute_setbuffer>();
        cmd_argbuf.type = WMTComputeCommandSetBuffer;
        cmd_argbuf.buffer = allocator_->gpu_heap_buffer_;
        cmd_argbuf.offset = Offset;
        cmd_argbuf.index = SM50_BINDING_INDEX_ROOT_ARGUMENTS;
      }
      dirty_state_.clr(DirtyState::ComputeRootArguments);
    }

    if (dirty_state_.test(DirtyState::ComputeRootSignature) && !SkipResourceBinding) {
      if (rootsig_compute_) {
        auto Offset = EncodeStaticSamplers(rootsig_compute_.ptr());
        auto &cmd_argbuf = allocator_->EncodeComputeCommand<wmtcmd_compute_setbuffer>();
        cmd_argbuf.type = WMTComputeCommandSetBuffer;
        cmd_argbuf.buffer = allocator_->gpu_heap_buffer_;
        cmd_argbuf.offset = Offset;
        cmd_argbuf.index = SM50_BINDING_INDEX_STATIC_SAMPLERS;
      }
      dirty_state_.clr(DirtyState::ComputeRootSignature);
    }

    return true;
  }

  void STDMETHODCALLTYPE
  Dispatch(UINT X, UINT Y, UINT Z) {
    if (!PreDispatch())
      return;
    profile::bump(profile::counters().dispatches);

    auto &cmd_dispatch = allocator_->EncodeComputeCommand<wmtcmd_compute_dispatch>();
    cmd_dispatch.type = WMTComputeCommandDispatch;
    cmd_dispatch.size = {X, Y, Z};
  };

  bool
  PreBlit() {
    FlushBarrierPending();
    if (list_current_encoder_type_ != EncoderType::Blit) {
      StartCommandListPass<BlitEncoderData>();
    }
    return true;
  }

  /**
   * \brief Open a pass whose only job is to carry a counter sample.
   *
   * A standalone timestamp has no work to hang on, and Metal only samples at
   * encoder boundaries on this hardware. Blit is the cheapest carrier, compute is
   * the alternative; `DXMT_D3D12_COUNTER_CARRIER=compute|blit|none` picks one so
   * the choice can be measured instead of argued about (`none` leaves the sample
   * deferred to whatever pass comes next).
   */
  bool
  PreCounterSamplePass() {
    FlushBarrierPending();
    if (list_current_encoder_type_ != EncoderType::Null)
      return true;
    const char *carrier = getenv("DXMT_D3D12_COUNTER_CARRIER");
    const std::string_view mode = carrier ? carrier : "render";
    if (mode == "none")
      return false;
    if (mode == "render") {
      /* A one-attachment render pass: the only encoder whose stage boundary this
         hardware reports a counter sample for. The pass is 1x1, clears, and does
         not store, so it costs nothing beyond the encoder itself. */
      auto carrier_texture = device_->GetCounterCarrier();
      if (!carrier_texture)
        return false;
      auto render = StartCommandListPass<RenderEncoderData>();
      auto &color = render->colors[0];
      color.attachment = carrier_texture->texture->view(carrier_texture->texture->fullView);
      color.load_action = WMTLoadActionClear;
      color.store_action = WMTStoreActionDontCare;
      color.level = 0;
      color.slice = 0;
      color.depth_plane = 0;
      color.clear_color = {0.0f, 0.0f, 0.0f, 0.0f};
      render->render_target_count = 1;
      render->render_target_width = 1;
      render->render_target_height = 1;
      render->render_target_array_length = 1;
      render->default_raster_sample_count = 1;
      return true;
    }
    if (mode == "compute")
      StartCommandListPass<ComputeEncoderData>();
    else
      StartCommandListPass<BlitEncoderData>();
    return true;
  }

  void STDMETHODCALLTYPE
  CopyBufferRegion(
      ID3D12Resource *pDstBuffer, UINT64 DstOffset, ID3D12Resource *pSrcBuffer, UINT64 SrcOffset, UINT64 ByteCount
  ) {
    if (!pDstBuffer || !pSrcBuffer)
      return;
    if (!PreBlit())
      return;
    profile::bump(profile::counters().copies);

    auto &cmd_cp = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_buffer>();
    cmd_cp.type = WMTBlitCommandCopyFromBufferToBuffer;
    cmd_cp.src = static_cast<MTLD3D12Resource *>(pSrcBuffer)->buffer->current()->buffer();
    cmd_cp.dst = static_cast<MTLD3D12Resource *>(pDstBuffer)->buffer->current()->buffer();
    cmd_cp.src_offset = SrcOffset;
    cmd_cp.dst_offset = DstOffset;
    cmd_cp.copy_length = ByteCount;
  };

  void STDMETHODCALLTYPE
  CopyTextureRegion(
      const D3D12_TEXTURE_COPY_LOCATION *pDst, UINT DstX, UINT DstY, UINT DstZ, const D3D12_TEXTURE_COPY_LOCATION *pSrc,
      const D3D12_BOX *pSrcBox
  ) {
    if (!pDst || !pSrc)
      return;
    if (!PreBlit())
      return;
    profile::bump(profile::counters().copies);

    auto src_desc = pSrc->pResource->GetDesc();
    auto dst_desc = pDst->pResource->GetDesc();
    uint32_t src_level = 0, src_slice = 0, src_planar = 0;
    uint32_t dst_level = 0, dst_slice = 0, dst_planar = 0;
    D3D12_BOX src_box, full_src_box;

    if (pSrc->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT) {
      full_src_box = {
          0, 0, 0,
          pSrc->PlacedFootprint.Footprint.Width,
          pSrc->PlacedFootprint.Footprint.Height,
          pSrc->PlacedFootprint.Footprint.Depth
      };
    } else {
      DecomposeSubresource(src_desc, pSrc->SubresourceIndex, &src_level, &src_slice, &src_planar);
      full_src_box = GetResourceExtent(src_desc, src_level);
    }
    src_box = pSrcBox ? *pSrcBox : full_src_box;

    // discard invalid & empty box
    if (src_box.left >= src_box.right || src_box.front >= src_box.back || src_box.top >= src_box.bottom)
      return;

    if (pDst->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) {
      auto &dst = static_cast<MTLD3D12Resource *>(pDst->pResource)->texture;
      if (!dst)
        return;

      DecomposeSubresource(dst_desc, pDst->SubresourceIndex, &dst_level, &dst_slice, &dst_planar);

      MTL_DXGI_FORMAT_DESC dst_format;
      if (FAILED(MTLQueryDXGIFormat(device_->GetMTLDevice(), dst_desc.Format, dst_format))) {
        WARN("CopyTextureRegion: unsupported format ", dst_desc.Format);
        return;
      }
      auto dst_planar_count = dst_format.PlanarCount;

      if (pSrc->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT) {
        auto &src = static_cast<MTLD3D12Resource *>(pSrc->pResource)->buffer;
        if (!src)
          return;

        MTL_DXGI_FORMAT_DESC src_format;
        if (FAILED(MTLQueryDXGIFormat(device_->GetMTLDevice(), pSrc->PlacedFootprint.Footprint.Format, src_format))) {
          WARN("CopyTextureRegion: unsupported format ", pSrc->PlacedFootprint.Footprint.Format);
          return;
        }

        auto block_width = src_format.Flag & MTL_DXGI_FORMAT_BC ? 4 : 1;
        /* Offset arithmetic steps by whole blocks for BC: BytesPerTexel is zero
           there, the block is BlockSize bytes wide. */
        auto src_elem_size =
            (src_format.Flag & MTL_DXGI_FORMAT_BC) ? src_format.BlockSize : src_format.BytesPerTexel;
        auto src_depth_pitch = dst->textureType() == WMTTextureType3D
                                   ? (pSrc->PlacedFootprint.Footprint.Height / block_width) * pSrc->PlacedFootprint.Footprint.RowPitch
                                   : 0;

        auto &cmd_cp = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_texture_withblitoption>();
        cmd_cp.type = WMTBlitCommandCopyFromBufferToTextureWithBlitOption;
        cmd_cp.src = src->current()->buffer();
        cmd_cp.src_offset = pSrc->PlacedFootprint.Offset + (src_box.left / block_width) * src_elem_size +
                            (src_box.top / block_width) * pSrc->PlacedFootprint.Footprint.RowPitch + src_box.front * src_depth_pitch;
        cmd_cp.bytes_per_row = pSrc->PlacedFootprint.Footprint.RowPitch;
        cmd_cp.bytes_per_image = src_depth_pitch;
        cmd_cp.size = {src_box.right - src_box.left, src_box.bottom - src_box.top, src_box.back - src_box.front};
        cmd_cp.dst = dst->current()->texture();
        cmd_cp.level = dst_level;
        cmd_cp.slice = dst_slice;
        cmd_cp.options = (dst_planar_count > 1)
                             ? (dst_planar ? WMTBlitOptionStencilFromDepthStencil : WMTBlitOptionDepthFromDepthStencil)
                             : WMTBlitOptionNone;
        cmd_cp.origin = {DstX, DstY, DstZ};
      } else {
        auto &src = static_cast<MTLD3D12Resource *>(pSrc->pResource)->texture;
        if (!src)
          return;

        MTL_DXGI_FORMAT_DESC src_format;
        if (FAILED(MTLQueryDXGIFormat(device_->GetMTLDevice(), src_desc.Format, src_format))) {
          WARN("CopyTextureRegion: unsupported format ", src_desc.Format);
          return;
        }
        auto src_planar_count = src_format.PlanarCount;

        // copy between depth-stencil texture is tricky
        if (dst_planar_count > 1 || src_planar_count > 1) {
          // in this path, one/both of dst/src would be depth-stencil texture

          if (dst_planar_count > 1 && src_planar_count > 1 && dst_planar != src_planar) {
            WARN("CopyTextureRegion: unmatched planar"); // just in case
            return;
          }

          auto texel_size = (dst_planar == 1 || src_planar == 1) ? 1 : 4;
          auto width = src_box.right - src_box.left;
          auto height = src_box.bottom - src_box.top;
          auto bytes_per_row = align(width * texel_size, 256);
          auto bytes_per_image = bytes_per_row * height;

          auto [temp_buffer, temp_buffer_offset] = allocator_->AllocateTempBuffer(bytes_per_image, 256);

          auto &cmd_to_tmp = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_texture_to_buffer_withblitoption>();
          cmd_to_tmp.type = WMTBlitCommandCopyFromTextureToBufferWithBlitOption;
          cmd_to_tmp.src = src->current()->texture();
          cmd_to_tmp.level = src_level;
          cmd_to_tmp.slice = src_slice;
          cmd_to_tmp.origin = {src_box.left, src_box.top, src_box.front};
          cmd_to_tmp.size = {width, height, src_box.back - src_box.front};
          cmd_to_tmp.dst = temp_buffer;
          cmd_to_tmp.offset = temp_buffer_offset;
          cmd_to_tmp.bytes_per_image = 0; // DSV cannot be 3D
          cmd_to_tmp.bytes_per_row = bytes_per_row;
          cmd_to_tmp.options = (src_planar_count > 1) ? (src_planar ? WMTBlitOptionStencilFromDepthStencil
                                                                    : WMTBlitOptionDepthFromDepthStencil)
                                                      : WMTBlitOptionNone;

          auto &cmd_to_tex = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_texture_withblitoption>();
          cmd_to_tex.type = WMTBlitCommandCopyFromBufferToTextureWithBlitOption;
          cmd_to_tex.src = temp_buffer;
          cmd_to_tex.src_offset = temp_buffer_offset;
          cmd_to_tex.bytes_per_image = 0; // DSV cannot be 3D
          cmd_to_tex.bytes_per_row = bytes_per_row;
          cmd_to_tex.dst = dst->current()->texture();
          cmd_to_tex.level = dst_level;
          cmd_to_tex.slice = dst_slice;
          cmd_to_tex.origin = {DstX, DstY, DstZ};
          cmd_to_tex.size = {src_box.right - src_box.left, src_box.bottom - src_box.top, src_box.back - src_box.front};
          cmd_to_tex.options = (dst_planar_count > 1) ? (dst_planar ? WMTBlitOptionStencilFromDepthStencil
                                                                    : WMTBlitOptionDepthFromDepthStencil)
                                                      : WMTBlitOptionNone;
          return;
        }

        auto &cmd_cp = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_texture_to_texture>();
        cmd_cp.type = WMTBlitCommandCopyFromTextureToTexture;
        cmd_cp.src = src->current()->texture();
        cmd_cp.src_level = src_level;
        cmd_cp.src_slice = src_slice;
        cmd_cp.src_origin = {src_box.left, src_box.top, src_box.front};
        cmd_cp.src_size = {src_box.right - src_box.left, src_box.bottom - src_box.top, src_box.back - src_box.front};
        cmd_cp.dst = dst->current()->texture();
        cmd_cp.dst_level = dst_level;
        cmd_cp.dst_slice = dst_slice;
        cmd_cp.dst_origin = {DstX, DstY, DstZ};
      }
    } else if (pDst->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT) {
      auto &dst = static_cast<MTLD3D12Resource *>(pDst->pResource)->buffer;
      if (!dst)
        return;

      MTL_DXGI_FORMAT_DESC dst_format;
      if (FAILED(MTLQueryDXGIFormat(device_->GetMTLDevice(), pDst->PlacedFootprint.Footprint.Format, dst_format))) {
        WARN("CopyTextureRegion: unsupported format ", pDst->PlacedFootprint.Footprint.Format);
        return;
      }

      if (pSrc->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) {
        auto &src = static_cast<MTLD3D12Resource *>(pSrc->pResource)->texture;
        if (!src)
          return;

        MTL_DXGI_FORMAT_DESC src_format;
        if (FAILED(MTLQueryDXGIFormat(device_->GetMTLDevice(), src_desc.Format, src_format))) {
          WARN("CopyTextureRegion: unsupported format ", src_desc.Format);
          return;
        }
        auto src_planar_count = src_format.PlanarCount;

        auto block_width = dst_format.Flag & MTL_DXGI_FORMAT_BC ? 4 : 1;
        auto dst_elem_size =
            (dst_format.Flag & MTL_DXGI_FORMAT_BC) ? dst_format.BlockSize : dst_format.BytesPerTexel;
        auto dst_depth_pitch = src->textureType() == WMTTextureType3D
                                   ? (pDst->PlacedFootprint.Footprint.Height / block_width) * pDst->PlacedFootprint.Footprint.RowPitch
                                   : 0;

        auto &cmd_cp = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_texture_to_buffer_withblitoption>();
        cmd_cp.type = WMTBlitCommandCopyFromTextureToBufferWithBlitOption;
        cmd_cp.src = src->current()->texture();
        cmd_cp.level = src_level;
        cmd_cp.slice = src_slice;
        cmd_cp.origin = {src_box.left, src_box.top, src_box.front};
        cmd_cp.size = {src_box.right - src_box.left, src_box.bottom - src_box.top, src_box.back - src_box.front};
        cmd_cp.dst = dst->current()->buffer();
        cmd_cp.offset = pDst->PlacedFootprint.Offset + (DstX / block_width) * dst_elem_size +
                        (DstY / block_width) * pDst->PlacedFootprint.Footprint.RowPitch + DstZ * dst_depth_pitch;
        cmd_cp.bytes_per_row = pDst->PlacedFootprint.Footprint.RowPitch;
        cmd_cp.bytes_per_image = dst_depth_pitch;
        cmd_cp.options = (src_planar_count > 1)
                             ? (src_planar ? WMTBlitOptionStencilFromDepthStencil : WMTBlitOptionDepthFromDepthStencil)
                             : WMTBlitOptionNone;
      } else {
        // Both sides are buffers. Per the D3D12 rules the source box and
        // DstX/Y/Z are ignored in this case: the region is described purely by
        // the source footprint, and Width of a buffer footprint is a byte
        // count, so no format conversion is involved.
        auto &src = static_cast<MTLD3D12Resource *>(pSrc->pResource)->buffer;
        if (!src)
          return;

        const auto &src_fp = pSrc->PlacedFootprint.Footprint;
        const auto &dst_fp = pDst->PlacedFootprint.Footprint;
        if (src_fp.Format != dst_fp.Format) {
          WARN("CopyTextureRegion: buffer to buffer copy with mismatched formats");
          return;
        }
        if (src_fp.Width > dst_fp.Width) {
          WARN("CopyTextureRegion: buffer to buffer copy wider than the destination footprint");
          return;
        }

        const uint64_t row_bytes = src_fp.Width;
        const uint32_t rows = src_fp.Height ? src_fp.Height : 1;
        const uint32_t slices = src_fp.Depth ? src_fp.Depth : 1;
        const uint64_t src_pitch = src_fp.RowPitch;
        const uint64_t dst_pitch = dst_fp.RowPitch;

        if (src_pitch == row_bytes && dst_pitch == row_bytes) {
          // Fully contiguous on both sides: one blit for the whole region.
          auto &cmd_cp = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_buffer>();
          cmd_cp.type = WMTBlitCommandCopyFromBufferToBuffer;
          cmd_cp.src = src->current()->buffer();
          cmd_cp.src_offset = pSrc->PlacedFootprint.Offset;
          cmd_cp.dst = dst->current()->buffer();
          cmd_cp.dst_offset = pDst->PlacedFootprint.Offset;
          cmd_cp.copy_length = row_bytes * rows * slices;
          return;
        }

        // Padded footprints: copy one row at a time. Buffer footprints advance
        // by Height * RowPitch per depth slice.
        for (uint32_t z = 0; z < slices; z++) {
          const uint64_t src_slice_off = pSrc->PlacedFootprint.Offset + (uint64_t)z * rows * src_pitch;
          const uint64_t dst_slice_off = pDst->PlacedFootprint.Offset + (uint64_t)z * rows * dst_pitch;
          for (uint32_t y = 0; y < rows; y++) {
            auto &cmd_cp = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_buffer>();
            cmd_cp.type = WMTBlitCommandCopyFromBufferToBuffer;
            cmd_cp.src = src->current()->buffer();
            cmd_cp.src_offset = src_slice_off + (uint64_t)y * src_pitch;
            cmd_cp.dst = dst->current()->buffer();
            cmd_cp.dst_offset = dst_slice_off + (uint64_t)y * dst_pitch;
            cmd_cp.copy_length = row_bytes;
          }
        }
      }
    }
  };

  void STDMETHODCALLTYPE
  CopyResource(ID3D12Resource *pDstResource, ID3D12Resource *pSrcResource) {
    auto *pDst = static_cast<MTLD3D12Resource *>(pDstResource);
    auto *pSrc = static_cast<MTLD3D12Resource *>(pSrcResource);
    if (!pDst || !pSrc || (pDst == pSrc))
      return;

    auto DstDesc = pDst->GetDesc();
    auto SrcDesc = pSrc->GetDesc();
    if (DstDesc.Dimension != SrcDesc.Dimension)
      return;

    if (!PreBlit())
      return;

    if (DstDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
      auto &cmd_cp = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_buffer>();
      cmd_cp.type = WMTBlitCommandCopyFromBufferToBuffer;
      cmd_cp.copy_length = SrcDesc.Width;
      cmd_cp.src = pSrc->buffer->current()->buffer();
      cmd_cp.src_offset = 0;
      cmd_cp.dst = pDst->buffer->current()->buffer();
      cmd_cp.dst_offset = 0;
      return;
    }

    // TODO: handle reinterpret copy
    if (pDst->texture->pixelFormat() != pSrc->texture->pixelFormat()) {
      WARN("CopyResource: TODO: reinterpret copy");
      return;
    }

    auto &cmd_cp = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_texture>();
    cmd_cp.type = WMTBlitCommandCopyTexture;
    cmd_cp.src = pSrc->texture->current()->texture();
    cmd_cp.dst = pDst->texture->current()->texture();
  };

  /**
   * Tile geometry, mirroring MTLD3D12DeviceImpl::GetResourceTiling so that a tile
   * index means the same thing on both sides. 64KB per tile, 64 texel rows, a row
   * pitch of exactly 1024 bytes (8192 texels-worth of bits per row), one texel
   * deep. The pitch being a constant is what makes the linear-buffer side of a
   * tile copy expressible as a D3D12_PLACED_SUBRESOURCE_FOOTPRINT.
   */
  struct TileGeometry {
    D3D12_TILE_SHAPE shape;
    std::vector<D3D12_SUBRESOURCE_TILING> tilings;
    UINT num_subresources;
  };

  bool
  QueryTileGeometry(ID3D12Resource *resource, TileGeometry &out) {
    UINT total = 0;
    D3D12_PACKED_MIP_INFO packed = {};
    UINT count = 0;
    device_->GetResourceTiling(resource, &total, &packed, &out.shape, &count, 0, nullptr);
    if (!out.shape.WidthInTexels || !out.shape.HeightInTexels)
      return false;
    out.tilings.resize(total ? total : 1);
    count = (UINT)out.tilings.size();
    device_->GetResourceTiling(resource, nullptr, &packed, &out.shape, &count, 0, out.tilings.data());
    out.num_subresources = count;
    return count != 0;
  }

  /**
   * One tile <=> one tightly packed 64KB block of the linear buffer.
   *
   * With tiles emulated as fully resident there is no unmap step, so this is the
   * only place where the difference to real tiled resources used to be visible:
   * a save/restore channel through a tile-pool buffer. Copying the texels in and
   * out makes that channel behave, even though no memory is saved.
   */
  void
  CopyOneTile(
      ID3D12Resource *tiled, UINT subresource, UINT tile_x, UINT tile_y, UINT tile_z, const TileGeometry &geom,
      ID3D12Resource *buffer, UINT64 buffer_offset, bool buffer_to_resource
  ) {
    auto desc = tiled->GetDesc();
    auto extent = GetResourceExtent(desc, subresource % (desc.MipLevels ? desc.MipLevels : 1));
    UINT origin_x = tile_x * geom.shape.WidthInTexels;
    UINT origin_y = tile_y * geom.shape.HeightInTexels;
    UINT origin_z = tile_z * geom.shape.DepthInTexels;
    if (origin_x >= (UINT)extent.right || origin_y >= (UINT)extent.bottom || origin_z >= (UINT)extent.back)
      return;
    UINT width = std::min<UINT>(geom.shape.WidthInTexels, (UINT)extent.right - origin_x);
    UINT height = std::min<UINT>(geom.shape.HeightInTexels, (UINT)extent.bottom - origin_y);
    UINT depth = std::min<UINT>(geom.shape.DepthInTexels, (UINT)extent.back - origin_z);

    D3D12_TEXTURE_COPY_LOCATION buffer_loc = {};
    buffer_loc.pResource = buffer;
    buffer_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    buffer_loc.PlacedFootprint.Offset = buffer_offset;
    buffer_loc.PlacedFootprint.Footprint.Format = desc.Format;
    buffer_loc.PlacedFootprint.Footprint.Width = width;
    buffer_loc.PlacedFootprint.Footprint.Height = height;
    buffer_loc.PlacedFootprint.Footprint.Depth = depth;
    buffer_loc.PlacedFootprint.Footprint.RowPitch = 1024; // 8192 bits per row, constant by construction
    D3D12_TEXTURE_COPY_LOCATION resource_loc = {};
    resource_loc.pResource = tiled;
    resource_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    resource_loc.SubresourceIndex = subresource;

    if (buffer_to_resource) {
      D3D12_BOX src_box = {0, 0, 0, width, height, depth};
      CopyTextureRegion(&resource_loc, origin_x, origin_y, origin_z, &buffer_loc, &src_box);
    } else {
      D3D12_BOX src_box = {
          (UINT)origin_x, (UINT)origin_y, (UINT)origin_z, (UINT)origin_x + width, (UINT)origin_y + height,
          (UINT)origin_z + depth};
      CopyTextureRegion(&buffer_loc, 0, 0, 0, &resource_loc, &src_box);
    }
  }

  void STDMETHODCALLTYPE CopyTiles(
      ID3D12Resource *tiled_resource, const D3D12_TILED_RESOURCE_COORDINATE *tile_region_start_coordinate,
      const D3D12_TILE_REGION_SIZE *tile_region_size, ID3D12Resource *buffer, UINT64 buffer_offset,
      D3D12_TILE_COPY_FLAGS flags
  ) {
    if (!tiled_resource || !tile_region_start_coordinate || !tile_region_size || !buffer)
      return;

    const bool buffer_to_resource = flags & D3D12_TILE_COPY_FLAG_LINEAR_BUFFER_TO_SWIZZLED_TILED_RESOURCE;
    auto desc = tiled_resource->GetDesc();

    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
      // A buffer resource tiles as plain 64KB blocks, so the tile copy is the
      // buffer copy it would have been on real hardware.
      UINT64 tiles = tile_region_size->UseBox ? tile_region_size->NumTiles : tile_region_size->NumTiles;
      if (!tiles)
        return;
      UINT64 byte_count = tiles * 65536ull;
      UINT64 resource_offset = tile_region_start_coordinate->X * 65536ull;
      if (buffer_to_resource)
        CopyBufferRegion(tiled_resource, resource_offset, buffer, buffer_offset, byte_count);
      else
        CopyBufferRegion(buffer, buffer_offset, tiled_resource, resource_offset, byte_count);
      return;
    }

    TileGeometry geom;
    if (!QueryTileGeometry(tiled_resource, geom))
      return;

    const UINT subresource = tile_region_start_coordinate->Subresource;
    if (subresource >= geom.num_subresources)
      return;
    auto &tiling = geom.tilings[subresource];

    if (!PreBlit())
      return;

    UINT64 tile_index_in_buffer = 0;
    auto emit = [&](UINT tx, UINT ty, UINT tz) {
      CopyOneTile(
          tiled_resource, subresource, tx, ty, tz, geom, buffer, buffer_offset + tile_index_in_buffer * 65536ull,
          buffer_to_resource
      );
      tile_index_in_buffer++;
    };

    if (tile_region_size->UseBox) {
      UINT x_end = std::min<UINT>(tiling.WidthInTiles, tile_region_start_coordinate->X + tile_region_size->Width);
      UINT y_end = std::min<UINT>(tiling.HeightInTiles, tile_region_start_coordinate->Y + tile_region_size->Height);
      UINT z_end = std::min<UINT>(tiling.DepthInTiles, tile_region_start_coordinate->Z + tile_region_size->Depth);
      for (UINT z = tile_region_start_coordinate->Z; z < z_end; z++)
        for (UINT y = tile_region_start_coordinate->Y; y < y_end; y++)
          for (UINT x = tile_region_start_coordinate->X; x < x_end; x++)
            emit(x, y, z);
    } else {
      // NumTiles consecutive tiles from the coordinate, walking the subresource
      // row-major in tile space. Engines use this to save a whole mip at once.
      UINT linear = tile_region_start_coordinate->X +
                    (tile_region_start_coordinate->Y + tile_region_start_coordinate->Z * tiling.HeightInTiles) *
                        tiling.WidthInTiles;
      UINT total = tiling.WidthInTiles * tiling.HeightInTiles * tiling.DepthInTiles;
      UINT count = std::min<UINT>(tile_region_size->NumTiles, total > linear ? total - linear : 0);
      if (count != tile_region_size->NumTiles) {
        static bool warned = false;
        if (!warned) {
          warned = true;
          WARN("CopyTiles: region runs past the end of subresource ", subresource, ", clamping to ", count, " tiles");
        }
      }
      for (UINT i = 0; i < count; i++, linear++) {
        UINT x = linear % tiling.WidthInTiles;
        UINT y = (linear / tiling.WidthInTiles) % tiling.HeightInTiles;
        UINT z = linear / (tiling.WidthInTiles * tiling.HeightInTiles);
        emit(x, y, z);
      }
    }
    return;
  };

  void STDMETHODCALLTYPE ResolveSubresource(
      ID3D12Resource *pDstResource, UINT DstSubresource, ID3D12Resource *pSrcResource, UINT SrcSubresource,
      DXGI_FORMAT Format
  ) {
    auto *pDst = static_cast<MTLD3D12Resource *>(pDstResource);
    auto *pSrc = static_cast<MTLD3D12Resource *>(pSrcResource);

    if (!pDst->texture || !pSrc->texture)
      return;
    profile::bump(profile::counters().resolves);

    auto DstMips = pDst->texture->miplevelCount();
    auto DstLevel = DstSubresource % DstMips;
    auto DstSlice = DstSubresource / DstMips;

    auto resolve = StartCommandListPass<ResolveEncoderData>();

    MTL_DXGI_FORMAT_DESC format_desc;
    if (FAILED(MTLQueryDXGIFormat(device_->GetMTLDevice(), Format, format_desc))) {
      ERR("ResolveSubresource: invalid format ", Format);
      return;
    }
    {
      auto format = format_desc.PixelFormat;
      TextureViewDescriptor src_desc;
      auto &src = pSrc->texture;
      auto &dst = pDst->texture;
      src_desc.format = format;
      src_desc.type = src->textureType();
      src_desc.arraySize = 1;
      src_desc.firstArraySlice = SrcSubresource; // src must be a MS(Array) texture which has exactly 1 mipmap level
      src_desc.miplevelCount = 1;
      src_desc.firstMiplevel = 0;

      TextureViewDescriptor dst_desc;
      dst_desc.format = format;
      dst_desc.type = WMTTextureType2D;
      dst_desc.arraySize = 1;
      dst_desc.firstArraySlice = DstSlice;
      dst_desc.miplevelCount = 1;
      dst_desc.firstMiplevel = DstLevel;

      auto src_view = src->createView(src_desc);
      auto dst_view = dst->createView(dst_desc);

      resolve->src = src->view(src_view);
      resolve->dst = dst->view(dst_view);
    }
    EndCommandListPass();
  };

  void STDMETHODCALLTYPE
  IASetPrimitiveTopology(D3D12_PRIMITIVE_TOPOLOGY Topology) {
    if (topology_ != Topology) {
      topology_ = Topology;
      dirty_state_.set(DirtyState::Topology);
    }
  };

  void STDMETHODCALLTYPE
  RSSetViewports(UINT NumViewports, const D3D12_VIEWPORT *pViewports) {
    if (NumViewports > D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE)
      return;
    num_viewports = NumViewports;
    for (auto i = 0u; i < NumViewports; i++) {
      viewports[i] = pViewports[i];
    }
    dirty_state_.set(DirtyState::Viewport);
  };

  void STDMETHODCALLTYPE
  RSSetScissorRects(UINT NumRects, const D3D12_RECT *rects) {
    if (NumRects > D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE)
      return;
    num_scissors = NumRects;
    for (auto i = 0u; i < NumRects; i++) {
      scissors[i] = rects[i];
    }
    dirty_state_.set(DirtyState::ScissorRect);
  };

  void STDMETHODCALLTYPE
  OMSetBlendFactor(const FLOAT BlendFactors[4]) {
    if (BlendFactors) {
      memcpy(blend_factor_, BlendFactors, std::size(blend_factor_) * sizeof(blend_factor_[0]));
    } else {
      blend_factor_[0] = 1.0f;
      blend_factor_[1] = 1.0f;
      blend_factor_[2] = 1.0f;
      blend_factor_[3] = 1.0f;
    }
    dirty_state_.set(DirtyState::BlendFactor);
  };

  void STDMETHODCALLTYPE
  OMSetStencilRef(UINT StencilRef) {
    if (stencil_ref_ == (UINT8)StencilRef)
      return;
    stencil_ref_ = (UINT8)StencilRef;
    dirty_state_.set(DirtyState::StencilRef);
  };

  void STDMETHODCALLTYPE
  SetPipelineState(ID3D12PipelineState *pPSO) {
    if (!pPSO) {
      pso_graphics_ = nullptr;
      pso_compute_ = nullptr;
      dirty_state_.set(DirtyState::GraphicsPipelineState, DirtyState::ComputePipelineState);
      return;
    }

    auto pso = static_cast<MTLD3D12PipelineState *>(pPSO);
    if (pso->IsComputePipelineState) {
      auto compute_pso = static_cast<MTLD3D12ComputePipelineState *>(pPSO);
      if (pso_compute_.ptr() == compute_pso)
        return;
      pso_compute_ = compute_pso;
      pso_graphics_ = nullptr;
      dirty_state_.set(DirtyState::GraphicsPipelineState, DirtyState::ComputePipelineState);
      return;
    }

    auto graphics_pso = static_cast<MTLD3D12GraphicsPipelineState *>(pPSO);
    if (pso_graphics_.ptr() == graphics_pso)
      return;
    pso_graphics_ = graphics_pso;
    pso_compute_ = nullptr;
    dirty_state_.set(DirtyState::GraphicsPipelineState, DirtyState::ComputePipelineState, DirtyState::VertexBuffer);
  };

  void STDMETHODCALLTYPE ResourceBarrier(UINT Count, const D3D12_RESOURCE_BARRIER *barriers) {
    if (!barriers || !Count)
      return;
    profile::bump(profile::counters().barriers, Count);
    /**
     * A barrier carries no work of its own. What it does say is that the pass
     * currently open can no longer treat its tile memory as the newest copy:
     *
     * - transition: the resource is about to be used in a different role, which
     *   is exactly the "write here, read back there" pattern that needs the
     *   encoder to close;
     * - aliasing: the memory is reused, so whatever was written through the
     *   previous resource has to land first;
     * - UAV: two unordered accesses need an ordering point, and with untracked
     *   resources the encoder boundary (plus its fence) is that point.
     *
     * The split is deferred to the next draw/dispatch/blit so that a run of
     * barriers costs one split instead of one each.
     */
    for (unsigned i = 0; i < Count; i++) {
      switch (barriers[i].Type) {
      case D3D12_RESOURCE_BARRIER_TYPE_TRANSITION:
      case D3D12_RESOURCE_BARRIER_TYPE_ALIASING:
      case D3D12_RESOURCE_BARRIER_TYPE_UAV:
        barrier_pending_ = true;
        break;
      default:
        WARN("ResourceBarrier: unknown barrier type ", (unsigned)barriers[i].Type);
        break;
      }
    }
  };

  void STDMETHODCALLTYPE ExecuteBundle(ID3D12GraphicsCommandList *CommandList) {
    if (!CommandList)
      return;
    auto bundle = static_cast<MTLD3D12GraphicsCommandListImpl *>(CommandList);
    if (!bundle->allocator_ || bundle->encoder_count == std::numeric_limits<size_t>::max()) {
      // Still recording (or never closed): replaying a half-written chain would
      // link garbage into this list.
      WARN("ExecuteBundle: the bundle is still being recorded, skipping it");
      return;
    }

    unsigned spliced = 0, skipped = 0;
    /**
    Passes hang off each header in encoder_lists_ as a linked list, so the list
    has to be walked node by node: iterating the headers alone would only visit
    their Null placeholders and splice nothing at all.
    */
    for (auto &head : bundle->allocator_->encoder_lists_) {
      for (EncoderData *node = head.next; node; node = node->next) {
        auto &pass = *node;
      if (pass.type == EncoderType::Render) {
        /**
        Bundles inherit the caller's render targets, so splice into the caller's
        pass. When no pass is open yet, PreDraw() builds one from the state this
        list currently has bound, which is exactly what the bundle expects.

        A bundle that only clears (a recorded ClearRenderTargetView without any
        draw) carries all of its work in the prepass chain, and that needs no
        pipeline state at all; only an actual draw requires one.
        */
        auto src = static_cast<RenderEncoderData *>(&pass);
        bool const src_has_draws = src->cmd_head.next.ptr != nullptr;
        if (src_has_draws && !pso_graphics_) {
          skipped++;
          continue;
        }
        if (list_current_encoder_type_ != EncoderType::Render) {
          // Ignore the status: with no PSO this still opens a pass that the
          // prepass (clear) commands can be spliced into.
          if (PreDraw() == DrawCallStatus::Invalid && src_has_draws) {
            skipped++;
            continue;
          }
        }
        if (list_current_encoder_type_ != EncoderType::Render) {
          skipped++;
          continue;
        }
        auto dst = static_cast<RenderEncoderData *>(allocator_->encoder_current);
        dst->use_visibility_result = dst->use_visibility_result || src->use_visibility_result;
        SpliceCommandHead(dst->cmd_prepass_tail, src->cmd_prepass_head.next.ptr);
        SpliceCommandHead(dst->cmd_tail, src->cmd_head.next.ptr);
        spliced++;
      } else if (pass.type == EncoderType::Compute) {
        if (list_current_encoder_type_ != EncoderType::Compute) {
          skipped++;
          continue;
        }
        auto src = static_cast<ComputeEncoderData *>(&pass);
        auto dst = static_cast<ComputeEncoderData *>(allocator_->encoder_current);
        SpliceCommandHead(dst->cmd_tail, src->cmd_head.next.ptr);
        spliced++;
      } else if (pass.type == EncoderType::Clear) {
        /**
        A full-target clear is recorded as its own single-encoder pass, so a
        bundle holding nothing but ClearRenderTargetView lands here. Re-issue it
        on this list: the pass carries the whole description with it.
        */
        auto src = static_cast<ClearEncoderData *>(&pass);
        auto dst = StartCommandListPass<ClearEncoderData>();
        dst->color = src->color;
        dst->attachment = src->attachment;
        dst->clear_dsv = src->clear_dsv;
        dst->array_length = src->array_length;
        dst->width = src->width;
        dst->height = src->height;
        dst->depth_plane = src->depth_plane;
        EndCommandListPass();
        spliced++;
      } else if (pass.type == EncoderType::Blit) {
        // A blit pass inside a bundle would have to be replayed between draws;
        // the blit encoder is separate and cannot be interleaved here.
        skipped++;
      }
      }
    }

    /**
    Bundle state changes must not leak into the caller. The spliced commands do
    carry their own PSO and binding commands, so invalidating the dirty flags makes
    the next draw of this list re-emit its full state instead of assuming the
    bundle left the pipeline untouched.
    */
    dirty_state_.set(DirtyState::GraphicsPipelineState);
    dirty_state_.set(DirtyState::GraphicsRootArguments);
    dirty_state_.set(DirtyState::VertexBuffer);

    profile::bump(profile::counters().bundles);

    if (!spliced && skipped) {
      WARN("ExecuteBundle: no recorded pass could be spliced (", skipped, " skipped)");
    }
  };

  void STDMETHODCALLTYPE SetDescriptorHeaps(UINT HeapCount, ID3D12DescriptorHeap *const *Heaps) {
    // no need to do anything here because because we encode the full descriptor table address in root argument
  };

  void STDMETHODCALLTYPE
  SetComputeRootSignature(ID3D12RootSignature *pRootSignature) {
    if (rootsig_compute_.ptr() == pRootSignature)
      return;
    if (pRootSignature) {
      rootsig_compute_ = static_cast<MTLD3D12RootSignature *>(pRootSignature);
      assert(rootsig_compute_->UploadQwords < std::size(rootarg_compute_staging_));
    } else {
      rootsig_compute_ = nullptr;
    }
    dirty_state_.set(DirtyState::ComputeRootArguments, DirtyState::ComputeRootSignature);
  };

  void STDMETHODCALLTYPE
  SetGraphicsRootSignature(ID3D12RootSignature *pRootSignature) {
    if (rootsig_graphics_.ptr() == pRootSignature)
      return;
    if (pRootSignature) {
      rootsig_graphics_ = static_cast<MTLD3D12RootSignature *>(pRootSignature);
      assert(rootsig_graphics_->UploadQwords < std::size(rootarg_graphics_staging_));
    } else {
      rootsig_graphics_ = nullptr;
    }
    dirty_state_.set(DirtyState::GraphicsRootArguments, DirtyState::GraphicsRootSignature);
  };

  void STDMETHODCALLTYPE SetComputeRootDescriptorTable(UINT Index, D3D12_GPU_DESCRIPTOR_HANDLE BaseDescriptor) {
    if (!rootsig_compute_)
      return;
    if (Index >= rootsig_compute_->ParameterSlots)
      return;
    rootarg_compute_staging_[rootsig_compute_->SlotQwordOffsets[Index]] =
        BaseDescriptor.ptr ? BaseDescriptor.ptr : device_->GetNullDescriptorAddress();
    dirty_state_.set(DirtyState::ComputeRootArguments);
  };

  void STDMETHODCALLTYPE
  SetGraphicsRootDescriptorTable(UINT Index, D3D12_GPU_DESCRIPTOR_HANDLE BaseDescriptor) {
    if (!rootsig_graphics_)
      return;
    if (Index >= rootsig_graphics_->ParameterSlots)
      return;
    rootarg_graphics_staging_[rootsig_graphics_->SlotQwordOffsets[Index]] =
        BaseDescriptor.ptr ? BaseDescriptor.ptr : device_->GetNullDescriptorAddress();
    dirty_state_.set(DirtyState::GraphicsRootArguments);
  };

  void STDMETHODCALLTYPE SetComputeRoot32BitConstant(UINT Index, UINT Data, UINT DstOffset) {
    if (!rootsig_compute_)
      return;
    if (Index >= rootsig_compute_->ParameterSlots)
      return;
    auto dst = reinterpret_cast<uint32_t *>(rootarg_compute_staging_ + rootsig_compute_->SlotQwordOffsets[Index]);
    dst[DstOffset] = Data;
    dirty_state_.set(DirtyState::ComputeRootArguments);
  };

  void STDMETHODCALLTYPE
  SetGraphicsRoot32BitConstant(UINT Index, UINT Data, UINT DstOffset) {
    if (!rootsig_graphics_)
      return;
    if (Index >= rootsig_graphics_->ParameterSlots)
      return;
    auto dst = reinterpret_cast<uint32_t *>(rootarg_graphics_staging_ + rootsig_graphics_->SlotQwordOffsets[Index]);
    dst[DstOffset] = Data;
    dirty_state_.set(DirtyState::GraphicsRootArguments);
  };

  void STDMETHODCALLTYPE
  SetComputeRoot32BitConstants(UINT Index, UINT ConstantCount, const void *pData, UINT DstOffset) {
    if (!rootsig_compute_)
      return;
    if (Index >= rootsig_compute_->ParameterSlots)
      return;
    auto src = reinterpret_cast<const uint32_t *>(pData);
    auto dst = reinterpret_cast<uint32_t *>(rootarg_compute_staging_ + rootsig_compute_->SlotQwordOffsets[Index]);
    for (unsigned i = 0; i < ConstantCount; i++) {
      dst[i + DstOffset] = src[i];
    }
    dirty_state_.set(DirtyState::ComputeRootArguments);
  };

  void STDMETHODCALLTYPE
  SetGraphicsRoot32BitConstants(UINT Index, UINT ConstantCount, const void *pData, UINT DstOffset) {
    if (!rootsig_graphics_)
      return;
    if (Index >= rootsig_graphics_->ParameterSlots)
      return;
    auto src = reinterpret_cast<const uint32_t *>(pData);
    auto dst = reinterpret_cast<uint32_t *>(rootarg_graphics_staging_ + rootsig_graphics_->SlotQwordOffsets[Index]);
    for (unsigned i = 0; i < ConstantCount; i++) {
      dst[i + DstOffset] = src[i];
    }
    dirty_state_.set(DirtyState::GraphicsRootArguments);
  };

  void STDMETHODCALLTYPE SetComputeRootConstantBufferView(UINT Index, D3D12_GPU_VIRTUAL_ADDRESS VA) {
    if (!rootsig_compute_)
      return;
    if (Index >= rootsig_compute_->ParameterSlots)
      return;
    rootarg_compute_staging_[rootsig_compute_->SlotQwordOffsets[Index]] = VA ? VA : device_->GetNullBufferAddress();
    dirty_state_.set(DirtyState::ComputeRootArguments);
  };

  void STDMETHODCALLTYPE
  SetGraphicsRootConstantBufferView(UINT Index, D3D12_GPU_VIRTUAL_ADDRESS VA) {
    if (!rootsig_graphics_)
      return;
    if (Index >= rootsig_graphics_->ParameterSlots)
      return;
    rootarg_graphics_staging_[rootsig_graphics_->SlotQwordOffsets[Index]] = VA ? VA : device_->GetNullBufferAddress();
    dirty_state_.set(DirtyState::GraphicsRootArguments);
  };

  void STDMETHODCALLTYPE SetComputeRootShaderResourceView(UINT Index, D3D12_GPU_VIRTUAL_ADDRESS VA) {
    if (!rootsig_compute_)
      return;
    if (Index >= rootsig_compute_->ParameterSlots)
      return;
    rootarg_compute_staging_[rootsig_compute_->SlotQwordOffsets[Index]] = VA ? VA : device_->GetNullBufferAddress();
    dirty_state_.set(DirtyState::ComputeRootArguments);
  };

  void STDMETHODCALLTYPE
  SetGraphicsRootShaderResourceView(UINT Index, D3D12_GPU_VIRTUAL_ADDRESS VA) {
    if (!rootsig_graphics_)
      return;
    if (Index >= rootsig_graphics_->ParameterSlots)
      return;
    rootarg_graphics_staging_[rootsig_graphics_->SlotQwordOffsets[Index]] = VA ? VA : device_->GetNullBufferAddress();
    dirty_state_.set(DirtyState::GraphicsRootArguments);
  };

  void STDMETHODCALLTYPE SetComputeRootUnorderedAccessView(UINT Index, D3D12_GPU_VIRTUAL_ADDRESS VA) {
    if (!rootsig_compute_)
      return;
    if (Index >= rootsig_compute_->ParameterSlots)
      return;
    rootarg_compute_staging_[rootsig_compute_->SlotQwordOffsets[Index]] = VA ? VA : device_->GetNullBufferAddress();
    dirty_state_.set(DirtyState::ComputeRootArguments);
  };

  void STDMETHODCALLTYPE
  SetGraphicsRootUnorderedAccessView(UINT Index, D3D12_GPU_VIRTUAL_ADDRESS VA) {
    if (!rootsig_graphics_)
      return;
    if (Index >= rootsig_graphics_->ParameterSlots)
      return;
    rootarg_graphics_staging_[rootsig_graphics_->SlotQwordOffsets[Index]] = VA ? VA : device_->GetNullBufferAddress();
    dirty_state_.set(DirtyState::GraphicsRootArguments);
  };

  void STDMETHODCALLTYPE
  IASetIndexBuffer(const D3D12_INDEX_BUFFER_VIEW *pView) {
    auto index_buffer_allocation = pView ? device_->LookupBufferByVA(pView->BufferLocation, &index_offset) : nullptr;
    if (index_buffer_allocation) {
      index_buffer_address = pView->BufferLocation;
      index_buffer = index_buffer_allocation->buffer();
      index_type = pView->Format == DXGI_FORMAT_R32_UINT ? WMTIndexTypeUInt32 : WMTIndexTypeUInt16;
    } else {
      index_buffer_address = 0;
      index_buffer = {};
      index_type = {};
      index_offset = {};
    }
  };

  void STDMETHODCALLTYPE
  IASetVertexBuffers(UINT StartSlot, UINT Count, const D3D12_VERTEX_BUFFER_VIEW *Views) {
    if (!Views)
      return;
    
    for (unsigned Slot = StartSlot; Slot < StartSlot + Count; Slot++) {
      vertex_buffers_[Slot] = Views[Slot - StartSlot];
    }
    dirty_state_.set(DirtyState::VertexBuffer);
  };

  void STDMETHODCALLTYPE SOSetTargets(UINT StartSlot, UINT Count, const D3D12_STREAM_OUTPUT_BUFFER_VIEW *Views) {
    // Stream output has no Metal equivalent in this backend; the draws still
    // run, they just do not write their SO buffers.
    WARN("SOSetTargets: stream output is not supported, ignoring ", Count, " target(s) at slot ", StartSlot);
  };

  void STDMETHODCALLTYPE
  OMSetRenderTargets(
      UINT NumRTV, const D3D12_CPU_DESCRIPTOR_HANDLE *RTVs, WINBOOL SingleDescriptor,
      const D3D12_CPU_DESCRIPTOR_HANDLE *DSV
  ) {
    EndCommandListPass();

    num_rtvs = NumRTV;
    for (unsigned i = 0; i < NumRTV; i++) {
      auto RTV = SingleDescriptor ? D3D12_CPU_DESCRIPTOR_HANDLE{RTVs[0].ptr + i * 32 /* kRTVDSVHeapIncrementalSize */}
                                  : RTVs[i];
      rtvs[i] = RTV;
    }
    dsv = DSV ? *DSV : D3D12_CPU_DESCRIPTOR_HANDLE();
  };

  void STDMETHODCALLTYPE
  ClearDepthStencilView(
      D3D12_CPU_DESCRIPTOR_HANDLE DSV, D3D12_CLEAR_FLAGS Flags, FLOAT Depth, UINT8 Stencil, UINT RectCount,
      const D3D12_RECT *Rects
  ) {
    auto [Heap, Index] = GetRenderTargetHeap(device_, DSV);
    auto AttachmentDesc = Heap->GetRenderTarget(Index);
    if (!AttachmentDesc.Texture)
      return;
    profile::bump(profile::counters().clears);
    auto CheckedFlags = Flags & DepthStencilPlanarFlags(AttachmentDesc.Texture->pixelFormat(AttachmentDesc.View));
    if (!CheckedFlags)
      return;
    if (Rects) {
      EndCommandListPass();
      allocator_->clear_rtv_.begin(AttachmentDesc.Texture, AttachmentDesc.View, 0, CheckedFlags);
      for (unsigned i = 0; i < RectCount; i++) {
        auto rect = Rects[i];
        uint32_t rect_offset_x = std::max(rect.left, (LONG)0);
        uint32_t rect_offset_y = std::max(rect.top, (LONG)0);
        int32_t rect_width = rect.right - rect_offset_x;
        int32_t rect_height = rect.bottom - rect_offset_y;
        if (rect_height <= 0 || rect_width <= 0)
          continue;
        allocator_->clear_rtv_.clear(rect_offset_x, rect_offset_y, rect_width, rect_height, Depth, Stencil);
      }
      allocator_->clear_rtv_.end();
      return;
    }
    auto encoder_info = StartCommandListPass<ClearEncoderData>();
    encoder_info->clear_dsv = CheckedFlags;
    encoder_info->depth_stencil = {Depth, Stencil};
    encoder_info->attachment = AttachmentDesc.Texture->view(AttachmentDesc.View);
    encoder_info->array_length = AttachmentDesc.RenderTargetArrayLength;
    encoder_info->width = AttachmentDesc.Width;
    encoder_info->height = AttachmentDesc.Height;
    encoder_info->depth_plane = 0;

    EndCommandListPass();
  };

  void STDMETHODCALLTYPE
  ClearRenderTargetView(
      D3D12_CPU_DESCRIPTOR_HANDLE RTV, const FLOAT Color[4], UINT RectCount, const D3D12_RECT *Rects
  ) {
    auto [Heap, Index] = GetRenderTargetHeap(device_, RTV);
    auto AttachmentDesc = Heap->GetRenderTarget(Index);
    if (!AttachmentDesc.Texture)
      return;
    profile::bump(profile::counters().clears);
    if (Rects) {
      EndCommandListPass();
      allocator_->clear_rtv_.begin(AttachmentDesc.Texture, AttachmentDesc.View, AttachmentDesc.DepthPlane);
      for (unsigned i = 0; i < RectCount; i++) {
        auto rect = Rects[i];
        uint32_t rect_offset_x = std::max(rect.left, (LONG)0);
        uint32_t rect_offset_y = std::max(rect.top, (LONG)0);
        int32_t rect_width = rect.right - rect_offset_x;
        int32_t rect_height = rect.bottom - rect_offset_y;
        if (rect_height <= 0 || rect_width <= 0)
          continue;
        allocator_->clear_rtv_.clear(
            rect_offset_x, rect_offset_y, rect_width, rect_height, AttachmentDesc.RenderTargetArrayLength,
            {Color[0], Color[1], Color[2], Color[3]}
        );
      }
      allocator_->clear_rtv_.end();
      return;
    }
    auto encoder_info = StartCommandListPass<ClearEncoderData>();
    encoder_info->clear_dsv = 0;
    encoder_info->color = {Color[0], Color[1], Color[2], Color[3]};
    SanitizeRTVClearColor(AttachmentDesc.Texture->pixelFormat(AttachmentDesc.View), encoder_info->color);
    encoder_info->attachment = AttachmentDesc.Texture->view(AttachmentDesc.View);
    encoder_info->array_length = AttachmentDesc.RenderTargetArrayLength;
    encoder_info->width = AttachmentDesc.Width;
    encoder_info->height = AttachmentDesc.Height;
    encoder_info->depth_plane = AttachmentDesc.DepthPlane;
    EndCommandListPass();
  };

  void STDMETHODCALLTYPE
  ClearUnorderedAccessViewUint(
      D3D12_GPU_DESCRIPTOR_HANDLE GpuHandle, D3D12_CPU_DESCRIPTOR_HANDLE CpuHandle, ID3D12Resource *pResource,
      const UINT Values[4], UINT RectCount, const D3D12_RECT *pRects
  ) {
    auto [Heap, Index] = GetShaderVisibleDescriptorHeap(device_, CpuHandle);
    auto &Descriptor = Heap->GetDescriptor(Index);
    auto color = std::array<uint32_t, 4>({Values[0], Values[1], Values[2], Values[3]});
    D3D12_RECT full_rect;
    EndCommandListPass();
    switch (Descriptor.type) {
    case ShaderVisibleDescriptorType::UAVBuffer: {
      allocator_->clear_uav_.begin(color, Descriptor.UAVBuffer.buffer);
      full_rect = {
          (LONG)Descriptor.UAVBuffer.slice.byteOffset >> 2, 0,
          (LONG)((Descriptor.UAVBuffer.slice.byteOffset + Descriptor.UAVBuffer.slice.byteLength) >> 2), 1
      };
      break;
    }
    case ShaderVisibleDescriptorType::UAVTexture: {
      allocator_->clear_uav_.begin(color, Descriptor.UAVTexture.texture, Descriptor.UAVTexture.view);
      full_rect = {
          0, 0, (LONG)Descriptor.UAVTexture.texture->width(Descriptor.UAVTexture.view),
          (LONG)Descriptor.UAVTexture.texture->height(Descriptor.UAVTexture.view)
      };
      break;
    }
    case ShaderVisibleDescriptorType::UAVTexelBuffer: {
      allocator_->clear_uav_.begin(color, Descriptor.UAVTexelBuffer.buffer, Descriptor.UAVTexelBuffer.view);
      full_rect = {
          (LONG)Descriptor.UAVTexelBuffer.slice.firstElement, 0,
          (LONG)(Descriptor.UAVTexelBuffer.slice.firstElement + Descriptor.UAVTexelBuffer.slice.elementCount), 1
      };
      break;
    }
    default:
      allocator_->clear_uav_.end();
      return;
    }

    const D3D12_RECT *rects = RectCount > 0 ? pRects : &full_rect;
    UINT rect_count = RectCount > 0 ? RectCount : 1;

    for (unsigned i = 0; i < rect_count; i++) {
      auto &rect = rects[i];
      auto width = rect.right - rect.left;
      auto height = rect.bottom - rect.top;
      if (width <= 0 || height <= 0)
        continue;
      allocator_->clear_uav_.clear(rect.left, rect.top, width, height);
    }

    allocator_->clear_uav_.end();
  };

  void STDMETHODCALLTYPE
  ClearUnorderedAccessViewFloat(
      D3D12_GPU_DESCRIPTOR_HANDLE GpuHandle, D3D12_CPU_DESCRIPTOR_HANDLE CpuHandle, ID3D12Resource *pResource,
      const float Values[4], UINT RectCount, const D3D12_RECT *pRects
  ) {
    auto [Heap, Index] = GetShaderVisibleDescriptorHeap(device_, CpuHandle);
    auto &Descriptor = Heap->GetDescriptor(Index);
    auto color = std::array<float, 4>({Values[0], Values[1], Values[2], Values[3]});
    D3D12_RECT full_rect;
    EndCommandListPass();
    switch (Descriptor.type) {
    case ShaderVisibleDescriptorType::UAVBuffer: {
      allocator_->clear_uav_.begin(color, Descriptor.UAVBuffer.buffer);
      full_rect = {
          (LONG)Descriptor.UAVBuffer.slice.byteOffset >> 2, 0,
          (LONG)((Descriptor.UAVBuffer.slice.byteOffset + Descriptor.UAVBuffer.slice.byteLength) >> 2), 1
      };
      break;
    }
    case ShaderVisibleDescriptorType::UAVTexture: {
      allocator_->clear_uav_.begin(color, Descriptor.UAVTexture.texture, Descriptor.UAVTexture.view);
      full_rect = {
          0, 0, (LONG)Descriptor.UAVTexture.texture->width(Descriptor.UAVTexture.view),
          (LONG)Descriptor.UAVTexture.texture->height(Descriptor.UAVTexture.view)
      };
      break;
    }
    case ShaderVisibleDescriptorType::UAVTexelBuffer: {
      allocator_->clear_uav_.begin(color, Descriptor.UAVTexelBuffer.buffer, Descriptor.UAVTexelBuffer.view);
      full_rect = {
          (LONG)Descriptor.UAVTexelBuffer.slice.firstElement, 0,
          (LONG)(Descriptor.UAVTexelBuffer.slice.firstElement + Descriptor.UAVTexelBuffer.slice.elementCount), 1
      };
      break;
    }
    default:
      allocator_->clear_uav_.end();
      return;
    }

    const D3D12_RECT *rects = RectCount > 0 ? pRects : &full_rect;
    UINT rect_count = RectCount > 0 ? RectCount : 1;

    for (unsigned i = 0; i < rect_count; i++) {
      auto &rect = rects[i];
      auto width = rect.right - rect.left;
      auto height = rect.bottom - rect.top;
      if (width <= 0 || height <= 0)
        continue;
      allocator_->clear_uav_.clear(rect.left, rect.top, width, height);
    }

    allocator_->clear_uav_.end();
  };

  void STDMETHODCALLTYPE DiscardResource(ID3D12Resource *pResource, const D3D12_DISCARD_REGION *pRegion) {
    // do nothing for now
  };

  void STDMETHODCALLTYPE
  BeginQuery(ID3D12QueryHeap *pHeap, D3D12_QUERY_TYPE Type, UINT Index) {
    switch (Type) {
    case D3D12_QUERY_TYPE_OCCLUSION:
    case D3D12_QUERY_TYPE_BINARY_OCCLUSION: {
      if (!occlusion_query_state_.Begin(
              static_cast<MTLD3D12QueryHeap *>(pHeap), Index, vro_state_.getNextReadOffset()
          )) {
        ERR("D3D12CommandList::BeginQuery(): exists outstanding `BeginQuery()` of occlusion query at index ", Index);
        cmdlist_valid_ = false;
      }
      break;
    }
    case D3D12_QUERY_TYPE_TIMESTAMP: {
      // D3D12 records a timestamp at EndQuery only; BeginQuery is a no-op here
      // and keeping it silent avoids aborting titles that call both.
      break;
    }
    case D3D12_QUERY_TYPE_PIPELINE_STATISTICS: {
      // Statistic counters are absolute per pass, so the BeginQuery sample is what
      // makes the delta possible: slot i owns samples 2*i (begin) and 2*i+1 (end).
      auto heap = static_cast<MTLD3D12QueryHeap *>(pHeap);
      EmitCounterSample(heap->statistic_sample_buffer_handle, Index * 2);
      break;
    }
    default: {
      DEBUG("BeginQuery ", Type);
      break;
    }
    }
  };

  void STDMETHODCALLTYPE
  EndQuery(ID3D12QueryHeap *pHeap, D3D12_QUERY_TYPE Type, UINT Index) {
    switch (Type) {
    case D3D12_QUERY_TYPE_OCCLUSION:
    case D3D12_QUERY_TYPE_BINARY_OCCLUSION: {
      if (!occlusion_query_state_.End(static_cast<MTLD3D12QueryHeap *>(pHeap), Index, vro_state_.getNextReadOffset())) {
        ERR("D3D12CommandList::EndQuery(): called without corresponding `BeginQuery()` at index ", Index);
        cmdlist_valid_ = false;
      }
      break;
    }
    case D3D12_QUERY_TYPE_TIMESTAMP: {
      auto heap = static_cast<MTLD3D12QueryHeap *>(pHeap);
      /**
      A timestamp is an encoder boundary and never an in-pass command. With no
      pass open there is nothing to hang the boundary on, and the sample would
      stay in the deferred queue until some later pass claimed it, which loses it
      whenever the list contains no further work. Give it a throwaway compute
      pass instead: a blit pass is cheaper, but its sampling point is the one this
      GPU reports as unsupported (`AtBlitBoundary`), so the sample came back as
      zero in one run out of six.
      */
      if (heap->counter_sample_buffer_handle && list_current_encoder_type_ == EncoderType::Null)
        PreCounterSamplePass();
      EmitCounterSample(heap->counter_sample_buffer_handle, Index, true);
      ClosePassForCounterSample();
      break;
    }
    case D3D12_QUERY_TYPE_PIPELINE_STATISTICS: {
      auto heap = static_cast<MTLD3D12QueryHeap *>(pHeap);
      EmitCounterSample(heap->statistic_sample_buffer_handle, Index * 2 + 1, true);
      ClosePassForCounterSample();
      break;
    }
    default: {
      DEBUG("EndQuery ", Type);
      break;
    }
    }
  };

  void STDMETHODCALLTYPE
  ResolveQueryData(
      ID3D12QueryHeap *pHeap, D3D12_QUERY_TYPE Type, UINT StartIndex, UINT QueryCount, ID3D12Resource *pDstBuffer,
      UINT64 AlignedDstBufferOffset
  ) {
    if (Type == D3D12_QUERY_TYPE_OCCLUSION || Type == D3D12_QUERY_TYPE_BINARY_OCCLUSION) {
      auto heap = static_cast<MTLD3D12QueryHeap *>(pHeap);
      OcclusionQueryResolveInfo info;
      for (unsigned i = 0; i < QueryCount; i++) {
        if (occlusion_query_state_.GetResolveInfo(heap, StartIndex + i, info)) {
          if (~info.visibility_offset_start)
            ResolveOcclusionQueryData(info);
        } else {
          ERR("D3D12CommandList::ResolveQueryData(): `BeginQuery()` without corresponding `EndQuery()` at index ", StartIndex + i);
          cmdlist_valid_ = false;
        }
      }

      if (!PreBlit())
        return;

      auto Dst = static_cast<MTLD3D12Resource *>(pDstBuffer);
      for (unsigned i = 0; i < QueryCount; i++) {
        auto &cmd_cp = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_buffer>();
        cmd_cp.type = WMTBlitCommandCopyFromBufferToBuffer;
        cmd_cp.src = heap->query_heap;
        cmd_cp.dst = Dst->buffer->current()->buffer();
        cmd_cp.src_offset = sizeof(uint64_t) * ((StartIndex + i) * 2 + (Type == D3D12_QUERY_TYPE_BINARY_OCCLUSION));
        cmd_cp.dst_offset = AlignedDstBufferOffset + sizeof(uint64_t) * i;
        cmd_cp.copy_length = sizeof(uint64_t);
      }

      return;
    }
    if (Type == D3D12_QUERY_TYPE_TIMESTAMP) {
      auto heap = static_cast<MTLD3D12QueryHeap *>(pHeap);
      if (!PreBlit())
        return;
      auto Dst = static_cast<MTLD3D12Resource *>(pDstBuffer);
      if (heap->counter_sample_buffer_handle) {
        /**
        `resolveCounters` demands a destination offset aligned to the constant buffer
        alignment (256 bytes on Apple GPUs), while D3D12 only requires 8. Resolve into
        a scratch region of the GPU heap and let a plain buffer copy land the values at
        the offset the caller asked for.
        */
        auto [_unused, scratch] = allocator_->AllocateGPUHeap(sizeof(uint64_t) * QueryCount, 256);
        // resolveCounters needs the sample buffer attached to the blit pass.
        allocator_->encoder_current->NoteCounterSampleBuffer(heap->counter_sample_buffer_handle);
        auto &cmd = allocator_->EncodeBlitCommand<wmtcmd_blit_resolvecounters>();
        ::memset(&cmd, 0, sizeof(cmd));
        cmd.type = WMTBlitCommandResolveCounters;
        cmd.sample_buffer = heap->counter_sample_buffer_handle;
        cmd.start = StartIndex;
        cmd.len = QueryCount;
        cmd.dst_buffer = allocator_->gpu_heap_buffer_;
        cmd.dst_offset = scratch;

        auto &cmd_cp = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_buffer>();
        ::memset(&cmd_cp, 0, sizeof(cmd_cp));
        cmd_cp.type = WMTBlitCommandCopyFromBufferToBuffer;
        cmd_cp.src = allocator_->gpu_heap_buffer_;
        cmd_cp.src_offset = scratch;
        cmd_cp.dst = Dst->buffer->current()->buffer();
        cmd_cp.dst_offset = AlignedDstBufferOffset;
        cmd_cp.copy_length = sizeof(uint64_t) * QueryCount;
      } else {
        // No timestamp counters on this device: hand back zeros instead of
        // whatever the readback buffer happened to contain.
        auto &cmd = allocator_->EncodeBlitCommand<wmtcmd_blit_fillbuffer>();
        cmd.type = WMTBlitCommandFillBuffer;
        cmd.buffer = Dst->buffer->current()->buffer();
        cmd.offset = AlignedDstBufferOffset;
        cmd.length = sizeof(uint64_t) * QueryCount;
        cmd.value = 0;
      }
      return;
    }
    if (Type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS) {
      auto heap = static_cast<MTLD3D12QueryHeap *>(pHeap);
      auto Dst = static_cast<MTLD3D12Resource *>(pDstBuffer);
      auto pso = device_->GetPipelineStatisticsResolvePSO();

      if (!heap->statistic_sample_buffer_handle || !pso.handle) {
        /**
        No statistic counter set, or the built-in resolve kernel failed to build:
        hand back zeros rather than stale memory. Tools then read "no work".
        */
        if (!warned_pipeline_statistics_) {
          WARN("ResolveQueryData: pipeline statistics are unavailable on this device, "
               "resolving to zero");
          warned_pipeline_statistics_ = true;
        }
        if (!PreBlit())
          return;
        auto &cmd = allocator_->EncodeBlitCommand<wmtcmd_blit_fillbuffer>();
        ::memset(&cmd, 0, sizeof(cmd));
        cmd.type = WMTBlitCommandFillBuffer;
        cmd.buffer = Dst->buffer->current()->buffer();
        cmd.offset = AlignedDstBufferOffset;
        cmd.length = sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS) * QueryCount;
        cmd.value = 0;
        return;
      }

      /**
      Step 1, on the blit encoder: resolve the 2*QueryCount raw statistic samples
      into a scratch region of the GPU heap. `MTLCounterResultStatistic` is 8 uint64
      per sample, so a slot needs 16 counters.
      */
      const size_t raw_stride = 16 * sizeof(uint64_t);
      auto [_unused, raw_offset] = allocator_->AllocateGPUHeap(raw_stride * QueryCount, 256);

      if (!PreBlit())
        return;
      allocator_->encoder_current->NoteCounterSampleBuffer(heap->statistic_sample_buffer_handle);
      auto &cmd_resolve = allocator_->EncodeBlitCommand<wmtcmd_blit_resolvecounters>();
      ::memset(&cmd_resolve, 0, sizeof(cmd_resolve));
      cmd_resolve.type = WMTBlitCommandResolveCounters;
      cmd_resolve.sample_buffer = heap->statistic_sample_buffer_handle;
      cmd_resolve.start = StartIndex * 2;
      cmd_resolve.len = QueryCount * 2;
      cmd_resolve.dst_buffer = allocator_->gpu_heap_buffer_;
      cmd_resolve.dst_offset = raw_offset;

      /**
      Step 2, on a compute pass: subtract the two samples and write the D3D12 layout.
      One threadgroup per query slot.
      */
      /* The kernel writes to another 256-aligned scratch slot, and a blit copy moves
         the payload to whatever (8-byte aligned) offset the caller passed. */
      const size_t out_stride = sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS);
      auto [_unused2, out_offset] = allocator_->AllocateGPUHeap(out_stride * QueryCount, 256);

      StartCommandListPass<ComputeEncoderData>();

      auto &cmd_raw = allocator_->EncodeComputeCommand<wmtcmd_compute_setbuffer>();
      ::memset(&cmd_raw, 0, sizeof(cmd_raw));
      cmd_raw.type = WMTComputeCommandSetBuffer;
      cmd_raw.index = 0;
      cmd_raw.buffer = allocator_->gpu_heap_buffer_;
      cmd_raw.offset = raw_offset;

      auto &cmd_dst = allocator_->EncodeComputeCommand<wmtcmd_compute_setbuffer>();
      ::memset(&cmd_dst, 0, sizeof(cmd_dst));
      cmd_dst.type = WMTComputeCommandSetBuffer;
      cmd_dst.index = 1;
      cmd_dst.buffer = allocator_->gpu_heap_buffer_;
      cmd_dst.offset = out_offset;

      auto &cmd_pso = allocator_->EncodeComputeCommand<wmtcmd_compute_setpso>();
      ::memset(&cmd_pso, 0, sizeof(cmd_pso));
      cmd_pso.type = WMTComputeCommandSetPSO;
      cmd_pso.pso = pso.handle;
      cmd_pso.threadgroup_size = {1, 1, 1};

      auto &cmd_dispatch = allocator_->EncodeComputeCommand<wmtcmd_compute_dispatch>();
      ::memset(&cmd_dispatch, 0, sizeof(cmd_dispatch));
      cmd_dispatch.type = WMTComputeCommandDispatch;
      cmd_dispatch.size = {QueryCount, 1, 1};

      if (!PreBlit())
        return;
      auto &cmd_copy = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_buffer>();
      ::memset(&cmd_copy, 0, sizeof(cmd_copy));
      cmd_copy.type = WMTBlitCommandCopyFromBufferToBuffer;
      cmd_copy.src = allocator_->gpu_heap_buffer_;
      cmd_copy.src_offset = out_offset;
      cmd_copy.dst = Dst->buffer->current()->buffer();
      cmd_copy.dst_offset = AlignedDstBufferOffset;
      cmd_copy.copy_length = out_stride * QueryCount;
      return;
    }
    DEBUG("ResolveQueryData ", Type);
  };

  void
  BumpVisibilityResultOffset() {
    assert(allocator_->encoder_current->type == EncoderType::Render);
    auto encoder = static_cast<RenderEncoderData *>(allocator_->encoder_current);
    bool has_outstanding_query = occlusion_query_state_.HasOutstandingQuery();
    encoder->use_visibility_result = encoder->use_visibility_result || has_outstanding_query;

    uint64_t offset;
    if (vro_state_.tryGetNextWriteOffset(has_outstanding_query, offset)) {
      auto &cmd = allocator_->EncodeRenderCommand<wmtcmd_render_setvisibilitymode>();
      cmd.type = WMTRenderCommandSetVisibilityMode;
      if (~offset == 0) {
        cmd.mode = WMTVisibilityResultModeDisabled;
        cmd.offset = 0;
      } else {
        cmd.mode = WMTVisibilityResultModeCounting;
        cmd.offset = offset * sizeof(uint64_t);
      }
    }
  }

  void
  ResolveOcclusionQueryData(OcclusionQueryResolveInfo const &info) {
    if (list_current_encoder_type_ != EncoderType::OcclusionQueryResolve)
      StartCommandListPass<OcclusionQueryResolveEncoderData>();
    auto encoder = static_cast<OcclusionQueryResolveEncoderData *>(allocator_->encoder_current);
    encoder->info.push_back(info);
  }

  void STDMETHODCALLTYPE SetPredication(ID3D12Resource *pBuffer, UINT64 AlignedBufferOffset, D3D12_PREDICATION_OP Op) {
    // Ignoring predication makes all subsequent draws execute unconditionally.
    // That is the safe direction: it over-draws into cleared targets instead of
    // dropping occluded-but-required geometry.
    WARN("SetPredication: predication is not supported, draws will execute unconditionally");
  };

  void STDMETHODCALLTYPE SetMarker(UINT Metadata, const void *data, UINT size) {
    // D3D12 legacy markers carry a null-terminated ANSI string.
    char label[WMT_DEBUG_MARKER_NAME_LENGTH] = {};
    if (data && size) {
      size_t length = ::strnlen(static_cast<const char *>(data), size);
      if (length >= sizeof(label))
        length = sizeof(label) - 1;
      ::memcpy(label, data, length);
    }
    EmitDebugMarkerCommand(DebugMarkerKind::Signpost, label, true);
  };

  void STDMETHODCALLTYPE BeginEvent(UINT Metadata, const void *data, UINT size) {
    char label[WMT_DEBUG_MARKER_NAME_LENGTH] = {};
    if (data && size) {
      size_t length = ::strnlen(static_cast<const char *>(data), size);
      if (length >= sizeof(label))
        length = sizeof(label) - 1;
      ::memcpy(label, data, length);
    }
    // The rail is unbalanced across command lists by design (BeginEvent on one
    // list, EndEvent on another), so each pair is pushed and popped on the
    // Metal command buffer of whichever queue encodes it: unbalanced pops are
    // ignored by Metal rather than fatal.
    EmitDebugMarkerCommand(DebugMarkerKind::Push, label, true);
  };

  void STDMETHODCALLTYPE EndEvent() {
    EmitDebugMarkerCommand(DebugMarkerKind::Pop, nullptr, true);
  };

  void STDMETHODCALLTYPE ExecuteIndirect(
      ID3D12CommandSignature *pCommandSignature, UINT MaxCommandCount, ID3D12Resource *pArgBuffer,
      UINT64 ArgBufferOffset, ID3D12Resource *pCountBuffer, UINT64 CountBufferOffset
  ) {
    auto sig = static_cast<MTLD3D12CommandSignature *>(pCommandSignature);
    auto arg_buffer = static_cast<MTLD3D12Resource *>(pArgBuffer);
    if (!arg_buffer || !arg_buffer->buffer)
      return;
    auto ArgBufferAddress = arg_buffer->buffer->current()->gpuAddress() + ArgBufferOffset;
    uint64_t CountBufferAddress = 0;
    if (auto count_buffer = static_cast<MTLD3D12Resource *>(pCountBuffer)) {
      if (!count_buffer->buffer)
        return;
      CountBufferAddress = count_buffer->buffer->current()->gpuAddress() + CountBufferOffset;
    }
    if (sig->CommandType == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH) {
      if (!PreDispatch(sig->UpdateRootArguments))
        return;

      auto cmd = allocator_->EncodeIndirectComputeCommand(sig, pso_compute_.ptr(), MaxCommandCount);
      cmd->max_count_buffer = CountBufferAddress;
      cmd->argument_buffer = ArgBufferAddress;

      if (sig->UpdateRootArguments) {
        cmd->rootsig_qwords = EncodeRootArgument(rootsig_compute_.ptr(), rootarg_compute_staging_, MaxCommandCount);
        cmd->rootsig_qwords += allocator_->gpu_heap_buffer_address_;
        cmd->rootsig_qwords_stride = rootsig_compute_->UploadQwords;
        cmd->static_samplers = EncodeStaticSamplers(rootsig_compute_.ptr());
        cmd->static_samplers += allocator_->gpu_heap_buffer_address_;
      }

      return;
    }
    WMTPrimitiveType primitive_type;
    uint32_t cp_count;
    if (!to_metal_primitive_type(topology_, primitive_type, cp_count))
      return;
    bool encode_binding = sig->UpdateRootArguments || sig->UpdateIndexBuffer || sig->UpdateVertexBuffers ||
                          pso_graphics_->is_geometry || pso_graphics_->is_tess;
    DrawCallStatus status = PreDraw(encode_binding);
    if (status == DrawCallStatus::Invalid)
      return;

    BumpVisibilityResultOffset();
    auto cmd = allocator_->EncodeIndirectRenderCommand(sig, pso_graphics_.ptr(), MaxCommandCount, topology_);
    cmd->max_count_buffer = CountBufferAddress;
    cmd->argument_buffer = ArgBufferAddress;
    cmd->primitive_type = primitive_type;
    if (sig->CommandType == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED) {
      cmd->index_buffer = index_buffer_address;
      cmd->index_buffer_format = index_type == WMTIndexTypeUInt32 ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT;
    } else {
      cmd->index_buffer = 0;
      cmd->index_buffer_format = DXGI_FORMAT_UNKNOWN;
    }
    if (status == DrawCallStatus::Geometry) {
      std::tie(cmd->vertex_per_warp, cmd->vertex_increment_per_warp) = get_gs_vertex_count(topology_);
    }
    if (status == DrawCallStatus::Tessellation) {
      cmd->control_point_count = cp_count;
      cmd->threads_per_patch = pso_graphics_->tess_threads_per_patch;
    }
    if (status != DrawCallStatus::Ordinary) {
      if (!device_->mesh_icb_supported)
        return ExecuteIndirectMeshUnroll(cmd, MaxCommandCount);
      auto [Unused, Offset] = allocator_->AllocateGPUHeap(sizeof(DXMT_DRAW_DYNAMIC_IB_ARGUMENTS) * MaxCommandCount, 32);
      cmd->dyn_ib_args = allocator_->gpu_heap_buffer_address_ + Offset;
    }
    if (!encode_binding)
      return;
    cmd->rootsig_qwords = EncodeRootArgument(rootsig_graphics_.ptr(), rootarg_graphics_staging_, MaxCommandCount);
    cmd->rootsig_qwords += allocator_->gpu_heap_buffer_address_;
    cmd->rootsig_qwords_stride = rootsig_graphics_->UploadQwords;
    cmd->static_samplers = EncodeStaticSamplers(rootsig_graphics_.ptr());
    cmd->static_samplers += allocator_->gpu_heap_buffer_address_;
    auto [VBOffset, VBStride] = PopulateVertexBufferTable(MaxCommandCount);
    cmd->vertex_buffer = allocator_->gpu_heap_buffer_address_ + VBOffset;
    cmd->vertex_argbuf_stride = VBStride;
  };

  void
  ExecuteIndirectMeshUnroll(IndirectRenderCommandData *cmd, UINT MaxCommandCount) {
    auto [_, IBArgOffset] = allocator_->AllocateGPUHeap(sizeof(DXMT_DRAW_DYNAMIC_IB_ARGUMENTS) * MaxCommandCount, 32);
    cmd->dyn_ib_args = allocator_->gpu_heap_buffer_address_ + IBArgOffset;
    auto [__, DrawArgOffset] = allocator_->AllocateGPUHeap(sizeof(D3D12_DISPATCH_ARGUMENTS) * MaxCommandCount, 32);
    cmd->static_samplers = allocator_->gpu_heap_buffer_address_ + DrawArgOffset;
    auto RAOffset = EncodeRootArgument(rootsig_graphics_.ptr(), rootarg_graphics_staging_, MaxCommandCount);
    cmd->rootsig_qwords = RAOffset;
    cmd->rootsig_qwords += allocator_->gpu_heap_buffer_address_;
    cmd->rootsig_qwords_stride = rootsig_graphics_->UploadQwords;
    auto [VBOffset, VBStride] = PopulateVertexBufferTable(MaxCommandCount);
    cmd->vertex_buffer = allocator_->gpu_heap_buffer_address_ + VBOffset;
    cmd->vertex_argbuf_stride = VBStride;

    {
      auto SSOffset = EncodeStaticSamplers(rootsig_graphics_.ptr());
      auto &cmd_fsargbuf = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
      cmd_fsargbuf.type = WMTRenderCommandSetFragmentBuffer;
      cmd_fsargbuf.buffer = allocator_->gpu_heap_buffer_;
      cmd_fsargbuf.offset = SSOffset;
      cmd_fsargbuf.index = SM50_BINDING_INDEX_STATIC_SAMPLERS;
      auto &cmd_osargbuf = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
      cmd_osargbuf.type = WMTRenderCommandSetObjectBuffer;
      cmd_osargbuf.buffer = allocator_->gpu_heap_buffer_;
      cmd_osargbuf.offset = SSOffset;
      cmd_osargbuf.index = SM50_BINDING_INDEX_STATIC_SAMPLERS;
      auto &cmd_msargbuf = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
      cmd_msargbuf.type = WMTRenderCommandSetMeshBuffer;
      cmd_msargbuf.buffer = allocator_->gpu_heap_buffer_;
      cmd_msargbuf.offset = SSOffset;
      cmd_msargbuf.index = SM50_BINDING_INDEX_STATIC_SAMPLERS;
    }

    for (unsigned i = 0; i < MaxCommandCount; i++) {

      auto IBArgOffsetLocal = IBArgOffset + i * sizeof(DXMT_DRAW_DYNAMIC_IB_ARGUMENTS);
      auto VBOffsetLocal = VBOffset + i * VBStride;
      auto RAOffsetLocal = RAOffset + i * sizeof(uint64_t) * rootsig_graphics_->UploadQwords;

      auto &cmd_osvb = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
      cmd_osvb.type = WMTRenderCommandSetObjectBuffer;
      cmd_osvb.buffer = allocator_->gpu_heap_buffer_;
      cmd_osvb.offset = VBOffsetLocal;
      cmd_osvb.index = SM50_BINDING_INDEX_VERTEX_BUFFER;

      auto &cmd_osdrawarg = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
      cmd_osdrawarg.type = WMTRenderCommandSetObjectBuffer;
      cmd_osdrawarg.buffer = allocator_->gpu_heap_buffer_;
      cmd_osdrawarg.offset = IBArgOffsetLocal;
      cmd_osdrawarg.index = SM50_BINDING_INDEX_DRAW_ARGUMENTS;

      auto &cmd_fsargbuf = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
      cmd_fsargbuf.type = WMTRenderCommandSetFragmentBuffer;
      cmd_fsargbuf.buffer = allocator_->gpu_heap_buffer_;
      cmd_fsargbuf.offset = RAOffsetLocal;
      cmd_fsargbuf.index = SM50_BINDING_INDEX_ROOT_ARGUMENTS;
      auto &cmd_osargbuf = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
      cmd_osargbuf.type = WMTRenderCommandSetObjectBuffer;
      cmd_osargbuf.buffer = allocator_->gpu_heap_buffer_;
      cmd_osargbuf.offset = RAOffsetLocal;
      cmd_osargbuf.index = SM50_BINDING_INDEX_ROOT_ARGUMENTS;
      auto &cmd_msargbuf = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
      cmd_msargbuf.type = WMTRenderCommandSetMeshBuffer;
      cmd_msargbuf.buffer = allocator_->gpu_heap_buffer_;
      cmd_msargbuf.offset = RAOffsetLocal;
      cmd_msargbuf.index = SM50_BINDING_INDEX_ROOT_ARGUMENTS;

      auto &cmd_mesh = allocator_->EncodeRenderCommand<wmtcmd_render_draw_meshthreadgroups_indirect>();
      cmd_mesh.type = WMTRenderCommandDrawMeshThreadgroupsIndirect;
      cmd_mesh.indirect_args_buffer = allocator_->gpu_heap_buffer_;
      cmd_mesh.indirect_args_offset = DrawArgOffset + i * sizeof(D3D12_DISPATCH_ARGUMENTS);
      if (pso_graphics_->is_geometry) {
        auto [vertex_per_warp, _] = get_gs_vertex_count(topology_);
        cmd_mesh.object_threadgroup_size = {vertex_per_warp, 1, 1};
        cmd_mesh.mesh_threadgroup_size = {1, 1, 1};
      } else if (pso_graphics_->is_tess) {
        auto PatchPerGroup = 32 / pso_graphics_->tess_threads_per_patch;
        auto ThreadsPerPatch = pso_graphics_->tess_threads_per_patch;
        cmd_mesh.object_threadgroup_size = {ThreadsPerPatch, PatchPerGroup, 1};
        cmd_mesh.mesh_threadgroup_size = {32, 1, 1};
      } else {
        // unreachable
        cmd_mesh.object_threadgroup_size = {0, 0, 0};
        cmd_mesh.mesh_threadgroup_size = {0, 0, 0};
      }
    }
  }

  void STDMETHODCALLTYPE
  AtomicCopyBufferUINT(
      ID3D12Resource *pDstBuffer, UINT64 DstOffset, ID3D12Resource *pSrcBuffer, UINT64 SrcOffset, UINT Dependencies,
      ID3D12Resource *const *ppDependentResources, const D3D12_SUBRESOURCE_RANGE_UINT64 *pDependentSubresourceRanges
  ) {
    // The copy itself is a plain whole-source buffer copy; the dependency
    // ranges only order it against earlier UAV work, which this backend already
    // serializes at encoder boundaries.
    if (!pDstBuffer || !pSrcBuffer)
      return;
    auto SrcDesc = static_cast<MTLD3D12Resource *>(pSrcBuffer)->GetDesc();
    CopyBufferRegion(pDstBuffer, DstOffset, pSrcBuffer, SrcOffset, SrcDesc.Width);
  }

  void STDMETHODCALLTYPE
  AtomicCopyBufferUINT64(
      ID3D12Resource *pDstBuffer, UINT64 DstOffset, ID3D12Resource *pSrcBuffer, UINT64 SrcOffset, UINT Dependencies,
      ID3D12Resource *const *ppDependentResources, const D3D12_SUBRESOURCE_RANGE_UINT64 *pDependentSubresourceRanges
  ) {
    if (!pDstBuffer || !pSrcBuffer)
      return;
    auto SrcDesc = static_cast<MTLD3D12Resource *>(pSrcBuffer)->GetDesc();
    CopyBufferRegion(pDstBuffer, DstOffset, pSrcBuffer, SrcOffset, SrcDesc.Width);
  }

  void STDMETHODCALLTYPE
  OMSetDepthBounds(FLOAT Min, FLOAT Max) {
    WARN("OMSetDepthBounds: ignoring (", Min, ", ", Max, ")");
  }

  void STDMETHODCALLTYPE
  SetSamplePositions(UINT NumSamplesPerPixel, UINT NumPixels, D3D12_SAMPLE_POSITION *pSamplePositions) {
    // Programmable sample positions have no Metal equivalent; the device
    // reports D3D12_PROGRAMMABLE_SAMPLE_POSITIONS_TIER_NOT_SUPPORTED.
    WARN("SetSamplePositions: programmable sample positions are not supported, ignoring");
  }

  void STDMETHODCALLTYPE
  ResolveSubresourceRegion(
      ID3D12Resource *pDstResource, UINT DstSubresource, UINT DstX, UINT DstY, ID3D12Resource *pSrcResource,
      UINT SrcSubresource, D3D12_RECT *pSrcRect, DXGI_FORMAT Format, D3D12_RESOLVE_MODE ResolveMode
  ) {
    if (ResolveMode != D3D12_RESOLVE_MODE_AVERAGE) {
      WARN("ResolveSubresourceRegion: resolve mode ", ResolveMode, " is not supported, resolving average");
    }
    auto *pSrc = static_cast<MTLD3D12Resource *>(pSrcResource);
    auto *pDst = static_cast<MTLD3D12Resource *>(pDstResource);
    if (!pSrc || !pDst || !pSrc->texture || !pDst->texture)
      return;

    const bool has_region = pSrcRect || DstX || DstY;
    if (!has_region) {
      ResolveSubresource(pDstResource, DstSubresource, pSrcResource, SrcSubresource, Format);
      return;
    }

    if (pSrc->texture->sampleCount() > 1) {
      /**
      Metal's multisample resolve is a render pass store action covering the whole
      resolve texture: there is no region entry point. Copying the destination away
      and restoring the bands outside the rectangle would need a scratch texture
      whose lifetime has to span the deferred submission, which the allocator does
      not model yet. Resolve the whole subresource and say so.
      */
      WARN("ResolveSubresourceRegion: sub-region resolve of a multisampled source resolves the whole subresource");
      ResolveSubresource(pDstResource, DstSubresource, pSrcResource, SrcSubresource, Format);
      return;
    }

    MTL_DXGI_FORMAT_DESC format_desc;
    if (FAILED(MTLQueryDXGIFormat(device_->GetMTLDevice(), Format, format_desc))) {
      ERR("ResolveSubresourceRegion: invalid format ", Format);
      return;
    }

    const auto src_mips = pSrc->texture->miplevelCount();
    const auto dst_mips = pDst->texture->miplevelCount();
    const UINT SrcLevel = SrcSubresource % src_mips;
    const UINT SrcSlice = SrcSubresource / src_mips;
    const UINT DstLevel = DstSubresource % dst_mips;
    const UINT DstSlice = DstSubresource / dst_mips;

    D3D12_RECT rect;
    if (pSrcRect) {
      rect = *pSrcRect;
    } else {
      rect = D3D12_RECT{
          0, 0, (LONG)std::max(pSrc->texture->width() >> SrcLevel, 1u),
          (LONG)std::max(pSrc->texture->height() >> SrcLevel, 1u)
      };
    }
    const LONG width = rect.right - rect.left;
    const LONG height = rect.bottom - rect.top;
    if (width <= 0 || height <= 0) {
      return;
    }

    /**
    Copy from the allocation textures directly: Metal's region copy takes explicit
    slice/level, so no per-call texture view is needed, and the allocation outlives
    the deferred submission whereas a temporary view would not.
    */
    if (format_desc.PixelFormat != pSrc->texture->pixelFormat() ||
        format_desc.PixelFormat != pDst->texture->pixelFormat()) {
      WARN("ResolveSubresourceRegion: format reinterpretation is not supported, "
           "copying with the resource format");
    }

    if (!PreBlit())
      return;

    auto &cmd = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_texture_region>();
    cmd.type = WMTBlitCommandCopyTextureRegion;
    cmd.src = pSrc->texture->current()->texture();
    cmd.src_slice = SrcSlice;
    cmd.src_level = SrcLevel;
    cmd.src_origin = {(uint64_t)rect.left, (uint64_t)rect.top, 0};
    cmd.src_size = {(uint64_t)width, (uint64_t)height, 1};
    cmd.dst = pDst->texture->current()->texture();
    cmd.dst_slice = DstSlice;
    cmd.dst_level = DstLevel;
    cmd.dst_origin = {(uint64_t)DstX, (uint64_t)DstY, 0};
  }

  void STDMETHODCALLTYPE
  SetViewInstanceMask(UINT Mask) {
    // View instancing is reported as D3D12_VIEW_INSTANCING_TIER_NOT_SUPPORTED.
    if (Mask)
      WARN("SetViewInstanceMask: view instancing is not supported, ignoring mask ", Mask);
  }

  void STDMETHODCALLTYPE
  WriteBufferImmediate(
      UINT Count, const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER *pParams, const D3D12_WRITEBUFFERIMMEDIATE_MODE *pModes
  ) {
    /**
    FIXME: mode is deliberately ignored for now
    TODO(fence): needs guarantee of this blit pass waiting all previous commands
    */
    if (!pParams || !PreBlit())
      return;

    auto [Mapped, Offset] = allocator_->AllocateGPUHeap(Count * sizeof(uint32_t), 16);
    for (unsigned i = 0; i < Count; i++) {
      uint64_t DstOffset;
      auto Dst = device_->LookupBufferByVA(pParams[i].Dest, &DstOffset);
      if (!Dst)
        continue;

      reinterpret_cast<uint32_t *>(Mapped)[i] = pParams[i].Value;
      auto &cmd_cp = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_buffer>();
      cmd_cp.type = WMTBlitCommandCopyFromBufferToBuffer;
      cmd_cp.src = allocator_->gpu_heap_buffer_;
      cmd_cp.dst = Dst->buffer();
      cmd_cp.src_offset = Offset + i * sizeof(uint32_t);
      cmd_cp.dst_offset = DstOffset;
      cmd_cp.copy_length = sizeof(uint32_t);
    }
  }

  void STDMETHODCALLTYPE
  SetProtectedResourceSession(ID3D12ProtectedResourceSession *pProtectedResourceSession) {
    if (pProtectedResourceSession)
      WARN("SetProtectedResourceSession: protected resources are not supported, ignoring");
  }

  /**
   * \brief D3D12 render pass, implemented at tier 0.
   *
   * Metal has no tile-memory residency that maps onto a D3D12 render pass, so
   * a pass degenerates into "switch attachments and honour the beginning
   * accesses". Clearing is emulated through the existing clear encoders.
   *
   * TODO(d3d12): honour D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_DISCARD as a
   * dont-care store action once the render encoder carries per-attachment
   * store actions coming from the pass description.
   */
  void STDMETHODCALLTYPE
  BeginRenderPass(
      UINT NumRenderTargets, const D3D12_RENDER_PASS_RENDER_TARGET_DESC *pRenderTargets,
      const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC *pDepthStencil, D3D12_RENDER_PASS_FLAGS Flags
  ) {
    if (Flags & (D3D12_RENDER_PASS_FLAG_SUSPENDING_PASS | D3D12_RENDER_PASS_FLAG_RESUMING_PASS))
      WARN("BeginRenderPass: suspending/resuming passes are not supported, treating as a pass boundary");

    if (NumRenderTargets > 8) {
      ERR("BeginRenderPass: ", NumRenderTargets, " render targets exceed the limit");
      return;
    }

    EndCommandListPass();

    for (unsigned i = 0; i < NumRenderTargets; i++) {
      if (pRenderTargets[i].BeginningAccess.Type == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR) {
        const auto &ClearValue = pRenderTargets[i].BeginningAccess.Clear.ClearValue;
        ClearRenderTargetView(pRenderTargets[i].cpuDescriptor, ClearValue.Color, 0, nullptr);
      }
    }

    if (pDepthStencil) {
      D3D12_CLEAR_FLAGS ClearFlags = static_cast<D3D12_CLEAR_FLAGS>(0);
      if (pDepthStencil->DepthBeginningAccess.Type == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR)
        ClearFlags = static_cast<D3D12_CLEAR_FLAGS>(ClearFlags | D3D12_CLEAR_FLAG_DEPTH);
      if (pDepthStencil->StencilBeginningAccess.Type == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR)
        ClearFlags = static_cast<D3D12_CLEAR_FLAGS>(ClearFlags | D3D12_CLEAR_FLAG_STENCIL);
      if (ClearFlags) {
        ClearDepthStencilView(
            pDepthStencil->cpuDescriptor, ClearFlags,
            pDepthStencil->DepthBeginningAccess.Clear.ClearValue.DepthStencil.Depth,
            pDepthStencil->DepthBeginningAccess.Clear.ClearValue.DepthStencil.Stencil, 0, nullptr
        );
      }
    }

    num_rtvs = NumRenderTargets;
    render_pass_discard_rtv_mask = 0;
    for (unsigned i = 0; i < NumRenderTargets; i++) {
      rtvs[i] = pRenderTargets[i].cpuDescriptor;
      if (pRenderTargets[i].EndingAccess.Type == D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_DISCARD)
        render_pass_discard_rtv_mask |= (uint8_t)(1u << i);
    }
    dsv = pDepthStencil ? pDepthStencil->cpuDescriptor : D3D12_CPU_DESCRIPTOR_HANDLE();

    render_pass_discard_dsv = false;
    if (pDepthStencil) {
      if (pDepthStencil->DepthEndingAccess.Type == D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_DISCARD)
        render_pass_discard_dsv = true;
      if (pDepthStencil->StencilEndingAccess.Type == D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_DISCARD)
        render_pass_discard_dsv = true;
    }
  }

  void STDMETHODCALLTYPE
  EndRenderPass() {
    /**
    Reaching here is the last chance to honour `D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_DISCARD`:
    the pass an application opened may have been split into several Metal passes by
    barriers, and only the final one may drop its contents. Earlier passes must keep
    storing, because the later ones load from them.

    A colour attachment that resolves has to store: Metal rejects a resolve whose
    source uses the dont-care store action.
    */
    auto encoder = allocator_->encoder_current;
    if (encoder && encoder->type == EncoderType::Render) {
      auto render = static_cast<RenderEncoderData *>(encoder);
      for (unsigned i = 0; i < 8; i++) {
        if (!(render_pass_discard_rtv_mask & (1u << i)))
          continue;
        auto &rt = render->colors[i];
        if (!rt.attachment || rt.resolve_attachment)
          continue;
        rt.store_action = WMTStoreActionDontCare;
      }
      if (render_pass_discard_dsv) {
        if (render->depth.attachment)
          render->depth.store_action = WMTStoreActionDontCare;
        if (render->stencil.attachment)
          render->stencil.store_action = WMTStoreActionDontCare;
      }
    }
    render_pass_discard_rtv_mask = 0;
    render_pass_discard_dsv = false;
    EndCommandListPass();
  }

  void STDMETHODCALLTYPE
  InitializeMetaCommand(
      ID3D12MetaCommand *pMetaCommand, const void *pInitializationParametersData,
      SIZE_T InitializationParametersDataSizeInBytes
  ) {
    WARN("InitializeMetaCommand: meta commands are not supported, ignoring");
  }

  void STDMETHODCALLTYPE
  ExecuteMetaCommand(
      ID3D12MetaCommand *pMetaCommand, const void *pExecutionParametersData, SIZE_T ExecutionParametersDataSizeInBytes
  ) {
    WARN("ExecuteMetaCommand: meta commands are not supported, ignoring");
  }

  void STDMETHODCALLTYPE
  BuildRaytracingAccelerationStructure(
      const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC *pDesc, UINT NumPostbuildInfoDescs,
      const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC *pPostbuildInfoDescs
  ) {
    WARN("BuildRaytracingAccelerationStructure: raytracing is not supported, ignoring");
  }

  void STDMETHODCALLTYPE
  EmitRaytracingAccelerationStructurePostbuildInfo(
      const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC *pDesc, UINT NumSourceAccelerationStructures,
      const D3D12_GPU_VIRTUAL_ADDRESS *pSourceAccelerationStructureData
  ) {
    WARN("EmitRaytracingAccelerationStructurePostbuildInfo: raytracing is not supported, ignoring");
  }

  void STDMETHODCALLTYPE
  CopyRaytracingAccelerationStructure(
      D3D12_GPU_VIRTUAL_ADDRESS DestAccelerationStructureData, D3D12_GPU_VIRTUAL_ADDRESS SourceAccelerationStructureData,
      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE Mode
  ) {
    WARN("CopyRaytracingAccelerationStructure: raytracing is not supported, ignoring");
  }

  void STDMETHODCALLTYPE
  SetPipelineState1(ID3D12StateObject *pStateObject) {
    if (pStateObject)
      WARN("SetPipelineState1: state objects are not supported, ignoring");
  }

  void STDMETHODCALLTYPE
  DispatchRays(const D3D12_DISPATCH_RAYS_DESC *pDesc) {
    WARN("DispatchRays: raytracing is not supported, ignoring");
  }

  void STDMETHODCALLTYPE
  RSSetShadingRate(D3D12_SHADING_RATE BaseShadingRate, const D3D12_SHADING_RATE_COMBINER *pCombiners) {
    (void)pCombiners;
    // The tier is reported as NOT_SUPPORTED, so a compliant title never asks for a
    // rate above 1x1. Engines that set it anyway (some UE5 paths do) are not worth
    // a warning per draw: log the first one only.
    if (BaseShadingRate != D3D12_SHADING_RATE_1X1) {
      static bool warned = false;
      if (!warned) {
        warned = true;
        WARN("RSSetShadingRate: rate {:#x} ignored (Metal has no VRS; see OPTIONS6)",
             (unsigned)BaseShadingRate);
      }
    }
  }

  void STDMETHODCALLTYPE
  RSSetShadingRateImage(ID3D12Resource *pShadingRateImage) {
    if (pShadingRateImage) {
      static bool warned = false;
      if (!warned) {
        warned = true;
        WARN("RSSetShadingRateImage: shading rate image ignored (no Metal VRS)");
      }
    }
  }

  void STDMETHODCALLTYPE
  DispatchMesh(UINT ThreadGroupCountX, UINT ThreadGroupCountY, UINT ThreadGroupCountZ) {
    // Reachable only if the application ignores the mesh shader tier query.
    WARN("DispatchMesh: mesh shaders are not supported, ignoring");
  }

  void STDMETHODCALLTYPE
  Barrier(UINT32 BarrierGroupNum, const D3D12_BARRIER_GROUP *pBarrierGroups) {
    /**
    Enhanced barriers are claimed (OPTIONS12.EnhancedBarriersSupported = TRUE), so
    this is now the primary path for titles built against Agility-era headers.
    Semantics: every group collapses into one coarse Metal memory barrier in the
    open pass, and a texture/UAV group also sets barrier_pending_ so the next draw
    starts a fresh encoder. That is a superset of the ordering the title asked for.
    What is *not* done: layouts (a Metal texture has none), sync-before/after
    scoping (all barriers are at least as strict as AtStageBoundary ordering allows),
    and any validation of illegal usage - the D3D12 debug layer does that, we do not.
    */
    if (!BarrierGroupNum || !pBarrierGroups)
      return;
    EmitMemoryBarrier();
    /* A texture group says the attachments are about to be read back, which only
     * an encoder boundary can expose; same treatment as a legacy transition. */
    for (uint32_t i = 0; i < BarrierGroupNum; i++) {
      if (pBarrierGroups[i].Type != D3D12_BARRIER_TYPE_GLOBAL)
        barrier_pending_ = true;
    }
  }
};

HRESULT STDMETHODCALLTYPE
MTLD3D12CommandAllocatorImpl::CreateCommandList(
    UINT NodeMask, D3D12_COMMAND_LIST_TYPE Type, ID3D12PipelineState *pInitialPipelineState, REFIID riid,
    void **ppCommandList
) {
  if (Type != type_)
    return E_INVALIDARG;

  auto cmd_list = Com(new MTLD3D12GraphicsCommandListImpl(device_));
  HRESULT hr = cmd_list->Initialize(this, pInitialPipelineState);
  if (FAILED(hr))
    return hr;
  return cmd_list->QueryInterface(riid, ppCommandList);
}

}; // namespace dxmt