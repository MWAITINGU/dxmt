/*
 * Copyright 2026 Feifan He for CodeWeavers
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#pragma once

#include <cstdlib>
#include <cstring>

#include "llvm/IR/IRBuilder.h"

namespace dxmt {

/**
 * DXBC carries no floating-point semantics beyond "IEEE for these ops", so the
 * generated IR has no fast-math flags at all: every add and multiply is a
 * strict IEEE operation, and LLVM may not reassociate, fold a multiply-add or
 * use a reciprocal. For straight-line pixel shaders that costs nothing.
 *
 * For a ray-marching kernel it is the whole inner loop: without reassociation
 * the loop cannot be restructured, unrolled profitably or vectorized, which is
 * why running the full O3 pipeline over such a shader changes nothing (measured
 * on Radiance: 632/719 ms before, 710-719 ms with O2/O3, all inside run-to-run
 * noise).
 *
 * Turning the flags on is a semantic change, so it stays behind
 * DXMT_D3D12_FAST_MATH=1 and every builder in the DXBC converters picks it up
 * at construction. Off by default: a shader that reads a NaN or depends on
 * exact rounding keeps the old behaviour.
 */
inline bool
fastMathEnabled() {
  static const bool value = []() {
    const char *env = getenv("DXMT_D3D12_FAST_MATH");
    return env && *env && strcmp(env, "0") != 0;
  }();
  return value;
}

inline void
applyFastMathFlags(llvm::IRBuilder<> &builder) {
  if (fastMathEnabled())
    builder.setFastMathFlags(llvm::FastMathFlags::getFast());
}

} // namespace dxmt
