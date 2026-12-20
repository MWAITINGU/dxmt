/*
 * D3D12 runtime smoke test.
 *
 * Headless: no window, no swap chain. Every case renders or dispatches into
 * offscreen resources and reads the result back, so it can run unattended
 * under Wine (arm64ec build) or on any host with a D3D12 driver.
 *
 * Two kinds of outcome per case:
 *   PASS  - the API returned success and the result matches what was written
 *   FAIL  - the API returned an error, or the bytes read back differ
 *   SKIP  - the entry point returned E_NOTIMPL (feature not implemented yet)
 *
 * Exit code is the number of FAIL cases, so a CI step can just check for 0.
 *
 * This file is part of a personal, non-commercial experiment fork. It is not
 * intended for upstream contribution (see AGENTS.md).
 */

#include <cstdio>
#include <cstring>
#include <cstdint>

#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define UNICODE
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>

enum Res { kOk, kSkip, kFail };

static const char *g_case = "";

#define OK(expr)                                                                                                     \
  do {                                                                                                               \
    HRESULT _hr = (expr);                                                                                            \
    if (_hr == E_NOTIMPL) {                                                                                          \
      printf("  SKIP  %s:%d  (E_NOTIMPL)\n", __FILE__, __LINE__);                                                    \
      return kSkip;                                                                                                  \
    }                                                                                                                \
    if (FAILED(_hr)) {                                                                                               \
      printf("  FAIL  %s:%d  hr=0x%08lx\n", __FILE__, __LINE__, (unsigned long)_hr);                                  \
      return kFail;                                                                                                  \
    }                                                                                                                \
  } while (0)

#define EXPECT(cond)                                                                                                 \
  do {                                                                                                               \
    if (!(cond)) {                                                                                                   \
      printf("  FAIL  %s:%d  (%s)\n", __FILE__, __LINE__, #cond);                                                    \
      return kFail;                                                                                                  \
    }                                                                                                                \
  } while (0)

/* ------------------------------------------------------------------ helpers */

static D3D12_HEAP_PROPERTIES HeapProps(D3D12_HEAP_TYPE type) {
  D3D12_HEAP_PROPERTIES p = {};
  p.Type = type;
  p.CreationNodeMask = 1;
  p.VisibleNodeMask = 1;
  return p;
}

static D3D12_RESOURCE_DESC Tex2DDesc(UINT64 width, UINT height, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags,
                                     UINT16 mips = 1, UINT16 array_size = 1) {
  D3D12_RESOURCE_DESC d = {};
  d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  d.Width = width;
  d.Height = height;
  d.DepthOrArraySize = array_size;
  d.MipLevels = mips;
  d.Format = format;
  d.SampleDesc.Count = 1;
  d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
  d.Flags = flags;
  return d;
}

static D3D12_RESOURCE_DESC BufferDesc(UINT64 size) {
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

static void Transition(ID3D12GraphicsCommandList *list, ID3D12Resource *res, D3D12_RESOURCE_STATES before,
                       D3D12_RESOURCE_STATES after, UINT subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) {
  D3D12_RESOURCE_BARRIER b = {};
  b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  b.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
  b.Transition.pResource = res;
  b.Transition.Subresource = subresource;
  b.Transition.StateBefore = before;
  b.Transition.StateAfter = after;
  list->ResourceBarrier(1, &b);
}

static bool Compile(const char *source, const char *entry, const char *target, ID3DBlob **out) {
  ID3DBlob *errors = nullptr;
  HRESULT hr = D3DCompile(source, strlen(source), "smoke.hlsl", nullptr, nullptr, entry, target,
                          D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, out, &errors);
  if (FAILED(hr)) {
    printf("  compile %s/%s failed hr=0x%08lx", entry, target, (unsigned long)hr);
    if (errors) {
      printf(": %.*s", (int)errors->GetBufferSize(), (const char *)errors->GetBufferPointer());
      errors->Release();
    }
    printf("\n");
    return false;
  }
  if (errors)
    errors->Release();
  return true;
}

/* Single-triangle VS/PS pair, no vertex buffer: the vertex shader fabricates
 * positions from SV_VertexID so the test needs no input layout at all. */
static const char *kTriHLSL = R"(
struct VSOut { float4 pos : SV_Position; float4 col : COLOR0; };

VSOut vs_main(uint vid : SV_VertexID) {
  VSOut o;
  float2 p = float2((vid << 1) & 2, vid & 2);
  o.pos = float4(p * 2.0 - 1.0, 0.0, 1.0);
  o.col = float4(1.0, 1.0, 1.0, 1.0);
  return o;
}

float4 ps_main(VSOut i) : SV_Target {
  return i.col;
}
)";

/* A fence-backed "wait until idle" helper; every case that submits work uses it. */
static bool InitQueueAndFence(ID3D12Device *dev, ID3D12CommandQueue **queue, ID3D12Fence **fence,
                              HANDLE *event, UINT64 *value) {
  D3D12_COMMAND_QUEUE_DESC qd = {};
  qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
  qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
  if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(queue))))
    return false;
  if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence))))
    return false;
  *event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  *value = 0;
  return *event != nullptr;
}

