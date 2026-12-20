/*
 * Deterministic ALU/compute throughput probe.
 *
 * The Radiance benchmark is a good end-to-end check but a bad measuring stick:
 * its debris count is random per run, so two runs of the same build differ by
 * 15 % and no shader change can be resolved against that noise. This probe
 * removes the randomness: a fixed grid, a fixed instruction count, a fixed
 * number of dispatches, timed on the CPU around a fence wait.
 *
 * The kernel is shaped like a ray-marcher inner loop on purpose - a length()
 * (sqrt), a division and a dependent march step - because those are the
 * operations a fast-math flag actually changes (reciprocal, rsqrt, contraction).
 * Run it once normally and once with DXMT_D3D12_FAST_MATH=1 to see whether the
 * flag buys anything at all before trusting it on a real program.
 *
 * Usage: dx12_alu.exe [dispatches] [threads-per-axis]
 */

#define WIN32_LEAN_AND_MEAN
#define UNICODE

#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>

#include <cstdio>
#include <cstring>
#include <vector>

static const char *kHLSL = R"(
RWStructuredBuffer<float> outb : register(u0);

cbuffer Param : register(b0) {
  uint g_iterations;
  float3 g_pad;
};

[numthreads(64, 1, 1)]
void cs_main(uint3 tid : SV_DispatchThreadID) {
  float t = (float)tid.x * 1e-4f;
  float3 p = float3(t, t * 0.5f, 1.0f + t);
  float3 dir = normalize(float3(0.3f, 0.2f, 0.9f));
  float3 c = float3(0.1f, -0.2f, 4.0f);
  float acc = 0.0f;

  for (uint i = 0; i < g_iterations; i++) {
    p += dir * 0.25f;
    /* distance to a sphere: the sqrt + division pair a marcher is built on */
    float d = length(p - c) - 1.0f;
    acc += 1.0f / (abs(d) + 0.0625f);
    dir = normalize(dir + float3(0.001f, -0.0007f, 0.0f));
  }

  outb[tid.x] = acc;
}
)";

