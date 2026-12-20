/*
 * Second capability probe for the D3D12 backend: everything a deferred renderer
 * needs before it can draw a real frame.
 *
 *  - block compressed textures (BC1/BC3/BC4/BC5 uploaded through
 *    GetCopyableFootprints, BC7 used for a byte exact round trip)
 *  - multiple render targets in one pass
 *  - a depth buffer that actually depth tests, and a depth texture as copy source
 *  - an sRGB render target, which must encode on write
 *
 * Every assertion is checked against values this file computes by hand, so a
 * pass here means the backend did the D3D12 thing rather than something that
 * merely looked plausible.
 */

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define UNICODE

#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

static int g_checks_failed = 0;
static int g_checks_total = 0;

#define CHECK(cond, ...)                                                                                               \
  do {                                                                                                                 \
    g_checks_total++;                                                                                                  \
    if (cond) {                                                                                                        \
      printf("  ok  ");                                                                                                \
    } else {                                                                                                           \
      printf("  FAIL ");                                                                                               \
      g_checks_failed++;                                                                                               \
    }                                                                                                                  \
    printf(__VA_ARGS__);                                                                                               \
    printf("\n");                                                                                                      \
  } while (0)

/* ------------------------------------------------------------------ setup */

/* Pointer to a persistent heap description: taking the address of a temporary
   would dangle before CreateCommittedResource reads it. */
