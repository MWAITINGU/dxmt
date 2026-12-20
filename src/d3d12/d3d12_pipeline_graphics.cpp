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

#include "config/config.hpp"
#include "d3d12_device.hpp"
#include "d3d12_pageable.hpp"
#include "d3d12_pipeline.hpp"
#include "d3d12_shader_cache.hpp"
#include "../d3d10/d3d10_blob.hpp"
#include "dxmt_format.hpp"
#include "com/com_object.hpp"
#include "com/com_pointer.hpp"
#include "sha1/sha1_util.hpp"
#include "DXBCParser/BlobContainer.h"
#include "DXBCParser/DXBCUtils.h"

namespace dxmt {

constexpr WMTCompareFunction kCompareFunctionMap[] = {
    WMTCompareFunctionNever, // padding 0
    WMTCompareFunctionNever, // 1 - 1
    WMTCompareFunctionLess,    WMTCompareFunctionEqual,    WMTCompareFunctionLessEqual,
    WMTCompareFunctionGreater, WMTCompareFunctionNotEqual, WMTCompareFunctionGreaterEqual,
    WMTCompareFunctionAlways // 8 - 1
};

constexpr WMTStencilOperation kStencilOperationMap[] = {
    WMTStencilOperationZero, // invalid
    WMTStencilOperationKeep,
    WMTStencilOperationZero,
    WMTStencilOperationReplace,
    // D3D11_STENCIL_OP_INCR_SAT: Increment the stencil value by 1, and clamp
    // the result.
    WMTStencilOperationIncrementClamp,
    WMTStencilOperationDecrementClamp,
    WMTStencilOperationInvert,
    // D3D11_STENCIL_OP_INCR:Increment the stencil value by 1, and wrap the
    // result if necessary.

    WMTStencilOperationIncrementWrap,
    WMTStencilOperationDecrementWrap,

};

constexpr WMTBlendOperation kBlendOpMap[] = {
    WMTBlendOperationAdd, // padding 0
    WMTBlendOperationAdd, WMTBlendOperationSubtract, WMTBlendOperationReverseSubtract,
    WMTBlendOperationMin, WMTBlendOperationMax,
};

constexpr WMTLogicOperation kLogicOpMap[] = {
    WMTLogicOperationClear,        WMTLogicOperationSet,         WMTLogicOperationCopy,
    WMTLogicOperationCopyInverted, WMTLogicOperationNoOp,        WMTLogicOperationInvert,
    WMTLogicOperationAnd,          WMTLogicOperationNand,        WMTLogicOperationOr,
    WMTLogicOperationNor,          WMTLogicOperationXor,         WMTLogicOperationEquiv,
    WMTLogicOperationAndReverse,   WMTLogicOperationAndInverted, WMTLogicOperationOrReverse,
    WMTLogicOperationOrInverted,
};

constexpr WMTBlendFactor kBlendFactorMap[] = {
    WMTBlendFactorZero, // padding 0
    WMTBlendFactorZero,
    WMTBlendFactorOne,
    WMTBlendFactorSourceColor,
    WMTBlendFactorOneMinusSourceColor,
    WMTBlendFactorSourceAlpha,
    WMTBlendFactorOneMinusSourceAlpha,
    WMTBlendFactorDestinationAlpha,
    WMTBlendFactorOneMinusDestinationAlpha,
    WMTBlendFactorDestinationColor,
    WMTBlendFactorOneMinusDestinationColor,
    WMTBlendFactorSourceAlphaSaturated,
    WMTBlendFactorZero,       // invalid,12
    WMTBlendFactorZero,       // invalid,13
    WMTBlendFactorBlendColor, // BLEND_FACTOR
    WMTBlendFactorOneMinusBlendColor,
    WMTBlendFactorSource1Color,
    WMTBlendFactorOneMinusSource1Color,
    WMTBlendFactorSource1Alpha,
    WMTBlendFactorOneMinusSource1Alpha,
    WMTBlendFactorBlendAlpha,
    WMTBlendFactorOneMinusBlendAlpha,
};

constexpr WMTBlendFactor kBlendAlphaFactorMap[] = {
    WMTBlendFactorZero, // padding 0
    WMTBlendFactorZero,
    WMTBlendFactorOne,
    WMTBlendFactorSourceColor,
    WMTBlendFactorOneMinusSourceColor,
    WMTBlendFactorSourceAlpha,
    WMTBlendFactorOneMinusSourceAlpha,
    WMTBlendFactorDestinationAlpha,
    WMTBlendFactorOneMinusDestinationAlpha,
    WMTBlendFactorDestinationColor,
    WMTBlendFactorOneMinusDestinationColor,
    WMTBlendFactorSourceAlphaSaturated,
    WMTBlendFactorZero,       // invalid,12
    WMTBlendFactorZero,       // invalid,13
    WMTBlendFactorBlendAlpha, // BLEND_FACTOR
    WMTBlendFactorOneMinusBlendAlpha,
    WMTBlendFactorSource1Color,
    WMTBlendFactorOneMinusSource1Color,
    WMTBlendFactorSource1Alpha,
    WMTBlendFactorOneMinusSource1Alpha,
};

constexpr WMTColorWriteMask kColorWriteMaskMap[] = {
    // 0000
    WMTColorWriteMaskNone,
    // 0001
    WMTColorWriteMaskRed,
    // 0010
    WMTColorWriteMaskGreen,
    // 0011,
    WMTColorWriteMaskRed | WMTColorWriteMaskGreen,
    // 0100
    WMTColorWriteMaskBlue,
    // 0101
    WMTColorWriteMaskBlue | WMTColorWriteMaskRed,
    // 0110
    WMTColorWriteMaskBlue | WMTColorWriteMaskGreen,
    // 0111
    WMTColorWriteMaskBlue | WMTColorWriteMaskRed | WMTColorWriteMaskGreen,

    // 1000
    WMTColorWriteMaskAlpha,
    // 1001
    WMTColorWriteMaskAlpha | WMTColorWriteMaskRed,
    // 1010
    WMTColorWriteMaskAlpha | WMTColorWriteMaskGreen,
    // 1011,
    WMTColorWriteMaskAlpha | WMTColorWriteMaskRed | WMTColorWriteMaskGreen,
    // 1100
    WMTColorWriteMaskAlpha | WMTColorWriteMaskBlue,
    // 0101
    WMTColorWriteMaskAlpha | WMTColorWriteMaskBlue | WMTColorWriteMaskRed,
    // 1110
    WMTColorWriteMaskAlpha | WMTColorWriteMaskBlue | WMTColorWriteMaskGreen,
    // 1111
    WMTColorWriteMaskAlpha | WMTColorWriteMaskBlue | WMTColorWriteMaskRed | WMTColorWriteMaskGreen,
};

HRESULT
ExtractMTLInputLayoutElements(
    MTLD3D12Device *device, const void *pShaderBytecodeWithInputSignature,
    const D3D12_INPUT_ELEMENT_DESC *pInputElementDescs, uint32_t NumElements, SM50_IA_INPUT_ELEMENT *pInputLayout,
    uint32_t *pNumElementsOut
) {

  using namespace microsoft;
  uint16_t append_offset[32] = {0};
  uint32_t register_mask = 0;

  CSignatureParser parser;
  HRESULT hr = DXBCGetInputSignature(pShaderBytecodeWithInputSignature, &parser);
  if (FAILED(hr)) {
    return hr;
  }
  const D3D11_SIGNATURE_PARAMETER *pParameters;
  auto num_parameters = parser.GetParameters(&pParameters);

  UINT attribute_count = 0;
  for (UINT j = 0; j < NumElements; j++) {
    auto &desc = pInputElementDescs[j];

    MTL_DXGI_FORMAT_DESC metal_format;
    if (FAILED(MTLQueryDXGIFormat(device->GetMTLDevice(), desc.Format, metal_format))) {
      ERR("CreateInputLayout: Unsupported vertex format: ", desc.Format);
      return E_FAIL;
    }

    if (!metal_format.AttributeFormat) {
      ERR("CreateInputLayout: Unsupported vertex format: ", desc.Format);
      return E_INVALIDARG;
    }
    if (!metal_format.BytesPerTexel) {
      ERR("CreateInputLayout: not an ordinary or packed format: ", desc.Format);
      return E_INVALIDARG;
    }
    auto aligned_byte_offset = desc.AlignedByteOffset == D3D11_APPEND_ALIGNED_ELEMENT
                                   ? align(append_offset[desc.InputSlot], std::min(4u, metal_format.BytesPerTexel))
                                   : desc.AlignedByteOffset;
    append_offset[desc.InputSlot] = aligned_byte_offset + metal_format.BytesPerTexel;

    auto pSig = std::find_if(pParameters, pParameters + num_parameters, [&](const D3D11_SIGNATURE_PARAMETER &inputSig) {
      return desc.SemanticIndex == inputSig.SemanticIndex && strcasecmp(desc.SemanticName, inputSig.SemanticName) == 0;
    });
    if (pSig == pParameters + num_parameters)
      continue; // shader has no such input register, so skip it
    auto &inputSig = *pSig;
    auto &attribute = pInputLayout[attribute_count++];

    attribute.format = metal_format.AttributeFormat;

    attribute.slot = desc.InputSlot;
    attribute.reg = inputSig.Register;
    attribute.aligned_byte_offset = aligned_byte_offset;
    // the layout stride is provided in IASetVertexBuffer
    attribute.step_function = desc.InputSlotClass;
    attribute.step_rate =
        desc.InputSlotClass == D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA ? desc.InstanceDataStepRate : 1;
    register_mask |= (1 << inputSig.Register);
  }
  for (UINT i = 0; i < num_parameters; i++) {
    auto &inputSig = pParameters[i];
    if (inputSig.SystemValue != D3D10_SB_NAME_UNDEFINED)
      continue; // ignore SIV & SGV
    if (!(register_mask & (1 << inputSig.Register))) {
      WARN(
          "CreateInputLayout: Vertex shader expects ", inputSig.SemanticName, "_", inputSig.SemanticIndex,
          " but it's not in input layout element descriptors"
      );
      return E_INVALIDARG;
    }
  }
  *pNumElementsOut = attribute_count;

  return S_OK;
}

/**
 * A PSO may legally leave `pRootSignature` null when the shader carries its own
 * `[RootSignature(...)]`, which the compiler stores as an RTS0 chunk inside the
 * DXBC container. In that case the shader bytecode is the root signature source
 * and may be handed to airconv; in every other case it must not be, or airconv
 * fails to parse a blob that has no RTS0 at all.
 */
static bool
ShaderCarriesRootSignature(const void *bytecode, SIZE_T length) {
  if (!bytecode || !length)
    return false;
  const void *raw = nullptr;
  UINT raw_size = 0;
  return SUCCEEDED(microsoft::DXBCGetRootSignature(bytecode, &raw, &raw_size)) && raw_size != 0;
}

HRESULT
MTLD3D12PipelineState::InitializeShader(
    D3D12_SHADER_BYTECODE Bytecode, sm50_shader_t *ppShader, struct MTL_SHADER_REFLECTION *pRefl
) {
  using namespace microsoft;
  HRESULT hr;
  CDXBCParser Parser;
  if (FAILED(hr = Parser.ReadDXBC(Bytecode.pShaderBytecode, Bytecode.BytecodeLength)))
    return hr;

  SM50Error error;
  if (SM50Initialize(Bytecode.pShaderBytecode, Bytecode.BytecodeLength, ppShader, pRefl, &error)) {
    ERR("Failed to initialize shader: ", SM50GetErrorMessageString(error));
    return E_FAIL;
  }

  return S_OK;
}

class MTLD3D12GraphicsPipelineStateImpl : public MTLD3D12Pageable<MTLD3D12GraphicsPipelineState> {
protected:
  MTL_SHADER_REFLECTION ref_vs;
  MTL_SHADER_REFLECTION ref_ps;

