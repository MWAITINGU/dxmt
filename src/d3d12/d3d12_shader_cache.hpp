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

#include "Metal.hpp"
#include "airconv_public.h"
#include "d3d12_pipeline.hpp"
#include "sha1/sha1_util.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace dxmt {

class MTLD3D12Device;

/**
 * Identifies one airconv translation.

 * Metal's own pipeline cache (`MTLBinaryArchive`) starts working at
 * `newRenderPipelineState`, which is already after the DXBC/DXIL → metallib
 * translation has run. That translation is the expensive half when a title
 * creates thousands of pipeline states on load, and it is deterministic: the
 * same shader plus the same argument chain produce the same bytes.

 * Two keys that compare equal must therefore produce byte-identical metallib
 * output, so everything that reaches the converter has to be folded in: the
 * stage tag, every shader involved (a hull/domain pair shares one program), and
 * the whole argument chain — which carries the root signature, the vertex
 * layout, the pixel formats and the sample mask.
 */
class ShaderCacheKey {
public:
  explicit ShaderCacheKey(const char *stage);

  ShaderCacheKey &bytes(const void *data, size_t size);

  ShaderCacheKey &u32(uint32_t value);

  ShaderCacheKey &text(const char *text);

  /// Folds in every field of the given argument chain, following `next`.
  ShaderCacheKey &chain(const SM50_SHADER_COMPILATION_ARGUMENT_DATA *args);

  /// Hex digest. Call once, after the last contribution.
  std::string hex();

private:
  Sha1HashState hash_;
  bool finished_ = false;
};

/**
 * On-disk store for translated metallibs, one file per key.
 *
 * Lives under `%LOCALAPPDATA%\dxmt\shader-cache` by default. Set
 * `DXMT_D3D12_SHADER_CACHE` to a directory to move it, or to `0` to turn the
 * cache off. A stale or truncated entry is detected by its header and dropped
 * rather than being handed to `newLibrary`.
 */
class ShaderCache {
public:
  static ShaderCache &
  Get();

  bool
  enabled() const {
    return !directory_.empty();
  }

  bool load(const std::string &key, std::vector<uint8_t> &out);

  void store(const std::string &key, const void *data, size_t size);

  void erase(const std::string &key);

  /// Default cache directory, or an empty string when the cache is disabled.
  static std::string DefaultDirectory();

private:
  ShaderCache();

  std::string directory_;
  uint32_t hits_ = 0;
  uint32_t misses_ = 0;
  uint32_t writes_ = 0;
  uint32_t failures_ = 0;
  bool reported_once_ = false;
};

/**
 * `SM50Compile` with a disk cache in front of it.

 * On a hit the metallib comes straight off disk and Metal's compiler is the
 * only thing left to run. On a miss the shader is translated as before and the
 * result is stored, so the second launch of a title pays neither.

 * Returns an empty reference on failure, with `err` set.
 */
WMT::Reference<WMT::Library> CompileShaderCached(
    MTLD3D12Device *device, sm50_shader_t shader, SM50_SHADER_COMPILATION_ARGUMENT_DATA *args, const char *entry,
    ShaderCacheKey &key, WMT::Reference<WMT::Error> &err
);

typedef int (*SM50ShaderPairCompileFn)(
    sm50_shader_t, sm50_shader_t, SM50_SHADER_COMPILATION_ARGUMENT_DATA *, const char *, sm50_bitcode_t *, sm50_error_t *
);

/// Same, for the entry points that translate two shaders into one program
/// (geometry, hull/vertex, domain/hull).
WMT::Reference<WMT::Library> CompileShaderPairCached(
    MTLD3D12Device *device, sm50_shader_t first, sm50_shader_t second, SM50_SHADER_COMPILATION_ARGUMENT_DATA *args,
    const char *entry, SM50ShaderPairCompileFn compile, ShaderCacheKey &key, WMT::Reference<WMT::Error> &err
);

/**
 * Driver blob handed to the application through `ID3D12PipelineState::GetCachedBlob`.

 * D3D12 lets a driver return an opaque blob that the application stores next to
 * its own pipeline cache and passes back in `CachedPSO` later. dxmt has nothing
 * serializable per pipeline state — the compiled artifact is shared between
 * states through `ShaderCache` and `MTLBinaryArchive` — so the blob carries the
 * cache key instead. A caller that stores and replays it gets the same shader
 * cache hits it would get anyway, instead of an `E_FAIL` that makes titles
 * disable their pipeline cache.
 */
constexpr uint32_t kCachedPipelineBlobMagic = 0x4F53504D; // 'MPSO'
constexpr uint32_t kCachedPipelineBlobVersion = 1;

struct CachedPipelineBlobHeader {
  uint32_t magic;
  uint32_t version;
  uint32_t key_length;
  uint32_t reserved;
};

/// True when the blob carries this backend's header.
bool
IsOwnCachedPipelineBlob(const void *blob, size_t size);

} // namespace dxmt
