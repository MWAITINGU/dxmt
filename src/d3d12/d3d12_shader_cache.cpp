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

#include "d3d12_shader_cache.hpp"
#include "d3d12_profile.hpp"

#include "config/config.hpp"
#include "d3d12_device.hpp"

#include <cstring>
#include <mutex>

namespace dxmt {

/**
 * Bump when anything that shapes the produced metallib changes on our side:
 * airconv's instruction lowering, the metallib writer, the argument-chain
 * interpretation below. Entries written by an older build then simply miss
 * instead of being replayed into a Metal compiler that no longer agrees with
 * them.
 */
static constexpr uint32_t kShaderCacheFormat = 1;

static constexpr uint32_t kShaderCacheMagic = 0x534D5844; // 'DXMS'
static constexpr uint32_t kShaderCacheVersion = 1;
static constexpr uint64_t kShaderCacheMaxEntry = 64ull * 1024 * 1024;

struct ShaderCacheFileHeader {
  uint32_t magic;
  uint32_t version;
  uint32_t crc;
  uint32_t reserved;
  uint64_t size;
};

static uint32_t
Crc32(const void *data, size_t size) {
  auto bytes = static_cast<const uint8_t *>(data);
  uint32_t crc = 0xFFFFFFFFu;
  for (size_t i = 0; i < size; i++) {
    crc ^= bytes[i];
    for (unsigned bit = 0; bit < 8; bit++)
      crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1u)));
  }
  return ~crc;
}

static std::string
EnvironmentValue(const char *name) {
  char buffer[MAX_PATH] = {};
  DWORD length = GetEnvironmentVariableA(name, buffer, sizeof(buffer));
  if (!length || length >= sizeof(buffer))
    return {};
  return std::string(buffer, length);
}

