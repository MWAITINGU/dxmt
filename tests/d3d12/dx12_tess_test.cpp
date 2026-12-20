/*
 * Tessellation on the d3d12 backend: hull/domain shaders from HLSL through
 * D3DCompile (hs_5_0 / ds_5_0), a quad patch list, and a domain shader that maps
 * the unit square onto a disc. The disc is the evidence: a pass-through quad
 * covers the frame corners, a tessellated one does not, and the covered area
 * grows towards the true circle as the tess factor rises.
 */

#define WIN32_LEAN_AND_MEAN
#define UNICODE

#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

static int g_failed = 0;

#define CHECK(cond, ...)                                                                                               \
  do {                                                                                                                 \
    if (cond) {                                                                                                        \
      printf("  ok   ");                                                                                               \
    } else {                                                                                                           \
      printf("  FAIL ");                                                                                               \
      g_failed++;                                                                                                      \
    }                                                                                                                  \
    printf(__VA_ARGS__);                                                                                               \
    printf("\n");                                                                                                      \
  } while (0)

/* ------------------------------------------------------------- shader source */

/*
 * The disc mapping lives in the domain shader on purpose: it is evaluated once
 * per tessellated vertex, so the silhouette is a polygon whose segment count is
 * the tess factor. `EDGE`/`INSIDE` are substituted per variant.
 */
static const char *kPatchConstants = R"(
struct VSOut { float3 pos : POSITION; };

struct HSConst {
  float edges[4] : SV_TessFactor;
  float inside[2] : SV_InsideTessFactor;
};

HSConst PatchConst(InputPatch<VSOut, 4> patch) {
  HSConst o;
  o.edges[0] = o.edges[1] = o.edges[2] = o.edges[3] = FACTOR;
  o.inside[0] = o.inside[1] = FACTOR;
  return o;
}

VSOut VSMain(float3 pos : POSITION) {
  VSOut o;
  o.pos = pos;
  return o;
}

[domain("quad")]
[partitioning("fractional_odd")]
[outputtopology("triangle_cw")]
[outputcontrolpoints(4)]
[patchconstantfunc("PatchConst")]
VSOut HSMain(InputPatch<VSOut, 4> patch, uint i : SV_OutputControlPointID) {
  VSOut o;
  o.pos = patch[i].pos;
  return o;
}

struct DSOut {
  float4 pos : SV_Position;
  float2 uv : TEXCOORD0;
};

[domain("quad")]
DSOut DSMain(HSConst c, float2 uv : SV_DomainLocation, const OutputPatch<VSOut, 4> patch) {
  DSOut o;
  float3 p = lerp(lerp(patch[0].pos, patch[1].pos, uv.x), lerp(patch[2].pos, patch[3].pos, uv.x), uv.y);
  /* Map the unit square onto the unit disc by clamping the radius: everything
     outside the circle collapses onto its boundary, so the covered area is the
     disc and the frame corners stay empty. */
  float r = length(p.xy);
  float2 c2 = r > 1.0 ? p.xy / r : p.xy;
  o.pos = float4(c2, 0.0, 1.0);
  o.uv = uv;
  return o;
}

float4 PSMain(DSOut i) : SV_Target {
  /* uv spans the disc radius, so the colour proves the domain shader ran with
     interpolated domain locations rather than per-corner constants. */
  return float4(i.uv, saturate(1.0 - length(i.uv * 2.0 - 1.0)), 1.0);
}
)";

/* A plain full-frame quad, used to prove the coverage measurement itself works. */
static const char *kPlainHLSL = R"(
struct VSOut { float4 pos : SV_Position; };

VSOut VSMain(float3 pos : POSITION) {
  VSOut o;
  o.pos = float4(pos.xy, 0.0, 1.0);
  return o;
}

float4 PSMain(VSOut i) : SV_Target {
  return float4(0.2, 0.6, 0.9, 1.0);
}
)";

/* ------------------------------------------------------------------- helpers */

