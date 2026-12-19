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
 * \brief PSO cache behind `ID3D12Device::CreatePipelineLibrary`.
 *
 * Two layers, in the same order vkd3d-proton uses:
 *
 *  1. In-process: `StorePipeline` keeps a live pipeline object, and
 *     `LoadGraphicsPipeline` with the same name returns that very object. No
 *     compilation of any kind happens.
 *  2. On disk: the library blob embeds the device-wide `MTLBinaryArchive`
 *     (see `DXMT_D3D12_PSO_CACHE`), so a later process can restore the archive
 *     and let Metal skip pipeline compilation. Restoring a blob written on a
 *     different GPU or OS build returns the D3D12-mandated error code instead of
 *     silently producing a useless cache.
 *
 * A blob is self-contained: header, name table (the names this library stored)
 * and the archive bytes. Metal can only serialize an archive to a file, so the
 * blob is produced by writing a temporary file and reading it back; that path is
 * a plain `/tmp` path, which wine maps through `Z:`.
 */

#include "com/com_pointer.hpp"
#include "d3d12_pageable.hpp"
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

/**
 * The two cache error codes live in newer Windows SDK headers than the mingw one
 * used to build this project. The values are the ones documented for
 * `D3D12CreateDevice` ... `cached_pso` validation.
 */
#ifndef D3D12_ERROR_ADAPTER_NOT_FOUND
#define D3D12_ERROR_ADAPTER_NOT_FOUND _HRESULT_TYPEDEF_(0x887A0007L)
#endif
#ifndef D3D12_ERROR_DRIVER_VERSION_MISMATCH
#define D3D12_ERROR_DRIVER_VERSION_MISMATCH _HRESULT_TYPEDEF_(0x887A0022L)
#endif

namespace dxmt {

namespace {

const GUID kPipelineLibraryMagic = {0x6d786474, 0x5053, 0x4f4f, {0x9a, 0x1f, 0x2c, 0x37, 0x51, 0x8d, 0x0e, 0x11}};
constexpr uint32_t kPipelineLibraryVersion = 2;

struct PipelineLibraryBlobHeader {
  GUID magic;
  uint32_t version;
  uint32_t header_size;
  uint32_t environment_hash;
  uint32_t name_table_size;
  uint64_t archive_size;
  uint32_t archive_hash;
  uint32_t reserved;
};
static_assert(sizeof(PipelineLibraryBlobHeader) == 48, "blob header layout");

struct NameEntryHeader {
  uint32_t byte_length;
  uint32_t char_count;
};

uint32_t
Fnv1a32(const void *data, size_t size, uint32_t seed = 2166136261u) {
  auto bytes = static_cast<const uint8_t *>(data);
  uint32_t hash = seed;
  for (size_t i = 0; i < size; i++) {
    hash ^= bytes[i];
    hash *= 16777619u;
  }
  return hash;
}

/**
 * A cheap stand-in for the archive's own environment check: the GPU name plus the
 * OS version triple. `MTLBinaryArchive` refuses entries from another GPU or OS
 * build anyway; this hash just lets us fail early with the right D3D12 error code
 * instead of restoring an archive that will not hit.
 */
uint32_t
EnvironmentHash(MTLD3D12Device *device) {
  auto metal = device->GetMTLDevice();
  auto name = metal.name().getUTF8String();
  uint32_t hash = Fnv1a32(name.c_str(), name.size());
  uint64_t major = 0, minor = 0, patch = 0;
  WMTGetOSVersion(&major, &minor, &patch);
  uint64_t version[3] = {major, minor, patch};
  return Fnv1a32(version, sizeof(version), hash);
}

bool
ReadWholeFile(const char *path, std::vector<uint8_t> &out) {
  HANDLE file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE)
    return false;
  LARGE_INTEGER size = {};
  if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0 || size.QuadPart > (16 << 20)) {
    CloseHandle(file);
    return false;
  }
  out.resize(static_cast<size_t>(size.QuadPart));
  DWORD read = 0;
  BOOL ok = ReadFile(file, out.data(), static_cast<DWORD>(out.size()), &read, nullptr);
  CloseHandle(file);
  return ok && read == out.size();
}

bool
WriteWholeFile(const char *path, const void *data, size_t size) {
  HANDLE file = CreateFileA(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE)
    return false;
  DWORD written = 0;
  BOOL ok = WriteFile(file, data, static_cast<DWORD>(size), &written, nullptr);
  CloseHandle(file);
  return ok && written == size;
}

} // namespace

class MTLD3D12PipelineLibraryImpl : public MTLD3D12DeviceChild<ID3D12PipelineLibrary> {
public:
  MTLD3D12PipelineLibraryImpl(MTLD3D12Device *pDevice) : MTLD3D12DeviceChild<ID3D12PipelineLibrary>(pDevice) {}

