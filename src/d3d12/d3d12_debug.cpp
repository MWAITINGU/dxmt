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

#include "d3d12_debug.hpp"
#include "com/com_pointer.hpp"
#include "log/log.hpp"
#include "util_string.hpp"

#include <atomic>

namespace dxmt {

static std::atomic<bool> g_debug_layer_enabled = {false};

bool
d3d12_debug_layer_enabled() {
  return g_debug_layer_enabled.load();
}

MTLD3D12Debug::MTLD3D12Debug() {}

HRESULT STDMETHODCALLTYPE
MTLD3D12Debug::QueryInterface(REFIID riid, void **ppvObject) {
  if (ppvObject == nullptr)
    return E_POINTER;

  *ppvObject = nullptr;

  if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Debug)) {
    *ppvObject = ref(this);
    return S_OK;
  }

  return E_NOINTERFACE;
}

void STDMETHODCALLTYPE
MTLD3D12Debug::EnableDebugLayer() {
  g_debug_layer_enabled = true;
  WARN("D3D12 debug layer is not implemented, EnableDebugLayer() ignored");
}

} // namespace dxmt
