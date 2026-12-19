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

#include "com/com_pointer.hpp"
#include "d3d12_pageable.hpp"

namespace dxmt {

class MTLD3D12QueryHeapImpl : public MTLD3D12Pageable<MTLD3D12QueryHeap> {
public:
  MTLD3D12QueryHeapImpl(MTLD3D12Device *pDevice) : MTLD3D12Pageable<MTLD3D12QueryHeap>(pDevice) {}

  HRESULT
  Initialize(const D3D12_QUERY_HEAP_DESC *pDesc) {
    query_count = pDesc->Count;

    /**
    Two uint64_t are allocated for each occlusion query slot, one for binary occlusion.
    We need to store both numerical and binary value because we implement `ResolveQueryData` as a blit, where
    `D3D12_QUERY_TYPE` actually matters.

    Pipeline statistics need the full eight-counter struct, and timestamp slots are
    backed by a Metal counter sample buffer instead of the D3D side buffer.
    */
    size_t query_size = sizeof(uint64_t);
    switch (pDesc->Type) {
    case D3D12_QUERY_HEAP_TYPE_OCCLUSION:
      query_size = sizeof(uint64_t) * 2;
      break;
    case D3D12_QUERY_HEAP_TYPE_TIMESTAMP: {
      /* GetClockCalibration/GetTimestampFrequency report nanoseconds, and the
         timestamp counter set resolves to MTLCounterResultTimestamp, which is a
         single uint64 per sample: the two agree on slot width. */
      counter_sample_buffer = device_->GetMTLDevice().newCounterSampleBuffer(pDesc->Count, true);
      if (!counter_sample_buffer) {
        WARN("MTLD3D12QueryHeapImpl: device exposes no timestamp counter set, "
             "timestamp queries will resolve to zero");
      } else {
        counter_sample_buffer_handle = (uint64_t)counter_sample_buffer.handle;
      }
      break;
    }
    case D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS: {
      query_size = sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS);
      /* Metal reports statistic counters as absolute per-pass values, so a D3D12
         delta needs the sample taken at BeginQuery and the one taken at EndQuery:
         two slots per query, resolved on the CPU in ResolveQueryData. */
      auto sample_count = pDesc->Count * 2;
      statistic_sample_buffer =
          device_->GetMTLDevice().newCounterSampleBuffer(WMTCounterSetStatistic, sample_count, true);
      if (!statistic_sample_buffer) {
        WARN("MTLD3D12QueryHeapImpl: device exposes no statistic counter set, "
             "pipeline statistics will resolve to zero");
      } else {
        statistic_sample_buffer_handle = (uint64_t)statistic_sample_buffer.handle;
      }
      break;
    }
    default:
      break;
    }

    WMTBufferInfo info;
    info.memory.set(nullptr);
    info.length = query_size * query_count;
    info.options = WMTResourceStorageModePrivate | WMTResourceHazardTrackingModeUntracked;

    query_heap = device_->GetMTLDevice().newBuffer(info);

    if (!query_heap) {
      ERR("MTLD3D12QueryHeapImpl: failed to allocate query heap");
      return E_OUTOFMEMORY;
    }
    query_heap_address = info.gpu_address;
    device_->RegisterResidency(query_heap);
    return S_OK;
  }

  ~MTLD3D12QueryHeapImpl() {
    if (query_heap) {
      device_->UnregisterResidency(query_heap);
    }
    query_heap = {};
    query_heap_address = 0;
  }

  HRESULT
  STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) {
    if (ppvObject == nullptr)
      return E_POINTER;

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Object) || riid == __uuidof(ID3D12DeviceChild) ||
        riid == __uuidof(ID3D12Pageable) || riid == __uuidof(ID3D12QueryHeap)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (logQueryInterfaceError(__uuidof(ID3D12QueryHeap), riid)) {
      WARN("D3D12QueryHeap: Unknown interface query ", str::format(riid));
    }

    return E_NOINTERFACE;
  }
};

HRESULT
CreateQueryHeap(MTLD3D12Device *pDevice, const D3D12_QUERY_HEAP_DESC *pDesc, REFIID riid, void **ppQueryHeap) {
  auto heap = Com(new MTLD3D12QueryHeapImpl(pDevice));
  HRESULT hr = heap->Initialize(pDesc);
  if (FAILED(hr))
    return hr;
  if (!ppQueryHeap)
    return S_FALSE;
  return heap->QueryInterface(riid, ppQueryHeap);
}

} // namespace dxmt