  WMT::Reference<WMT::DepthStencilState> dsso;
  WMT::Reference<WMT::DepthStencilState> dsso_depth_readonly;
  WMT::Reference<WMT::DepthStencilState> dsso_stencil_readonly;
  WMT::Reference<WMT::DepthStencilState> dsso_readonly;
  WMT::Reference<WMT::DepthStencilState> dsso_no_stencil;
  WMT::Reference<WMT::DepthStencilState> dsso_readonly_no_stencil;

  WMT::Reference<WMT::RenderPipelineState> pso;

  /// Content key handed out through `GetCachedBlob`.
  std::string cached_blob_key_;

public:
  void
  SetCachedBlobKey(std::string key) {
    cached_blob_key_ = std::move(key);
  }

  MTLD3D12GraphicsPipelineStateImpl(MTLD3D12Device *pDevice) :
      MTLD3D12Pageable<MTLD3D12GraphicsPipelineState>(pDevice) {
    IsComputePipelineState = FALSE;
  }

  bool
  BlendFactorIsDualSource(D3D12_BLEND Blend) {
    return (Blend >= D3D12_BLEND_SRC1_COLOR) && (Blend <= D3D12_BLEND_INV_SRC1_ALPHA);
  }

  template <typename RenderPipelineInfo>
  HRESULT
  InitializePSO(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *pDesc, RenderPipelineInfo &info, bool &dual_source_blending) {
    HRESULT hr;
    MTL_DXGI_FORMAT_DESC format_desc;
    uint32_t effective_dual_source_rtvs = 0;

    if (!pDesc->PS.pShaderBytecode) {
      ref_ps.PixelShader = {};
    }

    for (unsigned i = 0; i < pDesc->NumRenderTargets; i++) {
      if (pDesc->RTVFormats[i] == DXGI_FORMAT_UNKNOWN)
        continue;
      if (!(ref_ps.PixelShader.ValidRenderTargets & (1 << i)))
        continue;
      if (i >= 2 && dual_source_blending)
        break;
      auto &rt = info.colors[i];
      auto Format = pDesc->RTVFormats[i];
      if (FAILED(hr = MTLQueryDXGIFormat(device_->GetMTLDevice(), Format, format_desc))) {
        return hr;
      }
      rt.pixel_format = format_desc.PixelFormat;

      auto renderTarget = pDesc->BlendState.RenderTarget[pDesc->BlendState.IndependentBlendEnable ? i : 0];

      if (renderTarget.BlendEnable && renderTarget.LogicOpEnable)
        return E_INVALIDARG;

      if (pDesc->BlendState.IndependentBlendEnable && renderTarget.LogicOpEnable)
        return E_INVALIDARG;

      rt.write_mask = kColorWriteMaskMap[renderTarget.RenderTargetWriteMask];

      if (rt.pixel_format == WMTPixelFormatRGB9E5Float)
        rt.write_mask = (rt.write_mask & ~WMTColorWriteMaskAlpha) ? WMTColorWriteMaskAll : 0;

      if (renderTarget.BlendEnable) {
        if (!any_bit_set(device_->GetMTLPixelFormatCapability(rt.pixel_format) & FormatCapability::Blend)) {
          WARN("CreateGraphicsPipelineState: pixel format ", rt.pixel_format, " is not blendable");
          return E_INVALIDARG;
        }
        if (BlendFactorIsDualSource(renderTarget.SrcBlendAlpha) || BlendFactorIsDualSource(renderTarget.SrcBlend) ||
            BlendFactorIsDualSource(renderTarget.DestBlendAlpha) || BlendFactorIsDualSource(renderTarget.DestBlend)) {
          dual_source_blending = true;
        }
        rt.alpha_blend_operation = kBlendOpMap[renderTarget.BlendOpAlpha];
        rt.rgb_blend_operation = kBlendOpMap[renderTarget.BlendOp];
        rt.blending_enabled = renderTarget.BlendEnable;
        rt.src_alpha_blend_factor = kBlendAlphaFactorMap[renderTarget.SrcBlendAlpha];
        rt.src_rgb_blend_factor = kBlendFactorMap[renderTarget.SrcBlend];
        rt.dst_alpha_blend_factor = kBlendAlphaFactorMap[renderTarget.DestBlendAlpha];
        rt.dst_rgb_blend_factor = kBlendFactorMap[renderTarget.DestBlend];
      }
      if (i < 2)
        effective_dual_source_rtvs++;
    }

    if (dual_source_blending && effective_dual_source_rtvs > 1)
      return E_INVALIDARG;

    if (pDesc->DSVFormat != DXGI_FORMAT_UNKNOWN) {
      if (FAILED(hr = MTLQueryDXGIFormat(device_->GetMTLDevice(), pDesc->DSVFormat, format_desc))) {
        return hr;
      }
      auto dsv_flags = DepthStencilPlanarFlags(format_desc.PixelFormat);
      if (dsv_flags & 1)
        info.depth_pixel_format = format_desc.PixelFormat;
      if (dsv_flags & 2)
        info.stencil_pixel_format = format_desc.PixelFormat;
    }

    if constexpr (std::is_same_v<RenderPipelineInfo, WMTRenderPipelineInfo>) {
      switch (pDesc->PrimitiveTopologyType) {
      case D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT:
        info.input_primitive_topology = WMTPrimitiveTopologyClassPoint;
        break;
      case D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE:
        info.input_primitive_topology = WMTPrimitiveTopologyClassLine;
        break;
      case D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE:
      case D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH:
        info.input_primitive_topology = WMTPrimitiveTopologyClassTriangle;
        break;
      default:
        break;
      }
    }

    info.raster_sample_count = pDesc->SampleDesc.Count;
    info.support_indirect_command_buffers = true;

    info.alpha_to_coverage_enabled = pDesc->BlendState.AlphaToCoverageEnable && !ref_ps.PixelShader.HasCoverageOutput;

    return S_OK;
  }

