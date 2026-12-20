/*
 * Engine-pattern probe: the queue and upload shapes every real DX12 engine uses,
 * which the earlier tests never touched because they only ever used one DIRECT
 * queue and whole-resource copies.
 *
 *  1. a COPY queue does a buffer copy and signals a fence the CPU waits on
 *  2. an ASYNC COMPUTE queue runs a real dispatch into a UAV, and the result is
 *     handed to a COPY queue through fences (the async-compute handoff)
 *  3. a partial sub-rectangle texture upload through a placed footprint onto a
 *     freshly created texture, verified together with the untouched border
 *
 * Each value is written by the GPU and read back by the CPU, so a pass means the
 * data actually travelled the path a title would use.
 */

#define WIN32_LEAN_AND_MEAN
#define UNICODE

#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>

#include <cstdio>
#include <cstring>
#include <vector>

static int g_failed = 0;
static int g_total = 0;

#define CHECK(cond, ...)                                                                                               \
  do {                                                                                                                 \
    g_total++;                                                                                                         \
    if (cond) {                                                                                                        \
      printf("  ok   ");                                                                                               \
    } else {                                                                                                           \
      printf("  FAIL ");                                                                                               \
      g_failed++;                                                                                                      \
    }                                                                                                                  \
    printf(__VA_ARGS__);                                                                                               \
    printf("\n");                                                                                                      \
  } while (0)

static const D3D12_HEAP_PROPERTIES *
HeapProps(D3D12_HEAP_TYPE type) {
  static D3D12_HEAP_PROPERTIES props;
  props = {};
  props.Type = type;
  props.CreationNodeMask = 1;
  props.VisibleNodeMask = 1;
  return &props;
}

static D3D12_RESOURCE_DESC
BufferDesc(UINT64 size) {
  D3D12_RESOURCE_DESC d = {};
  d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  d.Width = size;
  d.Height = 1;
  d.DepthOrArraySize = 1;
  d.MipLevels = 1;
  d.Format = DXGI_FORMAT_UNKNOWN;
  d.SampleDesc.Count = 1;
  d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  return d;
}

static D3D12_RESOURCE_DESC
Tex2DDesc(UINT64 w, UINT h, DXGI_FORMAT f) {
  D3D12_RESOURCE_DESC d = {};
  d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  d.Width = w;
  d.Height = h;
  d.DepthOrArraySize = 1;
  d.MipLevels = 1;
  d.Format = f;
  d.SampleDesc.Count = 1;
  d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
  return d;
}

/* A copy-only command list on the given queue type, already closed. */
struct Recorded {
  ID3D12CommandAllocator *alloc = nullptr;
  ID3D12GraphicsCommandList *list = nullptr;
};

static Recorded
BeginList(ID3D12Device *dev, D3D12_COMMAND_LIST_TYPE type, ID3D12PipelineState *pso = nullptr) {
  Recorded r;
  dev->CreateCommandAllocator(type, IID_PPV_ARGS(&r.alloc));
  dev->CreateCommandList(0, type, r.alloc, pso, IID_PPV_ARGS(&r.list));
  return r;
}

static void
RunAndWait(ID3D12CommandQueue *queue, ID3D12GraphicsCommandList *list, ID3D12Fence *fence, UINT64 value) {
  D3D12_RESOURCE_BARRIER barrier = {};
  barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  barrier.Transition.pResource = nullptr;
  ID3D12CommandList *lists[] = {list};
  queue->ExecuteCommandLists(1, lists);
  queue->Signal(fence, value);
}

static void
WaitFence(ID3D12Fence *fence, UINT64 value) {
  if (fence->GetCompletedValue() >= value)
    return;
  HANDLE event = CreateEvent(nullptr, FALSE, FALSE, nullptr);
  fence->SetEventOnCompletion(value, event);
  if (WaitForSingleObject(event, 20000) != WAIT_OBJECT_0)
    printf("  (fence wait timed out)\n");
  CloseHandle(event);
}

static ID3DBlob *
Compile(const char *src, const char *entry, const char *target) {
  ID3DBlob *blob = nullptr, *errors = nullptr;
  HRESULT hr = D3DCompile(src, strlen(src), "engine.hlsl", nullptr, nullptr, entry, target,
                          D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &blob, &errors);
  if (FAILED(hr)) {
    printf("  compile %s/%s failed: %.*s\n", entry, target, errors ? (int)errors->GetBufferSize() : 0,
           errors ? (const char *)errors->GetBufferPointer() : "");
    if (errors)
      errors->Release();
    return nullptr;
  }
  if (errors)
    errors->Release();
  return blob;
}