static bool WaitIdle(ID3D12CommandQueue *queue, ID3D12Fence *fence, HANDLE event, UINT64 *value) {
  const UINT64 target = ++(*value);
  if (FAILED(queue->Signal(fence, target)))
    return false;
  if (fence->GetCompletedValue() < target) {
    if (FAILED(fence->SetEventOnCompletion(target, event)))
      return false;
    if (WaitForSingleObject(event, 20000) != WAIT_OBJECT_0)
      return false;
  }
  return true;
}

/* --------------------------------------------------------------- the cases */

static Res CaseDeviceInterfaces(ID3D12Device *dev) {
  /* The interface surface we extend in this fork: every one of these QIs must
   * succeed, otherwise an app that asks for Device9/CL7 silently loses features. */
  const IID *device_iids[] = {
      &__uuidof(ID3D12Device),   &__uuidof(ID3D12Device1),  &__uuidof(ID3D12Device2),
      &__uuidof(ID3D12Device3),  &__uuidof(ID3D12Device4),  &__uuidof(ID3D12Device5),
      &__uuidof(ID3D12Device6),  &__uuidof(ID3D12Device7),  &__uuidof(ID3D12Device8),
      &__uuidof(ID3D12Device9),  &__uuidof(ID3D12Device10),
  };
  for (const IID *iid : device_iids) {
    void *p = nullptr;
    OK(dev->QueryInterface(*iid, &p));
    EXPECT(p != nullptr);
    static_cast<IUnknown *>(p)->Release();
  }

  ID3D12CommandQueue *queue = nullptr;
  D3D12_COMMAND_QUEUE_DESC qd = {};
  qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
  OK(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)));

  const IID *queue_iids[] = {&__uuidof(ID3D12CommandQueue), &__uuidof(ID3D12DeviceChild)};
  for (const IID *iid : queue_iids) {
    void *p = nullptr;
    OK(queue->QueryInterface(*iid, &p));
    static_cast<IUnknown *>(p)->Release();
  }

  ID3D12CommandAllocator *alloc = nullptr;
  OK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)));
  ID3D12GraphicsCommandList *list = nullptr;
  OK(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, IID_PPV_ARGS(&list)));

  const IID *list_iids[] = {
      &__uuidof(ID3D12GraphicsCommandList),  &__uuidof(ID3D12GraphicsCommandList1),
      &__uuidof(ID3D12GraphicsCommandList2), &__uuidof(ID3D12GraphicsCommandList3),
      &__uuidof(ID3D12GraphicsCommandList4), &__uuidof(ID3D12GraphicsCommandList5),
      &__uuidof(ID3D12GraphicsCommandList6), &__uuidof(ID3D12GraphicsCommandList7),
  };
  for (const IID *iid : list_iids) {
    void *p = nullptr;
    OK(list->QueryInterface(*iid, &p));
    EXPECT(p != nullptr);
    static_cast<IUnknown *>(p)->Release();
  }

  list->Release();
  alloc->Release();
  queue->Release();
  return kOk;
}

static Res CaseFeatureSupport(ID3D12Device *dev) {
  D3D12_FEATURE_DATA_ARCHITECTURE arch = {};
  OK(dev->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE, &arch, sizeof(arch)));

  D3D12_FEATURE_DATA_D3D12_OPTIONS opts = {};
  OK(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &opts, sizeof(opts)));
  /* The binding layer is bindless, so tier 3 is the honest answer. */
  EXPECT(opts.ResourceBindingTier == D3D12_RESOURCE_BINDING_TIER_3);

  D3D12_FEATURE_DATA_D3D12_OPTIONS1 opts1 = {};
  OK(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &opts1, sizeof(opts1)));
  /* airconv lowers wave intrinsics; if this is FALSE a SM6 shader will lie. */
  EXPECT(opts1.WaveOps != FALSE);

  D3D12_FEATURE_DATA_SHADER_MODEL shader_model = {D3D_SHADER_MODEL_6_0};
  OK(dev->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &shader_model, sizeof(shader_model)));
  EXPECT(shader_model.HighestShaderModel >= D3D_SHADER_MODEL_5_1);

  D3D12_FEATURE_DATA_FORMAT_SUPPORT fs = {DXGI_FORMAT_R8G8B8A8_UNORM};
  OK(dev->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs)));
  EXPECT((fs.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET) != 0);

  D3D12_FEATURE_DATA_FORMAT_SUPPORT ds = {DXGI_FORMAT_D32_FLOAT};
  OK(dev->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &ds, sizeof(ds)));
  EXPECT((ds.Support1 & D3D12_FORMAT_SUPPORT1_DEPTH_STENCIL) != 0);

  D3D12_FEATURE_DATA_PROTECTED_RESOURCE_SESSION_SUPPORT prot = {};
  OK(dev->CheckFeatureSupport(D3D12_FEATURE_PROTECTED_RESOURCE_SESSION_SUPPORT, &prot, sizeof(prot)));
  return kOk;
}

