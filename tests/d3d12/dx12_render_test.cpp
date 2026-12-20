/*
 * D3D12 capability probe + tiny renderer.
 *
 * Part one prints what the device actually answers when a title negotiates a
 * device: feature level, shader model, the capability tiers, MSAA support.
 * Part two renders a lit scene -- a sphere and a ground plane with a grid,
 * Blinn-Phong lighting, a depth buffer and distance fog -- into an offscreen
 * target, reads it back, checks that the image looks like a lit scene, and
 * writes it out as a PPM so it can be looked at.
 *
 * Headless: no window, no swap chain. Runs under Wine with the arm64ec d3d12
 * build, or on anything with a D3D12 driver.
 *
 * This file is part of a personal, non-commercial experiment fork. It is not
 * intended for upstream contribution (see AGENTS.md).
 */

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define UNICODE
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>

/* ------------------------------------------------------------------ matrix */

struct Mat4 {
  float m[4][4];
};

static Mat4 MatIdentity() {
  Mat4 r = {};
  r.m[0][0] = r.m[1][1] = r.m[2][2] = r.m[3][3] = 1.0f;
  return r;
}

static Mat4 MatMul(const Mat4 &a, const Mat4 &b) {
  Mat4 r = {};
  for (int i = 0; i < 4; i++)
    for (int j = 0; j < 4; j++) {
      float s = 0.0f;
      for (int k = 0; k < 4; k++)
        s += a.m[i][k] * b.m[k][j];
      r.m[i][j] = s;
    }
  return r;
}

static void Vec3Normalize(float v[3]) {
  float l = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
  if (l > 1e-6f) {
    v[0] /= l;
    v[1] /= l;
    v[2] /= l;
  }
}

static void Vec3Cross(const float a[3], const float b[3], float out[3]) {
  out[0] = a[1] * b[2] - a[2] * b[1];
  out[1] = a[2] * b[0] - a[0] * b[2];
  out[2] = a[0] * b[1] - a[1] * b[0];
}

