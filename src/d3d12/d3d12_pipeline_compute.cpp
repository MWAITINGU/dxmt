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

#include "Metal.hpp"
#include "com/com_pointer.hpp"
#include "d3d12_device.hpp"
#include "d3d12_pageable.hpp"
#include "d3d12_pipeline.hpp"
#include "d3d12_shader_cache.hpp"
#include "../d3d10/d3d10_blob.hpp"
#include "log/log.hpp"
#include "DXBCParser/DXBCUtils.h"

namespace dxmt {

class MTLD3D12ComputePipelineStateImpl : public MTLD3D12Pageable<MTLD3D12ComputePipelineState> {

  MTL_SHADER_REFLECTION ref_cs;

  std::string cached_blob_key_;

public:
  void
  SetCachedBlobKey(std::string key) {
    cached_blob_key_ = std::move(key);
  }

  MTLD3D12ComputePipelineStateImpl(MTLD3D12Device *pDevice) : MTLD3D12Pageable<MTLD3D12ComputePipelineState>(pDevice) {
    IsComputePipelineState = 1;
  }

  HRESULT
  Initialize(const D3D12_COMPUTE_PIPELINE_STATE_DESC *pDesc) {

    SM50Shader shader_cs;

    SM50_SHADER_ROOT_SIGNATURE_DATA rootsig;
    rootsig.type = SM50_SHADER_ROOT_SIGNATURE;
    /* Mirrors the graphics path: a null `pRootSignature` is only usable when the
     * shader embeds [RootSignature(...)] as an RTS0 chunk. Otherwise compile with
     * no root signature rather than feeding airconv a blob it cannot parse. */
    bool use_rootsig = true;
    if (pDesc->pRootSignature) {
      rootsig.bytecode_length = static_cast<MTLD3D12RootSignature *>(pDesc->pRootSignature)->GetBlob(&rootsig.bytecode);
    } else {
      const void *raw = nullptr;
      UINT raw_size = 0;
      if (pDesc->CS.pShaderBytecode && pDesc->CS.BytecodeLength &&
          SUCCEEDED(microsoft::DXBCGetRootSignature(pDesc->CS.pShaderBytecode, &raw, &raw_size)) && raw_size) {
        rootsig.bytecode = pDesc->CS.pShaderBytecode;
        rootsig.bytecode_length = pDesc->CS.BytecodeLength;
      } else {
        use_rootsig = false;
      }
    }
    rootsig.next = nullptr;

    SM50_SHADER_COMMON_DATA common;
    common.flags = {};
    common.type = SM50_SHADER_COMMON;
    common.metal_version = SM50_SHADER_METAL_310;
    common.next = use_rootsig ? (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)&rootsig : nullptr;

    if (HRESULT hr = InitializeShader(pDesc->CS, &shader_cs, &ref_cs); FAILED(hr))
      return hr;

    threadgroup_size = {ref_cs.ThreadgroupSize[0], ref_cs.ThreadgroupSize[1], ref_cs.ThreadgroupSize[2]};

    /* Keyed on the bytecode, the root signature and the common flags: a compute
       shader's metallib depends on nothing else. */
    ShaderCacheKey cs_key("cs");
    cs_key.bytes(pDesc->CS.pShaderBytecode, pDesc->CS.BytecodeLength)
        .chain(reinterpret_cast<SM50_SHADER_COMPILATION_ARGUMENT_DATA *>(&common));

    auto metal = device_->GetMTLDevice();

    WMT::Reference<WMT::Error> err;

    auto cs_lib = CompileShaderCached(
        device_, shader_cs, reinterpret_cast<SM50_SHADER_COMPILATION_ARGUMENT_DATA *>(&common), "cs_main", cs_key, err
    );
    if (!cs_lib) {
      ERR("Failed to compile cs shader");
      return E_FAIL;
    }

    auto cs_func = cs_lib.newFunction("cs_main");

    // PSO
    {
      WMTComputePipelineInfo info;
      WMT::InitializeComputePipelineInfo(info);
      info.compute_function = cs_func;
      info.support_indirect_command_buffers = true;

      device_->AttachPipelineArchive(info);
      pso = metal.newComputePipelineState(info, err);
      if (!pso) {
        ERR("Failed to create compute PSO: ", err.description().getUTF8String());
        return E_FAIL;
      }
      device_->NotePipelineArchiveEntry();
    }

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
      WARN("D3D12ComputePipelineState: Unknown interface query ", str::format(riid));
    }

    return E_NOINTERFACE;
  }

  virtual HRESULT STDMETHODCALLTYPE
  GetCachedBlob(ID3DBlob **blob) {
    if (!blob)
      return E_POINTER;
    *blob = nullptr;
    /* See the graphics path: the blob is a content key, not a serialized
       pipeline. It exists so that callers keeping their own PSO cache are not
       forced to disable it after an E_FAIL. */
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
};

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
CreateComputePipelineState(
    MTLD3D12Device *pDevice, const D3D12_COMPUTE_PIPELINE_STATE_DESC *pDesc, REFIID riid, void **ppPipelineState
) {
  InitReturnPtr(ppPipelineState);
  NoteCachedPipelineBlob("CreateComputePipelineState", pDesc->CachedPSO);
  auto pso = Com(new MTLD3D12ComputePipelineStateImpl(pDevice));
  HRESULT hr = pso->Initialize(pDesc);
  if (FAILED(hr))
    return hr;

  /* The same content key the shader cache used, so a blob written by one run
     identifies the artifact the next run will look for. */
  ShaderCacheKey key("cs-pso");
  key.bytes(pDesc->CS.pShaderBytecode, pDesc->CS.BytecodeLength);
  key.u32(pDesc->NodeMask);
  if (pDesc->pRootSignature) {
    const void *blob = nullptr;
    auto length = static_cast<MTLD3D12RootSignature *>(pDesc->pRootSignature)->GetBlob(&blob);
    key.bytes(blob, length);
  }
  pso->SetCachedBlobKey(key.hex());
  return pso->QueryInterface(riid, ppPipelineState);
};

} // namespace dxmt