static Res CaseResources(ID3D12Device *dev) {
  ID3D12Resource *rt = nullptr;
  D3D12_CLEAR_VALUE clear = {};
  clear.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  D3D12_RESOURCE_DESC rt_desc = Tex2DDesc(64, 64, DXGI_FORMAT_R8G8B8A8_UNORM,
                                          D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
  D3D12_HEAP_PROPERTIES default_heap = HeapProps(D3D12_HEAP_TYPE_DEFAULT);
  OK(dev->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &rt_desc,
                                  D3D12_RESOURCE_STATE_COMMON, &clear, IID_PPV_ARGS(&rt)));

  D3D12_RESOURCE_DESC up_desc = BufferDesc(4096);
  D3D12_HEAP_PROPERTIES upload_heap = HeapProps(D3D12_HEAP_TYPE_UPLOAD);
  ID3D12Resource *upload = nullptr;
  OK(dev->CreateCommittedResource(&upload_heap, D3D12_HEAP_FLAG_NONE, &up_desc,
                                  D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upload)));
  void *mapped = nullptr;
  OK(upload->Map(0, nullptr, &mapped));
  EXPECT(mapped != nullptr);
  memset(mapped, 0xAB, 4096);
  upload->Unmap(0, nullptr);

  D3D12_HEAP_PROPERTIES readback_heap = HeapProps(D3D12_HEAP_TYPE_READBACK);
  ID3D12Resource *readback = nullptr;
  OK(dev->CreateCommittedResource(&readback_heap, D3D12_HEAP_FLAG_NONE, &up_desc,
                                  D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback)));

  /* Placed resource in an explicit heap: exercises CreateHeap + CreatePlacedResource. */
  D3D12_HEAP_DESC hd = {};
  hd.SizeInBytes = 1024 * 1024;
  hd.Properties = default_heap;
  hd.Alignment = 0;
  ID3D12Heap *heap = nullptr;
  OK(dev->CreateHeap(&hd, IID_PPV_ARGS(&heap)));

  D3D12_RESOURCE_DESC placed_desc = Tex2DDesc(32, 32, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE);
  ID3D12Resource *placed = nullptr;
  HRESULT hr = dev->CreatePlacedResource(heap, 0, &placed_desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                         IID_PPV_ARGS(&placed));
  if (hr == E_NOTIMPL) {
    printf("  note: CreatePlacedResource is E_NOTIMPL, placed path skipped\n");
  } else {
    OK(hr);
    placed->Release();
  }

  heap->Release();
  readback->Release();
  upload->Release();
  rt->Release();
  return kOk;
}

/* The end-to-end case: clear a texture to a known colour, copy it to a readback
 * buffer, compare the bytes. This is the cheapest check that the whole
 * encoder -> command buffer -> queue -> completion path actually works. */
static Res CaseClearReadback(ID3D12Device *dev) {
  const UINT S = 64;
  const float kClear[4] = {0.25f, 0.50f, 0.75f, 1.0f};
  const UINT8 kExpected[4] = {64, 128, 191, 255};

  ID3D12CommandQueue *queue = nullptr;
  ID3D12Fence *fence = nullptr;
  HANDLE event = nullptr;
  UINT64 value = 0;
  if (!InitQueueAndFence(dev, &queue, &fence, &event, &value))
    return kFail;

  ID3D12Resource *rt = nullptr;
  D3D12_CLEAR_VALUE clear = {};
  clear.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  memcpy(clear.Color, kClear, sizeof(kClear));
  D3D12_RESOURCE_DESC rt_desc = Tex2DDesc(S, S, DXGI_FORMAT_R8G8B8A8_UNORM,
                                          D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
  D3D12_HEAP_PROPERTIES default_heap = HeapProps(D3D12_HEAP_TYPE_DEFAULT);
  HRESULT hr = dev->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &rt_desc,
                                            D3D12_RESOURCE_STATE_COMMON, &clear, IID_PPV_ARGS(&rt));
  OK(hr);

  ID3D12Resource *readback = nullptr;
  D3D12_RESOURCE_DESC rb_desc = BufferDesc(UINT64(S) * S * 4);
  D3D12_HEAP_PROPERTIES readback_heap = HeapProps(D3D12_HEAP_TYPE_READBACK);
  OK(dev->CreateCommittedResource(&readback_heap, D3D12_HEAP_FLAG_NONE, &rb_desc,
                                  D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback)));

  ID3D12CommandAllocator *alloc = nullptr;
  OK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)));
  ID3D12GraphicsCommandList *list = nullptr;
  OK(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, IID_PPV_ARGS(&list)));

  D3D12_CPU_DESCRIPTOR_HANDLE rtv = {};
  ID3D12DescriptorHeap *rtv_heap = nullptr;
  D3D12_DESCRIPTOR_HEAP_DESC rhd = {};
  rhd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
  rhd.NumDescriptors = 1;
  OK(dev->CreateDescriptorHeap(&rhd, IID_PPV_ARGS(&rtv_heap)));
  rtv = rtv_heap->GetCPUDescriptorHandleForHeapStart();
  dev->CreateRenderTargetView(rt, nullptr, rtv);

  Transition(list, rt, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
  list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
  list->ClearRenderTargetView(rtv, kClear, 0, nullptr);
  Transition(list, rt, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);

  D3D12_TEXTURE_COPY_LOCATION src = {};
  src.pResource = rt;
  src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  src.SubresourceIndex = 0;
  D3D12_TEXTURE_COPY_LOCATION dst = {};
  dst.pResource = readback;
  dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  dst.PlacedFootprint.Offset = 0;
  dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  dst.PlacedFootprint.Footprint.Width = S;
  dst.PlacedFootprint.Footprint.Height = S;
  dst.PlacedFootprint.Footprint.Depth = 1;
  dst.PlacedFootprint.Footprint.RowPitch = S * 4;
  list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);

  OK(list->Close());
  ID3D12CommandList *lists[] = {list};
  queue->ExecuteCommandLists(1, lists);
  EXPECT(WaitIdle(queue, fence, event, &value));

  void *mapped = nullptr;
  EXPECT(SUCCEEDED(readback->Map(0, nullptr, &mapped)));
  const UINT8 *px = static_cast<const UINT8 *>(mapped);
  bool match = true;
  for (UINT i = 0; i < 4; i++) {
    int delta = int(px[i]) - int(kExpected[i]);
    if (delta < -1 || delta > 1) {
      printf("  pixel[%u] = %u, expected %u\n", i, px[i], kExpected[i]);
      match = false;
    }
  }
  /* The last row is the one that catches a wrong RowPitch / flipped copy. */
  const UINT8 *last = px + (S - 1) * S * 4;
  for (UINT i = 0; i < 4; i++) {
    int delta = int(last[i]) - int(kExpected[i]);
    if (delta < -1 || delta > 1) {
      printf("  last row pixel[%u] = %u, expected %u\n", i, last[i], kExpected[i]);
      match = false;
    }
  }
  readback->Unmap(0, nullptr);
  EXPECT(match);

  list->Release();
  alloc->Release();
  rtv_heap->Release();
  readback->Release();
  rt->Release();
  CloseHandle(event);
  fence->Release();
  queue->Release();
  return kOk;
}