static float Vec3Dot(const float a[3], const float b[3]) {
  return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

/* Right-handed look-at, stored row-major so the shader can use mul(M, v). */
static Mat4 MatLookAt(const float eye[3], const float at[3], const float up[3]) {
  float z[3] = {eye[0] - at[0], eye[1] - at[1], eye[2] - at[2]};
  Vec3Normalize(z);
  float x[3];
  Vec3Cross(up, z, x);
  Vec3Normalize(x);
  float y[3];
  Vec3Cross(z, x, y);

  Mat4 r = MatIdentity();
  r.m[0][0] = x[0];
  r.m[0][1] = x[1];
  r.m[0][2] = x[2];
  r.m[0][3] = -Vec3Dot(x, eye);
  r.m[1][0] = y[0];
  r.m[1][1] = y[1];
  r.m[1][2] = y[2];
  r.m[1][3] = -Vec3Dot(y, eye);
  r.m[2][0] = z[0];
  r.m[2][1] = z[1];
  r.m[2][2] = z[2];
  r.m[2][3] = -Vec3Dot(z, eye);
  return r;
}

/* Right-handed perspective mapping z into [0, 1], which is what D3D clip space
 * wants. */
static Mat4 MatPerspective(float fov_y, float aspect, float zn, float zf) {
  float f = 1.0f / std::tan(fov_y * 0.5f);
  Mat4 r = {};
  r.m[0][0] = f / aspect;
  r.m[1][1] = f;
  r.m[2][2] = zf / (zn - zf);
  r.m[2][3] = zn * zf / (zn - zf);
  r.m[3][2] = -1.0f;
  return r;
}

/* ---------------------------------------------------------------- geometry */

struct Vtx {
  float p[3];
  float n[3];
};

static void BuildSphere(float radius, int slices, int stacks, std::vector<Vtx> &verts, std::vector<uint16_t> &idx) {
  const uint16_t base = (uint16_t)verts.size();
  const float kPi = 3.14159265358979323846f;

  for (int stack = 0; stack <= stacks; stack++) {
    float v = (float)stack / (float)stacks;
    float phi = v * kPi;
    for (int slice = 0; slice <= slices; slice++) {
      float u = (float)slice / (float)slices;
      float theta = u * 2.0f * kPi;
      float nx = std::sin(phi) * std::cos(theta);
      float ny = std::cos(phi);
      float nz = std::sin(phi) * std::sin(theta);
      Vtx vtx = {};
      vtx.p[0] = nx * radius;
      vtx.p[1] = ny * radius + radius; /* sit the sphere on y = 0 */
      vtx.p[2] = nz * radius;
      vtx.n[0] = nx;
      vtx.n[1] = ny;
      vtx.n[2] = nz;
      verts.push_back(vtx);
    }
  }

  for (int stack = 0; stack < stacks; stack++) {
    for (int slice = 0; slice < slices; slice++) {
      uint16_t a = (uint16_t)(base + stack * (slices + 1) + slice);
      uint16_t b = (uint16_t)(a + slices + 1);
      idx.push_back(a);
      idx.push_back(b);
      idx.push_back((uint16_t)(a + 1));
      idx.push_back(b);
      idx.push_back((uint16_t)(b + 1));
      idx.push_back((uint16_t)(a + 1));
    }
  }
}

/* D3D12 defaults to FrontCounterClockwise = FALSE, i.e. a triangle whose vertices
 * appear clockwise on the render target (with y pointing down, as D3D's window
 * coordinates do) is front-facing. This quad is written so that the default
 * winding makes it front-facing; flip `clockwise` to get the opposite. */
static void BuildGround(float extent, bool clockwise, std::vector<Vtx> &verts, std::vector<uint16_t> &idx) {
  const uint16_t base = (uint16_t)verts.size();
  const float n[3] = {0.0f, 1.0f, 0.0f};
  const float corners[4][2] = {{-extent, extent}, {extent, extent}, {extent, -extent}, {-extent, -extent}};
  for (int i = 0; i < 4; i++) {
    Vtx v = {};
    v.p[0] = corners[i][0];
    v.p[1] = 0.0f;
    v.p[2] = corners[i][1];
    memcpy(v.n, n, sizeof(n));
    verts.push_back(v);
  }
  const uint16_t ccw[6] = {0, 1, 2, 0, 2, 3};
  const uint16_t cw[6] = {0, 2, 1, 0, 3, 2};
  const uint16_t *quad = clockwise ? cw : ccw;
  for (int i = 0; i < 6; i++)
    idx.push_back((uint16_t)(base + quad[i]));
}

/* A camera-facing quad used to observe winding: vertex order 0,1,2 walks
 * bottom-left -> bottom-right -> top-right, which is counter-clockwise on a
 * y-down render target and therefore *back*-facing by D3D's default rule. */
static void BuildBillboard(float cx, float cy, float cz, float half, bool clockwise,
                           std::vector<Vtx> &verts, std::vector<uint16_t> &idx) {
  const uint16_t base = (uint16_t)verts.size();
  const float corners[4][2] = {{-half, -half}, {half, -half}, {half, half}, {-half, half}};
  for (int i = 0; i < 4; i++) {
    Vtx v = {};
    v.p[0] = cx + corners[i][0];
    v.p[1] = cy + corners[i][1];
    v.p[2] = cz;
    v.n[2] = -1.0f;
    verts.push_back(v);
  }
  const uint16_t ccw[6] = {0, 1, 2, 0, 2, 3};
  const uint16_t cw[6] = {0, 2, 1, 0, 3, 2};
  const uint16_t *quad = clockwise ? cw : ccw;
  for (int i = 0; i < 6; i++)
    idx.push_back((uint16_t)(base + quad[i]));
}

/* -------------------------------------------------------------------- HLSL */

static const char *kSceneHLSL = R"(
Texture2D albedoTexture : register(t0);
SamplerState albedoPoint : register(s0);   /* static sampler, s0 */

cbuffer Frame : register(b0) {
  row_major float4x4 world;
  row_major float4x4 viewproj;
  float4 lightDir;   /* direction the light travels */
  float4 cameraPos;
  float4 params;     /* x = spec power, y = ambient, z = grid scale, w = surface id */
};

struct VSOut {
  float4 pos      : SV_Position;
  float3 worldPos : TEXCOORD0;
  float3 normal   : TEXCOORD1;
};

VSOut vs_main(float3 p : POSITION, float3 n : NORMAL) {
  VSOut o;
  float4 wp = mul(world, float4(p, 1.0));
  o.worldPos = wp.xyz;
  o.normal = mul((float3x3)world, n);
  o.pos = mul(viewproj, wp);
  return o;
}

float4 ps_main(VSOut i, bool front : SV_IsFrontFace) : SV_Target {
  /* Winding probe: green for a front-facing triangle, magenta for a back-facing
     one. Deliberately unlit so the answer is unambiguous. */
  if (params.w > 1.5) {
    if (params.w < 2.5) {
      return front ? float4(0.0, 1.0, 0.0, 1.0) : float4(1.0, 0.0, 1.0, 1.0);
    }
    /* Textured quad: the colours come straight out of a 8x8 checker texture, so the
       two tints in the frame prove an SRV plus a sampler reached the shader. */
    float2 uv = saturate((i.worldPos.xy - float2(-0.4, 2.0)) * 1.25);
    return float4(albedoTexture.Sample(albedoPoint, uv).rgb, 1.0);
  }

  float3 L = normalize(-lightDir.xyz);
  float3 V = normalize(cameraPos.xyz - i.worldPos);

  /* Two-sided lighting driven by SV_IsFrontFace, the way real content does it.
     This used to trip an assertion in the DXBC signature reader, so it doubles
     as a regression test for that fix. */
  float3 N = normalize(i.normal);
  if (!front)
    N = -N;

  float3 H = normalize(L + V);

  float ndl = saturate(dot(N, L));
  float ndh = saturate(dot(N, H));
  float spec = pow(ndh, params.x) * (ndl > 0.0 ? 1.0 : 0.0);

  /* Sphere is a warm red, the ground a cool grey. */
  float3 sphereAlbedo = float3(0.82, 0.34, 0.22);
  float3 groundAlbedo = float3(0.46, 0.49, 0.56);
  float3 albedo = lerp(sphereAlbedo, groundAlbedo, saturate(params.w));

  /* Grid lines on the ground, faded with distance through the fog term below. */
  float2 g = abs(frac(i.worldPos.xz * params.z) - 0.5);
  /* `line` is a keyword to the compiler behind D3DCompile, so the local is named
     gridline. */
  float gridline = 1.0 - saturate(min(g.x, g.y) * 26.0);
  albedo *= 1.0 - 0.55 * gridline * saturate(params.w);

  float3 ambient = albedo * params.y;
  float3 diffuse = albedo * ndl * 0.95;
  float3 color = ambient + diffuse + spec * 0.70;

  float dist = length(cameraPos.xyz - i.worldPos);
  float fog = saturate((dist - 10.0) * 0.055);
  color = lerp(color, float3(0.05, 0.06, 0.09), fog);

  return float4(color, 1.0);
}
)";

/* ---------------------------------------------------------------- helpers */

static D3D12_HEAP_PROPERTIES HeapProps(D3D12_HEAP_TYPE type) {
  D3D12_HEAP_PROPERTIES p = {};
  p.Type = type;
  p.CreationNodeMask = 1;
  p.VisibleNodeMask = 1;
  return p;
}