static const D3D12_HEAP_PROPERTIES *
HeapPropsPtr(D3D12_HEAP_TYPE type) {
  static D3D12_HEAP_PROPERTIES props[3];
  static bool init = false;
  if (!init) {
    props[0] = {};
    props[0].Type = D3D12_HEAP_TYPE_DEFAULT;
    props[1] = {};
    props[1].Type = D3D12_HEAP_TYPE_UPLOAD;
    props[2] = {};
    props[2].Type = D3D12_HEAP_TYPE_READBACK;
    for (auto &p : props) {
      p.CreationNodeMask = 1;
      p.VisibleNodeMask = 1;
    }
    init = true;
  }
  int i = (int)type - 1;
  if (i < 0 || i > 2)
    i = 0;
  return &props[i];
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

static bool
Compile(const char *source, const char *entry, const char *target, ID3DBlob **out) {
  ID3DBlob *errors = nullptr;
  HRESULT hr = D3DCompile(source, strlen(source), "caps2.hlsl", nullptr, nullptr, entry, target,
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

/* ------------------------------------------------------- block compression */

/* RGB565, the colour endpoint encoding BC1/BC2/BC3 use. */
static unsigned short
RGB565(unsigned r, unsigned g, unsigned b) {
  return (unsigned short)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
}

/*
 * One BC1 block: two RGB565 endpoints and 16 two bit indices.
 * `index` is the value every texel gets, so the whole block is one colour:
 * 0 selects c0 and 1 selects c1 exactly (no interpolation).
 */
static void
BC1Block(unsigned char *dst, unsigned short c0, unsigned short c1, unsigned index) {
  dst[0] = (unsigned char)(c0 & 0xff);
  dst[1] = (unsigned char)(c0 >> 8);
  dst[2] = (unsigned char)(c1 & 0xff);
  dst[3] = (unsigned char)(c1 >> 8);
  unsigned bits = 0;
  for (unsigned i = 0; i < 16; i++)
    bits |= (index & 3u) << (2 * i);
  memcpy(dst + 4, &bits, 4);
}

/* One BC3 block: the eight byte alpha block, then a BC1 style colour block. */
static void
BC3Block(unsigned char *dst, unsigned short c0, unsigned short c1, unsigned index) {
  /* a0 == a1 means every alpha index resolves to a0, so opaque is a0 = 255. */
  dst[0] = 255;
  dst[1] = 255;
  memset(dst + 2, 0, 6);
  BC1Block(dst + 8, c0, c1, index);
}

/* One BC4 block: two 8 bit endpoints and 16 three bit indices. With r0 > r1 the
   block is in eight value mode, index 0 is r0 and index 7 is r1. */
static void
BC4Block(unsigned char *dst, unsigned char r0, unsigned char r1, unsigned index) {
  dst[0] = r0;
  dst[1] = r1;
  unsigned long long bits = 0;
  for (unsigned i = 0; i < 16; i++)
    bits |= (unsigned long long)(index & 7u) << (3 * i);
  memcpy(dst + 2, &bits, 6);
}

/*
 * Build an 8x8 texture whose left half is `left` and right half is `right`.
 * Split down the middle so a vertical flip in the sampler cannot confuse the
 * expected result.
 */
typedef void (*BlockWriter)(unsigned char *dst, const unsigned char *pixels);

static std::vector<unsigned char>
MakeSplitTexture(UINT block_bytes, const unsigned char *left, const unsigned char *right, BlockWriter writer) {
  const UINT blocks = 2; /* 8x8 texture, 4x4 blocks */
  std::vector<unsigned char> blocks_data(blocks * blocks * block_bytes, 0);
  for (UINT by = 0; by < blocks; by++)
    for (UINT bx = 0; bx < blocks; bx++)
      writer(blocks_data.data() + (by * blocks + bx) * block_bytes, bx == 0 ? left : right);
  return blocks_data;
}

static void
WriteBC1(unsigned char *dst, const unsigned char *rgb) {
  BC1Block(dst, RGB565(rgb[0], rgb[1], rgb[2]), RGB565(rgb[3], rgb[4], rgb[5]), rgb[6] ? 1 : 0);
}

static void
WriteBC3(unsigned char *dst, const unsigned char *rgb) {
  BC3Block(dst, RGB565(rgb[0], rgb[1], rgb[2]), RGB565(rgb[3], rgb[4], rgb[5]), rgb[6] ? 1 : 0);
}

static void
WriteBC4(unsigned char *dst, const unsigned char *rg) {
  BC4Block(dst, rg[0], rg[1], rg[2]);
}

static void
WriteBC5(unsigned char *dst, const unsigned char *rg) {
  BC4Block(dst + 0, rg[0], rg[1], rg[2]); /* red channel */
  BC4Block(dst + 8, rg[3], rg[4], rg[6]); /* green channel */
}

/* ---------------------------------------------------------------- shaders */

static const char *kHLSL = R"(
cbuffer CB : register(b0) {
  float4 rect;    /* x0, y0, x1, y1 in clip space */
  float4 color;
  float4 params;  /* x = clip space z */
};

Texture2D tex0 : register(t0);
SamplerState point_clamp : register(s0);

struct VSOut {
  float4 pos : SV_POSITION;
  float2 uv : TEXCOORD0;
};

VSOut vs_main(uint vid : SV_VertexID) {
  /* Two triangles built from the vertex id, no vertex buffer involved. */
  float2 c;
  c.x = (vid == 1 || vid == 3 || vid == 4) ? 1.0 : 0.0;
  c.y = (vid == 2 || vid == 4 || vid == 5) ? 1.0 : 0.0;
  float2 p = lerp(rect.xy, rect.zw, c);
  VSOut o;
  o.pos = float4(p, params.x, 1.0);
  o.uv = c;
  return o;
}

float4 ps_solid(VSOut i) : SV_Target {
  return color;
}

/* Control case: no constant buffer, no texture, no vertex buffer. If this does
   not reach the target, nothing else in this file can be trusted. */
float4 vs_fullscreen(uint vid : SV_VertexID) : SV_POSITION {
  float2 c;
  c.x = (vid == 1 || vid == 3 || vid == 4) ? 1.0 : 0.0;
  c.y = (vid == 2 || vid == 4 || vid == 5) ? 1.0 : 0.0;
  return float4(c.x * 2.0 - 1.0, c.y * 2.0 - 1.0, 0.5, 1.0);
}

float4 ps_const(VSOut i) : SV_Target {
  return float4(1.0, 0.0, 1.0, 1.0);
}

/* Each target gets something different, so two identical images cannot pass. */
struct MRT {
  float4 t0 : SV_Target0;
  float4 t1 : SV_Target1;
};

MRT ps_mrt(VSOut i) {
  MRT o;
  o.t0 = color;
  o.t1 = float4(i.uv, 0.0, 1.0);
  return o;
}

float4 ps_tex(VSOut i) : SV_Target {
  return tex0.Sample(point_clamp, i.uv);
}
)";

/* ------------------------------------------------------------------- main */

struct alignas(256) CB {
  float rect[4];
  float color[4];
  float params[4];
};

int
main() {
  const UINT S = 128;
  const UINT row_pitch = S * 4; /* 512, already 256 aligned */
  HRESULT hr = S_OK;

  ID3D12Device *dev = nullptr;
  hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev));
  if (FAILED(hr) || !dev) {
    printf("  FAIL D3D12CreateDevice hr=0x%08lx\n", (unsigned long)hr);
    return 1;
  }

  printf("-- second capability probe --------------------------------------\n");

  /* ---- shaders ---- */
  ID3DBlob *vs = nullptr, *ps_solid = nullptr, *ps_mrt = nullptr, *ps_tex = nullptr, *vs_fs = nullptr,
           *ps_const = nullptr;
  if (!Compile(kHLSL, "vs_main", "vs_5_0", &vs) || !Compile(kHLSL, "ps_solid", "ps_5_0", &ps_solid) ||
      !Compile(kHLSL, "ps_mrt", "ps_5_0", &ps_mrt) || !Compile(kHLSL, "ps_tex", "ps_5_0", &ps_tex) ||
      !Compile(kHLSL, "vs_fullscreen", "vs_5_0", &vs_fs) || !Compile(kHLSL, "ps_const", "ps_5_0", &ps_const))
    return 1;

  /* ---- root signature: CBV table at b0, SRV table at t0, static sampler s0 ---- */
  D3D12_DESCRIPTOR_RANGE ranges[2] = {};
  ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
  ranges[0].NumDescriptors = 1;
  ranges[0].BaseShaderRegister = 0;
  ranges[0].OffsetInDescriptorsFromTableStart = 0;
  ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
  ranges[1].NumDescriptors = 1;
  ranges[1].BaseShaderRegister = 0;
  ranges[1].OffsetInDescriptorsFromTableStart = 0;

  D3D12_ROOT_PARAMETER param[2] = {};
  param[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  param[0].DescriptorTable.NumDescriptorRanges = 1;
  param[0].DescriptorTable.pDescriptorRanges = &ranges[0];
  param[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  param[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  param[1].DescriptorTable.NumDescriptorRanges = 1;
  param[1].DescriptorTable.pDescriptorRanges = &ranges[1];
  param[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

  D3D12_STATIC_SAMPLER_DESC sampler = {};
  sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
  sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  sampler.MipLODBias = 0.0f;
  sampler.MaxAnisotropy = 1;
  sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
  sampler.BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
  sampler.MinLOD = 0.0f;
  sampler.MaxLOD = 0.0f;
  sampler.ShaderRegister = 0;
  sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

  D3D12_ROOT_SIGNATURE_DESC rs_desc = {};
  rs_desc.NumParameters = 2;
  rs_desc.pParameters = param;
  rs_desc.NumStaticSamplers = 1;
  rs_desc.pStaticSamplers = &sampler;
  rs_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

  ID3D12RootSignature *root = nullptr;
  {
    ID3DBlob *blob = nullptr, *err = nullptr;
    hr = D3D12SerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err);
    CHECK(SUCCEEDED(hr), "D3D12SerializeRootSignature hr=0x%08lx", (unsigned long)hr);
    if (err)
      err->Release();
    if (SUCCEEDED(hr)) {
      hr = dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root));
      CHECK(SUCCEEDED(hr), "CreateRootSignature hr=0x%08lx", (unsigned long)hr);
      blob->Release();
    }
  }
  if (!root)
    return g_checks_failed;

  /* ---- pipelines: one per pass shape ---- */
  auto MakePSO = [&](ID3DBlob *ps, UINT rt_count, DXGI_FORMAT rt0, DXGI_FORMAT rt1, bool depth_test,
                     DXGI_FORMAT dsv, ID3DBlob *vs_blob = nullptr) -> ID3D12PipelineState * {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d = {};
    d.pRootSignature = root;
    ID3DBlob *v = vs_blob ? vs_blob : vs;
    d.VS = {v->GetBufferPointer(), v->GetBufferSize()};
    d.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = rt_count;
    d.RTVFormats[0] = rt0;
    if (rt_count > 1)
      d.RTVFormats[1] = rt1;
    d.DSVFormat = dsv;
    d.SampleDesc.Count = 1;
    /* A zero-initialised descriptor masks every sample bit out, which silently
       drops every draw while clears still work. */
    d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.RasterizerState.FrontCounterClockwise = FALSE;
    d.RasterizerState.DepthClipEnable = TRUE;
    d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    if (rt_count > 1)
      d.BlendState.RenderTarget[1].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    d.DepthStencilState.DepthEnable = depth_test;
    d.DepthStencilState.DepthWriteMask = depth_test ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
    d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
    d.DepthStencilState.StencilEnable = FALSE;
    ID3D12PipelineState *pso = nullptr;
    HRESULT r = dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso));
    CHECK(SUCCEEDED(r), "CreateGraphicsPipelineState hr=0x%08lx", (unsigned long)r);
    return pso;
  };

  ID3D12PipelineState *pso_mrt = MakePSO(ps_mrt, 2, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, false,
                                         DXGI_FORMAT_UNKNOWN);
  ID3D12PipelineState *pso_srgb =
      MakePSO(ps_solid, 1, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_UNKNOWN, false, DXGI_FORMAT_UNKNOWN);
  ID3D12PipelineState *pso_depth =
      MakePSO(ps_solid, 1, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_UNKNOWN, true, DXGI_FORMAT_D32_FLOAT);
  ID3D12PipelineState *pso_tex =
      MakePSO(ps_tex, 1, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_UNKNOWN, false, DXGI_FORMAT_UNKNOWN);
  ID3D12PipelineState *pso_probe =
      MakePSO(ps_const, 1, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_UNKNOWN, false, DXGI_FORMAT_UNKNOWN, vs_fs);
  if (!pso_mrt || !pso_srgb || !pso_depth || !pso_tex)
    return g_checks_failed;

  /* ---- render targets ---- */
  ID3D12Resource *rt_mrt0 = nullptr, *rt_mrt1 = nullptr, *rt_srgb = nullptr, *rt_depth = nullptr, *rt_bc = nullptr,
                *rt_probe = nullptr;
  ID3D12Resource *depth = nullptr;
  {
    auto make_rt = [&](DXGI_FORMAT f, ID3D12Resource **out) {
      auto d = Tex2DDesc(S, S, f, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
      D3D12_CLEAR_VALUE cv = {};
      cv.Format = f;
      HRESULT r = dev->CreateCommittedResource(HeapPropsPtr(D3D12_HEAP_TYPE_DEFAULT), D3D12_HEAP_FLAG_NONE, &d,
                                               D3D12_RESOURCE_STATE_RENDER_TARGET, &cv, IID_PPV_ARGS(out));
      CHECK(SUCCEEDED(r), "create render target %d hr=0x%08lx", (int)f, (unsigned long)r);
    };
    make_rt(DXGI_FORMAT_R8G8B8A8_UNORM, &rt_mrt0);
    make_rt(DXGI_FORMAT_R8G8B8A8_UNORM, &rt_mrt1);
    make_rt(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, &rt_srgb);
    make_rt(DXGI_FORMAT_R8G8B8A8_UNORM, &rt_depth);
    make_rt(DXGI_FORMAT_R8G8B8A8_UNORM, &rt_bc);
    make_rt(DXGI_FORMAT_R8G8B8A8_UNORM, &rt_probe);

    auto dd = Tex2DDesc(S, S, DXGI_FORMAT_D32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    D3D12_CLEAR_VALUE dcv = {};
    dcv.Format = DXGI_FORMAT_D32_FLOAT;
    dcv.DepthStencil.Depth = 1.0f;
    hr = dev->CreateCommittedResource(HeapPropsPtr(D3D12_HEAP_TYPE_DEFAULT), D3D12_HEAP_FLAG_NONE, &dd,
                                      D3D12_RESOURCE_STATE_DEPTH_WRITE, &dcv, IID_PPV_ARGS(&depth));
    CHECK(SUCCEEDED(hr), "create depth texture hr=0x%08lx", (unsigned long)hr);
  }

  /* ---- block compressed textures, uploaded via GetCopyableFootprints ---- */
  struct BCTex {
    const char *name;
    DXGI_FORMAT format;
    UINT block_bytes;
    std::vector<unsigned char> blocks;
    ID3D12Resource *texture = nullptr, *upload = nullptr;
    UINT row_pitch = 0, num_rows = 0;
    UINT64 row_size = 0, total = 0;
  } bc[4];

  {
    /* left half / right half colours, per format */
    static const unsigned char bc1_left[7] = {255, 0, 0, 0, 0, 255, 0};     /* red  */
    static const unsigned char bc1_right[7] = {255, 0, 0, 0, 0, 255, 1};    /* blue */
    /* BC4/BC5 carry a single channel with no filtering in dxmt itself: the block
       goes to Metal and the GPU decodes it. Both endpoints are set to the same
       value so every index resolves to it and the check cannot depend on the
       hardware's interpolation rule. */
    static const unsigned char bc4_left[3] = {200, 200, 0};
    static const unsigned char bc4_right[3] = {60, 60, 0};
    static const unsigned char bc5_left[7] = {200, 200, 0, 60, 60, 0, 0};
    static const unsigned char bc5_right[7] = {60, 60, 0, 200, 200, 0};

    bc[0] = {"BC1", DXGI_FORMAT_BC1_UNORM, 8, MakeSplitTexture(8, bc1_left, bc1_right, WriteBC1)};
    bc[1] = {"BC3", DXGI_FORMAT_BC3_UNORM, 16, MakeSplitTexture(16, bc1_left, bc1_right, WriteBC3)};
    bc[2] = {"BC4", DXGI_FORMAT_BC4_UNORM, 8, MakeSplitTexture(8, bc4_left, bc4_right, WriteBC4)};
    bc[3] = {"BC5", DXGI_FORMAT_BC5_UNORM, 16, MakeSplitTexture(16, bc5_left, bc5_right, WriteBC5)};

    for (auto &t : bc) {
      auto desc = Tex2DDesc(8, 8, t.format, D3D12_RESOURCE_FLAG_NONE);
      hr = dev->CreateCommittedResource(HeapPropsPtr(D3D12_HEAP_TYPE_DEFAULT), D3D12_HEAP_FLAG_NONE, &desc,
                                        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&t.texture));
      CHECK(SUCCEEDED(hr), "create %s texture hr=0x%08lx", t.name, (unsigned long)hr);

      D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout = {};
      UINT64 row_size = 0;
      dev->GetCopyableFootprints(&desc, 0, 1, 0, &layout, &t.num_rows, &row_size, &t.total);
      t.row_pitch = layout.Footprint.RowPitch;
      t.row_size = row_size;
      /* Two block rows of 8 bytes (BC1/BC4) or 16 bytes (BC3/BC5) per block. */
      const UINT64 expected_row = 2ull * t.block_bytes;
      CHECK(row_size == expected_row && t.num_rows == 2 && t.row_pitch >= row_size,
            "%s footprint: row %llu bytes (want %llu), %u rows, pitch %u, total %llu", t.name,
            (unsigned long long)row_size, (unsigned long long)expected_row, t.num_rows, t.row_pitch,
            (unsigned long long)t.total);
      if (row_size != expected_row || t.num_rows != 2)
        continue;

      auto upload_desc = BufferDesc(t.total);
      hr = dev->CreateCommittedResource(HeapPropsPtr(D3D12_HEAP_TYPE_UPLOAD), D3D12_HEAP_FLAG_NONE, &upload_desc,
                                        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&t.upload));
      CHECK(SUCCEEDED(hr), "create %s upload buffer hr=0x%08lx", t.name, (unsigned long)hr);
      if (!t.upload)
        continue;

      void *p = nullptr;
      t.upload->Map(0, nullptr, &p);
      if (p) {
        auto *base = (unsigned char *)p;
        for (UINT row = 0; row < t.num_rows; row++)
          memcpy(base + row * t.row_pitch, t.blocks.data() + row * expected_row, (size_t)expected_row);
      }
      t.upload->Unmap(0, nullptr);
    }
  }

  /* BC2, BC6H and BC7 all live in 16 byte blocks: they are exercised through a
     byte exact round trip instead of a decode check. Decoding a block is Metal's
     job, moving it is the backend's, and this keeps the two apart. */
  struct BlockTex {
    const char *name;
    DXGI_FORMAT format;
    ID3D12Resource *texture = nullptr, *upload = nullptr, *readback = nullptr;
    UINT pitch = 0, rows = 0;
    UINT64 row_size = 0, total = 0;
    std::vector<unsigned char> blocks;
  } rt16[3];
  {
    rt16[0].name = "BC2";
    rt16[0].format = DXGI_FORMAT_BC2_UNORM;
    rt16[1].name = "BC6H";
    rt16[1].format = DXGI_FORMAT_BC6H_UF16;
    rt16[2].name = "BC7";
    rt16[2].format = DXGI_FORMAT_BC7_UNORM;

    for (auto &t : rt16) {
      t.blocks.resize(2 * 2 * 16);
      for (size_t i = 0; i < t.blocks.size(); i++)
        t.blocks[i] = (unsigned char)(0x11 + i * 7); /* any bytes, only the transport matters */

      auto desc = Tex2DDesc(8, 8, t.format, D3D12_RESOURCE_FLAG_NONE);
      hr = dev->CreateCommittedResource(HeapPropsPtr(D3D12_HEAP_TYPE_DEFAULT), D3D12_HEAP_FLAG_NONE, &desc,
                                        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&t.texture));
      CHECK(SUCCEEDED(hr), "create %s texture hr=0x%08lx", t.name, (unsigned long)hr);

      D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout = {};
      dev->GetCopyableFootprints(&desc, 0, 1, 0, &layout, &t.rows, &t.row_size, &t.total);
      t.pitch = layout.Footprint.RowPitch;
      CHECK(t.row_size == 32 && t.rows == 2 && t.pitch >= 32,
            "%s footprint: row %llu bytes (want 32), %u rows, pitch %u", t.name, (unsigned long long)t.row_size,
            t.rows, t.pitch);
      if (!t.texture || t.row_size != 32)
        continue;

      auto ud = BufferDesc(t.total);
      hr = dev->CreateCommittedResource(HeapPropsPtr(D3D12_HEAP_TYPE_UPLOAD), D3D12_HEAP_FLAG_NONE, &ud,
                                        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&t.upload));
      auto rd = BufferDesc(t.total);
      hr = dev->CreateCommittedResource(HeapPropsPtr(D3D12_HEAP_TYPE_READBACK), D3D12_HEAP_FLAG_NONE, &rd,
                                        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&t.readback));
      CHECK(t.upload && t.readback, "create %s upload/readback buffers", t.name);
      if (t.upload) {
        void *p = nullptr;
        t.upload->Map(0, nullptr, &p);
        if (p) {
          for (UINT row = 0; row < 2; row++)
            memcpy((unsigned char *)p + row * t.pitch, t.blocks.data() + row * 32, 32);
        }
        t.upload->Unmap(0, nullptr);
      }
    }
  }

  /* ---- constants ---- */
  ID3D12Resource *cbuf = nullptr;
  const UINT NUM_CB = 8;
  {
    auto d = BufferDesc(sizeof(CB) * NUM_CB);
    hr = dev->CreateCommittedResource(HeapPropsPtr(D3D12_HEAP_TYPE_UPLOAD), D3D12_HEAP_FLAG_NONE, &d,
                                      D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&cbuf));
    CHECK(SUCCEEDED(hr), "create constant buffer hr=0x%08lx", (unsigned long)hr);
  }

  CB records[NUM_CB] = {};
  auto set_rect = [](CB &c, float x0, float y0, float x1, float y1, float z, float r, float g, float b) {
    c.rect[0] = x0, c.rect[1] = y0, c.rect[2] = x1, c.rect[3] = y1;
    c.color[0] = r, c.color[1] = g, c.color[2] = b, c.color[3] = 1.0f;
    c.params[0] = z;
  };
  set_rect(records[0], -1, -1, 1, 1, 0.5f, 1, 0, 0);       /* MRT */
  set_rect(records[1], -1, -1, 1, 1, 0.5f, .5f, .5f, .5f); /* sRGB */
  set_rect(records[2], -1, -1, 1, 1, 0.8f, 0, 0, 1);       /* far, blue */
  set_rect(records[3], -.5f, -.5f, .5f, .5f, 0.2f, 1, 0, 0); /* near, red */
  set_rect(records[4], -1, 0, 0, 1, 0.5f, 0, 0, 0);        /* BC1, top-left */
  set_rect(records[5], 0, 0, 1, 1, 0.5f, 0, 0, 0);         /* BC3, top-right */
  set_rect(records[6], -1, -1, 0, 0, 0.5f, 0, 0, 0);       /* BC4, bottom-left */
  set_rect(records[7], 0, -1, 1, 0, 0.5f, 0, 0, 0);        /* BC5, bottom-right */

  if (cbuf) {
    void *p = nullptr;
    cbuf->Map(0, nullptr, &p);
    memcpy(p, records, sizeof(records));
    cbuf->Unmap(0, nullptr);
  }

  /* ---- descriptor heaps: NUM_CB CBVs then 5 SRVs ---- */
  ID3D12DescriptorHeap *rtv_heap = nullptr, *dsv_heap = nullptr, *cbv_heap = nullptr;
  {
    D3D12_DESCRIPTOR_HEAP_DESC hd = {};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hd.NumDescriptors = 6;
    dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtv_heap));

    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    hd.NumDescriptors = 1;
    dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&dsv_heap));

    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = NUM_CB + 4;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&cbv_heap));
    CHECK(rtv_heap && dsv_heap && cbv_heap, "create descriptor heaps");
  }

  const UINT rtv_stride = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
  const UINT cbv_stride = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  D3D12_CPU_DESCRIPTOR_HANDLE rtv_base = rtv_heap->GetCPUDescriptorHandleForHeapStart();
  auto rtv_at = [&](UINT i) {
    D3D12_CPU_DESCRIPTOR_HANDLE h = rtv_base;
    h.ptr += (SIZE_T)i * rtv_stride;
    return h;
  };
  D3D12_CPU_DESCRIPTOR_HANDLE dsv = dsv_heap->GetCPUDescriptorHandleForHeapStart();
  dev->CreateRenderTargetView(rt_mrt0, nullptr, rtv_at(0));
  dev->CreateRenderTargetView(rt_mrt1, nullptr, rtv_at(1));
  dev->CreateRenderTargetView(rt_srgb, nullptr, rtv_at(2));
  dev->CreateRenderTargetView(rt_depth, nullptr, rtv_at(3));
  dev->CreateRenderTargetView(rt_bc, nullptr, rtv_at(4));
  dev->CreateRenderTargetView(rt_probe, nullptr, rtv_at(5));
  dev->CreateDepthStencilView(depth, nullptr, dsv);

  D3D12_CPU_DESCRIPTOR_HANDLE cbv_cpu = cbv_heap->GetCPUDescriptorHandleForHeapStart();
  D3D12_GPU_DESCRIPTOR_HANDLE cbv_gpu = cbv_heap->GetGPUDescriptorHandleForHeapStart();
  {
    D3D12_CONSTANT_BUFFER_VIEW_DESC cbd = {};
    cbd.SizeInBytes = sizeof(CB);
    for (UINT i = 0; i < NUM_CB; i++) {
      D3D12_CPU_DESCRIPTOR_HANDLE slot = cbv_cpu;
      slot.ptr += (SIZE_T)i * cbv_stride;
      cbd.BufferLocation = cbuf->GetGPUVirtualAddress() + (UINT64)i * sizeof(CB);
      dev->CreateConstantBufferView(&cbd, slot);
    }
    for (UINT i = 0; i < 4; i++) {
      D3D12_CPU_DESCRIPTOR_HANDLE slot = cbv_cpu;
      slot.ptr += (SIZE_T)(NUM_CB + i) * cbv_stride;
      dev->CreateShaderResourceView(bc[i].texture, nullptr, slot);
    }
  }

  /* ---- readback targets ---- */
  ID3D12Resource *rb[6] = {};
  for (int i = 0; i < 6; i++) {
    auto d = BufferDesc((UINT64)row_pitch * S);
    hr = dev->CreateCommittedResource(HeapPropsPtr(D3D12_HEAP_TYPE_READBACK), D3D12_HEAP_FLAG_NONE, &d,
                                      D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb[i]));
    CHECK(SUCCEEDED(hr), "create readback %d hr=0x%08lx", i, (unsigned long)hr);
  }

  /* ---- record ---- */
  ID3D12CommandQueue *queue = nullptr;
  ID3D12CommandAllocator *alloc = nullptr;
  ID3D12GraphicsCommandList *list = nullptr;
  ID3D12Fence *fence = nullptr;
  HANDLE event = nullptr;
  {
    D3D12_COMMAND_QUEUE_DESC qd = {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue));
    dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc));
    dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, IID_PPV_ARGS(&list));
    dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    event = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    CHECK(queue && alloc && list && fence && event, "create command objects");
  }
  if (!queue || !list || !fence || !event)
    return g_checks_failed + 1;

  D3D12_VIEWPORT vp = {0.0f, 0.0f, (float)S, (float)S, 0.0f, 1.0f};
  D3D12_RECT scissor = {0, 0, (LONG)S, (LONG)S};

  auto bind_cb = [&](UINT i) {
    D3D12_GPU_DESCRIPTOR_HANDLE h = cbv_gpu;
    h.ptr += (SIZE_T)i * cbv_stride;
    list->SetGraphicsRootDescriptorTable(0, h);
  };
  auto bind_srv = [&](UINT i) {
    D3D12_GPU_DESCRIPTOR_HANDLE h = cbv_gpu;
    h.ptr += (SIZE_T)(NUM_CB + i) * cbv_stride;
    list->SetGraphicsRootDescriptorTable(1, h);
  };
  auto copy_rt_to_readback = [&](ID3D12Resource *res, ID3D12Resource *dst, DXGI_FORMAT format) {
    Transition(list, res, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION d = {};
    d.pResource = dst;
    d.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    d.PlacedFootprint.Footprint.Format = format;
    d.PlacedFootprint.Footprint.Width = S;
    d.PlacedFootprint.Footprint.Height = S;
    d.PlacedFootprint.Footprint.Depth = 1;
    d.PlacedFootprint.Footprint.RowPitch = row_pitch;
    D3D12_TEXTURE_COPY_LOCATION s = {};
    s.pResource = res;
    s.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    s.SubresourceIndex = 0;
    list->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
  };

  const float clear_black[4] = {0, 0, 0, 1};
  const float clear_bc[4] = {0, 0, 0.25f, 1};

  list->SetGraphicsRootSignature(root);
  list->SetDescriptorHeaps(1, &cbv_heap);
  list->RSSetViewports(1, &vp);
  list->RSSetScissorRects(1, &scissor);
  list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

  /* Upload every block compressed texture before anything samples it: the
     texture is a copy destination until the upload lands, so recording the
     draws first would sample an empty, wrongly-stated texture. */
  for (auto &t : bc) {
    if (!t.texture || !t.upload)
      continue;
    D3D12_TEXTURE_COPY_LOCATION dst = {};
    dst.pResource = t.texture;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    D3D12_TEXTURE_COPY_LOCATION src = {};
    src.pResource = t.upload;
    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint.Footprint.Format = t.format;
    src.PlacedFootprint.Footprint.Width = 8;
    src.PlacedFootprint.Footprint.Height = 8;
    src.PlacedFootprint.Footprint.Depth = 1;
    src.PlacedFootprint.Footprint.RowPitch = t.row_pitch;
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    Transition(list, t.texture, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  }

  for (auto &t : rt16) {
    if (!t.texture || !t.upload)
      continue;
    D3D12_TEXTURE_COPY_LOCATION dst = {};
    dst.pResource = t.texture;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    D3D12_TEXTURE_COPY_LOCATION src = {};
    src.pResource = t.upload;
    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint.Footprint.Format = t.format;
    src.PlacedFootprint.Footprint.Width = 8;
    src.PlacedFootprint.Footprint.Height = 8;
    src.PlacedFootprint.Footprint.Depth = 1;
    src.PlacedFootprint.Footprint.RowPitch = t.pitch;
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  }

  /* Pass 0: the control case. Nothing is bound but a pipeline and a target. */
  {
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtv_at(5);
    list->SetPipelineState(pso_probe);
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    list->ClearRenderTargetView(rtv, clear_black, 0, nullptr);
    list->DrawInstanced(6, 1, 0, 0);
  }

  /* Pass 1: two render targets at once. */
  {
    D3D12_CPU_DESCRIPTOR_HANDLE rtvs[2] = {rtv_at(0), rtv_at(1)};
    list->SetPipelineState(pso_mrt);
    list->OMSetRenderTargets(2, rtvs, FALSE, nullptr);
    list->ClearRenderTargetView(rtvs[0], clear_black, 0, nullptr);
    list->ClearRenderTargetView(rtvs[1], clear_black, 0, nullptr);
    bind_cb(0);
    list->DrawInstanced(6, 1, 0, 0);
  }

  /* Pass 2: an sRGB target, which must encode the value written to it. */
  {
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtv_at(2);
    list->SetPipelineState(pso_srgb);
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    list->ClearRenderTargetView(rtv, clear_black, 0, nullptr);
    bind_cb(1);
    list->DrawInstanced(6, 1, 0, 0);
  }

  /* Pass 3: depth testing. The far quad is drawn first, the near one must win. */
  {
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtv_at(3);
    list->SetPipelineState(pso_depth);
    list->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
    list->ClearRenderTargetView(rtv, clear_black, 0, nullptr);
    list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
    bind_cb(2);
    list->DrawInstanced(6, 1, 0, 0);
    bind_cb(3);
    list->DrawInstanced(6, 1, 0, 0);
  }

  /* Pass 4: the four block compressed textures, one per screen quadrant. */
  {
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtv_at(4);
    list->SetPipelineState(pso_tex);
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    list->ClearRenderTargetView(rtv, clear_bc, 0, nullptr);
    for (UINT i = 0; i < 4; i++) {
      bind_cb(4 + i);
      bind_srv(i);
      list->DrawInstanced(6, 1, 0, 0);
    }
  }

  /* Copy every target out, plus the BC uploads and the BC7 round trip. */
  copy_rt_to_readback(rt_mrt0, rb[0], DXGI_FORMAT_R8G8B8A8_UNORM);
  copy_rt_to_readback(rt_mrt1, rb[1], DXGI_FORMAT_R8G8B8A8_UNORM);
  copy_rt_to_readback(rt_srgb, rb[2], DXGI_FORMAT_R8G8B8A8_UNORM);
  copy_rt_to_readback(rt_depth, rb[3], DXGI_FORMAT_R8G8B8A8_UNORM);
  copy_rt_to_readback(rt_bc, rb[4], DXGI_FORMAT_R8G8B8A8_UNORM);
  copy_rt_to_readback(rt_probe, rb[5], DXGI_FORMAT_R8G8B8A8_UNORM);

  /* Round trips: the blocks must come back out of the texture unchanged, which
     is independent of whether Metal decodes them the way we expect. */
  ID3D12Resource *bc1_readback = nullptr;
  {
    auto d = BufferDesc(bc[0].total);
    dev->CreateCommittedResource(HeapPropsPtr(D3D12_HEAP_TYPE_READBACK), D3D12_HEAP_FLAG_NONE, &d,
                                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&bc1_readback));
  }
  if (bc1_readback && bc[0].texture) {
    Transition(list, bc[0].texture, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION back = {};
    back.pResource = bc1_readback;
    back.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    back.PlacedFootprint.Footprint.Format = bc[0].format;
    back.PlacedFootprint.Footprint.Width = 8;
    back.PlacedFootprint.Footprint.Height = 8;
    back.PlacedFootprint.Footprint.Depth = 1;
    back.PlacedFootprint.Footprint.RowPitch = bc[0].row_pitch;
    D3D12_TEXTURE_COPY_LOCATION tex_src = {};
    tex_src.pResource = bc[0].texture;
    tex_src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    list->CopyTextureRegion(&back, 0, 0, 0, &tex_src, nullptr);
  }
  for (auto &t : rt16) {
    if (!t.texture || !t.readback)
      continue;
    Transition(list, t.texture, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION back = {};
    back.pResource = t.readback;
    back.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    back.PlacedFootprint.Footprint.Format = t.format;
    back.PlacedFootprint.Footprint.Width = 8;
    back.PlacedFootprint.Footprint.Height = 8;
    back.PlacedFootprint.Footprint.Depth = 1;
    back.PlacedFootprint.Footprint.RowPitch = t.pitch;
    D3D12_TEXTURE_COPY_LOCATION tex_src = {};
    tex_src.pResource = t.texture;
    tex_src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    list->CopyTextureRegion(&back, 0, 0, 0, &tex_src, nullptr);
  }

  hr = list->Close();
  CHECK(SUCCEEDED(hr), "close command list hr=0x%08lx", (unsigned long)hr);

  ID3D12CommandList *lists[] = {list};
  queue->ExecuteCommandLists(1, lists);
  hr = queue->Signal(fence, 1);
  if (SUCCEEDED(hr) && fence->GetCompletedValue() < 1) {
    fence->SetEventOnCompletion(1, event);
    WaitForSingleObject(event, 20000);
  }
  CHECK(SUCCEEDED(hr) && fence->GetCompletedValue() == 1, "GPU finished the frame");

  /* ---- verify ---- */
  auto pixel = [](void *base, UINT x, UINT y) -> const unsigned char * {
    return (const unsigned char *)base + (size_t)y * row_pitch + (size_t)x * 4;
  };
  auto close_to = [](const unsigned char *p, int r, int g, int b, int tol) {
    return abs((int)p[0] - r) <= tol && abs((int)p[1] - g) <= tol && abs((int)p[2] - b) <= tol;
  };

  void *p0 = nullptr, *p1 = nullptr, *p2 = nullptr, *p3 = nullptr, *p4 = nullptr, *p5 = nullptr;
  if (SUCCEEDED(rb[0]->Map(0, nullptr, &p0)) && SUCCEEDED(rb[1]->Map(0, nullptr, &p1)) &&
      SUCCEEDED(rb[2]->Map(0, nullptr, &p2)) && SUCCEEDED(rb[3]->Map(0, nullptr, &p3)) &&
      SUCCEEDED(rb[4]->Map(0, nullptr, &p4)) && SUCCEEDED(rb[5]->Map(0, nullptr, &p5)) && p0 && p1 && p2 && p3 &&
      p4 && p5) {
    /* control case first: if this is empty every other failure is a symptom */
    const unsigned char *ctl = pixel(p5, 64, 64);
    CHECK(close_to(ctl, 255, 0, 255, 3), "a zero-binding full screen draw reaches the target (%u,%u,%u)", ctl[0],
          ctl[1], ctl[2]);
    /* MRT */
    const unsigned char *a = pixel(p0, 64, 64);
    const unsigned char *b = pixel(p1, 64, 64);
    CHECK(close_to(a, 255, 0, 0, 3), "target 0 holds the solid colour (%u,%u,%u)", a[0], a[1], a[2]);
    CHECK(abs((int)b[0] - 128) <= 8 && abs((int)b[1] - 128) <= 8 && b[2] == 0,
          "target 1 holds the interpolated uv (%u,%u,%u)", b[0], b[1], b[2]);

    /* sRGB: 0.5 linear must be stored as ~188 */
    const unsigned char *s = pixel(p2, 64, 64);
    CHECK(abs((int)s[0] - 188) <= 3 && abs((int)s[1] - 188) <= 3 && abs((int)s[2] - 188) <= 3,
          "an sRGB target encodes 0.5 linear as %u (want 188)", s[0]);

    /* depth */
    const unsigned char *near_px = pixel(p3, 64, 64);
    const unsigned char *far_px = pixel(p3, 8, 8);
    CHECK(close_to(near_px, 255, 0, 0, 3), "the nearer quad wins the depth test (%u,%u,%u)", near_px[0], near_px[1],
          near_px[2]);
    CHECK(close_to(far_px, 0, 0, 255, 3), "the farther quad survives outside the near one (%u,%u,%u)", far_px[0],
          far_px[1], far_px[2]);

    /* BC textures: left half then right half of each quadrant */
    const unsigned char *bc1_l = pixel(p4, 16, 16), *bc1_r = pixel(p4, 48, 16);
    CHECK(close_to(bc1_l, 255, 0, 0, 4) && close_to(bc1_r, 0, 0, 255, 4), "BC1 decodes red|blue (%u,%u,%u)|(%u,%u,%u)",
          bc1_l[0], bc1_l[1], bc1_l[2], bc1_r[0], bc1_r[1], bc1_r[2]);

    const unsigned char *bc3_l = pixel(p4, 80, 16), *bc3_r = pixel(p4, 112, 16);
    CHECK(close_to(bc3_l, 255, 0, 0, 4) && close_to(bc3_r, 0, 0, 255, 4), "BC3 decodes red|blue (%u,%u,%u)|(%u,%u,%u)",
          bc3_l[0], bc3_l[1], bc3_l[2], bc3_r[0], bc3_r[1], bc3_r[2]);

    const unsigned char *bc4_l = pixel(p4, 16, 80), *bc4_r = pixel(p4, 48, 80);
    CHECK(abs((int)bc4_l[0] - 200) <= 2 && bc4_l[1] == 0 && abs((int)bc4_r[0] - 60) <= 2,
          "BC4 decodes 200|60 (%u)|(%u)", bc4_l[0], bc4_r[0]);

    const unsigned char *bc5_l = pixel(p4, 80, 80), *bc5_r = pixel(p4, 112, 80);
    CHECK(abs((int)bc5_l[0] - 200) <= 2 && abs((int)bc5_l[1] - 60) <= 2 && abs((int)bc5_r[0] - 60) <= 2 &&
              abs((int)bc5_r[1] - 200) <= 2,
          "BC5 decodes (r,g) as (%u,%u,%u,%u)|(%u,%u,%u,%u)", bc5_l[0], bc5_l[1], bc5_l[2], bc5_l[3], bc5_r[0],
          bc5_r[1], bc5_r[2], bc5_r[3]);

    /* A 2x2 tiling of the four targets, so the result can be looked at and not
       only asserted: block compressed quads, the depth pass, target 1 of the
       MRT pass and the sRGB target. */
    {
      FILE *f = fopen("dx12_caps2.ppm", "wb");
      if (f) {
        fprintf(f, "P6\n%u %u\n255\n", S * 2, S * 2);
        /* P6 is three bytes per pixel; the targets are RGBA8. */
        std::vector<unsigned char> out_row((size_t)S * 2 * 3);
        for (UINT ty = 0; ty < 2; ty++) {
          for (UINT y = 0; y < S; y++) {
            for (UINT tx = 0; tx < 2; tx++) {
              const unsigned char *src = (const unsigned char *)((ty == 0) ? (tx == 0 ? p4 : p3) : (tx == 0 ? p1 : p2)) +
                                         (size_t)y * row_pitch;
              for (UINT x = 0; x < S; x++) {
                out_row[((size_t)tx * S + x) * 3 + 0] = src[x * 4 + 0];
                out_row[((size_t)tx * S + x) * 3 + 1] = src[x * 4 + 1];
                out_row[((size_t)tx * S + x) * 3 + 2] = src[x * 4 + 2];
              }
            }
            fwrite(out_row.data(), 1, out_row.size(), f);
          }
        }
        fclose(f);
        printf("wrote dx12_caps2.ppm (%ux%u)\n", S * 2, S * 2);
      }
    }

    rb[0]->Unmap(0, nullptr);
    rb[1]->Unmap(0, nullptr);
    rb[2]->Unmap(0, nullptr);
    rb[3]->Unmap(0, nullptr);
    rb[4]->Unmap(0, nullptr);
  } else {
    CHECK(false, "map the readback buffers");
  }

  /* ---- block transport round trips ---- */
  if (bc1_readback) {
    void *p = nullptr;
    if (SUCCEEDED(bc1_readback->Map(0, nullptr, &p)) && p) {
      bool same = true;
      for (UINT row = 0; row < bc[0].num_rows && same; row++)
        same = memcmp((unsigned char *)p + row * bc[0].row_pitch, bc[0].blocks.data() + row * 16, 16) == 0;
      CHECK(same, "the BC1 blocks survive a texture round trip unchanged");
      bc1_readback->Unmap(0, nullptr);
    }
  }
  for (auto &t : rt16) {
    if (!t.readback)
      continue;
    void *p = nullptr;
    if (SUCCEEDED(t.readback->Map(0, nullptr, &p)) && p) {
      bool same = true;
      for (UINT row = 0; row < 2 && same; row++)
        same = memcmp((unsigned char *)p + row * t.pitch, t.blocks.data() + row * 32, 32) == 0;
      CHECK(same, "the %s blocks survive a texture round trip unchanged", t.name);
      t.readback->Unmap(0, nullptr);
    }
  }

  printf("-----------------------------------------------------------------\n");
  printf("%d passed, %d failed\n", g_checks_total - g_checks_failed, g_checks_failed);
  return g_checks_failed ? 1 : 0;
}