static Res CasePipeline(ID3D12Device *dev) {
  ID3DBlob *vs = nullptr, *ps = nullptr;
  EXPECT(Compile(kTriHLSL, "vs_main", "vs_5_0", &vs));
  EXPECT(Compile(kTriHLSL, "ps_main", "ps_5_0", &ps));

  D3D12_ROOT_PARAMETER root_param = {};
  root_param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  root_param.Constants.ShaderRegister = 0;
  root_param.Constants.RegisterSpace = 0;
  root_param.Constants.Num32BitValues = 1;
  root_param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

  D3D12_ROOT_SIGNATURE_DESC rs_desc = {};
  rs_desc.NumParameters = 1;
  rs_desc.pParameters = &root_param;
  rs_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

  ID3DBlob *rs_blob = nullptr, *rs_error = nullptr;
  OK(D3D12SerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1, &rs_blob, &rs_error));
  if (rs_error)
    rs_error->Release();

  ID3D12RootSignature *root = nullptr;
  OK(dev->CreateRootSignature(0, rs_blob->GetBufferPointer(), rs_blob->GetBufferSize(),
                              IID_PPV_ARGS(&root)));
  rs_blob->Release();

  D3D12_GRAPHICS_PIPELINE_STATE_DESC pso_desc = {};
  pso_desc.pRootSignature = root;
  pso_desc.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
  pso_desc.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
  pso_desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  pso_desc.SampleMask = UINT_MAX;
  pso_desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  pso_desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  pso_desc.RasterizerState.DepthClipEnable = TRUE;
  pso_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  pso_desc.NumRenderTargets = 1;
  pso_desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  pso_desc.SampleDesc.Count = 1;

  ID3D12PipelineState *pso = nullptr;
  HRESULT hr = dev->CreateGraphicsPipelineState(&pso_desc, IID_PPV_ARGS(&pso));
  if (hr == E_NOTIMPL) {
    vs->Release();
    ps->Release();
    root->Release();
    return kSkip;
  }
  OK(hr);
  EXPECT(pso != nullptr);

  /* Draw one triangle into an offscreen target and check that something landed. */
  const UINT S = 64;
  ID3D12CommandQueue *queue = nullptr;
  ID3D12Fence *fence = nullptr;
  HANDLE event = nullptr;
  UINT64 value = 0;
  EXPECT(InitQueueAndFence(dev, &queue, &fence, &event, &value));

  D3D12_CLEAR_VALUE clear = {};
  clear.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  clear.Color[3] = 1.0f;
  D3D12_RESOURCE_DESC rt_desc = Tex2DDesc(S, S, DXGI_FORMAT_R8G8B8A8_UNORM,
                                          D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
  D3D12_HEAP_PROPERTIES default_heap = HeapProps(D3D12_HEAP_TYPE_DEFAULT);
  ID3D12Resource *rt = nullptr;
  EXPECT(SUCCEEDED(dev->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &rt_desc,
                                                D3D12_RESOURCE_STATE_COMMON, &clear, IID_PPV_ARGS(&rt))));

  ID3D12Resource *readback = nullptr;
  D3D12_RESOURCE_DESC rb_desc = BufferDesc(UINT64(S) * S * 4);
  D3D12_HEAP_PROPERTIES readback_heap = HeapProps(D3D12_HEAP_TYPE_READBACK);
  EXPECT(SUCCEEDED(dev->CreateCommittedResource(&readback_heap, D3D12_HEAP_FLAG_NONE, &rb_desc,
                                                D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                IID_PPV_ARGS(&readback))));

  ID3D12DescriptorHeap *rtv_heap = nullptr;
  D3D12_DESCRIPTOR_HEAP_DESC rhd = {};
  rhd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
  rhd.NumDescriptors = 1;
  EXPECT(SUCCEEDED(dev->CreateDescriptorHeap(&rhd, IID_PPV_ARGS(&rtv_heap))));
  D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtv_heap->GetCPUDescriptorHandleForHeapStart();
  dev->CreateRenderTargetView(rt, nullptr, rtv);

  ID3D12CommandAllocator *alloc = nullptr;
  EXPECT(SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))));
  ID3D12GraphicsCommandList *list = nullptr;
  EXPECT(SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr,
                                          IID_PPV_ARGS(&list))));

  Transition(list, rt, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
  list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
  list->ClearRenderTargetView(rtv, clear.Color, 0, nullptr);
  D3D12_VIEWPORT viewport = {0.0f, 0.0f, float(S), float(S), 0.0f, 1.0f};
  D3D12_RECT scissor = {0, 0, (LONG)S, (LONG)S};
  list->RSSetViewports(1, &viewport);
  list->RSSetScissorRects(1, &scissor);
  list->SetGraphicsRootSignature(root);
  list->SetPipelineState(pso);
  list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  list->DrawInstanced(3, 1, 0, 0);
  Transition(list, rt, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);

  D3D12_TEXTURE_COPY_LOCATION src = {};
  src.pResource = rt;
  src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  D3D12_TEXTURE_COPY_LOCATION dst = {};
  dst.pResource = readback;
  dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  dst.PlacedFootprint.Footprint.Width = S;
  dst.PlacedFootprint.Footprint.Height = S;
  dst.PlacedFootprint.Footprint.Depth = 1;
  dst.PlacedFootprint.Footprint.RowPitch = S * 4;
  list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);

  EXPECT(SUCCEEDED(list->Close()));
  ID3D12CommandList *lists[] = {list};
  queue->ExecuteCommandLists(1, lists);
  EXPECT(WaitIdle(queue, fence, event, &value));

  void *mapped = nullptr;
  EXPECT(SUCCEEDED(readback->Map(0, nullptr, &mapped)));
  const UINT8 *px = static_cast<const UINT8 *>(mapped);
  UINT white = 0;
  for (UINT y = 0; y < S; y++)
    for (UINT x = 0; x < S; x++) {
      const UINT8 *p = px + (UINT64(y) * S + x) * 4;
      if (p[0] > 200 && p[1] > 200 && p[2] > 200)
        white++;
    }
  /* The triangle covers about a quarter of the target; anything non-zero means
   * the draw pipeline (root signature, PSO, airconv, encoder) produced work. */
  printf("  white pixels: %u of %u\n", white, S * S);
  readback->Unmap(0, nullptr);
  EXPECT(white > 0);

  list->Release();
  alloc->Release();
  rtv_heap->Release();
  readback->Release();
  rt->Release();
  CloseHandle(event);
  fence->Release();
  queue->Release();
  pso->Release();
  root->Release();
  vs->Release();
  ps->Release();
  return kOk;
}

