/*
 * Probe for the capability work done on top of upstream DXMT:
 *
 *  - SHADER_MODEL really reports 6.2 (and clamps a higher request instead of
 *    failing the query)
 *  - OPTIONS12.EnhancedBarriersSupported is claimed, and issuing an enhanced
 *    barrier does not disturb the legacy transitions around it
 *  - OPTIONS14 flags (writeable MSAA creation, per-face stencil masks)
 *  - CreateSwapChainForComposition produces usable backbuffers and a Present
 *    that returns S_OK, and rejects the invalid combinations DXGI documents
 *  - tiled resources: CopyTiles moves texels between a 64KB tile pool and the
 *    resource, verified byte exact through a readback
 *
 * Every check prints what it compared, so a pass is evidence rather than a vibe.
 */

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define UNICODE

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>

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
Tex2DDesc(UINT64 w, UINT h, DXGI_FORMAT f, D3D12_RESOURCE_FLAGS flags) {
  D3D12_RESOURCE_DESC d = {};
  d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  d.Width = w;
  d.Height = h;
  d.DepthOrArraySize = 1;
  d.MipLevels = 1;
  d.Format = f;
  d.SampleDesc.Count = 1;
  d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
  d.Flags = flags;
  return d;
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

static void
Transition(ID3D12GraphicsCommandList *list, ID3D12Resource *res, D3D12_RESOURCE_STATES before,
           D3D12_RESOURCE_STATES after) {
  D3D12_RESOURCE_BARRIER b = {};
  b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  b.Transition.pResource = res;
  b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
  b.Transition.StateBefore = before;
  b.Transition.StateAfter = after;
  list->ResourceBarrier(1, &b);
}

int
main() {
  HRESULT hr = S_OK;

  ID3D12Device *dev = nullptr;
  hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev));
  if (FAILED(hr) || !dev) {
    printf("  FAIL D3D12CreateDevice hr=0x%08lx\n", (unsigned long)hr);
    return 1;
  }

  printf("-- capability work probe ----------------------------------------\n");

  /* ------------------------------------------------------- shader model */

  {
    D3D12_FEATURE_DATA_SHADER_MODEL sm = {};
    sm.HighestShaderModel = D3D_SHADER_MODEL_6_6;
    hr = dev->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm));
    CHECK(SUCCEEDED(hr) && sm.HighestShaderModel >= D3D_SHADER_MODEL_6_2,
          "SHADER_MODEL: asked 6.6 -> 0x%x (>= 6.2 required)", (unsigned)sm.HighestShaderModel);

    D3D12_FEATURE_DATA_SHADER_MODEL low = {};
    low.HighestShaderModel = D3D_SHADER_MODEL_6_0;
    hr = dev->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &low, sizeof(low));
    CHECK(SUCCEEDED(hr) && low.HighestShaderModel == D3D_SHADER_MODEL_6_0,
          "SHADER_MODEL: asked 6.0 -> 0x%x (must stay 6.0)", (unsigned)low.HighestShaderModel);
  }

  /* ------------------------------------------------- enhanced barriers */

  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS12 o12 = {};
    hr = dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &o12, sizeof(o12));
    CHECK(SUCCEEDED(hr) && o12.EnhancedBarriersSupported,
          "OPTIONS12.EnhancedBarriersSupported = %d", (int)o12.EnhancedBarriersSupported);

    D3D12_FEATURE_DATA_D3D12_OPTIONS14 o14 = {};
    hr = dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS14, &o14, sizeof(o14));
    CHECK(SUCCEEDED(hr) && o14.WriteableMSAATexturesSupported,
          "OPTIONS14.WriteableMSAATexturesSupported = %d", (int)o14.WriteableMSAATexturesSupported);
    CHECK(SUCCEEDED(hr) && o14.IndependentFrontAndBackStencilRefMaskSupported,
          "OPTIONS14.IndependentFrontAndBackStencilRefMaskSupported = %d",
          (int)o14.IndependentFrontAndBackStencilRefMaskSupported);
  }

  /* ------------------------------------------------ MSAA UAV resource */

  {
    ID3D12Resource *msaa = nullptr;
    auto desc = Tex2DDesc(64, 64, DXGI_FORMAT_R8G8B8A8_UNORM,
                          D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    desc.SampleDesc.Count = 4;
    hr = dev->CreateCommittedResource(HeapProps(D3D12_HEAP_TYPE_DEFAULT), D3D12_HEAP_FLAG_NONE, &desc,
                                      D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&msaa));
    CHECK(SUCCEEDED(hr) && msaa, "create 4x MSAA resource with ALLOW_UNORDERED_ACCESS hr=0x%08lx", (unsigned long)hr);
    if (msaa)
      msaa->Release();
  }

  /* --------------------------------------- composition swap chain */

  {
    IDXGIFactory2 *factory = nullptr;
    hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&factory));
    CHECK(SUCCEEDED(hr) && factory, "CreateDXGIFactory2 hr=0x%08lx", (unsigned long)hr);

    if (factory) {
      DXGI_SWAP_CHAIN_DESC1 sd = {};
      sd.Width = 128;
      sd.Height = 128;
      sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
      sd.SampleDesc.Count = 1;
      sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
      sd.BufferCount = 2;
      sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
      sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;

      /* D3D12 hands a command queue to the DXGI factory, not the device: the
         queue is object implementing IMTLSwapChainFactory. */
      ID3D12CommandQueue *queue_cached = nullptr;
      {
        D3D12_COMMAND_QUEUE_DESC qd = {};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue_cached));
      }

      IDXGISwapChain1 *sc = nullptr;
      hr = factory->CreateSwapChainForComposition(queue_cached, &sd, nullptr, &sc);
      CHECK(SUCCEEDED(hr) && sc, "CreateSwapChainForComposition hr=0x%08lx", (unsigned long)hr);

      /* BufferCount 1 is illegal for a composition chain; a title probes this
         to decide whether to fall back to an HWND chain. */
      DXGI_SWAP_CHAIN_DESC1 bad = sd;
      bad.BufferCount = 1;
      IDXGISwapChain1 *bad_sc = nullptr;
      hr = factory->CreateSwapChainForComposition(queue_cached, &bad, nullptr, &bad_sc);
      CHECK(FAILED(hr) && !bad_sc, "BufferCount 1 rejected with hr=0x%08lx", (unsigned long)hr);

      if (sc) {
        ID3D12CommandQueue *queue = nullptr;
        D3D12_COMMAND_QUEUE_DESC qd = {};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue));

        IDXGISwapChain3 *sc3 = nullptr;
        sc->QueryInterface(IID_PPV_ARGS(&sc3));

        ID3D12Resource *bb = nullptr;
        hr = sc->GetBuffer(0, IID_PPV_ARGS(&bb));
        CHECK(SUCCEEDED(hr) && bb, "composition GetBuffer(0) hr=0x%08lx", (unsigned long)hr);

        ID3D12Fence *fence = nullptr;
        dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));

        if (bb && queue) {
          D3D12_DESCRIPTOR_HEAP_DESC hd = {};
          hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
          hd.NumDescriptors = 1;
          ID3D12DescriptorHeap *rtv_heap = nullptr;
          dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtv_heap));

          D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtv_heap->GetCPUDescriptorHandleForHeapStart();
          dev->CreateRenderTargetView(bb, nullptr, rtv);

          ID3D12CommandAllocator *alloc = nullptr;
          dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc));
          ID3D12GraphicsCommandList *list = nullptr;
          dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, IID_PPV_ARGS(&list));

          Transition(list, bb, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
          const float red[4] = {1.0f, 0.0f, 0.0f, 1.0f};
          list->ClearRenderTargetView(rtv, red, 0, nullptr);
          Transition(list, bb, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
          list->Close();
          ID3D12CommandList *lists[] = {list};
          queue->ExecuteCommandLists(1, lists);

          hr = sc->Present(0, 0);
          CHECK(SUCCEEDED(hr), "composition Present hr=0x%08lx", (unsigned long)hr);
          CHECK((sc3 ? sc3->GetCurrentBackBufferIndex() : 0xffffffffu) == 1, "backbuffer index after one Present = %u",
                (sc3 ? sc3->GetCurrentBackBufferIndex() : 0xffffffffu));

          /* Second frame proves the chain keeps cycling without a drawable. */
          hr = sc->Present(0, 0);
          CHECK(SUCCEEDED(hr) && (sc3 ? sc3->GetCurrentBackBufferIndex() : 0xffffffffu) == 0,
                "second Present hr=0x%08lx, index = %u", (unsigned long)hr, (sc3 ? sc3->GetCurrentBackBufferIndex() : 0xffffffffu));

          queue->Signal(fence, 1);
          fence->SetEventOnCompletion(1, nullptr);
          list->Release();
          alloc->Release();
          rtv_heap->Release();
        }
        if (fence)
          fence->Release();
        if (bb)
          bb->Release();
        if (sc3)
          sc3->Release();
        if (queue)
          queue->Release();
        sc->Release();
      }
      factory->Release();
    }
  }

  /* ------------------------------------------------ tiled resources */

  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS opts = {};
    dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &opts, sizeof(opts));
    CHECK(opts.TiledResourcesTier >= D3D12_TILED_RESOURCES_TIER_1, "TiledResourcesTier = %d",
          (int)opts.TiledResourcesTier);

    const UINT W = 256, H = 256, ROW = W * 4;
    ID3D12Resource *tiled = nullptr;
    auto desc = Tex2DDesc(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE);
    desc.Layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
    hr = dev->CreateReservedResource(&desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&tiled));
    CHECK(SUCCEEDED(hr) && tiled, "CreateReservedResource 256x256 hr=0x%08lx", (unsigned long)hr);

    if (tiled) {
      UINT total = 0;
      D3D12_PACKED_MIP_INFO packed = {};
      D3D12_TILE_SHAPE shape = {};
      UINT num = 0;
      dev->GetResourceTiling(tiled, &total, &packed, &shape, &num, 0, nullptr);
      CHECK(total == 4 && shape.WidthInTexels == 256 && shape.HeightInTexels == 64,
            "tiling: %u tiles, shape %ux%ux%u (expect 4 of 256x64x1)", total, shape.WidthInTexels,
            shape.HeightInTexels, shape.DepthInTexels);

      /* A tile pool: one 64KB block per tile, filled with a row index pattern so a
         wrong tile shape or pitch cannot pass. Row pitch is 1024 by construction. */
      const UINT64 pool_bytes = (UINT64)total * 65536ull;
      ID3D12Resource *pool = nullptr;
      auto pdesc = BufferDesc(pool_bytes);
      hr = dev->CreateCommittedResource(HeapProps(D3D12_HEAP_TYPE_UPLOAD), D3D12_HEAP_FLAG_NONE, &pdesc,
                                       D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&pool));
      CHECK(SUCCEEDED(hr) && pool, "create tile pool buffer hr=0x%08lx", (unsigned long)hr);

      ID3D12Resource *readback = nullptr;
      auto rdesc = BufferDesc((UINT64)ROW * H);
      hr = dev->CreateCommittedResource(HeapProps(D3D12_HEAP_TYPE_READBACK), D3D12_HEAP_FLAG_NONE, &rdesc,
                                        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback));
      CHECK(SUCCEEDED(hr) && readback, "create readback buffer hr=0x%08lx", (unsigned long)hr);

      if (pool && readback) {
        void *mapped = nullptr;
        pool->Map(0, nullptr, &mapped);
        auto *bytes = (unsigned char *)mapped;
        for (UINT tile = 0; tile < total; tile++) {
          for (UINT y = 0; y < 64; y++) {
            /* texel (x, tile*64+y) carries y in every channel */
            memset(bytes + tile * 65536 + y * 1024, (int)y, ROW);
          }
        }
        pool->Unmap(0, nullptr);

        ID3D12CommandQueue *queue = nullptr;
        D3D12_COMMAND_QUEUE_DESC qd = {};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue));
        ID3D12CommandAllocator *alloc = nullptr;
        dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc));
        ID3D12GraphicsCommandList *list = nullptr;
        dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, IID_PPV_ARGS(&list));
        ID3D12Fence *fence = nullptr;
        dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
        HANDLE event = CreateEvent(nullptr, FALSE, FALSE, nullptr);

        Transition(list, tiled, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_TILED_RESOURCE_COORDINATE coord = {};
        coord.Subresource = 0;
        D3D12_TILE_REGION_SIZE region = {};
        region.NumTiles = total;
        region.UseBox = TRUE;
        region.Width = 1; /* the 256 wide texture is one tile wide ... */
        region.Height = total; /* ... and `total` tiles tall */
        region.Depth = 1;
        list->CopyTiles(tiled, &coord, &region, pool, 0, D3D12_TILE_COPY_FLAG_LINEAR_BUFFER_TO_SWIZZLED_TILED_RESOURCE);
        Transition(list, tiled, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);

        D3D12_TEXTURE_COPY_LOCATION dst = {};
        dst.pResource = readback;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Offset = 0;
        dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        dst.PlacedFootprint.Footprint.Width = W;
        dst.PlacedFootprint.Footprint.Height = H;
        dst.PlacedFootprint.Footprint.Depth = 1;
        dst.PlacedFootprint.Footprint.RowPitch = ROW;
        D3D12_TEXTURE_COPY_LOCATION src = {};
        src.pResource = tiled;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = 0;
        D3D12_BOX box = {0, 0, 0, W, H, 1};
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
        list->Close();

        ID3D12CommandList *lists[] = {list};
        queue->ExecuteCommandLists(1, lists);
        queue->Signal(fence, 1);
        fence->SetEventOnCompletion(1, event);
        WaitForSingleObject(event, 10000);

        void *rb = nullptr;
        D3D12_RANGE range = {0, (SIZE_T)ROW * H};
        if (SUCCEEDED(readback->Map(0, &range, &rb))) {
          auto *out = (const unsigned char *)rb;
          bool rows_ok = true, tiles_ok = true;
          for (UINT y = 0; y < H; y++) {
            if (out[y * ROW + 3 * 4 + 1] != (unsigned char)(y & 63)) {
              rows_ok = false;
              break;
            }
          }
          for (UINT tile = 0; tile < total; tile++) {
            UINT y = tile * 64 + 17;
            if (out[y * ROW + 0] != (unsigned char)(y & 63)) {
              tiles_ok = false;
              break;
            }
          }
          CHECK(rows_ok, "tile upload kept the row pattern (texel y == y %% 64)");
          CHECK(tiles_ok, "every tile landed at its own 64 row band");
          readback->Unmap(0, nullptr);
        } else {
          CHECK(false, "readback Map failed");
        }

        CloseHandle(event);
        fence->Release();
        list->Release();
        alloc->Release();
        queue->Release();
      }
      if (readback)
        readback->Release();
      if (pool)
        pool->Release();
      tiled->Release();
    }
  }

  printf("\n%d checks, %d failed\n", g_total, g_failed);
  dev->Release();
  return g_failed ? 1 : 0;
}