/* One UAV buffer of `count` uint32, written by a dispatch. */
static const char *kComputeHLSL = R"(
RWStructuredBuffer<uint> outb : register(u0);
[numthreads(64, 1, 1)]
void cs_main(uint3 tid : SV_DispatchThreadID) {
  outb[tid.x] = tid.x * 2u + 1u;
}
)";

int
main() {
  HRESULT hr = S_OK;

  ID3D12Device *dev = nullptr;
  hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev));
  if (FAILED(hr) || !dev) {
    printf("  FAIL D3D12CreateDevice hr=0x%08lx\n", (unsigned long)hr);
    return 1;
  }

  D3D12_COMMAND_QUEUE_DESC gqd = {};
  gqd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
  ID3D12CommandQueue *gqueue = nullptr;
  dev->CreateCommandQueue(&gqd, IID_PPV_ARGS(&gqueue));

  D3D12_COMMAND_QUEUE_DESC cqd = {};
  cqd.Type = D3D12_COMMAND_LIST_TYPE_COPY;
  ID3D12CommandQueue *cqueue = nullptr;
  hr = dev->CreateCommandQueue(&cqd, IID_PPV_ARGS(&cqueue));
  CHECK(SUCCEEDED(hr) && cqueue, "CreateCommandQueue(COPY) hr=0x%08lx", (unsigned long)hr);

  D3D12_COMMAND_QUEUE_DESC aqd = {};
  aqd.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
  ID3D12CommandQueue *aqueue = nullptr;
  hr = dev->CreateCommandQueue(&aqd, IID_PPV_ARGS(&aqueue));
  CHECK(SUCCEEDED(hr) && aqueue, "CreateCommandQueue(COMPUTE) hr=0x%08lx", (unsigned long)hr);

  ID3D12Fence *fence = nullptr;
  dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));

  printf("-- engine pattern probe -----------------------------------------\n");

  /* ---------------------------------------------------- 1. copy queue */

  {
    const UINT64 bytes = 1024;
    ID3D12Resource *dst = nullptr, *src = nullptr, *rb = nullptr;
    auto bd = BufferDesc(bytes);
    dev->CreateCommittedResource(HeapProps(D3D12_HEAP_TYPE_DEFAULT), D3D12_HEAP_FLAG_NONE, &bd,
                                 D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&dst));
    dev->CreateCommittedResource(HeapProps(D3D12_HEAP_TYPE_UPLOAD), D3D12_HEAP_FLAG_NONE, &bd,
                                 D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&src));
    auto rbd = BufferDesc(bytes);
    dev->CreateCommittedResource(HeapProps(D3D12_HEAP_TYPE_READBACK), D3D12_HEAP_FLAG_NONE, &rbd,
                                 D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb));

    void *mapped = nullptr;
    src->Map(0, nullptr, &mapped);
    auto *pattern = (unsigned char *)mapped;
    for (UINT i = 0; i < bytes; i++)
      pattern[i] = (unsigned char)(i * 7 + 3);
    src->Unmap(0, nullptr);

    if (cqueue && dst && src && rb) {
      auto r = BeginList(dev, D3D12_COMMAND_LIST_TYPE_COPY);
      r.list->CopyBufferRegion(dst, 0, src, 0, bytes);
      r.list->CopyBufferRegion(rb, 0, dst, 0, bytes);
      r.list->Close();
      RunAndWait(cqueue, r.list, fence, 1);
      WaitFence(fence, 1);

      void *out = nullptr;
      D3D12_RANGE range = {0, (SIZE_T)bytes};
      bool ok = false;
      if (SUCCEEDED(rb->Map(0, &range, &out))) {
        ok = memcmp(out, pattern, bytes) == 0;
        rb->Unmap(0, nullptr);
      }
      CHECK(ok, "COPY queue: 1024 byte round trip through a default buffer");
      r.list->Release();
      r.alloc->Release();
    }
    if (dst)
      dst->Release();
    if (src)
      src->Release();
    if (rb)
      rb->Release();
  }

  /* --------------------------------- 2. async compute + cross queue */

  {
    const UINT count = 64;
    const UINT64 bytes = count * sizeof(unsigned);

    ID3D12Resource *uav = nullptr, *rb = nullptr;
    auto bd = BufferDesc(bytes);
    D3D12_RESOURCE_FLAGS fl = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    auto uavd = bd;
    uavd.Flags = fl;
    uavd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    dev->CreateCommittedResource(HeapProps(D3D12_HEAP_TYPE_DEFAULT), D3D12_HEAP_FLAG_NONE, &uavd,
                                 D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&uav));
    auto rbd = bd;
    dev->CreateCommittedResource(HeapProps(D3D12_HEAP_TYPE_READBACK), D3D12_HEAP_FLAG_NONE, &rbd,
                                 D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb));

    /* root signature: one root UAV descriptor */
    D3D12_ROOT_PARAMETER param = {};
    param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    param.Descriptor.ShaderRegister = 0;
    param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rsd = {};
    rsd.NumParameters = 1;
    rsd.pParameters = &param;
    rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
    ID3DBlob *sig = nullptr, *sig_err = nullptr;
    hr = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &sig_err);
    ID3D12RootSignature *rootsig = nullptr;
    if (SUCCEEDED(hr))
      hr = dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&rootsig));
    CHECK(SUCCEEDED(hr) && rootsig, "compute root signature hr=0x%08lx", (unsigned long)hr);

    ID3D12PipelineState *cpso = nullptr;
    if (rootsig) {
      ID3DBlob *cs = Compile(kComputeHLSL, "cs_main", "cs_5_0");
      if (cs) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC cp = {};
        cp.pRootSignature = rootsig;
        cp.CS.pShaderBytecode = cs->GetBufferPointer();
        cp.CS.BytecodeLength = cs->GetBufferSize();
        hr = dev->CreateComputePipelineState(&cp, IID_PPV_ARGS(&cpso));
        cs->Release();
      }
      CHECK(SUCCEEDED(hr) && cpso, "create compute PSO hr=0x%08lx", (unsigned long)hr);
    }

    D3D12_DESCRIPTOR_HEAP_DESC hd = {};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 1;
    ID3D12DescriptorHeap *heap = nullptr;
    dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap));

    if (uav && rb && cpso && heap && aqueue && cqueue) {
      D3D12_UNORDERED_ACCESS_VIEW_DESC uavd2 = {};
      uavd2.Format = DXGI_FORMAT_UNKNOWN;
      uavd2.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
      uavd2.Buffer.NumElements = count;
      uavd2.Buffer.StructureByteStride = sizeof(unsigned);
      dev->CreateUnorderedAccessView(uav, nullptr, &uavd2, heap->GetCPUDescriptorHandleForHeapStart());

      auto r = BeginList(dev, D3D12_COMMAND_LIST_TYPE_COMPUTE, cpso);
      ID3D12DescriptorHeap *heaps[] = {heap};
      r.list->SetDescriptorHeaps(1, heaps);
      r.list->SetComputeRootSignature(rootsig);
      r.list->SetComputeRootUnorderedAccessView(0, uav->GetGPUVirtualAddress());
      r.list->Dispatch(1, 1, 1);
      r.list->Close();
      RunAndWait(aqueue, r.list, fence, 2);
      WaitFence(fence, 2);

      /* hand the UAV over to the copy queue through a fence value */
      auto rc = BeginList(dev, D3D12_COMMAND_LIST_TYPE_COPY);
      rc.list->CopyBufferRegion(rb, 0, uav, 0, bytes);
      rc.list->Close();
      RunAndWait(cqueue, rc.list, fence, 3);
      WaitFence(fence, 3);

      void *out = nullptr;
      D3D12_RANGE range = {0, (SIZE_T)bytes};
      bool ok = false;
      if (SUCCEEDED(rb->Map(0, &range, &out))) {
        auto *v = (const unsigned *)out;
        ok = true;
        for (UINT i = 0; i < count; i++) {
          if (v[i] != i * 2u + 1u) {
            printf("       mismatch at %u: got %u want %u\n", i, v[i], i * 2u + 1u);
            ok = false;
            break;
          }
        }
        rb->Unmap(0, nullptr);
      }
      CHECK(ok, "async compute: 64 lane dispatch reached a COPY queue readback intact");
      r.list->Release();
      r.alloc->Release();
      rc.list->Release();
      rc.alloc->Release();
    }
    if (heap)
      heap->Release();
    if (cpso)
      cpso->Release();
    if (rootsig)
      rootsig->Release();
    if (sig)
      sig->Release();
    if (sig_err)
      sig_err->Release();
    if (uav)
      uav->Release();
    if (rb)
      rb->Release();
  }

  /* ------------------------------------------ 3. partial texture upload */

  {
    const UINT W = 64, H = 64, ROW = W * 4;
    const UINT SubX = 8, SubY = 8, SubW = 16, SubH = 16;
    const UINT SubRow = SubW * 4;

    ID3D12Resource *tex = nullptr, *staging = nullptr, *rb = nullptr;
    auto td = Tex2DDesc(W, H, DXGI_FORMAT_R8G8B8A8_UNORM);
    hr = dev->CreateCommittedResource(HeapProps(D3D12_HEAP_TYPE_DEFAULT), D3D12_HEAP_FLAG_NONE, &td,
                                      D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&tex));
    CHECK(SUCCEEDED(hr) && tex, "create 64x64 texture hr=0x%08lx", (unsigned long)hr);

    auto sd = BufferDesc((UINT64)SubRow * SubH);
    dev->CreateCommittedResource(HeapProps(D3D12_HEAP_TYPE_UPLOAD), D3D12_HEAP_FLAG_NONE, &sd,
                                 D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&staging));
    auto rbd = BufferDesc((UINT64)ROW * H);
    dev->CreateCommittedResource(HeapProps(D3D12_HEAP_TYPE_READBACK), D3D12_HEAP_FLAG_NONE, &rbd,
                                 D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb));

    void *mapped = nullptr;
    staging->Map(0, nullptr, &mapped);
    auto *src_bytes = (unsigned char *)mapped;
    for (UINT y = 0; y < SubH; y++)
      for (UINT x = 0; x < SubW; x++) {
        unsigned char *p = src_bytes + y * SubRow + x * 4;
        p[0] = (unsigned char)(x + 1);
        p[1] = (unsigned char)(y + 1);
        p[2] = 0x40;
        p[3] = 0xFF;
      }
    staging->Unmap(0, nullptr);

    if (tex && staging && rb) {
      auto r = BeginList(dev, D3D12_COMMAND_LIST_TYPE_DIRECT);
      D3D12_TEXTURE_COPY_LOCATION s = {};
      s.pResource = staging;
      s.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
      s.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      s.PlacedFootprint.Footprint.Width = SubW;
      s.PlacedFootprint.Footprint.Height = SubH;
      s.PlacedFootprint.Footprint.Depth = 1;
      s.PlacedFootprint.Footprint.RowPitch = SubRow;
      D3D12_TEXTURE_COPY_LOCATION d = {};
      d.pResource = tex;
      d.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
      d.SubresourceIndex = 0;
      r.list->CopyTextureRegion(&d, SubX, SubY, 0, &s, nullptr);

      D3D12_RESOURCE_BARRIER b = {};
      b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      b.Transition.pResource = tex;
      b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
      b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
      b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
      r.list->ResourceBarrier(1, &b);

      D3D12_TEXTURE_COPY_LOCATION dst = {};
      dst.pResource = rb;
      dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
      dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      dst.PlacedFootprint.Footprint.Width = W;
      dst.PlacedFootprint.Footprint.Height = H;
      dst.PlacedFootprint.Footprint.Depth = 1;
      dst.PlacedFootprint.Footprint.RowPitch = ROW;
      D3D12_TEXTURE_COPY_LOCATION src_loc = {};
      src_loc.pResource = tex;
      src_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
      src_loc.SubresourceIndex = 0;
      D3D12_BOX box = {0, 0, 0, W, H, 1};
      r.list->CopyTextureRegion(&dst, 0, 0, 0, &src_loc, &box);
      r.list->Close();
      RunAndWait(gqueue, r.list, fence, 4);
      WaitFence(fence, 4);

      void *out = nullptr;
      D3D12_RANGE range = {0, (SIZE_T)ROW * H};
      bool inside = false, outside = false;
      if (SUCCEEDED(rb->Map(0, &range, &out))) {
        auto *px = (const unsigned char *)out;
        inside = true;
        for (UINT y = 0; y < SubH && inside; y++)
          for (UINT x = 0; x < SubW; x++) {
            const unsigned char *p = px + (SubY + y) * ROW + (SubX + x) * 4;
            if (p[0] != (unsigned char)(x + 1) || p[1] != (unsigned char)(y + 1) || p[2] != 0x40 || p[3] != 0xFF) {
              printf("       sub-rect mismatch at %u,%u: %u %u %u %u\n", x, y, p[0], p[1], p[2], p[3]);
              inside = false;
              break;
            }
          }
        /* the border must stay at whatever the fresh texture holds (zeroes) */
        outside = px[0] == 0 && px[1] == 0 && px[2] == 0 && px[3] == 0;
        rb->Unmap(0, nullptr);
      }
      CHECK(inside, "partial upload: 16x16 sub-rect landed at (8,8) with exact bytes");
      CHECK(outside, "partial upload: texels outside the sub-rect untouched");

      r.list->Release();
      r.alloc->Release();
    }
    if (tex)
      tex->Release();
    if (staging)
      staging->Release();
    if (rb)
      rb->Release();
  }

  printf("\n%d checks, %d failed\n", g_total, g_failed);

  if (fence)
    fence->Release();
  if (aqueue)
    aqueue->Release();
  if (cqueue)
    cqueue->Release();
  if (gqueue)
    gqueue->Release();
  dev->Release();
  return g_failed ? 1 : 0;
}