static Res CaseTimestamp(ID3D12Device *dev) {
  UINT64 frequency = 0;
  ID3D12CommandQueue *queue = nullptr;
  ID3D12Fence *fence = nullptr;
  HANDLE event = nullptr;
  UINT64 value = 0;
  EXPECT(InitQueueAndFence(dev, &queue, &fence, &event, &value));
  OK(queue->GetTimestampFrequency(&frequency));
  EXPECT(frequency > 0);

  D3D12_QUERY_HEAP_DESC qhd = {};
  qhd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
  qhd.Count = 8;
  ID3D12QueryHeap *heap = nullptr;
  OK(dev->CreateQueryHeap(&qhd, IID_PPV_ARGS(&heap)));

  ID3D12Resource *results = nullptr;
  D3D12_RESOURCE_DESC rd = BufferDesc(8 * sizeof(UINT64));
  D3D12_HEAP_PROPERTIES readback_heap = HeapProps(D3D12_HEAP_TYPE_READBACK);
  OK(dev->CreateCommittedResource(&readback_heap, D3D12_HEAP_FLAG_NONE, &rd,
                                  D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&results)));

  ID3D12CommandAllocator *alloc = nullptr;
  OK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)));
  ID3D12GraphicsCommandList *list = nullptr;
  OK(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, IID_PPV_ARGS(&list)));

  list->EndQuery(heap, D3D12_QUERY_TYPE_TIMESTAMP, 0);
  /* A no-op global barrier as a spacer so the two samples are not back to back.
   * CL7 only; if the interface is missing just leave the samples adjacent. */
  ID3D12GraphicsCommandList7 *spacer7 = nullptr;
  if (SUCCEEDED(list->QueryInterface(IID_PPV_ARGS(&spacer7)))) {
    spacer7->Barrier(0, nullptr);
    spacer7->Release();
  }
  list->EndQuery(heap, D3D12_QUERY_TYPE_TIMESTAMP, 1);
  list->ResolveQueryData(heap, D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, results, 0);

  OK(list->Close());
  ID3D12CommandList *lists[] = {list};
  queue->ExecuteCommandLists(1, lists);
  EXPECT(WaitIdle(queue, fence, event, &value));

  void *mapped = nullptr;
  EXPECT(SUCCEEDED(results->Map(0, nullptr, &mapped)));
  const UINT64 *stamps = static_cast<const UINT64 *>(mapped);
  printf("  timestamps: %llu -> %llu (freq %llu)\n", (unsigned long long)stamps[0],
         (unsigned long long)stamps[1], (unsigned long long)frequency);
  /* A zero second sample usually means the counter buffer never got resolved. */
  EXPECT(stamps[0] != 0);
  EXPECT(stamps[1] >= stamps[0]);
  results->Unmap(0, nullptr);

  list->Release();
  alloc->Release();
  results->Release();
  heap->Release();
  CloseHandle(event);
  fence->Release();
  queue->Release();
  return kOk;
}