  void
  InitializeDSSO(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *pDesc) {
    WMTDepthStencilInfo info;
    info.depth_compare_function = WMTCompareFunctionAlways;
    info.depth_write_enabled = false;
    info.front_stencil.enabled = false;
    info.back_stencil.enabled = false;
    if (pDesc->DepthStencilState.DepthEnable) {
      info.depth_compare_function = kCompareFunctionMap[pDesc->DepthStencilState.DepthFunc];
      info.depth_write_enabled = pDesc->DepthStencilState.DepthWriteMask == D3D12_DEPTH_WRITE_MASK_ALL;
    }

    if (pDesc->DepthStencilState.StencilEnable) {
      info.front_stencil.enabled = true;
      info.back_stencil.enabled = true;

      info.front_stencil.depth_stencil_pass_op = kStencilOperationMap[pDesc->DepthStencilState.FrontFace.StencilPassOp];
      info.front_stencil.stencil_fail_op = kStencilOperationMap[pDesc->DepthStencilState.FrontFace.StencilFailOp];
      info.front_stencil.depth_fail_op = kStencilOperationMap[pDesc->DepthStencilState.FrontFace.StencilDepthFailOp];
      info.front_stencil.stencil_compare_function = kCompareFunctionMap[pDesc->DepthStencilState.FrontFace.StencilFunc];
      info.front_stencil.write_mask = pDesc->DepthStencilState.StencilWriteMask;
      info.front_stencil.read_mask = pDesc->DepthStencilState.StencilReadMask;

      info.back_stencil.depth_stencil_pass_op = kStencilOperationMap[pDesc->DepthStencilState.BackFace.StencilPassOp];
      info.back_stencil.stencil_fail_op = kStencilOperationMap[pDesc->DepthStencilState.BackFace.StencilFailOp];
      info.back_stencil.depth_fail_op = kStencilOperationMap[pDesc->DepthStencilState.BackFace.StencilDepthFailOp];
      info.back_stencil.stencil_compare_function = kCompareFunctionMap[pDesc->DepthStencilState.BackFace.StencilFunc];
      info.back_stencil.write_mask = pDesc->DepthStencilState.StencilWriteMask;
      info.back_stencil.read_mask = pDesc->DepthStencilState.StencilReadMask;
    }

    auto metal = device_->GetMTLDevice();
    dsso = metal.newDepthStencilState(info);
    {
      auto info_depth_readonly = info;
      info_depth_readonly.depth_write_enabled = false;
      dsso_depth_readonly = metal.newDepthStencilState(info_depth_readonly);
    }
    {
      auto info_stencil_readonly = info;
      info_stencil_readonly.back_stencil.stencil_fail_op = WMTStencilOperationKeep;
      info_stencil_readonly.back_stencil.depth_stencil_pass_op = WMTStencilOperationKeep;
      info_stencil_readonly.back_stencil.depth_fail_op = WMTStencilOperationKeep;
      info_stencil_readonly.front_stencil.stencil_fail_op = WMTStencilOperationKeep;
      info_stencil_readonly.front_stencil.depth_stencil_pass_op = WMTStencilOperationKeep;
      info_stencil_readonly.front_stencil.depth_fail_op = WMTStencilOperationKeep;
      dsso_stencil_readonly = metal.newDepthStencilState(info_stencil_readonly);
    }
    {
      auto info_readonly = info;
      info_readonly.depth_write_enabled = false;
      info_readonly.back_stencil.stencil_fail_op = WMTStencilOperationKeep;
      info_readonly.back_stencil.depth_stencil_pass_op = WMTStencilOperationKeep;
      info_readonly.back_stencil.depth_fail_op = WMTStencilOperationKeep;
      info_readonly.front_stencil.stencil_fail_op = WMTStencilOperationKeep;
      info_readonly.front_stencil.depth_stencil_pass_op = WMTStencilOperationKeep;
      info_readonly.front_stencil.depth_fail_op = WMTStencilOperationKeep;
      dsso_readonly = metal.newDepthStencilState(info_readonly);
    }
    {
      auto info_nostencil = info;
      info_nostencil.back_stencil.enabled = false;
      info_nostencil.front_stencil.enabled = false;
      dsso_no_stencil = metal.newDepthStencilState(info_nostencil);
    }
    {
      auto info_nostencil = info;
      info_nostencil.depth_write_enabled = false;
      info_nostencil.back_stencil.enabled = false;
      info_nostencil.front_stencil.enabled = false;
      dsso_readonly_no_stencil = metal.newDepthStencilState(info_nostencil);
    }
  }