static void
CreateDirectoryTree(const std::string &path) {
  std::string current;
  for (size_t i = 0; i <= path.size(); i++) {
    if (i == path.size() || path[i] == '\\' || path[i] == '/') {
      if (!current.empty() && current.back() != ':') {
        if (!CreateDirectoryA(current.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS)
          return;
      }
      if (i < path.size())
        current.push_back(path[i]);
    } else {
      current.push_back(path[i]);
    }
  }
}

ShaderCacheKey::ShaderCacheKey(const char *stage) {
  // The stage tag is part of the key: the same bytecode compiled as a vertex
  // and as a pixel shader produces different programs.
  hash_.update(&kShaderCacheFormat, sizeof(kShaderCacheFormat));
  /* Note: there is no build tag to fold in here (the generated version header
     is only on the dxmt module's include path), so a change to airconv's output
     must bump `kShaderCacheFormat` above. Entries that a Metal toolchain update
     makes unloadable are caught at load time and recompiled. */
  hash_.update(stage, std::strlen(stage) + 1);
}

ShaderCacheKey &
ShaderCacheKey::bytes(const void *data, size_t size) {
  hash_.update(&size, sizeof(size));
  if (data && size)
    hash_.update(data, size);
  return *this;
}

ShaderCacheKey &
ShaderCacheKey::u32(uint32_t value) {
  hash_.update(value);
  return *this;
}

ShaderCacheKey &
ShaderCacheKey::text(const char *text) {
  return bytes(text, std::strlen(text));
}

/**
 * Walks the argument chain and folds in the fields that reach the converter.
 * Padding and the `next` pointers themselves are left out, so the key depends on
 * meaning rather than on stack layout.
 */
ShaderCacheKey &
ShaderCacheKey::chain(const SM50_SHADER_COMPILATION_ARGUMENT_DATA *args) {
  for (auto argument = args; argument; argument = static_cast<decltype(argument)>(argument->next)) {
    u32(argument->type);
    switch (argument->type) {
    case SM50_SHADER_COMMON: {
      auto data = reinterpret_cast<const SM50_SHADER_COMMON_DATA *>(argument);
      u32((uint32_t)data->metal_version);
      u32((uint32_t)data->flags);
      break;
    }
    case SM50_SHADER_PSO_PIXEL_SHADER: {
      auto data = reinterpret_cast<const SM50_SHADER_PSO_PIXEL_SHADER_DATA *>(argument);
      u32(data->sample_mask);
      u32(data->dual_source_blending ? 1u : 0u);
      u32(data->disable_depth_output ? 1u : 0u);
      u32(data->unorm_output_reg_mask);
      bytes(data->pixel_formats, sizeof(data->pixel_formats));
      break;
    }
    case SM50_SHADER_IA_INPUT_LAYOUT: {
      auto data = reinterpret_cast<const SM50_SHADER_IA_INPUT_LAYOUT_DATA *>(argument);
      u32((uint32_t)data->index_buffer_format);
      u32(data->slot_mask);
      u32(data->num_elements);
      for (uint32_t i = 0; i < data->num_elements; i++) {
        auto &element = data->elements[i];
        u32(element.reg);
        u32(element.slot);
        u32(element.aligned_byte_offset);
        u32(element.format);
        u32(element.step_function);
        u32(element.step_rate);
      }
      break;
    }
    case SM50_SHADER_ROOT_SIGNATURE:
    case SM50_SHADER_ROOT_SIGNATURE2: {
      auto data = reinterpret_cast<const SM50_SHADER_ROOT_SIGNATURE_DATA *>(argument);
      bytes(data->bytecode, data->bytecode_length);
      break;
    }
    case SM50_SHADER_EMULATE_VERTEX_STREAM_OUTPUT: {
      auto data = reinterpret_cast<const SM50_SHADER_EMULATE_VERTEX_STREAM_OUTPUT_DATA *>(argument);
      u32(data->num_output_slots);
      u32(data->num_elements);
      bytes(data->strides, sizeof(data->strides));
      for (uint32_t i = 0; i < data->num_elements; i++) {
        auto &element = data->elements[i];
        u32(element.reg_id);
        u32(element.component);
        u32(element.output_slot);
        u32(element.offset);
      }
      break;
    }
    case SM50_SHADER_GS_PASS_THROUGH: {
      auto data = reinterpret_cast<const SM50_SHADER_GS_PASS_THROUGH_DATA *>(argument);
      u32(data->DataEncoded);
      u32(data->RasterizationDisabled ? 1u : 0u);
      break;
    }
    case SM50_SHADER_PSO_GEOMETRY_SHADER: {
      auto data = reinterpret_cast<const SM50_SHADER_PSO_GEOMETRY_SHADER_DATA *>(argument);
      u32(data->strip_topology ? 1u : 0u);
      break;
    }
    case SM50_SHADER_PSO_TESSELLATOR: {
      auto data = reinterpret_cast<const SM50_SHADER_PSO_TESSELLATOR_DATA *>(argument);
      u32(data->max_potential_tess_factor);
      break;
    }
    default:
      // An argument type this build does not know: the key can no longer be
      // trusted to identify the output, so fold in the pointer-free prefix only.
      break;
    }
  }
  return *this;
}

std::string
ShaderCacheKey::hex() {
  // `final()` consumes the state, so a second call would hash nothing.
  finished_ = true;
  return hash_.final().string();
}

std::string
ShaderCache::DefaultDirectory() {
  auto configured = EnvironmentValue("DXMT_D3D12_SHADER_CACHE");
  if (configured == "0")
    return {};
  if (!configured.empty())
    return configured;

  /* Wine maps %LOCALAPPDATA% onto the prefix's drive_c; falling back to nothing
     rather than to the current directory keeps a missing environment variable
     from scattering cache files wherever the title happens to start. */
  auto local = EnvironmentValue("LOCALAPPDATA");
  if (local.empty())
    return {};
  return local + "\\dxmt\\shader-cache";
}

ShaderCache::ShaderCache() : directory_(DefaultDirectory()) {
  if (directory_.empty()) {
    DEBUG("D3D12 shader cache: disabled (set DXMT_D3D12_SHADER_CACHE to a directory to enable)");
    return;
  }
  CreateDirectoryTree(directory_);
  DEBUG("D3D12 shader cache: ", directory_);
}

ShaderCache &
ShaderCache::Get() {
  static ShaderCache instance;
  return instance;
}

bool
ShaderCache::load(const std::string &key, std::vector<uint8_t> &out) {
  if (!enabled()) {
    misses_++;
    return false;
  }
  static std::mutex mutex;
  std::lock_guard<std::mutex> lock(mutex);

  auto path = directory_ + "\\" + key + ".metallib";
  HANDLE file =
      CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    misses_++;
    return false;
  }

  ShaderCacheFileHeader header = {};
  DWORD read = 0;
  bool ok = ReadFile(file, &header, sizeof(header), &read, nullptr) && read == sizeof(header) &&
            header.magic == kShaderCacheMagic && header.version == kShaderCacheVersion &&
            header.size <= kShaderCacheMaxEntry && header.size >= 16;

  if (ok) {
    out.resize((size_t)header.size);
    ok = ReadFile(file, out.data(), (DWORD)header.size, &read, nullptr) && read == header.size &&
         Crc32(out.data(), out.size()) == header.crc;
  }
  CloseHandle(file);

  if (!ok) {
    /* A truncated or foreign entry: drop it and let the caller recompile, which
       also repairs the file in place. */
    failures_++;
    erase(key);
    misses_++;
    return false;
  }

  hits_++;
  if (!reported_once_) {
    reported_once_ = true;
    DEBUG("D3D12 shader cache: first hit (", key.substr(0, 12), "), translation skipped");
  }
  return true;
}