static Res CaseBundle(ID3D12Device *dev) {
  const UINT S = 32;
  const float kClear[4] = {1.0f, 0.0f, 0.0f, 1.0f};

  ID3D12CommandQueue *queue = nullptr;
  ID3D12Fence *fence = nullptr;
  HANDLE event = nullptr;
  UINT64 value = 0;
  EXPECT(InitQueueAndFence(dev, &queue, &fence, &event, &value));

  D3D12_CLEAR_VALUE clear = {};
  clear.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  memcpy(clear.Color, kClear, sizeof(kClear));
  D3D12_RESOURCE_DESC rt_desc = Tex2DDesc(S, S, DXGI_FORMAT_R8G8B8A8_UNORM,
                                          D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
  D3D12_HEAP_PROPERTIES default_heap = HeapProps(D3D12_HEAP_TYPE_DEFAULT);
  ID3D12Resource *rt = nullptr;
  EXPECT(SUCCEEDED(dev->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &rt_desc,
                                                D3D12_RESOURCE_STATE_COMMON, &clear, IID_PPV_ARGS(&rt))));

  ID3D12Resource *readback = nullptr;
  D3D12_RESOURCE_DESC rb_desc = BufferDesc(UINT64(S) * S * 4);
  D3D12_HEAP_PROPERTIES readback_heap = HeapProps(D3D12_HEAP_TYPE_READBACK);
  EXPECT(SUCCEEDED(dev->CreateCommittedResource(&readback_heap, D3D12_HEAP_FLAG_NONE, &rb_desc,
                                                D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                IID_PPV_ARGS(&readback))));

  ID3D12DescriptorHeap *rtv_heap = nullptr;
  D3D12_DESCRIPTOR_HEAP_DESC rhd = {};
  rhd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
  rhd.NumDescriptors = 1;
  EXPECT(SUCCEEDED(dev->CreateDescriptorHeap(&rhd, IID_PPV_ARGS(&rtv_heap))));
  D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtv_heap->GetCPUDescriptorHandleForHeapStart();
  dev->CreateRenderTargetView(rt, nullptr, rtv);

  /* The bundle only records the clear; the main list sets the target and runs it. */
  ID3D12CommandAllocator *bundle_alloc = nullptr;
  EXPECT(SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_BUNDLE, IID_PPV_ARGS(&bundle_alloc))));
  ID3D12GraphicsCommandList *bundle = nullptr;
  HRESULT hr = dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_BUNDLE, bundle_alloc, nullptr,
                                      IID_PPV_ARGS(&bundle));
  if (hr == E_NOTIMPL) {
    bundle_alloc->Release();
    rtv_heap->Release();
    readback->Release();
    rt->Release();
    CloseHandle(event);
    fence->Release();
    queue->Release();
    return kSkip;
  }
  OK(hr);
  bundle->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
  bundle->ClearRenderTargetView(rtv, kClear, 0, nullptr);
  EXPECT(SUCCEEDED(bundle->Close()));

  ID3D12CommandAllocator *alloc = nullptr;
  EXPECT(SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))));
  ID3D12GraphicsCommandList *list = nullptr;
  EXPECT(SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr,
                                          IID_PPV_ARGS(&list))));

  Transition(list, rt, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
  /* Bundles cannot set render targets themselves; the caller binds them and the
   * bundle's recorded clear lands on them. */
  list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
  list->ExecuteBundle(bundle);
  Transition(list, rt, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);

  D3D12_TEXTURE_COPY_LOCATION src = {};
  src.pResource = rt;
  src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  D3D12_TEXTURE_COPY_LOCATION dst = {};
  dst.pResource = readback;
  dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  dst.PlacedFootprint.Footprint.Width = S;
  dst.PlacedFootprint.Footprint.Height = S;
  dst.PlacedFootprint.Footprint.Depth = 1;
  dst.PlacedFootprint.Footprint.RowPitch = S * 4;
  list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);

  EXPECT(SUCCEEDED(list->Close()));
  ID3D12CommandList *lists[] = {list};
  queue->ExecuteCommandLists(1, lists);
  EXPECT(WaitIdle(queue, fence, event, &value));

  void *mapped = nullptr;
  EXPECT(SUCCEEDED(readback->Map(0, nullptr, &mapped)));
  const UINT8 *px = static_cast<const UINT8 *>(mapped);
  printf("  bundled clear produced pixel %u,%u,%u,%u\n", px[0], px[1], px[2], px[3]);
  EXPECT(px[0] > 200 && px[1] < 64 && px[2] < 64);
  readback->Unmap(0, nullptr);

  list->Release();
  alloc->Release();
  bundle->Release();
  bundle_alloc->Release();
  rtv_heap->Release();
  readback->Release();
  rt->Release();
  CloseHandle(event);
  fence->Release();
  queue->Release();
  return kOk;
}