  void
  InitializeRasterizerState(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *pDesc) {
    fill_mode =
        pDesc->RasterizerState.FillMode == D3D12_FILL_MODE_SOLID ? WMTTriangleFillModeFill : WMTTriangleFillModeLines;
    switch (pDesc->RasterizerState.CullMode) {
    case D3D12_CULL_MODE_BACK:
      cull_mode = WMTCullModeBack;
      break;
    case D3D12_CULL_MODE_FRONT:
      cull_mode = WMTCullModeFront;
      break;
    case D3D12_CULL_MODE_NONE:
      cull_mode = WMTCullModeNone;
      break;
    }
    depth_clip_mode = pDesc->RasterizerState.DepthClipEnable ? WMTDepthClipModeClip : WMTDepthClipModeClamp;
    depth_bias = pDesc->RasterizerState.DepthBias;
    scole_scale = pDesc->RasterizerState.SlopeScaledDepthBias;
    depth_bias_clamp = pDesc->RasterizerState.DepthBiasClamp;
    winding = pDesc->RasterizerState.FrontCounterClockwise ? WMTWindingCounterClockwise : WMTWindingClockwise;
    forced_sample_count = pDesc->RasterizerState.ForcedSampleCount;
  }

  virtual HRESULT
  Initialize(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *pDesc) {
    if (pDesc->StreamOutput.NumEntries) {
      ERR("CreatePipelineState: SO not supported");
      return E_NOTIMPL;
    }

    if (pDesc->GS.pShaderBytecode) {
      ERR("CreatePipelineState: GS not supported");
      return E_NOTIMPL;
    }

    if (pDesc->HS.pShaderBytecode || pDesc->DS.pShaderBytecode) {
      ERR("CreatePipelineState: Tess not supported");
      return E_NOTIMPL;
    }

    HRESULT hr;

    SM50Shader shader_vs, shader_ps;
    auto metal = device_->GetMTLDevice();
    WMT::Reference<WMT::Error> err;
    WMT::Reference<WMT::Function> vs_func, ps_func;

    SM50_SHADER_COMMON_DATA common;
    common.flags = {};
    common.type = SM50_SHADER_COMMON;
    common.metal_version = SM50_SHADER_METAL_310;
    common.next = nullptr;

    if (pDesc->VS.pShaderBytecode) {
      if (FAILED(hr = InitializeShader(pDesc->VS, &shader_vs, &ref_vs)))
        return hr;
      SM50_SHADER_IA_INPUT_LAYOUT_DATA data_ia_layout;
      data_ia_layout.type = SM50_SHADER_IA_INPUT_LAYOUT;
      data_ia_layout.index_buffer_format = SM50_INDEX_BUFFER_FORMAT_NONE;
      std::vector<SM50_IA_INPUT_ELEMENT> elements(pDesc->InputLayout.NumElements);
      if (FAILED(
              hr = ExtractMTLInputLayoutElements(
                  device_, pDesc->VS.pShaderBytecode, pDesc->InputLayout.pInputElementDescs,
                  pDesc->InputLayout.NumElements, elements.data(), &data_ia_layout.num_elements
              )
          ))
        return hr;
      elements.resize(data_ia_layout.num_elements);
      data_ia_layout.elements = elements.data();
      slot_mask = 0;
      for (auto &element : elements) {
        slot_mask |= (1 << element.slot);
      }
      data_ia_layout.slot_mask = slot_mask;
      data_ia_layout.next = &common;

      SM50_SHADER_ROOT_SIGNATURE_DATA rootsig;
      rootsig.type = SM50_SHADER_ROOT_SIGNATURE;
      auto vs_args = (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)&rootsig;
      if (pDesc->pRootSignature) {
        rootsig.bytecode_length =
            static_cast<MTLD3D12RootSignature *>(pDesc->pRootSignature)->GetBlob(&rootsig.bytecode);
        rootsig.next = &data_ia_layout;
      } else if (ShaderCarriesRootSignature(pDesc->VS.pShaderBytecode, pDesc->VS.BytecodeLength)) {
        rootsig.bytecode = pDesc->VS.pShaderBytecode;
        rootsig.bytecode_length = pDesc->VS.BytecodeLength;
        rootsig.next = &data_ia_layout;
      } else {
        // No root signature at all: compile without one instead of handing the
        // shader's DXBC over as if it carried an RTS0 chunk.
        vs_args = (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)&data_ia_layout;
      }

      /* The translation is the expensive half of creating a pipeline state, and
         it is deterministic: the same bytecode and argument chain produce the
         same metallib. Everything that reaches the converter goes into the key,
         so a hit is indistinguishable from a fresh compile. */
      ShaderCacheKey vs_key("vs");
      vs_key.bytes(pDesc->VS.pShaderBytecode, pDesc->VS.BytecodeLength).chain(vs_args);
      auto vs_lib = CompileShaderCached(device_, shader_vs, vs_args, "vs_main", vs_key, err);
      if (!vs_lib) {
        ERR("Failed to compile vs shader");
        return E_FAIL;
      }
      vs_func = vs_lib.newFunction("vs_main");
    } else {
      ERR("no vertex shader");
      return E_INVALIDARG;
    }

    WMTRenderPipelineInfo info;
    WMT::InitializeRenderPipelineInfo(info);

    if (pDesc->PS.pShaderBytecode) {
      if (FAILED(hr = InitializeShader(pDesc->PS, &shader_ps, &ref_ps)))
        return hr;
    }

    bool dual_source_blending = false;

    if (FAILED(hr = InitializePSO(pDesc, info, dual_source_blending)))
      return hr;

    if (pDesc->PS.pShaderBytecode) {
      auto sha1 = Sha1HashState::compute(pDesc->PS.pShaderBytecode, pDesc->PS.BytecodeLength);

      std::string ps_name = "ps_main" + sha1.string().substr(0, 8);

      SM50_SHADER_PSO_PIXEL_SHADER_DATA data_ps;
      data_ps.dual_source_blending = dual_source_blending;
      data_ps.disable_depth_output = false;
      data_ps.unorm_output_reg_mask = 0;
      data_ps.sample_mask = pDesc->SampleMask;
      data_ps.type = SM50_SHADER_PSO_PIXEL_SHADER;
      data_ps.next = &common;

      memset(data_ps.pixel_formats, 0, sizeof(data_ps.pixel_formats));
      for (unsigned i = 0; i < pDesc->NumRenderTargets; i++) {
        data_ps.pixel_formats[i] = ORIGINAL_FORMAT(info.colors[i].pixel_format);
      }

      SM50_SHADER_ROOT_SIGNATURE_DATA rootsig;
      rootsig.type = SM50_SHADER_ROOT_SIGNATURE;
      auto ps_args = (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)&rootsig;
      if (pDesc->pRootSignature) {
        rootsig.bytecode_length =
            static_cast<MTLD3D12RootSignature *>(pDesc->pRootSignature)->GetBlob(&rootsig.bytecode);
        rootsig.next = &data_ps;
      } else if (ShaderCarriesRootSignature(pDesc->PS.pShaderBytecode, pDesc->PS.BytecodeLength)) {
        rootsig.bytecode = pDesc->PS.pShaderBytecode;
        rootsig.bytecode_length = pDesc->PS.BytecodeLength;
        rootsig.next = &data_ps;
      } else {
        ps_args = (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)&data_ps;
      }

      ShaderCacheKey ps_key("ps");
      ps_key.bytes(pDesc->PS.pShaderBytecode, pDesc->PS.BytecodeLength).chain(ps_args);
      auto ps_lib = CompileShaderCached(device_, shader_ps, ps_args, ps_name.c_str(), ps_key, err);
      if (!ps_lib) {
        ERR("Failed to compile ps shader");
        return E_FAIL;
      }
      ps_func = ps_lib.newFunction(ps_name.c_str());
    }

    // PSO
    {
      info.vertex_function = vs_func.handle;
      info.fragment_function = ps_func.handle;

      device_->AttachPipelineArchive(info);
      pso = metal.newRenderPipelineState(info, err);

      if (!pso) {
        ERR("Failed to create PSO: ", err.description().getUTF8String());
        return E_FAIL;
      }
      device_->NotePipelineArchiveEntry();
    }

    // DSSO
    InitializeDSSO(pDesc);

    InitializeRasterizerState(pDesc);

    return S_OK;
  }