void
ShaderCache::store(const std::string &key, const void *data, size_t size) {
  if (!enabled() || !data || size < 16 || size > kShaderCacheMaxEntry)
    return;
  static std::mutex mutex;
  std::lock_guard<std::mutex> lock(mutex);

  ShaderCacheFileHeader header = {};
  header.magic = kShaderCacheMagic;
  header.version = kShaderCacheVersion;
  header.crc = Crc32(data, size);
  header.size = size;

  auto path = directory_ + "\\" + key + ".metallib";
  auto temp = path + ".tmp";

  HANDLE file = CreateFileA(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    failures_++;
    return;
  }
  DWORD written = 0;
  bool ok = WriteFile(file, &header, sizeof(header), &written, nullptr) && written == sizeof(header);
  if (ok) {
    ok = WriteFile(file, data, (DWORD)size, &written, nullptr) && written == size;
  }
  CloseHandle(file);

  if (!ok) {
    DeleteFileA(temp.c_str());
    failures_++;
    return;
  }
  if (!MoveFileExA(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
    DeleteFileA(temp.c_str());
    failures_++;
    return;
  }
  writes_++;
}

void
ShaderCache::erase(const std::string &key) {
  if (!enabled())
    return;
  auto path = directory_ + "\\" + key + ".metallib";
  DeleteFileA(path.c_str());
}

static WMT::Reference<WMT::Library>
LibraryFromMetallib(MTLD3D12Device *device, const void *data, size_t size, WMT::Reference<WMT::Error> &err) {
  auto dispatch = WMT::MakeDispatchData(const_cast<void *>(data), size);
  return device->GetMTLDevice().newLibrary(dispatch, err);
}

WMT::Reference<WMT::Library>
CompileShaderCached(
    MTLD3D12Device *device, sm50_shader_t shader, SM50_SHADER_COMPILATION_ARGUMENT_DATA *args, const char *entry,
    ShaderCacheKey &key, WMT::Reference<WMT::Error> &err
) {
  key.text(entry);
  const std::string cache_key = key.hex();

  std::vector<uint8_t> cached;
  auto &cache = ShaderCache::Get();
  if (cache.load(cache_key, cached) && !cached.empty()) {
    auto library = LibraryFromMetallib(device, cached.data(), cached.size(), err);
    if (library)
      return library;
    /* Cached bytes that no longer load mean the entry outlived the Metal
       toolchain that produced it; recompile and overwrite it. */
    WARN("D3D12 shader cache: ", cache_key.substr(0, 12), " no longer loads (", err.description().getUTF8String(),
         "), recompiling");
    cache.erase(cache_key);
    err = {};
  }

  profile::bump(profile::counters().shader_compiles);
  profile::ScopedTime profile_compile(profile::counters().compile_ns);

  SM50ShaderBitcode bitcode;
  SM50Error compile_error;
  if (SM50Compile(shader, args, entry, &bitcode, &compile_error)) {
    ERR("Failed to compile shader ", entry, ": ", SM50GetErrorMessageString(compile_error));
    return {};
  }

  SM50_COMPILED_BITCODE compiled;
  SM50GetCompiledBitcode(bitcode, &compiled);
  cache.store(cache_key, compiled.Data, compiled.Size);
  return LibraryFromMetallib(device, compiled.Data, compiled.Size, err);
}

WMT::Reference<WMT::Library>
CompileShaderPairCached(
    MTLD3D12Device *device, sm50_shader_t first, sm50_shader_t second, SM50_SHADER_COMPILATION_ARGUMENT_DATA *args,
    const char *entry, SM50ShaderPairCompileFn compile, ShaderCacheKey &key, WMT::Reference<WMT::Error> &err
) {
  key.text(entry);
  const std::string cache_key = key.hex();

  std::vector<uint8_t> cached;
  auto &cache = ShaderCache::Get();
  if (cache.load(cache_key, cached) && !cached.empty()) {
    auto library = LibraryFromMetallib(device, cached.data(), cached.size(), err);
    if (library)
      return library;
    WARN("D3D12 shader cache: ", cache_key.substr(0, 12), " no longer loads (", err.description().getUTF8String(),
         "), recompiling");
    cache.erase(cache_key);
    err = {};
  }

  SM50ShaderBitcode bitcode;
  SM50Error compile_error;
  if (compile(first, second, args, entry, &bitcode, &compile_error)) {
    ERR("Failed to compile shader ", entry, ": ", SM50GetErrorMessageString(compile_error));
    return {};
  }

  SM50_COMPILED_BITCODE compiled;
  SM50GetCompiledBitcode(bitcode, &compiled);
  cache.store(cache_key, compiled.Data, compiled.Size);
  return LibraryFromMetallib(device, compiled.Data, compiled.Size, err);
}

bool
IsOwnCachedPipelineBlob(const void *blob, size_t size) {
  if (!blob || size < sizeof(CachedPipelineBlobHeader))
    return false;
  auto header = static_cast<const CachedPipelineBlobHeader *>(blob);
  return header->magic == kCachedPipelineBlobMagic && header->version == kCachedPipelineBlobVersion;
}

} // namespace dxmt