static Res CasePipelineLibrary(ID3D12Device *dev) {
  ID3D12Device1 *dev1 = nullptr;
  OK(dev->QueryInterface(IID_PPV_ARGS(&dev1)));
  ID3D12PipelineLibrary *library = nullptr;
  HRESULT hr = dev1->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&library));
  dev1->Release();
  if (hr == E_NOTIMPL) {
    printf("  note: CreatePipelineLibrary is E_NOTIMPL\n");
    return kSkip;
  }
  OK(hr);

  ID3DBlob *vs = nullptr, *ps = nullptr;
  EXPECT(Compile(kTriHLSL, "vs_main", "vs_5_0", &vs));
  EXPECT(Compile(kTriHLSL, "ps_main", "ps_5_0", &ps));

  D3D12_GRAPHICS_PIPELINE_STATE_DESC pso_desc = {};
  pso_desc.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
  pso_desc.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
  pso_desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  pso_desc.SampleMask = UINT_MAX;
  pso_desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  pso_desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  pso_desc.RasterizerState.DepthClipEnable = TRUE;
  pso_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  pso_desc.NumRenderTargets = 1;
  pso_desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  pso_desc.SampleDesc.Count = 1;

  ID3D12PipelineState *pso = nullptr;
  hr = dev->CreateGraphicsPipelineState(&pso_desc, IID_PPV_ARGS(&pso));
  if (hr == E_NOTIMPL) {
    vs->Release();
    ps->Release();
    library->Release();
    return kSkip;
  }
  OK(hr);

  OK(library->StorePipeline(L"smoke_pso", pso));

  ID3D12PipelineState *loaded = nullptr;
  OK(library->LoadGraphicsPipeline(L"smoke_pso", &pso_desc, IID_PPV_ARGS(&loaded)));
  EXPECT(loaded == pso); /* in-memory library reuses the live object */

  SIZE_T blob_size = library->GetSerializedSize();
  EXPECT(blob_size > 0);
  printf("  serialized library size: %llu\n", (unsigned long long)blob_size);

  loaded->Release();
  pso->Release();
  vs->Release();
  ps->Release();
  library->Release();
  return kOk;
}

static Res CaseSharedHandle(ID3D12Device *dev) {
  D3D12_RESOURCE_DESC desc = Tex2DDesc(16, 16, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE);
  D3D12_HEAP_PROPERTIES default_heap = HeapProps(D3D12_HEAP_TYPE_DEFAULT);
  D3D12_HEAP_FLAGS flags = D3D12_HEAP_FLAG_SHARED;
  ID3D12Resource *res = nullptr;
  HRESULT hr = dev->CreateCommittedResource(&default_heap, flags, &desc, D3D12_RESOURCE_STATE_COMMON,
                                            nullptr, IID_PPV_ARGS(&res));
  if (hr == E_NOTIMPL) {
    printf("  note: D3D12_HEAP_FLAG_SHARED is E_NOTIMPL\n");
    return kSkip;
  }
  OK(hr);

  HANDLE handle = nullptr;
  OK(dev->CreateSharedHandle(res, nullptr, GENERIC_ALL, nullptr, &handle));
  EXPECT(handle != nullptr);

  ID3D12Resource *opened = nullptr;
  OK(dev->OpenSharedHandle(handle, IID_PPV_ARGS(&opened)));
  EXPECT(opened != nullptr);

  D3D12_RESOURCE_DESC got = opened->GetDesc();
  EXPECT(got.Width == desc.Width && got.Height == desc.Height && got.Format == desc.Format);

  CloseHandle(handle);
  opened->Release();
  res->Release();
  return kOk;
}

/* Named exports are the only path that works across processes: the opening side
 * knows nothing but the name, so everything it needs has to travel with it.
 * Both resource kinds are exercised here, in-process. */
static Res CaseSharedByName(ID3D12Device *dev) {
  const wchar_t *name = L"dxmt-smoke-shared";
  const wchar_t *buffer_name = L"dxmt-smoke-shared-buffer";

  D3D12_RESOURCE_DESC tex_desc = Tex2DDesc(16, 16, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE);
  D3D12_HEAP_PROPERTIES heap = HeapProps(D3D12_HEAP_TYPE_DEFAULT);
  ID3D12Resource *tex = nullptr;
  HRESULT hr = dev->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &tex_desc, D3D12_RESOURCE_STATE_COMMON,
                                            nullptr, IID_PPV_ARGS(&tex));
  if (hr == E_NOTIMPL) {
    printf("  note: D3D12_HEAP_FLAG_SHARED is E_NOTIMPL\n");
    return kSkip;
  }
  OK(hr);

  HANDLE tex_handle = nullptr;
  OK(dev->CreateSharedHandle(tex, nullptr, GENERIC_ALL, name, &tex_handle));

  HANDLE tex_open = nullptr;
  OK(dev->OpenSharedHandleByName(name, GENERIC_ALL, &tex_open));
  ID3D12Resource *tex_imported = nullptr;
  OK(dev->OpenSharedHandle(tex_open, IID_PPV_ARGS(&tex_imported)));
  D3D12_RESOURCE_DESC got = tex_imported->GetDesc();
  EXPECT(got.Width == tex_desc.Width && got.Height == tex_desc.Height && got.Format == tex_desc.Format);

  D3D12_RESOURCE_DESC buffer_desc = BufferDesc(65536);
  D3D12_HEAP_PROPERTIES upload = HeapProps(D3D12_HEAP_TYPE_UPLOAD);
  ID3D12Resource *buffer = nullptr;
  OK(dev->CreateCommittedResource(&upload, D3D12_HEAP_FLAG_SHARED, &buffer_desc, D3D12_RESOURCE_STATE_GENERIC_READ,
                                  nullptr, IID_PPV_ARGS(&buffer)));

  HANDLE buf_handle = nullptr;
  OK(dev->CreateSharedHandle(buffer, nullptr, GENERIC_ALL, buffer_name, &buf_handle));

  HANDLE buf_open = nullptr;
  OK(dev->OpenSharedHandleByName(buffer_name, GENERIC_ALL, &buf_open));
  ID3D12Resource *buf_imported = nullptr;
  OK(dev->OpenSharedHandle(buf_open, IID_PPV_ARGS(&buf_imported)));

  /* Both sides map the same section, so a write on one side is visible on the
   * other without any copy. */
  void *local = nullptr, *remote = nullptr;
  OK(buffer->Map(0, nullptr, &local));
  OK(buf_imported->Map(0, nullptr, &remote));
  memcpy(local, "dxmt", 5);
  EXPECT(memcmp(remote, "dxmt", 5) == 0);
  buffer->Unmap(0, nullptr);
  buf_imported->Unmap(0, nullptr);

  CloseHandle(buf_open);
  CloseHandle(tex_open);
  CloseHandle(buf_handle);
  CloseHandle(tex_handle);
  buf_imported->Release();
  tex_imported->Release();
  buffer->Release();
  tex->Release();
  return kOk;
}