static const D3D12_HEAP_PROPERTIES *HeapPropsPtr(D3D12_HEAP_TYPE type) {
  static D3D12_HEAP_PROPERTIES props[3];
  static bool init = false;
  if (!init) {
    props[0] = HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    props[1] = HeapProps(D3D12_HEAP_TYPE_UPLOAD);
    props[2] = HeapProps(D3D12_HEAP_TYPE_READBACK);
    init = true;
  }
  int i = (int)type - 1;
  if (i < 0 || i > 2)
    i = 0;
  return &props[i];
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
  HRESULT hr = D3DCompile(source, strlen(source), "scene.hlsl", nullptr, nullptr, entry, target,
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

/* ------------------------------------------------------- capability probe */

static void ProbeFeatureLevels(ID3D12Device *dev) {
  D3D_FEATURE_LEVEL req[] = {D3D_FEATURE_LEVEL_12_2, D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0,
                             D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
  D3D12_FEATURE_DATA_FEATURE_LEVELS fl = {};
  fl.NumFeatureLevels = sizeof(req) / sizeof(req[0]);
  fl.pFeatureLevelsRequested = req;
  if (SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS, &fl, sizeof(fl))))
    printf("  feature level             : 0x%04x\n", (unsigned)fl.MaxSupportedFeatureLevel);
  else
    printf("  feature level             : query failed\n");
}

static void ProbeCapabilities(ID3D12Device *dev) {
  printf("-- capability probe ---------------------------------------------\n");
  ProbeFeatureLevels(dev);

  /* The query takes the highest model the caller knows and answers with the
   * device's ceiling; ask for 6.0 so a backend that only implements that does
   * not reject the call. */
  D3D12_FEATURE_DATA_SHADER_MODEL sm = {};
  sm.HighestShaderModel = D3D_SHADER_MODEL_6_0;
  if (SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm))))
    printf("  shader model              : 6.%u\n", (unsigned)(sm.HighestShaderModel - D3D_SHADER_MODEL_6_0));
  else
    printf("  shader model              : query failed\n");

  D3D12_FEATURE_DATA_D3D12_OPTIONS o = {};
  if (SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &o, sizeof(o)))) {
    printf("  resource binding tier     : %u\n", (unsigned)o.ResourceBindingTier);
    printf("  tiled resources tier      : %u\n", (unsigned)o.TiledResourcesTier);
    printf("  conservative raster tier  : %u\n", (unsigned)o.ConservativeRasterizationTier);
    printf("  resource heap tier        : %u\n", (unsigned)o.ResourceHeapTier);
    printf("  ROVs supported            : %s\n", o.ROVsSupported ? "yes" : "no");
    printf("  typed UAV load extra fmt  : %s\n", o.TypedUAVLoadAdditionalFormats ? "yes" : "no");
    printf("  output merger logic op    : %s\n", o.OutputMergerLogicOp ? "yes" : "no");
    printf("  VA bits per resource      : %u\n", o.MaxGPUVirtualAddressBitsPerResource);
    printf("  standard swizzle 64KB     : %s\n", o.StandardSwizzle64KBSupported ? "yes" : "no");
  } else {
    printf("  d3d12 options             : query failed\n");
  }

  D3D12_FEATURE_DATA_GPU_VIRTUAL_ADDRESS_SUPPORT va = {};
  if (SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_GPU_VIRTUAL_ADDRESS_SUPPORT, &va, sizeof(va))))
    printf("  VA bits (heap / resource) : %u / %u\n", va.MaxGPUVirtualAddressBitsPerProcess,
           va.MaxGPUVirtualAddressBitsPerResource);

  D3D12_FEATURE_DATA_ROOT_SIGNATURE rs = {};
  rs.HighestVersion = D3D_ROOT_SIGNATURE_VERSION_1_1;
  if (SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_ROOT_SIGNATURE, &rs, sizeof(rs))))
    printf("  root signature version    : %s\n",
           rs.HighestVersion == D3D_ROOT_SIGNATURE_VERSION_1_1 ? "1.1" : "1.0");

  D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS msaa = {};
  msaa.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  msaa.SampleCount = 4;
  if (SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &msaa, sizeof(msaa))))
    printf("  MSAA 4x quality levels    : %u\n", msaa.NumQualityLevels);
  else
    printf("  MSAA 4x quality levels    : not supported\n");

  D3D12_FEATURE_DATA_ARCHITECTURE arch = {};
  if (SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE, &arch, sizeof(arch))))
    printf("  tile-based / UMA          : %s / %s\n", arch.TileBasedRenderer ? "yes" : "no",
           arch.UMA ? "yes" : "no");

  printf("-----------------------------------------------------------------\n\n");
}

/* -------------------------------------------------------------- rendering */

/* D3D12 requires a constant buffer view to start on a 256-byte boundary, so the
   record itself is padded to that size instead of relying on sizeof. */
struct alignas(256) FrameCB {
  float world[16];
  float viewproj[16];
  float lightDir[4];
  float cameraPos[4];
  float params[4];
};

static int g_checks_failed = 0;

#define CHECK(cond, ...)                                                                                             \
  do {                                                                                                               \
    if (!(cond)) {                                                                                                   \
      printf("  FAIL  ");                                                                                            \
      printf(__VA_ARGS__);                                                                                           \
      printf("\n");                                                                                                  \
      g_checks_failed++;                                                                                             \
    } else {                                                                                                         \
      printf("  ok    ");                                                                                            \
      printf(__VA_ARGS__);                                                                                           \
      printf("\n");                                                                                                  \
    }                                                                                                                \
  } while (0)