static D3D12_HEAP_PROPERTIES HeapProps(D3D12_HEAP_TYPE type) {
  D3D12_HEAP_PROPERTIES p = {};
  p.Type = type;
  p.CreationNodeMask = 1;
  p.VisibleNodeMask = 1;
  return p;
}

static D3D12_RESOURCE_DESC Tex2DDesc(UINT64 w, UINT h, DXGI_FORMAT f, D3D12_RESOURCE_FLAGS flags) {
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
                       D3D12_RESOURCE_STATES after) {
  D3D12_RESOURCE_BARRIER b = {};
  b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  b.Transition.pResource = res;
  b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
  b.Transition.StateBefore = before;
  b.Transition.StateAfter = after;
  list->ResourceBarrier(1, &b);
}

static bool Compile(const char *source, const char *entry, const char *target, ID3DBlob **out) {
  ID3DBlob *errors = nullptr;
  HRESULT hr = D3DCompile(source, strlen(source), "tess.hlsl", nullptr, nullptr, entry, target,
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

/* The HS source with FACTOR replaced, so one template covers every tess factor. */
static std::string WithFactor(const char *source, int factor) {
  std::string s(source);
  std::string needle = "FACTOR";
  for (auto at = s.find(needle); at != std::string::npos; at = s.find(needle, at)) {
    s.replace(at, needle.size(), std::to_string(factor));
    at += 1;
  }
  return s;
}

static int g_checks_failed = 0;

static bool WaitIdle(ID3D12CommandQueue *queue, ID3D12Fence *fence, HANDLE event, UINT64 *value) {
  (*value)++;
  if (FAILED(queue->Signal(fence, *value)))
    return false;
  if (fence->GetCompletedValue() < *value) {
    if (FAILED(fence->SetEventOnCompletion(*value, event)))
      return false;
    return WaitForSingleObject(event, 20000) == WAIT_OBJECT_0;
  }
  return true;
}

/* ------------------------------------------------------------------ the pass */

struct PassResult {
  bool pipeline_created = false;
  double coverage = 0.0;   /* fraction of pixels with any non-zero channel */
  float center[4] = {};    /* centre texel, straight RGBA8 */
  float corner[4] = {};    /* top-left texel */
  bool read_ok = false;
};

/*
 * One draw into a fresh 256x256 target, read back and summarised.
 *
 * `tess_factor > 0` builds the hull/domain pipeline and draws a 4-control-point
 * patch list; `tess_factor == 0` builds the plain pipeline and draws two
 * triangles covering the same frame, which only exists to validate the metric.
 */
static PassResult
RunPass(ID3D12Device *dev, ID3D12CommandQueue *queue, ID3D12Fence *fence, HANDLE event, UINT64 *value, int tess_factor) {
  const UINT S = 256;
  const UINT row_pitch = (S * 4 + 255) & ~255u;
  PassResult result;

  auto default_heap = HeapProps(D3D12_HEAP_TYPE_DEFAULT);
  auto upload_heap = HeapProps(D3D12_HEAP_TYPE_UPLOAD);
  ID3D12Resource *target = nullptr;
  auto rt_desc = Tex2DDesc(S, S, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
  if (FAILED(dev->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &rt_desc,
                                          D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&target)))) {
    printf("  create target failed\n");
    return result;
  }

  ID3D12Resource *readback = nullptr;
  auto rb_desc = BufferDesc((UINT64)row_pitch * S);
  auto rb_heap = HeapProps(D3D12_HEAP_TYPE_READBACK);
  if (FAILED(dev->CreateCommittedResource(&rb_heap, D3D12_HEAP_FLAG_NONE, &rb_desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                          nullptr, IID_PPV_ARGS(&readback)))) {
    printf("  create readback failed\n");
    target->Release();
    return result;
  }

  ID3D12DescriptorHeap *rtv_heap = nullptr;
  D3D12_DESCRIPTOR_HEAP_DESC rhd = {};
  rhd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
  rhd.NumDescriptors = 1;
  if (FAILED(dev->CreateDescriptorHeap(&rhd, IID_PPV_ARGS(&rtv_heap)))) {
    printf("  create rtv heap failed\n");
    readback->Release();
    target->Release();
    return result;
  }
  D3D12_RENDER_TARGET_VIEW_DESC rtvd = {};
  rtvd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  rtvd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
  dev->CreateRenderTargetView(target, &rtvd, rtv_heap->GetCPUDescriptorHandleForHeapStart());

  /* An empty root signature: the shaders need no resources, only the pipeline. */
  ID3D12RootSignature *root = nullptr;
  D3D12_ROOT_SIGNATURE_DESC rsd = {};
  rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
  ID3DBlob *rs_blob = nullptr, *rs_err = nullptr;
  if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rs_blob, &rs_err)) ||
      FAILED(dev->CreateRootSignature(0, rs_blob->GetBufferPointer(), rs_blob->GetBufferSize(), IID_PPV_ARGS(&root)))) {
    printf("  empty root signature failed\n");
    if (rs_err)
      rs_err->Release();
    rtv_heap->Release();
    readback->Release();
    target->Release();
    return result;
  }
  rs_blob->Release();
  if (rs_err)
    rs_err->Release();

  /* Two triangles for the plain variant, four control points for the patch. */
  float corners[4][3] = {{-1.0f, -1.0f, 0.0f}, {1.0f, -1.0f, 0.0f}, {-1.0f, 1.0f, 0.0f}, {1.0f, 1.0f, 0.0f}};
  unsigned short plain_indices[6] = {0, 1, 2, 2, 1, 3};

  struct Vtx {
    float pos[3];
  };
  Vtx verts[4];
  for (int i = 0; i < 4; i++)
    memcpy(verts[i].pos, corners[i], sizeof(corners[i]));

  ID3D12Resource *vb = nullptr;
  auto vbb = BufferDesc(sizeof(verts));
  if (FAILED(dev->CreateCommittedResource(&upload_heap, D3D12_HEAP_FLAG_NONE, &vbb,
                                          D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&vb)))) {
    printf("  create vertex buffer failed\n");
    root->Release();
    rtv_heap->Release();
    readback->Release();
    target->Release();
    return result;
  }
  void *mapped = nullptr;
  vb->Map(0, nullptr, &mapped);
  memcpy(mapped, verts, sizeof(verts));
  vb->Unmap(0, nullptr);

  ID3D12Resource *ib = nullptr;
  auto ibb = BufferDesc(sizeof(plain_indices));
  if (FAILED(dev->CreateCommittedResource(&upload_heap, D3D12_HEAP_FLAG_NONE, &ibb,
                                          D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&ib)))) {
    printf("  create index buffer failed\n");
    vb->Release();
    root->Release();
    rtv_heap->Release();
    readback->Release();
    target->Release();
    return result;
  }
  ib->Map(0, nullptr, &mapped);
  memcpy(mapped, plain_indices, sizeof(plain_indices));
  ib->Unmap(0, nullptr);

  ID3D12PipelineState *pso = nullptr;
  D3D12_INPUT_ELEMENT_DESC layout[] = {{"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0,
                                        D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
  ID3DBlob *vs_blob = nullptr, *ps_blob = nullptr, *hs_blob = nullptr, *ds_blob = nullptr;
  bool compiled = false;

  if (tess_factor > 0) {
    /* Every stage compiles from the substituted source: the patch constant
       function lives in the same text, so an unsubstituted FACTOR would fail
       even in the stages that never call it. */
    auto hs_source = WithFactor(kPatchConstants, tess_factor);
    compiled = Compile(hs_source.c_str(), "VSMain", "vs_5_0", &vs_blob) &&
               Compile(hs_source.c_str(), "PSMain", "ps_5_0", &ps_blob) &&
               Compile(hs_source.c_str(), "HSMain", "hs_5_0", &hs_blob) &&
               Compile(hs_source.c_str(), "DSMain", "ds_5_0", &ds_blob);
  } else {
    compiled = Compile(kPlainHLSL, "VSMain", "vs_5_0", &vs_blob) && Compile(kPlainHLSL, "PSMain", "ps_5_0", &ps_blob);
  }
  if (!compiled) {
    if (vs_blob) vs_blob->Release();
    if (ps_blob) ps_blob->Release();
    if (hs_blob) hs_blob->Release();
    if (ds_blob) ds_blob->Release();
    ib->Release();
    vb->Release();
    root->Release();
    rtv_heap->Release();
    readback->Release();
    target->Release();
    return result;
  }

  D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
  pd.pRootSignature = root;
  pd.VS = {vs_blob->GetBufferPointer(), vs_blob->GetBufferSize()};
  pd.PS = {ps_blob->GetBufferPointer(), ps_blob->GetBufferSize()};
  if (hs_blob)
    pd.HS = {hs_blob->GetBufferPointer(), hs_blob->GetBufferSize()};
  if (ds_blob)
    pd.DS = {ds_blob->GetBufferPointer(), ds_blob->GetBufferSize()};
  pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  pd.SampleMask = UINT_MAX;
  pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  pd.RasterizerState.DepthClipEnable = TRUE;
  pd.PrimitiveTopologyType =
      tess_factor > 0 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  pd.NumRenderTargets = 1;
  pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  pd.SampleDesc.Count = 1;
  pd.InputLayout = {layout, 1};

  HRESULT hr = dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso));
  vs_blob->Release();
  ps_blob->Release();
  if (hs_blob)
    hs_blob->Release();
  if (ds_blob)
    ds_blob->Release();
  if (FAILED(hr)) {
    printf("  CreateGraphicsPipelineState(tess factor %d) hr=0x%08lx\n", tess_factor, (unsigned long)hr);
    ib->Release();
    vb->Release();
    root->Release();
    rtv_heap->Release();
    readback->Release();
    target->Release();
    return result;
  }
  result.pipeline_created = true;

  ID3D12CommandAllocator *alloc = nullptr;
  ID3D12GraphicsCommandList *list = nullptr;
  dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc));
  dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, IID_PPV_ARGS(&list));

  const float clear[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  auto rtv = rtv_heap->GetCPUDescriptorHandleForHeapStart();
  list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
  list->ClearRenderTargetView(rtv, clear, 0, nullptr);
  list->SetGraphicsRootSignature(root);
  list->SetPipelineState(pso);
  D3D12_VERTEX_BUFFER_VIEW vbv = {vb->GetGPUVirtualAddress(), sizeof(verts), sizeof(Vtx)};
  list->IASetVertexBuffers(0, 1, &vbv);
  list->IASetPrimitiveTopology(tess_factor > 0 ? D3D_PRIMITIVE_TOPOLOGY_4_CONTROL_POINT_PATCHLIST
                                              : D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  if (tess_factor > 0) {
    list->DrawInstanced(4, 1, 0, 0);
  } else {
    D3D12_INDEX_BUFFER_VIEW ibv = {ib->GetGPUVirtualAddress(), sizeof(plain_indices), DXGI_FORMAT_R16_UINT};
    list->IASetIndexBuffer(&ibv);
    list->DrawIndexedInstanced(6, 1, 0, 0, 0);
  }

  Transition(list, target, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
  D3D12_TEXTURE_COPY_LOCATION dst = {};
  dst.pResource = readback;
  dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  dst.PlacedFootprint.Footprint.Width = S;
  dst.PlacedFootprint.Footprint.Height = S;
  dst.PlacedFootprint.Footprint.Depth = 1;
  dst.PlacedFootprint.Footprint.RowPitch = row_pitch;
  D3D12_TEXTURE_COPY_LOCATION src = {};
  src.pResource = target;
  src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  src.SubresourceIndex = 0;
  list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);

  list->Close();
  ID3D12CommandList *lists[] = {list};
  queue->ExecuteCommandLists(1, lists);
  if (!WaitIdle(queue, fence, event, value)) {
    printf("  fence wait failed\n");
  } else {
    void *data = nullptr;
    if (SUCCEEDED(readback->Map(0, nullptr, &data))) {
      const uint8_t *pixels = static_cast<const uint8_t *>(data);
      size_t covered = 0;
      for (UINT y = 0; y < S; y++) {
        const uint8_t *row = pixels + (size_t)y * row_pitch;
        for (UINT x = 0; x < S; x++) {
          const uint8_t *px = row + x * 4;
          if (px[0] | px[1] | px[2])
            covered++;
        }
      }
      result.coverage = (double)covered / (double)(S * S);
      const uint8_t *center = pixels + (size_t)(S / 2) * row_pitch + (S / 2) * 4;
      const uint8_t *corner = pixels;
      for (int c = 0; c < 4; c++) {
        result.center[c] = center[c] / 255.0f;
        result.corner[c] = corner[c] / 255.0f;
      }
      result.read_ok = true;
      readback->Unmap(0, nullptr);
    } else {
      printf("  readback map failed\n");
    }
  }

  list->Release();
  alloc->Release();
  pso->Release();
  ib->Release();
  vb->Release();
  root->Release();
  rtv_heap->Release();
  readback->Release();
  target->Release();
  return result;
}

int main() {
  printf("dxmt d3d12 tessellation test\n");

  ID3D12Device *dev = nullptr;
  HRESULT hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev));
  if (FAILED(hr)) {
    printf("FATAL: D3D12CreateDevice failed hr=0x%08lx\n", (unsigned long)hr);
    return 1;
  }
  D3D12_FEATURE_DATA_D3D12_OPTIONS1 o1 = {};
  if (SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &o1, sizeof(o1))))
    printf("  tessellation: the backend reports OPTIONS1.TiledResources, no tess capability flag exists\n");

  ID3D12CommandQueue *queue = nullptr;
  D3D12_COMMAND_QUEUE_DESC qd = {};
  qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
  hr = dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue));
  if (FAILED(hr)) {
    printf("FATAL: CreateCommandQueue hr=0x%08lx\n", (unsigned long)hr);
    return 1;
  }
  ID3D12Fence *fence = nullptr;
  if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
    printf("FATAL: CreateFence failed\n");
    return 1;
  }
  HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  UINT64 value = 0;

  /* The metric itself first: a plain quad must report full coverage. */
  auto plain = RunPass(dev, queue, fence, event, &value, 0);
  CHECK(plain.pipeline_created, "plain VS/PS pipeline was created");
  CHECK(plain.read_ok && plain.coverage > 0.99, "plain quad covers the frame (%.3f)", plain.coverage);

  auto coarse = RunPass(dev, queue, fence, event, &value, 2);
  CHECK(coarse.pipeline_created, "hull/domain pipeline was created (tess factor 2)");

  auto fine = RunPass(dev, queue, fence, event, &value, 16);
  CHECK(fine.pipeline_created, "hull/domain pipeline was created (tess factor 16)");

  if (coarse.read_ok && fine.read_ok) {
    printf("  coverage: factor 2 = %.3f, factor 16 = %.3f (a circle is %.3f)\n", coarse.coverage, fine.coverage,
           0.7853981633974483);
    CHECK(fine.coverage > 0.70 && fine.coverage < 0.86, "the patch renders as a disc, not the full frame (%.3f)",
          fine.coverage);
    CHECK(fine.corner[0] + fine.corner[1] + fine.corner[2] < 0.02f, "frame corners stay empty (domain shader mapped "
                                                                    "the square onto a disc)");
    CHECK(fine.coverage > coarse.coverage + 0.01,
          "a finer tess factor approximates the circle better (%.3f > %.3f)", fine.coverage, coarse.coverage);
    CHECK(fabsf(fine.center[0] - 0.5f) < 0.06f && fabsf(fine.center[1] - 0.5f) < 0.06f,
          "the domain location is interpolated at the centre (uv %.3f %.3f)", fine.center[0], fine.center[1]);
  } else {
    CHECK(false, "tessellation readback did not complete");
  }

  CloseHandle(event);
  fence->Release();
  queue->Release();
  dev->Release();

  printf("\n%d checks, %d failed\n", 8, g_failed);
  printf("%s\n", g_failed == 0 ? "TESSELLATION TEST PASSED" : "TESSELLATION TEST FAILED");
  return g_failed;
}