  HRESULT
  STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) {
    if (ppvObject == nullptr)
      return E_POINTER;

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Object) || riid == __uuidof(ID3D12DeviceChild) ||
        riid == __uuidof(ID3D12Pageable) || riid == __uuidof(ID3D12PipelineState)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (logQueryInterfaceError(__uuidof(ID3D12PipelineState), riid)) {
      WARN("D3D12GraphicsPipelineState: Unknown interface query ", str::format(riid));
    }

    return E_NOINTERFACE;
  }

  virtual HRESULT STDMETHODCALLTYPE
  GetCachedBlob(ID3DBlob **blob) {
    if (!blob)
      return E_POINTER;
    *blob = nullptr;
    /* Nothing per-pipeline is serializable here: the compiled artifacts are
       shared through ShaderCache and MTLBinaryArchive, keyed by content. The
       blob therefore carries that content key. Callers that store it and pass
       it back in `CachedPSO` keep their own cache machinery working instead of
       seeing E_FAIL and disabling it for the rest of the session. */
    if (cached_blob_key_.empty())
      return E_FAIL;
    const uint32_t key_length = (uint32_t)cached_blob_key_.size();
    ID3D10Blob *out = nullptr;
    HRESULT hr = CreateBlobFromMalloc(sizeof(CachedPipelineBlobHeader) + key_length, &out);
    if (FAILED(hr))
      return hr;
    auto header = reinterpret_cast<CachedPipelineBlobHeader *>(out->GetBufferPointer());
    header->magic = kCachedPipelineBlobMagic;
    header->version = kCachedPipelineBlobVersion;
    header->key_length = key_length;
    header->reserved = 0;
    memcpy(header + 1, cached_blob_key_.data(), key_length);
    *blob = out;
    return S_OK;
  }

  virtual WMT::DepthStencilState
  GetDepthStencilState(UINT DSVPlanar, UINT DSVReadonlyFlags) {
    if (!DSVPlanar)
      return device_->default_depth_stencil_state;

    if (DSVPlanar == 1) {
      if (DSVReadonlyFlags & 1)
        return dsso_readonly_no_stencil;
      else
        return dsso_no_stencil;
    }

    assert(DSVPlanar == 3);

    switch (DSVReadonlyFlags) {
    case 3:
      return dsso_readonly;
    case 2:
      return dsso_stencil_readonly;
    case 1:
      return dsso_depth_readonly;
    default:
      return dsso;
    }
  }

  virtual WMT::RenderPipelineState
  GetRenderPipelineVariant(D3D12_PRIMITIVE_TOPOLOGY Topology) {
    return pso;
  }
};

bool
is_strip_topology(D3D12_PRIMITIVE_TOPOLOGY topo) {
  switch (topo) {
  case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP:
  case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ:
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP:
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ:
    return true;
  default:
    break;
  }
  return false;
}

class MTLD3D12GeometryGraphicsPipelineStateImpl : public MTLD3D12GraphicsPipelineStateImpl {
protected:
  MTL_SHADER_REFLECTION ref_gs;

  WMT::Reference<WMT::RenderPipelineState> pso_gs_strip;

public:
  MTLD3D12GeometryGraphicsPipelineStateImpl(MTLD3D12Device *pDevice) : MTLD3D12GraphicsPipelineStateImpl(pDevice) {}