static D3D12_HEAP_PROPERTIES
HeapProps(D3D12_HEAP_TYPE type) {
  D3D12_HEAP_PROPERTIES props = {};
  props.Type = type;
  props.CreationNodeMask = 1;
  props.VisibleNodeMask = 1;
  return props;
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

static double
NowMs() {
  static LARGE_INTEGER freq = {};
  if (!freq.QuadPart)
    QueryPerformanceFrequency(&freq);
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  return (double)now.QuadPart * 1000.0 / (double)freq.QuadPart;
}

int
main(int argc, char **argv) {
  const UINT dispatches = argc > 1 ? (UINT)atoi(argv[1]) : 30;
  const UINT threads = argc > 2 ? (UINT)atoi(argv[2]) : 854 * 480;
  const UINT iterations = 128;
  const UINT groups = (threads + 63) / 64;

  ID3D12Device *dev = nullptr;
  HRESULT hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev));
  if (FAILED(hr)) {
    printf("D3D12CreateDevice hr=0x%08lx\n", (unsigned long)hr);
    return 1;
  }

  /* --- shader --- */
  ID3DBlob *cs_blob = nullptr, *errors = nullptr;
  hr = D3DCompile(kHLSL, strlen(kHLSL), "alu.hlsl", nullptr, nullptr, "cs_main", "cs_5_0",
                  D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &cs_blob, &errors);
  if (FAILED(hr)) {
    printf("compile failed: %.*s\n", errors ? (int)errors->GetBufferSize() : 0,
           errors ? (const char *)errors->GetBufferPointer() : "");
    return 1;
  }

  D3D12_ROOT_PARAMETER params[2] = {};
  params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  params[0].Descriptor.ShaderRegister = 0;
  params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
  params[1].Descriptor.ShaderRegister = 0;
  D3D12_ROOT_SIGNATURE_DESC rs_desc = {};
  rs_desc.NumParameters = 2;
  rs_desc.pParameters = params;
  rs_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
  ID3DBlob *rs_blob = nullptr;
  ID3D12RootSignature *rootsig = nullptr;
  D3D12SerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1, &rs_blob, &errors);
  dev->CreateRootSignature(0, rs_blob->GetBufferPointer(), rs_blob->GetBufferSize(), IID_PPV_ARGS(&rootsig));

  D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc = {};
  pso_desc.pRootSignature = rootsig;
  pso_desc.CS = {cs_blob->GetBufferPointer(), cs_blob->GetBufferSize()};
  ID3D12PipelineState *pso = nullptr;
  hr = dev->CreateComputePipelineState(&pso_desc, IID_PPV_ARGS(&pso));
  if (FAILED(hr)) {
    printf("CreateComputePipelineState hr=0x%08lx\n", (unsigned long)hr);
    return 1;
  }

  /* --- resources: a UAV buffer and a constant buffer --- */
  auto uav_desc = BufferDesc((UINT64)threads * sizeof(float));
  uav_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  ID3D12Resource *uav = nullptr;
  auto uav_heap = HeapProps(D3D12_HEAP_TYPE_DEFAULT);
  dev->CreateCommittedResource(&uav_heap, D3D12_HEAP_FLAG_NONE, &uav_desc,
                               D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&uav));

  struct Param {
    UINT iterations;
    float pad[3];
  } param = {iterations, {0, 0, 0}};

  auto cb_desc = BufferDesc(256);
  ID3D12Resource *cb = nullptr;
  void *cb_mapped = nullptr;
  auto cb_heap = HeapProps(D3D12_HEAP_TYPE_UPLOAD);
  dev->CreateCommittedResource(&cb_heap, D3D12_HEAP_FLAG_NONE, &cb_desc,
                               D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&cb));
  cb->Map(0, nullptr, &cb_mapped);
  memcpy(cb_mapped, &param, sizeof(param));

  D3D12_UNORDERED_ACCESS_VIEW_DESC uav_view = {};
  uav_view.Format = DXGI_FORMAT_UNKNOWN;
  uav_view.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
  uav_view.Buffer.NumElements = threads;
  uav_view.Buffer.StructureByteStride = sizeof(float);

  D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {};
  heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
  heap_desc.NumDescriptors = 1;
  heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
  ID3D12DescriptorHeap *heap = nullptr;
  dev->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&heap));
  dev->CreateUnorderedAccessView(uav, nullptr, &uav_view, heap->GetCPUDescriptorHandleForHeapStart());

  ID3D12CommandQueue *queue = nullptr;
  D3D12_COMMAND_QUEUE_DESC q_desc = {};
  q_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
  dev->CreateCommandQueue(&q_desc, IID_PPV_ARGS(&queue));

  ID3D12CommandAllocator *alloc = nullptr;
  dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc));
  ID3D12GraphicsCommandList *list = nullptr;
  dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, pso, IID_PPV_ARGS(&list));

  ID3D12Fence *fence = nullptr;
  dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
  HANDLE event = CreateEvent(nullptr, FALSE, FALSE, nullptr);

  list->SetDescriptorHeaps(1, &heap);
  list->SetComputeRootSignature(rootsig);
  list->SetComputeRootUnorderedAccessView(0, uav->GetGPUVirtualAddress());
  list->SetComputeRootConstantBufferView(1, cb->GetGPUVirtualAddress());
  list->SetPipelineState(pso);
  for (UINT i = 0; i < dispatches; i++)
    list->Dispatch(groups, 1, 1);
  list->Close();

  ID3D12CommandList *lists[] = {list};
  queue->ExecuteCommandLists(1, lists);
  queue->Signal(fence, 1);
  fence->SetEventOnCompletion(1, event);
  WaitForSingleObject(event, 120000);

  /* the queue is idle before the timed run, so the number is the GPU's own */
  double t0 = NowMs();
  alloc->Reset();
  list->Reset(alloc, pso);
  list->SetDescriptorHeaps(1, &heap);
  list->SetComputeRootSignature(rootsig);
  list->SetComputeRootUnorderedAccessView(0, uav->GetGPUVirtualAddress());
  list->SetComputeRootConstantBufferView(1, cb->GetGPUVirtualAddress());
  list->SetPipelineState(pso);
  for (UINT i = 0; i < dispatches; i++)
    list->Dispatch(groups, 1, 1);
  list->Close();
  queue->ExecuteCommandLists(1, lists);
  queue->Signal(fence, 2);
  fence->SetEventOnCompletion(2, event);
  if (WaitForSingleObject(event, 120000) != WAIT_OBJECT_0) {
    printf("timed run timed out\n");
    return 1;
  }
  double total_ms = NowMs() - t0;

  double per_dispatch = total_ms / dispatches;
  double per_thread_ns = per_dispatch * 1e6 / threads;
  double per_iteration_ns = per_thread_ns / iterations;
  printf(
      "ALU PROBE threads=%u iterations=%u groups=%u dispatches=%u\n"
      "  total %.1f ms, %.2f ms/dispatch, %.2f ns/thread, %.3f ns/(thread*iteration)\n",
      threads, iterations, groups, dispatches, total_ms, per_dispatch, per_thread_ns, per_iteration_ns
  );
  return 0;
}