  /// Record a pipeline name that a restored blob listed, without a live PSO.
  void
  RestoreName(std::wstring name) {
    names_.insert(std::move(name));
    serialized_dirty_ = true;
  }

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
    names_.insert(name);
    serialized_dirty_ = true;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE
  LoadGraphicsPipeline(const WCHAR *name, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc, REFIID riid, void **state)
      override {
    if (!name || !state)
      return E_INVALIDARG;
    if (auto it = pipelines_.find(name); it != pipelines_.end())
      return it->second->QueryInterface(riid, state);
    if (!names_.count(name) || !desc)
      return E_INVALIDARG;

    /* Miss: rebuild from the description. The archive lookups are attached by
     * the device, so this path still skips the Metal pipeline compilation. */
    ID3D12PipelineState *raw = nullptr;
    HRESULT hr = device_->CreateGraphicsPipelineState(desc, __uuidof(ID3D12PipelineState), reinterpret_cast<void **>(&raw));
    if (FAILED(hr))
      return hr;
    auto com = Com<ID3D12PipelineState>(raw);
    raw->Release();
    hr = com->QueryInterface(riid, state);
    if (SUCCEEDED(hr)) {
      pipelines_[name] = std::move(com);
      serialized_dirty_ = true;
    }
    return hr;
  }

  HRESULT STDMETHODCALLTYPE
  LoadComputePipeline(const WCHAR *name, const D3D12_COMPUTE_PIPELINE_STATE_DESC *desc, REFIID riid, void **state)
      override {
    if (!name || !state)
      return E_INVALIDARG;
    if (auto it = pipelines_.find(name); it != pipelines_.end())
      return it->second->QueryInterface(riid, state);
    if (!names_.count(name) || !desc)
      return E_INVALIDARG;

    ID3D12PipelineState *raw = nullptr;
    HRESULT hr = device_->CreateComputePipelineState(desc, __uuidof(ID3D12PipelineState), reinterpret_cast<void **>(&raw));
    if (FAILED(hr))
      return hr;
    auto com = Com<ID3D12PipelineState>(raw);
    raw->Release();
    hr = com->QueryInterface(riid, state);
    if (SUCCEEDED(hr)) {
      pipelines_[name] = std::move(com);
      serialized_dirty_ = true;
    }
    return hr;
  }

  SIZE_T STDMETHODCALLTYPE
  GetSerializedSize() override {
    EnsureSerialized();
    return serialized_.size();
  }

  HRESULT STDMETHODCALLTYPE
  Serialize(void *data, SIZE_T size) override {
    if (!data)
      return E_INVALIDARG;
    EnsureSerialized();
    if (size < serialized_.size())
      return E_INVALIDARG;
    memcpy(data, serialized_.data(), serialized_.size());
    return S_OK;
  }

private:
  void
  EnsureSerialized() {
    if (!serialized_dirty_ && !serialized_.empty())
      return;

    std::vector<uint8_t> name_table;
    for (const auto &name : names_) {
      if (name.size() > 0xffff)
        continue;
      NameEntryHeader entry = {};
      entry.byte_length = static_cast<uint32_t>(name.size() * sizeof(WCHAR));
      entry.char_count = static_cast<uint32_t>(name.size());
      const auto offset = name_table.size();
      name_table.resize(offset + sizeof(entry) + entry.byte_length);
      memcpy(name_table.data() + offset, &entry, sizeof(entry));
      memcpy(name_table.data() + offset + sizeof(entry), name.data(), entry.byte_length);
    }

    /* The archive is only reachable through a file, so round-trip it. */
    std::vector<uint8_t> archive_bytes;
    if (auto archive = device_->GetPipelineArchive()) {
      char path[96];
      snprintf(path, sizeof(path), "/tmp/dxmt-d3d12-lib-%u-%u.bin", (unsigned)GetCurrentProcessId(),
               (unsigned)temp_file_counter_++);
      WMT::Reference<WMT::Error> err;
      archive.serialize(path, err);
      if (!err)
        ReadWholeFile(path, archive_bytes);
      else
        WARN("D3D12PipelineLibrary: archive serialization failed: ", err.description().getUTF8String());
      DeleteFileA(path);
      device_->FlushPipelineArchive();
    }

    PipelineLibraryBlobHeader header = {};
    header.magic = kPipelineLibraryMagic;
    header.version = kPipelineLibraryVersion;
    header.header_size = sizeof(header);
    header.environment_hash = EnvironmentHash(device_);
    header.name_table_size = static_cast<uint32_t>(name_table.size());
    header.archive_size = archive_bytes.size();
    header.archive_hash = archive_bytes.empty() ? 0 : Fnv1a32(archive_bytes.data(), archive_bytes.size());

    const size_t total = sizeof(header) + name_table.size() + archive_bytes.size();
    serialized_.resize(total);
    auto base = serialized_.data();
    memcpy(base, &header, sizeof(header));
    if (!name_table.empty())
      memcpy(base + sizeof(header), name_table.data(), name_table.size());
    if (!archive_bytes.empty())
      memcpy(base + sizeof(header) + name_table.size(), archive_bytes.data(), archive_bytes.size());
    serialized_dirty_ = false;
    DEBUG("D3D12PipelineLibrary: serialized ", names_.size(), " names and ", archive_bytes.size(),
          " archive bytes");
  }