static int RenderScene(ID3D12Device *dev) {
  const UINT S = 512;
  const UINT row_pitch = S * 4; /* 2048, a multiple of the 256-byte requirement */
  const float clear_rgba[4] = {0.05f, 0.06f, 0.09f, 1.0f};
  HRESULT hr = S_OK;

  /* ---- shaders ---- */
  ID3DBlob *vs = nullptr, *ps = nullptr;
  if (!Compile(kSceneHLSL, "vs_main", "vs_5_0", &vs) || !Compile(kSceneHLSL, "ps_main", "ps_5_0", &ps)) {
    dev->Release();
    return g_checks_failed + 1;
  }

  /* ---- root signature: a CBV table, an SRV table and one static sampler ---- */
  D3D12_DESCRIPTOR_RANGE ranges[2] = {};
  ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
  ranges[0].NumDescriptors = 1;
  ranges[0].BaseShaderRegister = 0;
  ranges[0].RegisterSpace = 0;
  ranges[0].OffsetInDescriptorsFromTableStart = 0;
  ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
  ranges[1].NumDescriptors = 1;
  ranges[1].BaseShaderRegister = 0; /* t0 */
  ranges[1].RegisterSpace = 0;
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

  D3D12_STATIC_SAMPLER_DESC static_sampler = {};
  static_sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
  static_sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  static_sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  static_sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  static_sampler.MipLODBias = 0.0f;
  static_sampler.MaxAnisotropy = 1;
  static_sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
  static_sampler.BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
  static_sampler.MinLOD = 0.0f;
  static_sampler.MaxLOD = 0.0f;
  static_sampler.ShaderRegister = 0; /* s0 */
  static_sampler.RegisterSpace = 0;
  static_sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

  D3D12_ROOT_SIGNATURE_DESC rs_desc = {};
  rs_desc.NumParameters = 2;
  rs_desc.pParameters = param;
  rs_desc.NumStaticSamplers = 1;
  rs_desc.pStaticSamplers = &static_sampler;
  rs_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

  ID3DBlob *rs_blob = nullptr, *rs_err = nullptr;
  hr = D3D12SerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1, &rs_blob, &rs_err);
  CHECK(SUCCEEDED(hr), "D3D12SerializeRootSignature hr=0x%08lx", (unsigned long)hr);
  if (FAILED(hr)) {
    if (rs_err)
      rs_err->Release();
    vs->Release();
    ps->Release();
    return g_checks_failed;
  }
  if (rs_err)
    rs_err->Release();

  ID3D12RootSignature *root = nullptr;
  hr = dev->CreateRootSignature(0, rs_blob->GetBufferPointer(), rs_blob->GetBufferSize(), IID_PPV_ARGS(&root));
  rs_blob->Release();
  CHECK(SUCCEEDED(hr), "CreateRootSignature hr=0x%08lx", (unsigned long)hr);
  if (FAILED(hr)) {
    vs->Release();
    ps->Release();
    return g_checks_failed;
  }

  /* ---- pipeline ---- */
  D3D12_INPUT_ELEMENT_DESC il[] = {
      {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
      {"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
  };

  D3D12_GRAPHICS_PIPELINE_STATE_DESC pso_desc = {};
  pso_desc.pRootSignature = root;
  pso_desc.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
  pso_desc.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
  pso_desc.InputLayout = {il, 2};
  pso_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  pso_desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  pso_desc.NumRenderTargets = 1;
  pso_desc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
  pso_desc.SampleDesc.Count = 1;
  pso_desc.SampleMask = UINT_MAX;
  pso_desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  pso_desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE; /* winding is not worth debugging here */
  pso_desc.RasterizerState.DepthClipEnable = TRUE;
  pso_desc.DepthStencilState.DepthEnable = TRUE;
  pso_desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
  pso_desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
  pso_desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;

  ID3D12PipelineState *pso = nullptr;
  hr = dev->CreateGraphicsPipelineState(&pso_desc, IID_PPV_ARGS(&pso));
  CHECK(SUCCEEDED(hr), "CreateGraphicsPipelineState hr=0x%08lx", (unsigned long)hr);
  if (FAILED(hr)) {
    vs->Release();
    ps->Release();
    root->Release();
    return g_checks_failed;
  }

  /* Same shaders, but now the rasterizer drops back-facing triangles. */
  ID3D12PipelineState *pso_cull = nullptr;
  pso_desc.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
  hr = dev->CreateGraphicsPipelineState(&pso_desc, IID_PPV_ARGS(&pso_cull));
  vs->Release();
  ps->Release();
  CHECK(SUCCEEDED(hr), "CreateGraphicsPipelineState(cull back) hr=0x%08lx", (unsigned long)hr);
  if (FAILED(hr) || !pso_cull) {
    root->Release();
    return g_checks_failed;
  }

  /* ---- geometry ---- */
  std::vector<Vtx> verts;
  std::vector<uint16_t> indices;
  BuildSphere(1.0f, 64, 32, verts, indices);
  const UINT sphere_indices = (UINT)indices.size();
  /* Extent 4 keeps every corner in front of the eye, so the winding is a real
     screen-space winding rather than a clipped degenerate case. */
  BuildGround(4.0f, /*clockwise=*/true, verts, indices);
  const UINT ground_indices = (UINT)indices.size() - sphere_indices;

  /* Winding probes. Each pair holds one clockwise (front) and one
     counter-clockwise (back) quad; the left pair is drawn with culling off and
     the right pair with back-face culling on. */
  const UINT probe_start = (UINT)indices.size();
  BuildBillboard(-1.55f, 1.95f, 0.0f, 0.22f, /*clockwise=*/true, verts, indices);
  BuildBillboard(-0.95f, 1.95f, 0.0f, 0.22f, /*clockwise=*/false, verts, indices);
  BuildBillboard(0.95f, 1.95f, 0.0f, 0.22f, /*clockwise=*/true, verts, indices);
  BuildBillboard(1.55f, 1.95f, 0.0f, 0.22f, /*clockwise=*/false, verts, indices);
  const UINT probe_indices = 6; /* one quad per draw */

  /* Textured quad, drawn with material 3: a single draw whose colour has to come
     out of the checker texture. */
  const UINT textured_start = (UINT)indices.size();
  BuildBillboard(0.0f, 2.4f, 0.0f, 0.4f, /*clockwise=*/true, verts, indices);

  const UINT vb_bytes = (UINT)(verts.size() * sizeof(Vtx));
  const UINT ib_bytes = (UINT)(indices.size() * sizeof(uint16_t));

  ID3D12Resource *vb = nullptr;
  {
    auto d = BufferDesc(vb_bytes);
    hr = dev->CreateCommittedResource(HeapPropsPtr(D3D12_HEAP_TYPE_UPLOAD), D3D12_HEAP_FLAG_NONE, &d,
                                     D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&vb));
    CHECK(SUCCEEDED(hr), "create vertex buffer hr=0x%08lx", (unsigned long)hr);
    if (SUCCEEDED(hr)) {
      void *p = nullptr;
      vb->Map(0, nullptr, &p);
      memcpy(p, verts.data(), vb_bytes);
      vb->Unmap(0, nullptr);
    }
  }

  ID3D12Resource *ib = nullptr;
  {
    auto d = BufferDesc(ib_bytes);
    hr = dev->CreateCommittedResource(HeapPropsPtr(D3D12_HEAP_TYPE_UPLOAD), D3D12_HEAP_FLAG_NONE, &d,
                                     D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&ib));
    CHECK(SUCCEEDED(hr), "create index buffer hr=0x%08lx", (unsigned long)hr);
    if (SUCCEEDED(hr)) {
      void *p = nullptr;
      ib->Map(0, nullptr, &p);
      memcpy(p, indices.data(), ib_bytes);
      ib->Unmap(0, nullptr);
    }
  }

  /* ---- frame constants: two 256-byte slots ---- */
  ID3D12Resource *cb = nullptr;
  {
    auto d = BufferDesc(sizeof(FrameCB) * 5);
    hr = dev->CreateCommittedResource(HeapPropsPtr(D3D12_HEAP_TYPE_UPLOAD), D3D12_HEAP_FLAG_NONE, &d,
                                     D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&cb));
    CHECK(SUCCEEDED(hr), "create constant buffer hr=0x%08lx", (unsigned long)hr);
  }

  const float eye[3] = {3.0f, 2.4f, 5.0f};
  const float at[3] = {0.0f, 1.0f, 0.0f};
  const float up[3] = {0.0f, 1.0f, 0.0f};
  Mat4 view = MatLookAt(eye, at, up);
  Mat4 proj = MatPerspective(45.0f * 3.14159265f / 180.0f, 1.0f, 0.1f, 120.0f);
  /* MatLookAt stores the camera basis in the rows, i.e. it is a column-vector
     matrix, and the projection is written the same way. The concatenation must
     therefore be proj * view, and the shader multiplies with mul(M, v). */
  Mat4 viewproj = MatMul(proj, view);

  if (cb) {
    FrameCB frames[5] = {};
    for (int i = 0; i < 5; i++) {
      Mat4 world = MatIdentity();
      memcpy(frames[i].world, world.m, sizeof(world.m));
      memcpy(frames[i].viewproj, viewproj.m, sizeof(viewproj.m));
      /* Light travels down-right-back; the shader negates it to get L. */
      float ld[3] = {0.52f, -0.74f, -0.42f};
      Vec3Normalize(ld);
      frames[i].lightDir[0] = ld[0];
      frames[i].lightDir[1] = ld[1];
      frames[i].lightDir[2] = ld[2];
      frames[i].lightDir[3] = 0.0f;
      frames[i].cameraPos[0] = eye[0];
      frames[i].cameraPos[1] = eye[1];
      frames[i].cameraPos[2] = eye[2];
      frames[i].cameraPos[3] = 1.0f;
      frames[i].params[0] = 48.0f;  /* specular power */
      frames[i].params[1] = 0.18f;  /* ambient */
      frames[i].params[2] = 0.5f;   /* grid scale */
      /* 0 = sphere, 1 = ground, 2 = winding probe (both probe draws share it),
         3 = textured quad. */
      frames[i].params[3] = i <= 1 ? (float)i : (i == 4 ? 3.0f : 2.0f);
    }
    /* The sphere gets a small rotation so its highlight is not axis aligned. */
    Mat4 rot = MatIdentity();
    const float a = 0.31f;
    rot.m[0][0] = std::cos(a);
    rot.m[0][2] = -std::sin(a);
    rot.m[2][0] = std::sin(a);
    rot.m[2][2] = std::cos(a);
    memcpy(frames[0].world, rot.m, sizeof(rot.m));
    /* DIAG: move the second slot far right so we can see what geometry it draws. */

    void *p = nullptr;
    cb->Map(0, nullptr, &p);
    memcpy(p, frames, sizeof(frames));

    cb->Unmap(0, nullptr);
  }

  /* ---- checker texture, uploaded through a placed footprint ---- */
  const UINT TW = 8, TH = 8, tex_row_pitch = 256; /* texture rows must be 256-aligned */
  const unsigned char texel_a[4] = {25, 90, 240, 255};   /* blue */
  const unsigned char texel_b[4] = {240, 215, 25, 255};  /* yellow */
  ID3D12Resource *texture = nullptr, *tex_upload = nullptr;
  {
    auto d = Tex2DDesc(TW, TH, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE);
    hr = dev->CreateCommittedResource(HeapPropsPtr(D3D12_HEAP_TYPE_DEFAULT), D3D12_HEAP_FLAG_NONE, &d,
                                      D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&texture));
    CHECK(SUCCEEDED(hr), "create texture hr=0x%08lx", (unsigned long)hr);

    auto du = BufferDesc((UINT64)tex_row_pitch * TH);
    hr = dev->CreateCommittedResource(HeapPropsPtr(D3D12_HEAP_TYPE_UPLOAD), D3D12_HEAP_FLAG_NONE, &du,
                                      D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&tex_upload));
    CHECK(SUCCEEDED(hr), "create texture upload hr=0x%08lx", (unsigned long)hr);
    if (texture && tex_upload) {
      void *p = nullptr;
      tex_upload->Map(0, nullptr, &p);
      if (p) {
        /* 4x4 blocks of 2x2 texels, so a point sampler shows both tints. */
        auto *rows = (unsigned char *)p;
        for (UINT y = 0; y < TH; y++) {
          for (UINT x = 0; x < TW; x++) {
            const unsigned char *src = (((x / 2) + (y / 2)) & 1) ? texel_b : texel_a;
            memcpy(rows + y * tex_row_pitch + x * 4, src, 4);
          }
        }
      }
      tex_upload->Unmap(0, nullptr);
    }
  }

  /* A second readback target so the texture contents can be verified on their own,
     independently of the SRV path. */
  ID3D12Resource *tex_readback = nullptr;
  {
    auto d = BufferDesc((UINT64)tex_row_pitch * TH);
    hr = dev->CreateCommittedResource(HeapPropsPtr(D3D12_HEAP_TYPE_READBACK), D3D12_HEAP_FLAG_NONE, &d,
                                      D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&tex_readback));
    CHECK(SUCCEEDED(hr), "create texture readback hr=0x%08lx", (unsigned long)hr);
  }

  /* ---- render target, depth, readback ---- */
  ID3D12Resource *rt = nullptr, *depth = nullptr, *readback = nullptr;
  {
    auto d = Tex2DDesc(S, S, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    D3D12_CLEAR_VALUE cv = {};
    cv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    memcpy(cv.Color, clear_rgba, sizeof(clear_rgba));
    hr = dev->CreateCommittedResource(HeapPropsPtr(D3D12_HEAP_TYPE_DEFAULT), D3D12_HEAP_FLAG_NONE, &d,
                                     D3D12_RESOURCE_STATE_RENDER_TARGET, &cv, IID_PPV_ARGS(&rt));
    CHECK(SUCCEEDED(hr), "create render target hr=0x%08lx", (unsigned long)hr);

    auto dd = Tex2DDesc(S, S, DXGI_FORMAT_D32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    D3D12_CLEAR_VALUE dcv = {};
    dcv.Format = DXGI_FORMAT_D32_FLOAT;
    dcv.DepthStencil.Depth = 1.0f;
    hr = dev->CreateCommittedResource(HeapPropsPtr(D3D12_HEAP_TYPE_DEFAULT), D3D12_HEAP_FLAG_NONE, &dd,
                                     D3D12_RESOURCE_STATE_DEPTH_WRITE, &dcv, IID_PPV_ARGS(&depth));
    CHECK(SUCCEEDED(hr), "create depth buffer hr=0x%08lx", (unsigned long)hr);

    auto rd = BufferDesc((UINT64)row_pitch * S);
    hr = dev->CreateCommittedResource(HeapPropsPtr(D3D12_HEAP_TYPE_READBACK), D3D12_HEAP_FLAG_NONE, &rd,
                                     D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback));
    CHECK(SUCCEEDED(hr), "create readback buffer hr=0x%08lx", (unsigned long)hr);
  }

  if (!rt || !depth || !readback || !vb || !ib || !cb) {
    if (rt) rt->Release();
    if (depth) depth->Release();
    if (readback) readback->Release();
    if (vb) vb->Release();
    if (ib) ib->Release();
    if (cb) cb->Release();
    pso->Release();
    root->Release();
    return g_checks_failed + 1;
  }

  /* ---- descriptor heaps ---- */
  ID3D12DescriptorHeap *rtv_heap = nullptr, *dsv_heap = nullptr, *cbv_heap = nullptr;
  {
    D3D12_DESCRIPTOR_HEAP_DESC hd = {};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hd.NumDescriptors = 1;
    hr = dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtv_heap));

    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    hr = dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&dsv_heap));

    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 6; /* five CBVs plus the texture SRV */
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    hr = dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&cbv_heap));
    CHECK(SUCCEEDED(hr), "create descriptor heaps hr=0x%08lx", (unsigned long)hr);
  }

  D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtv_heap->GetCPUDescriptorHandleForHeapStart();
  D3D12_CPU_DESCRIPTOR_HANDLE dsv = dsv_heap->GetCPUDescriptorHandleForHeapStart();
  dev->CreateRenderTargetView(rt, nullptr, rtv);
  dev->CreateDepthStencilView(depth, nullptr, dsv);

  const UINT cbv_stride = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  D3D12_CPU_DESCRIPTOR_HANDLE cbv_cpu = cbv_heap->GetCPUDescriptorHandleForHeapStart();
  D3D12_GPU_DESCRIPTOR_HANDLE cbv_gpu = cbv_heap->GetGPUDescriptorHandleForHeapStart();
  {
    D3D12_CONSTANT_BUFFER_VIEW_DESC cbd = {};
    cbd.SizeInBytes = sizeof(FrameCB);
    cbd.BufferLocation = cb->GetGPUVirtualAddress();
    for (int i = 0; i < 5; i++) {
      D3D12_CPU_DESCRIPTOR_HANDLE slot = cbv_cpu;
      slot.ptr += (SIZE_T)i * cbv_stride;
      cbd.BufferLocation = cb->GetGPUVirtualAddress() + (UINT64)i * sizeof(FrameCB);
      dev->CreateConstantBufferView(&cbd, slot);
    }
    D3D12_CPU_DESCRIPTOR_HANDLE srv_cpu = cbv_cpu;
    srv_cpu.ptr += (SIZE_T)5 * cbv_stride;
    dev->CreateShaderResourceView(texture, nullptr, srv_cpu);
  }

  /* ---- record ---- */
  ID3D12CommandQueue *queue = nullptr, *queue2 = nullptr;
  ID3D12CommandAllocator *alloc = nullptr;
  ID3D12GraphicsCommandList *list = nullptr;
  ID3D12Fence *fence = nullptr;
  HANDLE event = nullptr;
  {
    D3D12_COMMAND_QUEUE_DESC qd = {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    hr = dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue));
    CHECK(SUCCEEDED(hr), "create command queue hr=0x%08lx", (unsigned long)hr);

    /* A second queue as well: multi-queue submission is part of the surface a
     * real title touches. */
    hr = dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue2));
    CHECK(SUCCEEDED(hr), "create second command queue hr=0x%08lx", (unsigned long)hr);

    hr = dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc));
    hr = dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, IID_PPV_ARGS(&list));
    hr = dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    event = CreateEventA(nullptr, FALSE, FALSE, nullptr);
  }

  if (!queue || !alloc || !list || !fence || !event) {
    printf("  FAIL  command recording objects could not be created\n");
    g_checks_failed++;
  } else {
    D3D12_VIEWPORT vp = {0.0f, 0.0f, (float)S, (float)S, 0.0f, 1.0f};
    D3D12_RECT scissor = {0, 0, (LONG)S, (LONG)S};

    list->SetGraphicsRootSignature(root);
    list->SetPipelineState(pso);
    list->SetDescriptorHeaps(1, &cbv_heap);
    list->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
    list->RSSetViewports(1, &vp);
    list->RSSetScissorRects(1, &scissor);
    list->ClearRenderTargetView(rtv, clear_rgba, 0, nullptr);
    list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);

    D3D12_VERTEX_BUFFER_VIEW vbv = {};
    vbv.BufferLocation = vb->GetGPUVirtualAddress();
    vbv.SizeInBytes = vb_bytes;
    vbv.StrideInBytes = sizeof(Vtx);
    D3D12_INDEX_BUFFER_VIEW ibv = {};
    ibv.BufferLocation = ib->GetGPUVirtualAddress();
    ibv.SizeInBytes = ib_bytes;
    ibv.Format = DXGI_FORMAT_R16_UINT;
    list->IASetVertexBuffers(0, 1, &vbv);
    list->IASetIndexBuffer(&ibv);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    /* Two constant records in one buffer, each bound through its own descriptor
       slot. The ground shades differently from the sphere, so a correct frame
       proves the rebuilt descriptor table actually reached the shader. */
    list->SetGraphicsRootDescriptorTable(0, cbv_gpu);
    list->DrawIndexedInstanced(sphere_indices, 1, 0, 0, 0);
    D3D12_GPU_DESCRIPTOR_HANDLE slot_gpu = cbv_gpu;
    slot_gpu.ptr += cbv_stride;
    list->SetGraphicsRootDescriptorTable(0, slot_gpu);
    list->DrawIndexedInstanced(ground_indices, 1, sphere_indices, 0, 0);

    /* Upload the checker texture, then make it readable in the pixel shader. */
    if (texture && tex_upload) {
      D3D12_TEXTURE_COPY_LOCATION dst = {};
      dst.pResource = texture;
      dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
      dst.SubresourceIndex = 0;
      D3D12_TEXTURE_COPY_LOCATION src = {};
      src.pResource = tex_upload;
      src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
      src.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      src.PlacedFootprint.Footprint.Width = TW;
      src.PlacedFootprint.Footprint.Height = TH;
      src.PlacedFootprint.Footprint.Depth = 1;
      src.PlacedFootprint.Footprint.RowPitch = tex_row_pitch;
      list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
      if (tex_readback) {
        /* Round trip the texels back so an empty texture and a broken SRV cannot be
           confused with each other. */
        Transition(list, texture, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION rb_dst = {};
        rb_dst.pResource = tex_readback;
        rb_dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        rb_dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        rb_dst.PlacedFootprint.Footprint.Width = TW;
        rb_dst.PlacedFootprint.Footprint.Height = TH;
        rb_dst.PlacedFootprint.Footprint.Depth = 1;
        rb_dst.PlacedFootprint.Footprint.RowPitch = tex_row_pitch;
        D3D12_TEXTURE_COPY_LOCATION rb_src = {};
        rb_src.pResource = texture;
        rb_src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        rb_src.SubresourceIndex = 0;
        list->CopyTextureRegion(&rb_dst, 0, 0, 0, &rb_src, nullptr);
        Transition(list, texture, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
      } else {
        Transition(list, texture, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
      }

      D3D12_GPU_DESCRIPTOR_HANDLE tex_cb = cbv_gpu;
      tex_cb.ptr += (SIZE_T)4 * cbv_stride;
      list->SetGraphicsRootDescriptorTable(0, tex_cb);
      D3D12_GPU_DESCRIPTOR_HANDLE srv_gpu = cbv_gpu;
      srv_gpu.ptr += (SIZE_T)5 * cbv_stride;
      list->SetGraphicsRootDescriptorTable(1, srv_gpu);
      list->DrawIndexedInstanced(probe_indices, 1, textured_start, 0, 0);
    }

    /* Left pair: culling off, so both the clockwise and counter-clockwise quad
       reach the shader and SV_IsFrontFace separates them. */
    for (int i = 0; i < 2; i++) {
      D3D12_GPU_DESCRIPTOR_HANDLE probe = cbv_gpu;
      probe.ptr += (SIZE_T)(2 + i) * cbv_stride;
      list->SetGraphicsRootDescriptorTable(0, probe);
      list->DrawIndexedInstanced(probe_indices, 1, probe_start + i * probe_indices, 0, 0);
    }

    /* Right pair: back-face culling on. The clockwise quad must survive and the
       counter-clockwise one must vanish, which is what D3D's default front-face
       rule requires. */
    list->SetPipelineState(pso_cull);
    for (int i = 0; i < 2; i++) {
      D3D12_GPU_DESCRIPTOR_HANDLE probe = cbv_gpu;
      probe.ptr += (SIZE_T)(2 + i) * cbv_stride;
      list->SetGraphicsRootDescriptorTable(0, probe);
      list->DrawIndexedInstanced(probe_indices, 1, probe_start + (2 + i) * probe_indices, 0, 0);
    }

    Transition(list, rt, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);

    D3D12_TEXTURE_COPY_LOCATION dst = {};
    dst.pResource = readback;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Offset = 0;
    dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    dst.PlacedFootprint.Footprint.Width = S;
    dst.PlacedFootprint.Footprint.Height = S;
    dst.PlacedFootprint.Footprint.Depth = 1;
    dst.PlacedFootprint.Footprint.RowPitch = row_pitch;
    D3D12_TEXTURE_COPY_LOCATION src = {};
    src.pResource = rt;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);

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

    /* ---- read back and look at it ---- */
    void *p = nullptr;
    hr = readback->Map(0, nullptr, &p);
    CHECK(SUCCEEDED(hr) && p != nullptr, "map readback buffer");

    if (SUCCEEDED(hr) && p) {
      const unsigned char *px = (const unsigned char *)p;
      unsigned long long covered = 0;
      double luma_sum = 0.0, left_sum = 0.0, right_sum = 0.0;
      unsigned long long left_n = 0, right_n = 0;
      unsigned long long probe_front[2] = {0, 0}, probe_back[2] = {0, 0};
      unsigned long long texel_blue = 0, texel_yellow = 0;
      double max_luma = 0.0, min_luma = 1e9;

      for (UINT y = 0; y < S; y++) {
        for (UINT x = 0; x < S; x++) {
          const unsigned char *c = px + (size_t)y * row_pitch + (size_t)x * 4;
          float r = c[0] / 255.0f, g = c[1] / 255.0f, b = c[2] / 255.0f;
          float l = 0.2126f * r + 0.7152f * g + 0.0722f * b;

          float dr = r - clear_rgba[0], dg = g - clear_rgba[1], db = b - clear_rgba[2];
          if (dr * dr + dg * dg + db * db > 4e-4f)
            covered++;

          /* Winding probes are painted pure green (front) or pure magenta (back). */
          const int half = x < S / 2 ? 0 : 1;
          if (g > 0.55f && r < 0.35f && b < 0.35f)
            probe_front[half]++;
          else if (r > 0.55f && b > 0.55f && g < 0.35f)
            probe_back[half]++;

          /* The checker texture's two tints: blue (25,90,240) and yellow
             (240,215,25). Nothing else in the scene comes near either. */
          if (b > 0.6f && r < 0.3f && g > 0.15f && g < 0.55f)
            texel_blue++;
          else if (r > 0.6f && g > 0.6f && b < 0.3f)
            texel_yellow++;

          luma_sum += l;
          if (l > max_luma)
            max_luma = l;
          if (l < min_luma)
            min_luma = l;

          /* Restrict the left/right comparison to the sphere's part of the
           * frame (middle band) so the symmetric ground does not wash it out. */
          if (y > S * 0.22f && y < S * 0.68f && x > S * 0.28f && x < S * 0.72f) {
            if (x < S / 2) {
              left_sum += l;
              left_n++;
            } else {
              right_sum += l;
              right_n++;
            }
          }
        }
      }
      const double coverage = (double)covered / (double)(S * S);
      const double mean_luma = luma_sum / (double)(S * S);
      const double left_avg = left_n ? left_sum / (double)left_n : 0.0;
      const double right_avg = right_n ? right_sum / (double)right_n : 0.0;

      printf("\n-- render stats --------------------------------------------------\n");
      printf("  draw calls                : 7 (sphere %u tris, ground %u tris, 4 winding probes, 1 textured)\n",
             sphere_indices / 3, ground_indices / 3);
      printf("  coverage (non-background): %.1f%%\n", coverage * 100.0);
      printf("  mean luma                 : %.4f\n", mean_luma);
      printf("  min / max luma            : %.4f / %.4f\n", min_luma, max_luma);
      printf("  sphere band left / right  : %.4f / %.4f\n", left_avg, right_avg);
      printf("  winding probes (cull off) : front %llu px, back %llu px\n", probe_front[0],
             probe_back[0]);
      printf("  winding probes (cull back): front %llu px, back %llu px\n", probe_front[1],
             probe_back[1]);
      printf("  checker texture           : blue %llu px, yellow %llu px\n", texel_blue, texel_yellow);

      /* Independently confirm what the texture actually holds: a texture that never
         received its upload and a broken SRV look identical on screen otherwise. */
      if (tex_readback) {
        void *tp = nullptr;
        if (SUCCEEDED(tex_readback->Map(0, nullptr, &tp)) && tp) {
          const unsigned char *t = (const unsigned char *)tp;
          char line[256];
          int n = snprintf(line, sizeof(line), "  texture texels (0,0)(1,0)(0,1)(1,1):");
          for (int i = 0; i < 4 && n > 0 && (size_t)n < sizeof(line); i++) {
            const unsigned char *c = t + (i / 2) * tex_row_pitch + (i % 2) * 4;
            n += snprintf(line + n, sizeof(line) - (size_t)n, " (%u,%u,%u)", c[0], c[1], c[2]);
          }
          printf("%s\n", line);
          const unsigned char *t00 = t;
          CHECK(t00[0] == 25 && t00[1] == 90 && t00[2] == 240,
                "the texture holds the uploaded texel (%u,%u,%u)", t00[0], t00[1], t00[2]);
          tex_readback->Unmap(0, nullptr);
        }
      }
      printf("-----------------------------------------------------------------\n\n");

      CHECK(coverage > 0.15, "geometry covered the frame (%.1f%%)", coverage * 100.0);
      CHECK(max_luma > 0.90, "a specular highlight exists (max luma %.3f)", max_luma);
      CHECK(left_avg > right_avg + 0.02, "the light comes from the left (%.3f vs %.3f)", left_avg, right_avg);
      CHECK(mean_luma > 0.04 && mean_luma < 0.75, "the frame is neither black nor blown out (%.4f)", mean_luma);

      /* SV_IsFrontFace must separate the two windings when nothing is culled. */
      CHECK(probe_front[0] > 40, "SV_IsFrontFace reports the clockwise quad as front (%llu px)",
            probe_front[0]);
      CHECK(probe_back[0] > 40, "SV_IsFrontFace reports the counter-clockwise quad as back (%llu px)",
            probe_back[0]);
      /* And back-face culling must drop exactly the back-facing one. */
      CHECK(probe_front[1] > 40, "a front-facing triangle survives CULL_MODE_BACK (%llu px)",
            probe_front[1]);
      CHECK(probe_back[1] == 0, "a back-facing triangle is removed by CULL_MODE_BACK (%llu px)",
            probe_back[1]);

      /* The SRV + static sampler path: both checker tints have to show up, and in
         comparable amounts, or the texture never reached the shader. */
      CHECK(texel_blue > 300, "the sampled texture shows its first tint (%llu px)", texel_blue);
      CHECK(texel_yellow > 300, "the sampled texture shows its second tint (%llu px)", texel_yellow);
      {
        const double lo = texel_blue < texel_yellow ? (double)texel_blue : (double)texel_yellow;
        const double hi = texel_blue < texel_yellow ? (double)texel_yellow : (double)texel_blue;
        CHECK(hi > 0.0 && lo / hi > 0.3, "both checker tints cover a similar area (%.2f)", hi > 0.0 ? lo / hi : 0.0);
      }

      /* Write it out so a human can look at it. Gamma-corrected for viewing;
       * the stats above are on the linear values. */
      FILE *f = fopen("dx12_render.ppm", "wb");
      if (f) {
        fprintf(f, "P6\n%u %u\n255\n", S, S);
        for (UINT y = 0; y < S; y++) {
          for (UINT x = 0; x < S; x++) {
            const unsigned char *c = px + (size_t)y * row_pitch + (size_t)x * 4;
            unsigned char out[3];
            for (int k = 0; k < 3; k++) {
              float v = c[k] / 255.0f;
              v = std::pow(v, 1.0f / 2.2f);
              int iv = (int)(v * 255.0f + 0.5f);
              out[k] = (unsigned char)(iv < 0 ? 0 : (iv > 255 ? 255 : iv));
            }
            fwrite(out, 1, 3, f);
          }
        }
        fclose(f);
        printf("wrote dx12_render.ppm (%ux%u)\n", S, S);
      } else {
        printf("could not write dx12_render.ppm\n");
      }

      /* Unmap only after the pixel data has been used: everything above walks
       * the mapped pointer directly. */
      readback->Unmap(0, nullptr);
    }
  }

  if (event)
    CloseHandle(event);
  if (list) list->Release();
  if (alloc) alloc->Release();
  if (fence) fence->Release();
  if (queue2) queue2->Release();
  if (queue) queue->Release();
  if (cbv_heap) cbv_heap->Release();
  if (dsv_heap) dsv_heap->Release();
  if (rtv_heap) rtv_heap->Release();
  if (readback) readback->Release();
  if (depth) depth->Release();
  if (rt) rt->Release();
  if (cb) cb->Release();
  if (ib) ib->Release();
  if (vb) vb->Release();
  pso->Release();
  root->Release();
  return g_checks_failed;
}

int main() {
  printf("dxmt d3d12 capability probe + renderer\n\n");

  ID3D12Device *dev = nullptr;
  HRESULT hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev));
  if (FAILED(hr)) {
    printf("FATAL: D3D12CreateDevice(minimum 12_0) failed hr=0x%08lx\n", (unsigned long)hr);
    printf("The device still refuses a 12_0 minimum, so no title would get this far.\n");
    return 1;
  }
  ProbeCapabilities(dev);

  printf("-- rendering ----------------------------------------------------\n");
  int failures = RenderScene(dev);
  dev->Release();
  printf("\n%s (%d failed checks)\n", failures ? "RENDER TEST FAILED" : "RENDER TEST PASSED", failures);
  return failures;
}