static Res CaseResourceBarriers(ID3D12Device *dev) {
  ID3D12Resource *a = nullptr, *b = nullptr;
  D3D12_RESOURCE_DESC desc = BufferDesc(4096);
  D3D12_HEAP_PROPERTIES default_heap = HeapProps(D3D12_HEAP_TYPE_DEFAULT);
  OK(dev->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &desc,
                                  D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&a)));
  OK(dev->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &desc,
                                  D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&b)));

  ID3D12CommandAllocator *alloc = nullptr;
  OK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)));
  ID3D12GraphicsCommandList *list = nullptr;
  OK(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, IID_PPV_ARGS(&list)));

  Transition(list, a, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
  Transition(list, b, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
  list->CopyResource(a, b);

  /* A UAV barrier between two writes: must be accepted even though Metal has no
   * direct equivalent (we lower it to a memory barrier). */
  D3D12_RESOURCE_BARRIER uav = {};
  uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
  uav.UAV.pResource = a;
  list->ResourceBarrier(1, &uav);

  /* Aliasing barrier, D3D12-only concept. */
  D3D12_RESOURCE_BARRIER alias = {};
  alias.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
  alias.Aliasing.pResourceBefore = b;
  alias.Aliasing.pResourceAfter = a;
  list->ResourceBarrier(1, &alias);

  /* Enhanced global barrier, CL7. */
  ID3D12GraphicsCommandList7 *list7 = nullptr;
  if (SUCCEEDED(list->QueryInterface(IID_PPV_ARGS(&list7)))) {
    D3D12_GLOBAL_BARRIER gb = {D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_ACCESS_COMMON,
                               D3D12_BARRIER_ACCESS_COMMON};
    D3D12_BARRIER_GROUP group = {};
    group.Type = D3D12_BARRIER_TYPE_GLOBAL;
    group.NumBarriers = 1;
    group.pGlobalBarriers = &gb;
    list7->Barrier(1, &group);
    list7->Release();
  }

  EXPECT(SUCCEEDED(list->Close()));
  list->Release();
  alloc->Release();
  b->Release();
  a->Release();
  return kOk;
}

/* ------------------------------------------------------------------- driver */

struct CaseEntry {
  const char *name;
  Res (*fn)(ID3D12Device *);
};

int main(int argc, char **argv) {
  /* Optional case filter: `dx12_smoke timestamp` runs just that case, which makes
     it possible to repeat one flaky case without paying for the whole suite. */
  const char *filter = argc > 1 ? argv[1] : nullptr;
  printf("dxmt d3d12 smoke test\n");

  ID3D12Device *dev = nullptr;
  HRESULT hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev));
  if (FAILED(hr)) {
    printf("FATAL: D3D12CreateDevice failed hr=0x%08lx\n", (unsigned long)hr);
    return 1;
  }

  const CaseEntry cases[] = {
      {"device_interfaces", CaseDeviceInterfaces},
      {"feature_support", CaseFeatureSupport},
      {"resources", CaseResources},
      {"clear_readback", CaseClearReadback},
      {"pipeline_draw", CasePipeline},
      {"timestamp", CaseTimestamp},
      {"bundle", CaseBundle},
      {"pipeline_library", CasePipelineLibrary},
      {"shared_handle", CaseSharedHandle},
      {"shared_by_name", CaseSharedByName},
      {"resource_barriers", CaseResourceBarriers},
  };

  int pass = 0, fail = 0, skip = 0;
  for (const CaseEntry &c : cases) {
    if (filter && !strstr(c.name, filter))
      continue;
    printf("[ RUN  ] %s\n", c.name);
    Res r = c.fn(dev);
    switch (r) {
    case kOk:
      printf("[ PASS ] %s\n", c.name);
      pass++;
      break;
    case kSkip:
      printf("[ SKIP ] %s\n", c.name);
      skip++;
      break;
    case kFail:
      printf("[ FAIL ] %s\n", c.name);
      fail++;
      break;
    }
  }

  dev->Release();
  printf("\n%d passed, %d failed, %d skipped\n", pass, fail, skip);
  return fail;
}