  virtual HRESULT
  Initialize(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *pDesc) {
    if (pDesc->StreamOutput.NumEntries) {
      ERR("CreatePipelineState: SO not supported");
      return E_NOTIMPL;
    }

    if (pDesc->HS.pShaderBytecode || pDesc->DS.pShaderBytecode) {
      ERR("CreatePipelineState: Geo-Tess not supported");
      return E_NOTIMPL;
    }

    if (!pDesc->VS.pShaderBytecode) {
      return E_INVALIDARG;
    }

    HRESULT hr;
    SM50Shader shader_vs, shader_ps, shader_gs;
    auto metal = device_->GetMTLDevice();
    WMT::Reference<WMT::Error> err;
    WMT::Reference<WMT::Function> vsgs_func_strip, vsgs_func_nonstrip, gs_func_strip, gs_func_nonstrip, ps_func;

    SM50_SHADER_COMMON_DATA common;
    common.flags = {};
    common.type = SM50_SHADER_COMMON;
    common.metal_version = SM50_SHADER_METAL_310;
    common.next = nullptr;

    if (pDesc->VS.pShaderBytecode && pDesc->GS.pShaderBytecode) {
      if (FAILED(hr = InitializeShader(pDesc->VS, &shader_vs, &ref_vs)))
        return hr;
      if (FAILED(hr = InitializeShader(pDesc->GS, &shader_gs, &ref_gs)))
        return hr;

      {
        SM50_SHADER_IA_INPUT_LAYOUT_DATA data_ia_layout;
        data_ia_layout.type = SM50_SHADER_IA_INPUT_LAYOUT;
        data_ia_layout.index_buffer_format = SM50_INDEX_BUFFER_FORMAT_DYNAMIC;
        std::vector<SM50_IA_INPUT_ELEMENT> elements(pDesc->InputLayout.NumElements);
        if (FAILED(
                hr = ExtractMTLInputLayoutElements(
                    device_, pDesc->VS.pShaderBytecode, pDesc->InputLayout.pInputElementDescs,
                    pDesc->InputLayout.NumElements, elements.data(), &data_ia_layout.num_elements
                )
            ))
          return hr;
        elements.resize(data_ia_layout.num_elements);
        data_ia_layout.elements = elements.data();
        slot_mask = 0;
        for (auto &element : elements) {
          slot_mask |= (1 << element.slot);
        }
        data_ia_layout.slot_mask = slot_mask;
        data_ia_layout.next = &common;

        SM50_SHADER_ROOT_SIGNATURE_DATA rootsig;
        rootsig.type = SM50_SHADER_ROOT_SIGNATURE;
        if (pDesc->pRootSignature) {
          rootsig.bytecode_length =
              static_cast<MTLD3D12RootSignature *>(pDesc->pRootSignature)->GetBlob(&rootsig.bytecode);
        } else {
          rootsig.bytecode = pDesc->VS.pShaderBytecode;
          rootsig.bytecode_length = pDesc->VS.BytecodeLength;
        }
        rootsig.next = &data_ia_layout;

        SM50_SHADER_PSO_GEOMETRY_SHADER_DATA geometry;
        geometry.type = SM50_SHADER_PSO_GEOMETRY_SHADER;
        geometry.next = &rootsig;

        auto compile_vs = [&](bool strip) -> WMT::Reference<WMT::Function> {
          geometry.strip_topology = strip;
          /* `strip_topology` sits in the chain, so the two variants land on
             separate cache entries instead of overwriting each other. */
          ShaderCacheKey key("vsgs");
          key.bytes(pDesc->VS.pShaderBytecode, pDesc->VS.BytecodeLength)
              .bytes(pDesc->GS.pShaderBytecode, pDesc->GS.BytecodeLength)
              .chain(reinterpret_cast<SM50_SHADER_COMPILATION_ARGUMENT_DATA *>(&geometry));

          auto vsgs_lib = CompileShaderPairCached(
              device_, shader_vs, shader_gs, reinterpret_cast<SM50_SHADER_COMPILATION_ARGUMENT_DATA *>(&geometry),
              "vsgs_main", SM50CompileGeometryPipelineVertex, key, err
          );
          if (!vsgs_lib) {
            ERR("Failed to compile vsgs shader");
            return {};
          }
          return vsgs_lib.newFunction("vsgs_main");
        };

        vsgs_func_nonstrip = compile_vs(false);
        vsgs_func_strip = compile_vs(true);
      }
      {
        SM50_SHADER_ROOT_SIGNATURE_DATA rootsig;
        rootsig.type = SM50_SHADER_ROOT_SIGNATURE;
        if (pDesc->pRootSignature) {
          rootsig.bytecode_length =
              static_cast<MTLD3D12RootSignature *>(pDesc->pRootSignature)->GetBlob(&rootsig.bytecode);
        } else {
          rootsig.bytecode = pDesc->GS.pShaderBytecode;
          rootsig.bytecode_length = pDesc->GS.BytecodeLength;
        }
        rootsig.next = &common;

        SM50_SHADER_PSO_GEOMETRY_SHADER_DATA geometry;
        geometry.type = SM50_SHADER_PSO_GEOMETRY_SHADER;
        geometry.next = &rootsig;

        auto compile_gs = [&](bool strip) -> WMT::Reference<WMT::Function> {
          geometry.strip_topology = strip;

          ShaderCacheKey key("gs");
          key.bytes(pDesc->VS.pShaderBytecode, pDesc->VS.BytecodeLength)
              .bytes(pDesc->GS.pShaderBytecode, pDesc->GS.BytecodeLength)
              .chain(reinterpret_cast<SM50_SHADER_COMPILATION_ARGUMENT_DATA *>(&geometry));

          auto gs_lib = CompileShaderPairCached(
              device_, shader_vs, shader_gs, reinterpret_cast<SM50_SHADER_COMPILATION_ARGUMENT_DATA *>(&geometry),
              "gs_main", SM50CompileGeometryPipelineGeometry, key, err
          );
          if (!gs_lib) {
            ERR("Failed to compile gs shader");
            return {};
          }
          return gs_lib.newFunction("gs_main");
        };

        gs_func_nonstrip = compile_gs(false);
        gs_func_strip = compile_gs(true);
      }
    } else {
      ERR("no vertex/geometry shader");
      return E_INVALIDARG;
    }

    WMTMeshRenderPipelineInfo info;
    WMT::InitializeMeshRenderPipelineInfo(info);

    if (pDesc->PS.pShaderBytecode) {
      if (FAILED(hr = InitializeShader(pDesc->PS, &shader_ps, &ref_ps)))
        return hr;
    }

    bool dual_source_blending = false;

    if (FAILED(hr = InitializePSO(pDesc, info, dual_source_blending)))
      return hr;

    if (pDesc->PS.pShaderBytecode) {
      auto sha1 = Sha1HashState::compute(pDesc->PS.pShaderBytecode, pDesc->PS.BytecodeLength);

      std::string ps_name = "ps_main" + sha1.string().substr(0, 8);

      SM50_SHADER_PSO_PIXEL_SHADER_DATA data_ps;
      data_ps.dual_source_blending = dual_source_blending;
      data_ps.disable_depth_output = false;
      data_ps.unorm_output_reg_mask = 0;
      data_ps.sample_mask = pDesc->SampleMask;
      data_ps.type = SM50_SHADER_PSO_PIXEL_SHADER;
      data_ps.next = &common;

      memset(data_ps.pixel_formats, 0, sizeof(data_ps.pixel_formats));
      for (unsigned i = 0; i < pDesc->NumRenderTargets; i++) {
        data_ps.pixel_formats[i] = ORIGINAL_FORMAT(info.colors[i].pixel_format);
      }

      SM50_SHADER_ROOT_SIGNATURE_DATA rootsig;
      rootsig.type = SM50_SHADER_ROOT_SIGNATURE;
      auto ps_args = (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)&rootsig;
      if (pDesc->pRootSignature) {
        rootsig.bytecode_length =
            static_cast<MTLD3D12RootSignature *>(pDesc->pRootSignature)->GetBlob(&rootsig.bytecode);
        rootsig.next = &data_ps;
      } else if (ShaderCarriesRootSignature(pDesc->PS.pShaderBytecode, pDesc->PS.BytecodeLength)) {
        rootsig.bytecode = pDesc->PS.pShaderBytecode;
        rootsig.bytecode_length = pDesc->PS.BytecodeLength;
        rootsig.next = &data_ps;
      } else {
        ps_args = (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)&data_ps;
      }

      ShaderCacheKey ps_key("ps");
      ps_key.bytes(pDesc->PS.pShaderBytecode, pDesc->PS.BytecodeLength).chain(ps_args);
      auto ps_lib = CompileShaderCached(device_, shader_ps, ps_args, ps_name.c_str(), ps_key, err);
      if (!ps_lib) {
        ERR("Failed to compile ps shader");
        return E_FAIL;
      }
      ps_func = ps_lib.newFunction(ps_name.c_str());
    }

    // PSO
    auto compile_pso = [&](WMT::Function vsgs_func, WMT::Function gs_func) -> WMT::Reference<WMT::RenderPipelineState> {
      info.object_function = vsgs_func.handle;
      info.mesh_function = gs_func.handle;
      info.fragment_function = ps_func.handle;

      device_->AttachPipelineArchive(info);
      auto pso = metal.newRenderPipelineState(info, err);

      if (!pso) {
        ERR("Failed to create mesh PSO: ", err.description().getUTF8String());
        return {};
      }
      device_->NotePipelineArchiveEntry();
      return pso;
    };

    if (pso = compile_pso(vsgs_func_nonstrip, gs_func_nonstrip); !pso)
      return E_FAIL;
    if (pso_gs_strip = compile_pso(vsgs_func_strip, gs_func_strip); !pso_gs_strip)
      return E_FAIL;

    InitializeDSSO(pDesc);

    InitializeRasterizerState(pDesc);

    is_geometry = 1;

    return S_OK;
  }

