/*
 * Copyright 2026 DXMT contributors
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

/**
 * \file d3d12_pipeline_library.cpp
 *
 * \brief In-memory PSO cache behind `ID3D12Device::CreatePipelineLibrary`.
 *
 * Engines build a pipeline library so that the second run of the same content skips
 * shader compilation. A Metal PSO cannot be serialized into a D3D12 blob, so the
 * library only holds live pipeline state objects: within one process, `StorePipeline`
 * followed by `LoadGraphicsPipeline` returns the very same pipeline instead of
 * compiling it again, which is what the API is used for in practice.
 *
 * The serialized form carries a magic header only. Reloading that blob yields an
 * empty library: `LoadGraphicsPipeline` answers `E_INVALIDARG` and the caller falls
 * back to creating the pipeline from the description, which is the documented
 * behaviour for a cache miss. Cross-process reuse is therefore not provided.
 */

#include "com/com_pointer.hpp"
#include "d3d12_pageable.hpp"
#include <map>
#include <string>

namespace dxmt {

namespace {

const GUID kPipelineLibraryMagic = {0x6d786474, 0x5053, 0x4f4f, {0x9a, 0x1f, 0x2c, 0x37, 0x51, 0x8d, 0x0e, 0x11}};
constexpr uint32_t kPipelineLibraryVersion = 1;

struct PipelineLibraryBlobHeader {
  GUID magic;
  uint32_t version;
  uint32_t reserved;
};

} // namespace

class MTLD3D12PipelineLibraryImpl : public MTLD3D12DeviceChild<ID3D12PipelineLibrary> {
public:
  MTLD3D12PipelineLibraryImpl(MTLD3D12Device *pDevice) : MTLD3D12DeviceChild<ID3D12PipelineLibrary>(pDevice) {}

  HRESULT STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) override {
    if (ppvObject == nullptr)
      return E_POINTER;

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Object) || riid == __uuidof(ID3D12DeviceChild) ||
        riid == __uuidof(ID3D12PipelineLibrary)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (logQueryInterfaceError(__uuidof(ID3D12PipelineLibrary), riid)) {
      WARN("D3D12PipelineLibrary: Unknown interface query ", str::format(riid));
    }

    return E_NOINTERFACE;
  }

  HRESULT STDMETHODCALLTYPE
  StorePipeline(const WCHAR *name, ID3D12PipelineState *pipeline) override {
    if (!name || !pipeline)
      return E_INVALIDARG;
    auto state = Com<ID3D12PipelineState>::queryFrom(pipeline);
    if (!state)
      return E_INVALIDARG;
    pipelines_[name] = std::move(state);
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE
  LoadGraphicsPipeline(const WCHAR *name, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *, REFIID riid, void **state)
      override {
    return Load(name, riid, state);
  }

  HRESULT STDMETHODCALLTYPE
  LoadComputePipeline(const WCHAR *name, const D3D12_COMPUTE_PIPELINE_STATE_DESC *, REFIID riid, void **state)
      override {
    return Load(name, riid, state);
  }

  SIZE_T STDMETHODCALLTYPE
  GetSerializedSize() override {
    return sizeof(PipelineLibraryBlobHeader);
  }

  HRESULT STDMETHODCALLTYPE
  Serialize(void *data, SIZE_T size) override {
    if (!data)
      return E_INVALIDARG;
    if (size < sizeof(PipelineLibraryBlobHeader))
      return E_INVALIDARG;
    PipelineLibraryBlobHeader header{kPipelineLibraryMagic, kPipelineLibraryVersion, 0};
    memcpy(data, &header, sizeof(header));
    if (pipelines_.size())
      DEBUG("PipelineLibrary: ", pipelines_.size(), " pipelines are not serialized, the blob is a marker only");
    return S_OK;
  }

private:
  HRESULT Load(const WCHAR *name, REFIID riid, void **state) {
    if (!name || !state)
      return E_INVALIDARG;
    auto it = pipelines_.find(name);
    if (it == pipelines_.end())
      return E_INVALIDARG;
    return it->second->QueryInterface(riid, state);
  }

  std::map<std::wstring, Com<ID3D12PipelineState>> pipelines_;
};

HRESULT CreatePipelineLibrary(
    MTLD3D12Device *pDevice, const void *pBlob, SIZE_T blob_size, REFIID riid, void **ppPipelineLibrary
) {
  if (!ppPipelineLibrary)
    return E_POINTER;

  *ppPipelineLibrary = nullptr;

  if (pBlob && blob_size) {
    if (blob_size < sizeof(PipelineLibraryBlobHeader))
      return E_INVALIDARG;
    auto header = static_cast<const PipelineLibraryBlobHeader *>(pBlob);
    if (memcmp(&header->magic, &kPipelineLibraryMagic, sizeof(GUID)) ||
        header->version != kPipelineLibraryVersion) {
      WARN("CreatePipelineLibrary: unrecognized cache blob, rejecting");
      return E_INVALIDARG;
    }
  }

  auto library = Com(new MTLD3D12PipelineLibraryImpl(pDevice));
  return library->QueryInterface(riid, ppPipelineLibrary);
}

} // namespace dxmt