  std::map<std::wstring, Com<ID3D12PipelineState>> pipelines_;
  std::set<std::wstring> names_;
  std::vector<uint8_t> serialized_;
  bool serialized_dirty_ = true;
  uint32_t temp_file_counter_ = 0;
};

HRESULT
CreatePipelineLibrary(
    MTLD3D12Device *pDevice, const void *pBlob, SIZE_T blob_size, REFIID riid, void **ppPipelineLibrary
) {
  if (!ppPipelineLibrary)
    return E_POINTER;

  *ppPipelineLibrary = nullptr;

  auto library_impl = new MTLD3D12PipelineLibraryImpl(pDevice);
  auto library = Com<MTLD3D12PipelineLibraryImpl>(library_impl);

  if (pBlob && blob_size) {
    if (blob_size < sizeof(PipelineLibraryBlobHeader))
      return E_INVALIDARG;
    auto header = static_cast<const PipelineLibraryBlobHeader *>(pBlob);
    if (memcmp(&header->magic, &kPipelineLibraryMagic, sizeof(GUID)) || header->version != kPipelineLibraryVersion ||
        header->header_size != sizeof(*header)) {
      WARN("CreatePipelineLibrary: unrecognized cache blob, rejecting");
      return E_INVALIDARG;
    }
    if (header->environment_hash != EnvironmentHash(pDevice)) {
      /* Written on another GPU or another OS build: D3D12 has a code for each,
       * and the caller is expected to treat both as "cache miss". */
      WARN("CreatePipelineLibrary: blob was written for a different GPU or OS build");
      return D3D12_ERROR_DRIVER_VERSION_MISMATCH;
    }
    const uint64_t expected = uint64_t(header->header_size) + header->name_table_size + header->archive_size;
    if (expected > blob_size) {
      WARN("CreatePipelineLibrary: blob is truncated");
      return E_INVALIDARG;
    }

    const auto *base = static_cast<const uint8_t *>(pBlob);

    /* Names first: they decide which Load* calls may rebuild a pipeline. */
    const auto *names_base = base + header->header_size;
    uint32_t offset = 0;
    while (offset + sizeof(NameEntryHeader) <= header->name_table_size) {
      NameEntryHeader entry = {};
      memcpy(&entry, names_base + offset, sizeof(entry));
      if (offset + sizeof(entry) + entry.byte_length > header->name_table_size)
        break;
      auto chars = reinterpret_cast<const wchar_t *>(names_base + offset + sizeof(entry));
      library_impl->RestoreName(std::wstring(chars, chars + entry.char_count));
      offset += sizeof(entry) + entry.byte_length;
    }

    const auto *archive_bytes = base + header->header_size + header->name_table_size;
    if (header->archive_size) {
      if (Fnv1a32(archive_bytes, static_cast<size_t>(header->archive_size)) != header->archive_hash) {
        WARN("CreatePipelineLibrary: archive checksum mismatch, ignoring the blob content");
        return E_INVALIDARG;
      }
      char path[96];
      snprintf(path, sizeof(path), "/tmp/dxmt-d3d12-open-%u.bin", (unsigned)GetCurrentProcessId());
      if (WriteWholeFile(path, archive_bytes, static_cast<size_t>(header->archive_size))) {
        WMT::Reference<WMT::Error> err;
        auto archive = pDevice->GetMTLDevice().newBinaryArchive(path, err);
        if (archive) {
          pDevice->AddPipelineArchiveLookup(std::move(archive));
          DEBUG("CreatePipelineLibrary: restored ", header->archive_size, " bytes of pipeline archive");
        } else {
          DEBUG("CreatePipelineLibrary: Metal rejected the restored archive (",
               err ? err.description().getUTF8String() : "", "), treating the blob as empty");
        }
      }
      DeleteFileA(path);
    }
  }

  return library->QueryInterface(riid, ppPipelineLibrary);
}

} // namespace dxmt