  virtual WMT::RenderPipelineState
  GetRenderPipelineVariant(D3D12_PRIMITIVE_TOPOLOGY Topology) {
    return is_strip_topology(Topology) ? pso_gs_strip : pso;
  }
};

class MTLD3D12TessellationGraphicsPipelineStateImpl : public MTLD3D12GraphicsPipelineStateImpl {
protected:
  MTL_SHADER_REFLECTION ref_hs;
  MTL_SHADER_REFLECTION ref_ds;

public:
  MTLD3D12TessellationGraphicsPipelineStateImpl(MTLD3D12Device *pDevice) : MTLD3D12GraphicsPipelineStateImpl(pDevice) {}

  virtual HRESULT
  Initialize(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *pDesc) {
    if (pDesc->StreamOutput.NumEntries) {
      ERR("CreatePipelineState: SO not supported");
      return E_NOTIMPL;
    }

    if (!pDesc->VS.pShaderBytecode || !pDesc->HS.pShaderBytecode || !pDesc->DS.pShaderBytecode) {
      return E_INVALIDARG;
    }

    HRESULT hr;
    SM50Shader shader_vs, shader_ps, shader_hs, shader_ds;
    auto metal = device_->GetMTLDevice();
    WMT::Reference<WMT::Error> err;
    WMT::Reference<WMT::Function> vshs_func, ds_func, ps_func;

    SM50_SHADER_COMMON_DATA common;
    common.flags = {};
    common.type = SM50_SHADER_COMMON;
    common.metal_version = SM50_SHADER_METAL_310;
    common.next = nullptr;

    if (pDesc->VS.pShaderBytecode && pDesc->HS.pShaderBytecode && pDesc->DS.pShaderBytecode) {
      if (FAILED(hr = InitializeShader(pDesc->VS, &shader_vs, &ref_vs)))
        return hr;
      if (FAILED(hr = InitializeShader(pDesc->HS, &shader_hs, &ref_hs)))
        return hr;
      if (FAILED(hr = InitializeShader(pDesc->DS, &shader_ds, &ref_ds)))
        return hr;

      {
        SM50_SHADER_IA_INPUT_LAYOUT_DATA data_ia_layout;
        data_ia_layout.type = SM50_SHADER_IA_INPUT_LAYOUT;
        data_ia_layout.index_buffer_format = SM50_INDEX_BUFFER_FORMAT_DYNAMIC;
        std::vector<SM50_IA_INPUT_ELEMENT> elements(pDesc->InputLayout.NumElements);
        if (FAILED(
                hr = ExtractMTLInputLayoutElements(
                    device_, pDesc->VS.pShaderBytecode, pDesc->InputLayout.pInputElementDescs,
                    pDesc->InputLayout.NumElements, elements.data(), &data_ia_layout.num_elements
                )
            ))
          return hr;
        elements.resize(data_ia_layout.num_elements);
        data_ia_layout.elements = elements.data();
        slot_mask = 0;
        for (auto &element : elements) {
          slot_mask |= (1 << element.slot);
        }
        data_ia_layout.slot_mask = slot_mask;
        data_ia_layout.next = &common;

        SM50_SHADER_ROOT_SIGNATURE_DATA rootsig, rootsig_vs;
        rootsig.type = SM50_SHADER_ROOT_SIGNATURE;
        rootsig_vs.type = SM50_SHADER_ROOT_SIGNATURE2;
        if (pDesc->pRootSignature) {
          rootsig.bytecode_length =
              static_cast<MTLD3D12RootSignature *>(pDesc->pRootSignature)->GetBlob(&rootsig.bytecode);
          rootsig_vs.bytecode_length =
              static_cast<MTLD3D12RootSignature *>(pDesc->pRootSignature)->GetBlob(&rootsig_vs.bytecode);
        } else {
          rootsig.bytecode = pDesc->HS.pShaderBytecode;
          rootsig.bytecode_length = pDesc->HS.BytecodeLength;
          rootsig_vs.bytecode = pDesc->VS.pShaderBytecode;
          rootsig_vs.bytecode_length = pDesc->VS.BytecodeLength;
        }
        rootsig_vs.next = &data_ia_layout;
        rootsig.next = &rootsig_vs;

        uint32_t max_potential_factor = ref_ds.PostTessellator.MaxPotentialTessFactor;
        if (!device_->GetMTLDevice().supportsFamily(WMTGPUFamilyApple9)) {
          // indeed this value might be too conservative
          max_potential_factor = std::min(8u, max_potential_factor);
        }
        auto expected_tess_factor = ref_hs.Tessellator.MaxFactor;
        if (uint32_t tess_factor_config = Config::getInstance().getOption<int32_t>("d3d12.maxTessFactor", 0u);
            tess_factor_config >= 4 && tess_factor_config <= 64) {
          expected_tess_factor = tess_factor_config;
          max_potential_factor = std::min(tess_factor_config, max_potential_factor);
        }
        if ((float)max_potential_factor < expected_tess_factor) {
          WARN(
              "maxtessfactor(", expected_tess_factor, ") is too large for a mesh pipeline. Clamping to ",
              max_potential_factor
          );
        }

        SM50_SHADER_PSO_TESSELLATOR_DATA pso_tess;
        pso_tess.type = SM50_SHADER_PSO_TESSELLATOR;
        pso_tess.next = &rootsig;
        pso_tess.max_potential_tess_factor = max_potential_factor;

        {
          /* max_potential_tess_factor is clamped per device and can be lowered
             by configuration, so it is part of the key rather than assumed. */
          ShaderCacheKey key("vshs");
          key.bytes(pDesc->VS.pShaderBytecode, pDesc->VS.BytecodeLength)
              .bytes(pDesc->HS.pShaderBytecode, pDesc->HS.BytecodeLength)
              .chain(reinterpret_cast<SM50_SHADER_COMPILATION_ARGUMENT_DATA *>(&pso_tess));

          auto vshs_lib = CompileShaderPairCached(
              device_, shader_vs, shader_hs, reinterpret_cast<SM50_SHADER_COMPILATION_ARGUMENT_DATA *>(&pso_tess),
              "vshs_main", SM50CompileTessellationPipelineHull, key, err
          );
          if (!vshs_lib) {
            ERR("Failed to compile vshs shader");
            return E_FAIL;
          }
          vshs_func = vshs_lib.newFunction("vshs_main");
        }

        {
          ShaderCacheKey key("ds");
          key.bytes(pDesc->HS.pShaderBytecode, pDesc->HS.BytecodeLength)
              .bytes(pDesc->DS.pShaderBytecode, pDesc->DS.BytecodeLength)
              .chain(reinterpret_cast<SM50_SHADER_COMPILATION_ARGUMENT_DATA *>(&pso_tess));

          auto ds_lib = CompileShaderPairCached(
              device_, shader_hs, shader_ds, reinterpret_cast<SM50_SHADER_COMPILATION_ARGUMENT_DATA *>(&pso_tess),
              "ds_main", SM50CompileTessellationPipelineDomain, key, err
          );
          if (!ds_lib) {
            ERR("Failed to compile ds shader");
            return E_FAIL;
          }
          ds_func = ds_lib.newFunction("ds_main");
        }
      }
    } else {
      ERR("no vertex/hull/domain shader");
      return E_INVALIDARG;
    }

    WMTMeshRenderPipelineInfo info;
    WMT::InitializeMeshRenderPipelineInfo(info);

    if (pDesc->PS.pShaderBytecode) {
      if (FAILED(hr = InitializeShader(pDesc->PS, &shader_ps, &ref_ps)))
        return hr;
    }

    bool dual_source_blending = false;

    if (FAILED(hr = InitializePSO(pDesc, info, dual_source_blending)))
      return hr;

    if (pDesc->PS.pShaderBytecode) {
      auto sha1 = Sha1HashState::compute(pDesc->PS.pShaderBytecode, pDesc->PS.BytecodeLength);

      std::string ps_name = "ps_main" + sha1.string().substr(0, 8);

      SM50_SHADER_PSO_PIXEL_SHADER_DATA data_ps;
      data_ps.dual_source_blending = dual_source_blending;
      data_ps.disable_depth_output = false;
      data_ps.unorm_output_reg_mask = 0;
      data_ps.sample_mask = pDesc->SampleMask;
      data_ps.type = SM50_SHADER_PSO_PIXEL_SHADER;
      data_ps.next = &common;

      memset(data_ps.pixel_formats, 0, sizeof(data_ps.pixel_formats));
      for (unsigned i = 0; i < pDesc->NumRenderTargets; i++) {
        data_ps.pixel_formats[i] = ORIGINAL_FORMAT(info.colors[i].pixel_format);
      }

      SM50_SHADER_ROOT_SIGNATURE_DATA rootsig;
      rootsig.type = SM50_SHADER_ROOT_SIGNATURE;
      auto ps_args = (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)&rootsig;
      if (pDesc->pRootSignature) {
        rootsig.bytecode_length =
            static_cast<MTLD3D12RootSignature *>(pDesc->pRootSignature)->GetBlob(&rootsig.bytecode);
        rootsig.next = &data_ps;
      } else if (ShaderCarriesRootSignature(pDesc->PS.pShaderBytecode, pDesc->PS.BytecodeLength)) {
        rootsig.bytecode = pDesc->PS.pShaderBytecode;
        rootsig.bytecode_length = pDesc->PS.BytecodeLength;
        rootsig.next = &data_ps;
      } else {
        ps_args = (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)&data_ps;
      }

      ShaderCacheKey ps_key("ps");
      ps_key.bytes(pDesc->PS.pShaderBytecode, pDesc->PS.BytecodeLength).chain(ps_args);
      auto ps_lib = CompileShaderCached(device_, shader_ps, ps_args, ps_name.c_str(), ps_key, err);
      if (!ps_lib) {
        ERR("Failed to compile ps shader");
        return E_FAIL;
      }
      ps_func = ps_lib.newFunction(ps_name.c_str());
    }

    // PSO
    info.object_function = vshs_func.handle;
    info.mesh_function = ds_func.handle;
    info.fragment_function = ps_func.handle;

    device_->AttachPipelineArchive(info);
    pso = metal.newRenderPipelineState(info, err);

    if (!pso) {
      ERR("Failed to create mesh PSO: ", err.description().getUTF8String());
      return E_FAIL;
    }
    device_->NotePipelineArchiveEntry();

    InitializeDSSO(pDesc);

    InitializeRasterizerState(pDesc);

    is_tess = 1;
    tess_threads_per_patch = ref_hs.ThreadsPerPatch;

    return S_OK;
  }

