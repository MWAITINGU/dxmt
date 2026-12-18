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

#pragma once

#include "d3d12.h"
#include "d3d12sdklayers.h"
#include "com/com_object.hpp"

namespace dxmt {

/**
 * \brief Minimal ID3D12Debug implementation
 *
 * Several engines call D3D12GetDebugInterface() unconditionally during
 * device initialization and treat a failure as "the driver is broken",
 * aborting or falling back to D3D11. Answering the query with a no-op
 * debug layer keeps those applications on the D3D12 path. No validation
 * is performed: the debug layer is not implemented.
 */
class MTLD3D12Debug : public ComObject<ID3D12Debug> {
public:
  MTLD3D12Debug();

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppvObject) override;

  void STDMETHODCALLTYPE EnableDebugLayer() override;
};

/**
 * \brief Whether the application asked for the debug layer.
 *
 * Informational only. Useful for gating extra validation or logging.
 */
bool
d3d12_debug_layer_enabled();

} // namespace dxmt