  virtual WMT::RenderPipelineState
  GetRenderPipelineVariant(D3D12_PRIMITIVE_TOPOLOGY Topology) {
    return pso;
  }
};

/**
 * Everything in the description that changes the produced pipeline state: the
 * five shader stages, the render target and depth formats, the sample setup and
 * the root signature bytes. The path the description selects (plain, geometry or
 * tessellation) is implied by which stages are present.
 */
static std::string
GraphicsPipelineCacheKey(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *pDesc) {
  ShaderCacheKey key("pso");
  key.bytes(pDesc->VS.pShaderBytecode, pDesc->VS.BytecodeLength);
  key.bytes(pDesc->PS.pShaderBytecode, pDesc->PS.BytecodeLength);
  key.bytes(pDesc->GS.pShaderBytecode, pDesc->GS.BytecodeLength);
  key.bytes(pDesc->HS.pShaderBytecode, pDesc->HS.BytecodeLength);
  key.bytes(pDesc->DS.pShaderBytecode, pDesc->DS.BytecodeLength);
  key.u32(pDesc->SampleMask);
  key.u32(pDesc->SampleDesc.Count);
  key.u32((uint32_t)pDesc->DSVFormat);
  key.u32(pDesc->NumRenderTargets);
  for (UINT i = 0; i < pDesc->NumRenderTargets; i++)
    key.u32((uint32_t)pDesc->RTVFormats[i]);
  if (pDesc->pRootSignature) {
    const void *blob = nullptr;
    auto length = static_cast<MTLD3D12RootSignature *>(pDesc->pRootSignature)->GetBlob(&blob);
    key.bytes(blob, length);
  }
  return key.hex();
}

/**
 * A pipeline state may arrive together with a blob an earlier run stored. Ours
 * only carries a content key, so there is nothing to unpack: the shader cache
 * does the work either way. A blob written by another driver is stale by
 * definition and the description is trusted instead, which is what the spec
 * allows and what keeps a title's own cache from aborting.
 */
static void
NoteCachedPipelineBlob(const char *what, const D3D12_CACHED_PIPELINE_STATE &cached) {
  if (!cached.pCachedBlob)
    return;
  if (IsOwnCachedPipelineBlob(cached.pCachedBlob, cached.CachedBlobSizeInBytes)) {
    DEBUG(what, ": a blob written by this driver, shader cache will hit");
    return;
  }
  static bool warned = false;
  if (warned)
    return;
  warned = true;
  WARN(what, ": cached pipeline blob comes from a different driver, rebuilding from the description");
}

HRESULT
CreateGraphicsPipelineState(
    MTLD3D12Device *pDevice, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *pDesc, REFIID riid, void **ppPipelineState
) {
  InitReturnPtr(ppPipelineState);
  NoteCachedPipelineBlob("CreateGraphicsPipelineState", pDesc->CachedPSO);
  Com<MTLD3D12GraphicsPipelineStateImpl> pso;
  if (pDesc->GS.pShaderBytecode)
    pso = Com<MTLD3D12GraphicsPipelineStateImpl>(new MTLD3D12GeometryGraphicsPipelineStateImpl(pDevice));
  else if (pDesc->HS.pShaderBytecode)
    pso = Com<MTLD3D12GraphicsPipelineStateImpl>(new MTLD3D12TessellationGraphicsPipelineStateImpl(pDevice));
  else
    pso = Com(new MTLD3D12GraphicsPipelineStateImpl(pDevice));
  HRESULT hr = pso->Initialize(pDesc);
  if (FAILED(hr))
    return hr;
  pso->SetCachedBlobKey(GraphicsPipelineCacheKey(pDesc));
  return pso->QueryInterface(riid, ppPipelineState);
};

} // namespace dxmt