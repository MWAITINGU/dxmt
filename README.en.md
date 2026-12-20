# What this fork is: a D3D12 extension, debugged only on Apple M4, never tested with a real game

中文版见 [README.md](README.md)。

This repository is a personal fork of [3Shain/dxmt](https://github.com/3Shain/dxmt); the work branch is based on
upstream `main` at `ca4f7fb`. It does exactly one thing: push the in-tree, previously experimental D3D12 backend
forward, as close to the D3DMetal capability surface as it can get.

**Work branch**: `local/d3d12-caps-debug` (all D3D12 changes live on this branch)　·　**Same notice**: `docs/FORK-D3D12-NOTICE.md`

`main` follows upstream (currently `f9bff57`) and only adds this notice on top of it.

## Three premises (read these before evaluating any conclusion below)

1. **Debugged on Apple M4 only.** The query / counter / sampling paths were written against the Metal capabilities
   measured on this machine. Nothing was validated on Intel Macs, AMD Macs, M1–M3 or the A series; behaviour on other
   hardware may be completely different.
2. **No game has ever been tested.** Validation reaches compile level plus the in-repo probes:
   - arm64ec cross build passes (`.github/workflows/local-d3d12-build.yml`, artifact `d3d12-arm64ec`)
   - every translation unit touched by a change compiles with mingw
   - `src/dxmt/dxmt_command.metal` compiles with `xcrun metal`

   The three windowless probes shipped in the repo have been run on this machine (Apple M4 + Wine 11.2 + arm64ec);
   see "Local test results" below: `dx12_smoke` 11/11 (the flaky read of 0 on standalone timestamps was fixed this
   round, see "Known defects"), all twelve image / winding / texture assertions of
   `dx12_render` pass, and all sixty assertions of `dx12_caps2` (compressed textures / MRT / depth / sRGB) pass.
   Everything else — runtime correctness, performance, stability — is still unknown. "Implemented" in this document
   means the code path exists and links, not that it behaves correctly inside a real application.
3. **Personal testing only, non-commercial.** Not for commercial distribution or commercial products; see
   `docs/LOCAL-EXPERIMENT-NOTICE.md` for license and disclaimer.

In addition, this repository's `AGENTS.md` forbids using AI-generated code for upstream contributions. **Nothing on
this branch is pushed upstream as a PR**; its value is as a design reference for the maintainer to judge by hand
(the technical conclusions are collected in `docs/D3D12_ROADMAP.md`).

## Local test results (Apple M4, Wine 11.2, arm64ec)

GitHub Actions is no longer used (Actions is disabled on the fork, `workflow dispatch` returns 422). Instead the
build runs locally: `toolchains/llvm-mingw` (clang 23) + `toolchains/wine` (11.2) + meson
`--cross-file build-arm64ec.txt`, and `meson compile -C build` completes 200/200 targets.

`dx12_smoke.exe` (interface / capability / command-path cases):

| Case group | Result |
|---|---|
| device_interfaces / feature_support / rootsig / descriptor heaps | pass |
| pipeline_library (incl. PS root-signature linking) | pass |
| bundle (incl. Clear replay, set-RT-before-record) | pass |
| shared_handle / shared_by_name (name export + in-process handle table) | pass |
| queries / timestamps | pass (the flaky read of 0 on standalone timestamps is fixed: a 1x1 render pass carries the sample, 8/8 non-zero) |

`dx12_queues.exe` (engine-shaped cases: COPY-queue round trip / async compute across queues / partial texture upload):

```
  ok   COPY queue: 1024 bytes round-tripped through a staging buffer
  ok   COMPUTE queue: 64 lane dispatch reached a COPY queue readback intact
  ok   partial upload: 16x16 sub-rect landed at (8,8) with exact bytes
  ok   partial upload: texels outside the sub-rect untouched

9 checks, 0 failed
```

`dx12_render.exe` (a pure DX12 mini renderer: sphere + ground grid + directional light + specular + distance fog +
winding probes + textured quad):

```
-- render stats --------------------------------------------------
  draw calls                : 7 (sphere 4096 tris, ground 2 tris, 4 winding probes, 1 textured)
  coverage (non-background): 59.3%
  mean luma                 : 0.2542
  min / max luma            : 0.0594 / 0.9926
  sphere band left / right  : 0.2977 / 0.2181
  winding probes (cull off) : front 1319 px, back 1508 px
  winding probes (cull back): front 2487 px, back 0 px
  checker texture           : blue 3378 px, yellow 3346 px
  texture texels            : (25,90,240) (25,90,240) (25,90,240) (25,90,240)
-----------------------------------------------------------------
  ok  geometry covered the frame (59.3%)
  ok  a specular highlight exists (max luma 0.993)
  ok  the light comes from the left (0.298 vs 0.218)
  ok  the frame is neither black nor blown out (0.2542)
  ok  SV_IsFrontFace reports the clockwise quad as front (1319 px)
  ok  SV_IsFrontFace reports the counter-clockwise quad as back (1508 px)
  ok  a front-facing triangle survives CULL_MODE_BACK (2487 px)
  ok  a back-facing triangle is removed by CULL_MODE_BACK (0 px)
  ok  the texture holds the uploaded texel (25,90,240)
  ok  the sampled texture shows its first tint (3378 px)
  ok  the sampled texture shows its second tint (3346 px)
  ok  both checker tints cover a similar area (0.99)
```

The frame actually read back (512×512, exported by `dx12_render.exe` itself as PPM and converted to PNG, no second
gamma applied):

![dx12_render: one frame rendered by the D3D12 backend on this machine](docs/images/dx12_render.png)

The image maps one-to-one onto the assertions: a lit sphere in the middle (highlight upper-left, peak 0.993), an
orthographic grid floor below it, two green/magenta billboard pairs on the left as winding probes (green = clockwise
front face, magenta = counter-clockwise back face; the right pair loses its magenta once back-face culling is on),
and a blue/yellow checkerboard quad at the lower right. No shadows, no post-processing — this frame only proves that
"vertex / pixel pipeline, depth, culling, textures and samplers run on Metal"; it proves nothing about image quality.

The last four checks are the **texture / sampler** cases added in that round: an 8×8 blue/yellow checker texture is
uploaded through an upload buffer + `CopyTextureRegion` (`RowPitch = 256`) into a default-heap texture, transitioned
to `PIXEL_SHADER_RESOURCE`, and sampled in the pixel shader by a `Texture2D` with a static sampler (`s0`, POINT +
CLAMP) on a camera-facing quad. Besides counting blue/yellow pixels, the test copies the texture back and compares
the texels themselves — otherwise "texture never uploaded" and "SRV not bound" look identical on screen (both
black), and that copy-back is exactly how the bug was found. It also covers `D3D12_SRV_DIMENSION_TEXTURE2D`, a
static sampler in the root signature, and two descriptor tables (CBV table + SRV table) coexisting in one root
signature.

The four middle checks are the **winding / culling probes**: four camera-facing billboards, clockwise quads (the
front face under D3D12's default `FrontCounterClockwise = FALSE`) painted pure green and counter-clockwise ones pure
magenta; the left pair is drawn with `CULL_MODE_NONE`, the right pair with a second PSO using `CULL_MODE_BACK`.
Pixel counts after readback: with culling off both green and magenta appear (`SV_IsFrontFace` distinguishes the two
windings); with back-face culling on only green remains (magenta drops to 0, so what got culled was the back face,
not the front). This also pins down "is the cull direction inverted", which matters because real games cull
everything — an inverted direction makes whole meshes disappear.

Defects that this round exposed and fixed:

1. **A null root signature was treated as RTS0**: with `pDesc->pRootSignature == nullptr` the shader's own DXBC was
   fed to airconv as a root signature, tripping an `invalid root signature blob` assert. Now the rootsig data item is
   only chained when the shader really embeds `[RootSignature]` (both graphics and compute paths).
2. **Clear inside a bundle was dropped**: `ExecuteBundle` only handled Render/Compute/Blit passes, so Clear fell into
   `skipped`; on top of that the outer loop walked `encoder_lists_`, which stores only Null list heads, while real
   passes hang off `head.next`, so concatenation never worked at all. Now it walks both levels and handles
   `EncoderType::Clear`.
3. **Shared textures were not shareable**: `InitializeSharedAllocation` allocated a plain texture (mach port always
   0), and Metal only shares private-storage textures. Added `Shared` + `CpuInvisible` flags, plus a fallback to
   name-based export + in-process handle table when `D3DKMTShareObjects` is unavailable; also fixed a bit-width
   mismatch in the shared-handle encoding in `d3d12_device.cpp` (the magic's bit 44 collided with the 48-bit mask,
   so every handle failed to parse).
4. **Reading `SV_IsFrontFace` in a pixel shader asserted immediately**: the `DCL_INPUT_PS_SGV` branch fed the system
   value's `InterpolationMode` to `to_air_interpolation` unconditionally, while the compiler often fills
   `D3D10_SB_INTERPOLATION_UNDEFINED` for `SV_IsFrontFace`, falling into `default: assert(0)` and making the whole
   pixel shader uncompilable. System values do not interpolate, so the mode is no longer consulted
   (`InputFrontFacing` / `InputSampleIndex` are defined directly); `D3D10_SB_INTERPOLATION_UNDEFINED` now falls back
   to `center_perspective` (the D3DC convention for an unset mode) instead of asserting. The DXIL path never had
   this problem.
5. **Out-of-bounds descriptor-heap writes were silent**: entry points such as `CreateShaderResourceView` return
   `void`, and the heap's `Add*View` only returned `E_INVALIDARG` on an out-of-range index, so the caller never saw
   it, the descriptor was lost and the shader read 0. An `ERR` (printing index and heap capacity) was added to the
   SRV path. The concrete case: a heap with 5 entries receiving an SRV at index 5. The D3D12 debug layer reports
   this; dxmt used to say nothing.
6. **Test side**: `line` is a compiler keyword. Also, the first attempt at two-sided `SV_IsFrontFace` lighting made
   the whole ground dark — because of the test geometry itself: the ground quad's default winding came out as a
   **back face** (`front == false` → normal flipped → ambient only). Switching the quad to clockwise front face
   restored the image. Not a backend defect, but it explains the "dark ground" from the previous round.

### `dx12_caps2.exe`: what must be verified before deferred rendering

The second probe asks one question: for a G-Buffer renderer's dependency list, did the backend get it right?
All sixty assertions are green:

```
-- second capability probe --------------------------------------
  ok  a zero-binding full screen draw reaches the target (255,0,255)
  ok  target 0 holds the solid colour (255,0,0)
  ok  target 1 holds the interpolated uv (128,127,0)
  ok  an sRGB target encodes 0.5 linear as 188 (want 188)
  ok  the nearer quad wins the depth test (255,0,0)
  ok  the farther quad survives outside the near one (0,0,255)
  ok  BC1 decodes red|blue (255,0,0)|(0,0,255)
  ok  BC3 decodes red|blue (255,0,0)|(0,0,255)
  ok  BC4 decodes 200|60 (200)|(60)
  ok  BC5 decodes (r,g) as (200,60,0,255)|(60,200,0,255)
  ok  the BC1 blocks survive a texture round trip unchanged
  ok  the BC2 blocks survive a texture round trip unchanged
  ok  the BC6H blocks survive a texture round trip unchanged
  ok  the BC7 blocks survive a texture round trip unchanged
  (the rest are resource-creation and footprint self-checks)
```

It also writes `dx12_caps2.ppm`: the BC quad, the depth image, MRT target 1 and the sRGB target stitched into a 2×2.
Four BC quads (red|blue, red|blue, dark red|darker, orange|green), the depth image (blue background + red square in
the middle), the uv gradient of MRT target 1 and the 188 grey of an sRGB target are visible at a glance:

![dx12_caps2: four targets stitched into a 2×2](docs/images/dx12_caps2.png)

Top-left: four BC quads (BC1 red|blue, BC3 red|blue, BC4 dark red|darker, BC5 orange|green). Top-right: the depth
image (blue background + red square in the middle; deep blue is the far quad occluded by the near one). Bottom-left:
the uv gradient of MRT target 1. Bottom-right: the grey at 188 produced by writing 0.5 linear into an sRGB target.

It pins down:

- **Compressed textures (BC1/BC3/BC4/BC5)**: an 8×8 texture is packed into an upload buffer following the layout
  returned by `GetCopyableFootprints`, copied into a default heap with `CopyTextureRegion`, drawn into the four
  quadrants with POINT sampling, and the decoded colours are compared one by one. BC2 / BC6H / BC7 are only checked
  at **byte level** (upload → texture → readback, memcmp per block): how a block decodes is Metal's business, how it
  is moved is the backend's, and separating them keeps "decodes right but moves wrong" from being confused with
  "not implemented". BC4/BC5 use **equal endpoints** (`r0 == r1`) so every index decodes to the same value and the
  assertion does not depend on the hardware's interpolation rules.
- **Multiple render targets**: one PSO with two RTs; `SV_Target0` gets a solid colour and `SV_Target1` the
  interpolated uv. The two images differ, so "wrote only RT0" is caught (RT1's centre must be 128,127,0, not 0).
- **Depth**: `D32_FLOAT` with `DepthEnable/DEPTH_WRITE_MASK_ALL/LESS`, far blue quad first, near red quad second. The
  centre must be red (near wins); corners outside the near quad must stay blue (the far one is still there).
- **sRGB render target**: writing 0.5 linear into `R8G8B8A8_UNORM_SRGB` must read back about 188 — the write side is
  encoded by hardware, so a backend that builds the texture as UNORM reads 128 here.

Backend defects fixed in that round (all on the BC path; compressed textures were **completely unusable** before):

1. **`GetCopyableFootprints` gave up on BC formats**: `MTL_DXGI_FORMAT_DESC.BytesPerTexel` is 0 for BC (a block has
   no "single texel"), the footprint computation read 0, logged `ERR` and returned total = 0, so applications never
   got a layout and no BC texture could be uploaded. Now BC uses `BlockSize` (8 or 16 bytes) for the row byte count.
2. **`CopyTextureRegion` used offset 0 for BC**: both buffer→texture and texture→buffer computed the block offset as
   `(x / 4) * BytesPerTexel`, again losing the horizontal offset because `BytesPerTexel == 0`; only fully
   row-aligned copies happened to work. Now BC uses `BlockSize`.
3. **Wrong block-alignment check in `WriteToSubresource` / `ReadFromSubresource`**: it tested
   `box & (BlockSize - 1)`, i.e. treated the **block width in bytes** (8 or 16) as a **pixel alignment
   requirement**, rejecting legal block boundaries such as `x = 4`. Now it checks 4-pixel alignment.

Two test-side pitfalls worth recording:

- **Zero-initialised `D3D12_GRAPHICS_PIPELINE_STATE_DESC.SampleMask` masks out every sample**: `Clear*View` still
  works, but draws write no pixel at all, which looks like "the backend does not render". The first run of this probe
  came out fully black for this reason; a "zero-binding full-screen triangle" control case is what separated it from
  a real defect.
- **A BC texture must finish uploading *before* the draw that samples it**; if `CopyTextureRegion` is recorded after
  the draw, the texture is still `COPY_DEST` and sampling reads an empty texture — the symptom is indistinguishable
  from "BC not implemented at all".

## Disconfirmed "suspected defects" (falsified by experiment, do not act on them again)

- **"Rebinding a root descriptor table to a non-zero offset inside one descriptor heap does not take effect" — wrong,
  already falsified.** The second draw seemed to read the first slot, and it was recorded as a backend defect.
  Bisection later proved the backend was right and the test was wrong: its `struct FrameCB` was only 176 bytes while
  the second CBV was created at a 256-byte stride, so `memcpy` wrote the second record at +176 and the second draw
  got a misaligned / out-of-range CBV. The decisive experiment pointed two CBVs at the **same** VA (still in `base`
  and `base + 32` tables) and the frame became complete immediately. The fix is to declare `FrameCB` as
  `alignas(256)` and place records on a 256-byte stride. **The root descriptor table offset path was always fine**;
  multiple CBVs in one heap are verified working.

## Known defects (exposed by real runs, not fixed yet)

- **The `D3DCompile` failure path crashes**: a compile error is followed by `libc++abi: Pure virtual function
  called!`; the error message prints but the process exits afterwards.
- ~~**Standalone timestamp samples randomly read 0**~~ -> **fixed (carried by a 1x1 render pass).** `EndQuery(TIMESTAMP)`
  with no open pass must open a one-shot pass that only carries boundary samples, because Apple only supports encoder
  boundary sampling. The old conclusion was "reads 0 about 1 run in 3"; this round split it into three measurable
  variables, 8 runs each, running only `dx12_smoke timestamp`:

  | Carrier pass | Non-zero runs |
  |---|---|
  | one-shot blit (original implementation) | 3 / 8 |
  | one-shot compute | 3 / 8 |
  | no pass, sample left for the next real pass | 0 / 8 |

  So **the carrier type is not the variable**: blit and compute tie, and no pass always yields 0. On failure both
  samples read 0 together (all lost within one command buffer); on success both increment normally. Combined with
  the device capabilities (`AtStageBoundary` is YES, `AtBlitBoundary` / `AtDispatchBoundary` are NO) the root cause
  follows directly: "boundary sampling on an empty encoder" is unreliable on M4, and the only supported point is a
  render pass stage boundary.

  The fix is the direct consequence of that: **carry the sample in a 1x1 single-attachment render pass**. The device
  lazily creates a 1x1 RGBA8 render target (`MTLD3D12Device::GetCounterCarrier()`); when an isolated timestamp
  arrives, the list opens a pass holding only that texture (`loadAction = clear`, `storeAction = dontCare`, nothing
  is drawn) and the sample is pinned to the pass end boundary. Re-measured with the same protocol (8 runs each):

  | Carrier pass | Non-zero runs |
  |---|---|
  | one-shot blit (old default) | 5 / 8 |
  | one-shot compute | 3 / 8 |
  | no pass | 0 / 8 |
  | **1x1 render pass (new default)** | **8 / 8** |

  The cost is one extra empty pass encoder per isolated timestamp (one pixel, no store); measured against
  `dx12_smoke` / `dx12_render` / `dx12_tiles` / `dx12_queues` it changes nothing (all green). The switch is now
  `DXMT_D3D12_COUNTER_CARRIER=render|blit|compute|none`, **`render` by default**, with the other values kept for
  comparison. `dx12_smoke` is now **11/11**, so the earlier "1 failed" wording is obsolete.

  The four earlier experiments (stuffing fill/copy into the pass is worse, shared/private storage makes no
  difference, sampling pinned at the start boundary does not help) still hold and agree: they are different faces of
  the same "empty encoder" problem. **Known impact**: only isolated timestamps (with no render/compute pass
  accompanying them in the list) hit it; per-pass timestamps in a normal game go through Render/Compute pass
  boundaries and are correct in practice.

  Two debug switches came with this change: `DXMT_D3D12_COUNTER_CARRIER=render|blit|compute|none` picks the carrier
  pass (render by default), and `dx12_smoke.exe <substring>` runs only matching cases so a single point can be
  retested.

## Real DX12 application run (2026-12-20)

Besides the self-written probes, this round ran a **third-party, real DX12 application** on the backend for the first
time: Radiance Benchmark (Gaming67, x86-64, ray marching + compute writing a UAV to the back buffer +
`CreateSwapChainForHwnd` + an HDR option). Environment: Apple M4 + FineWine `wine-12.0-rc1`, with `d3d12.dll`,
`dxgi.dll`, `winemetal.dll` and `winemetal.so` next to the exe, using a test prefix.

![Real application: a frame of Radiance Benchmark rendered by this backend (ray marching, coloured lights, dynamic debris, ground shadows)](docs/images/realapp_radiance.png)

The frame is complete: a coloured brick wall, bloom from three point lights, a grid floor with shadows, debris
knocked off the wall, a white paddle at the bottom, and `FPS: 1 | HDR: ON` in the title bar. At debug level the log
contains only the archive hit and `shader cache: first hit (...), translation skipped` — **not a single warn/err** —
so every DX12 surface this program touches (device / queue / command list / root signature / descriptor heap / PSO /
compute pipeline / UAV / swapchain present / fence) is inside the implemented range.

The same exe **without our DLLs** (Wine's own vkd3d + MoltenVK) fails outright:

```
Fatal error
CreateDevice fallback (hr=0x80070057)
```

A white window and not one frame. In other words this program **cannot even create a device** on the current Wine
vkd3d, and only this backend runs it — the hardest available control for "it runs".

Frame rate (same program, same machine; trend only):

| Internal resolution | FPS | Score |
|---|---|---|
| 854×480 | ~1.5 | 2800 |
| 1920×928 | ~0.4 | 1000 |

The pixel count differs by 4.35× and the frame rate by 3.75× — **essentially linear** — so the bottleneck is the GPU
load of the ray marcher itself, not a fixed per-frame cost (a fixed cost would make both resolutions run at similar
frame rates). The low absolute numbers are the normal magnitude for a benchmark that takes hundreds of steps per
pixel, but they also mean the compute path deserves its own throughput calibration (see the roadmap).

One thing learned from a real application and already fixed:

- **The log is a buffered file stream, so a real application that is killed or crashes loses all of it.** While
  running Radiance the log file stayed at 0 bytes, because `Logger::emitMsg` only wrote with `<<` and never flushed,
  and real applications rarely exit gracefully. It now calls `m_fileStream.flush()` per line, so the trace before a
  crash survives. The self-written probes never exposed this because they all `return 0` normally.

Candidate entry points ruled out in the same round (recorded to save time later):

- **RetroArch 1.22.2**: `retroarch.exe` has a fixed `ImageBase` of `0x400000` and its PE has **no `.reloc` section**;
  arm64ec Wine has to relocate it, so `failed to create main module ... status c0000018` (the log says
  `Need to relocate module from 000000004000000, but there are no relocation records`). This is a Wine/PE-side
  limitation unrelated to the backend; the exe never even reaches `main`.
- **Godot 4.4** (previous round): it reaches this backend, but requires `CreateSwapChainForComposition` (DComp
  composition swap chain) plus 16-bit / SM 6.2, two separate pieces of work, so it is not used as a regression entry
  point for now.

## Per-frame ledger: `DXMT_D3D12_PROFILE` (new, 2026-12-20)

A low frame rate is a fact; *where* it goes used to be a guess. The backend now keeps its own books, at two grains:

```sh
DXMT_D3D12_PROFILE=1 wine game.exe   # one line per Present (programs with a swapchain)
DXMT_D3D12_PROFILE=2 wine probe.exe  # one line per ExecuteCommandLists (probes without a swapchain)
```

Each line carries the frame interval and the FPS derived from it, the pass count per encoder type, the
draw / dispatch / copy / clear / resolve / bundle / barrier counts, the command-list count and the submit time, and
how many PSOs were created and how many shaders compiled, with the compile time. The counters are atomic (command
lists may be recorded from several threads) and are reset on every line, so one line is exactly one frame.

Measured (Radiance Benchmark, 854x480, 80 debris, same M4):

| Metric | Value |
|---|---|
| draws per frame | **0** |
| render passes per frame | **0** |
| compute dispatches per frame | 2 |
| blit passes per frame | 1-2 |
| mean submit time | **0.113 ms** (max 3.03 ms, first frame only) |
| frame interval | 90 ms in the menu (11 FPS) -> 670 ms once running (1.5 FPS) |

The conclusion is clean: **the CPU side of a frame costs 0.1 ms and the whole frame time is on the GPU**, in pure
compute (zero draws, zero render passes, two dispatches and one or two blits). So 1.5 FPS is neither slow encoding
nor pass fragmentation — it is the ray-marching kernel's own GPU time. That moves the next step from "CPU
submission / pass merging" to "the MSL quality of the compute kernel (fast-math, half, register pressure)".

The same switch works on the self-written probes (`DXMT_D3D12_PROFILE=2`), for example one batch of `dx12_render.exe`:

```
D3D12 batch=0 dt=0.00ms fps=0.00 | pass r=2 c=0 b=3 | draw=7 dispatch=0 copy=3 clear=2 resolve=0 bundle=0 bar=3 | lists=1 submit=2.65ms | pso=2 shader=0 compile=0.00ms
```

### Shader optimisation switches measured: not the lever (2026-12-20)

With the ledger putting the cost on the GPU's compute kernel, the first suspect is codegen quality, so two switches
went in:

| Switch | Effect |
|---|---|
| `DXMT_D3D12_SHADER_OPT=o2\|o3` | runs LLVM's default whole-module pipeline (LICM, unrolling, vectorisation) on top of the existing, deliberately small pass set |
| `DXMT_D3D12_FAST_MATH=1` | gives every `IRBuilder` in the DXBC converters `FastMathFlags::getFast()`, allowing reassociation, FMA contraction, approximate reciprocal and approximate square root |

Radiance (854x480, 80 debris, cache cleared before each run so it really recompiles, median of the last 20 frames):

| Configuration | Median frame interval | FPS |
|---|---|---|
| default | 632 / 719.5 / 740.5 / 747.9 ms | 1.35-1.58 |
| `o2` | 719.1 ms | 1.39 |
| `o3` | 709.9 ms | 1.41 |
| `FAST_MATH=1` | 628.1 / 693.3 ms | 1.44-1.59 |
| `FAST_MATH=1 + o3` | 741.1 ms | 1.35 |

**Run-to-run scatter alone is +/-15 %, wider than any difference between two configurations**, so Radiance cannot
separate these switches. Rather than leave it there, the measurement needed a deterministic ruler:

`dx12_alu.exe` (new) runs a fixed grid and a fixed instruction count: a marcher-shaped kernel (`length()`, a division,
a dependent march step) over 410k threads x 128 iterations x 30 dispatches, timed on the CPU around a fence wait.

| Configuration | Total for 30 dispatches | Per dispatch |
|---|---|---|
| default | 28.7 ms | 0.96 ms |
| `FAST_MATH=1` | 28.8 ms | 0.96 ms |

**Identical.** Back-of-envelope against the M4's 1280 FP32 lanes puts each iteration at roughly 30 cycles, which is
exactly what `sqrt + division + normalize` costs under strict IEEE. In other words **the generated code is not
obviously wasteful and the global flags are not where the time went**. Radiance's 670 ms is its own per-pixel work
(410k pixels, hundreds of steps each with texture sampling), not a missing optimisation in our IR.

So the switches stay (default off, zero cost, possibly useful for other shaders), but speed will not come from them.
Going further means pulling that kernel's AIR out and looking at it item by item - texture sampling path, register
pressure, spills - which is per-shader work, not a flag.

## The hard boundary found on M4

ObjC probe results on this machine (Apple M4):

| Capability | Result |
|---|---|
| `MTLCounterSamplingPointAtStageBoundary` | **YES** |
| `MTLCounterSamplingPointAtDrawBoundary` | NO |
| `MTLCounterSamplingPointAtDispatchBoundary` | NO |
| `MTLCounterSamplingPointAtBlitBoundary` | NO |
| `device.counterSets` | only `timestamp`, **no `statistic`** |

The resulting design (details in `docs/D3D12_ROADMAP.md` §3.4.3):

- timestamp queries can only land on **pass boundaries**, so every timestamp query ends the current pass, paying for
  pass splitting and state re-emission;
- render pass boundary indices are **per stage** (`startOfVertexSampleIndex` / `endOfFragmentSampleIndex`), while
  compute/blit use encoder-level indices;
- `PIPELINE_STATISTICS` is **necessarily 0** on Apple Silicon; the full GPU parsing chain is kept but no real value
  can be obtained.

## Capability work, 2026-12-20 (six items)

Six items were landed in the order "can it make a real game boot", and all of them were
exercised on the M4 by a new `dx12_tiles.exe` (20 checks, 0 failed). What was done, what
was proven, and which item **cannot** be done:

| Item | Status | Where it lands and what was measured |
|---|---|---|
| 1. SM 6.2 / 16-bit | **reported** | `HighestShaderModel` moved from a 6.0 clamp to 6.2, and a request above it (say 6.6) is now **clamped** per the D3D12 contract instead of returning `E_INVALIDARG` - the old code was what turned Godot 4.4 away. `DXMT_D3D12_SHADER_MODEL=6.0/6.1/6.2` lowers it for A/B runs. Measured: ask 6.6 -> `0x62`, ask 6.0 -> `0x60` |
| 2. Enhanced barriers | **reported TRUE** | `OPTIONS12.EnhancedBarriersSupported = TRUE`. `Barrier()` collapses each group into one coarse Metal memory barrier, and a texture/UAV group also sets `barrier_pending_` so the next draw starts a fresh encoder: over-synchronised, never under. Layouts and sync-before scoping are ignored (a Metal texture has no layout), and nothing is validated |
| 3. Writeable MSAA | **reported TRUE (degraded)** | Metal refuses to bind a multisample texture as a UAV, which used to make the whole `CreateCommittedResource` fail. Creation now strips `ShaderWrite` (one warning) so the resource exists; UAV writes into an MSAA texture are dropped |
| 4. Independent front/back stencil | **reported TRUE (half)** | Per-face `readMask`/`writeMask` were already translated into separate Metal front/back stencil descriptors, so that half is real. The other half, `OMSetFrontAndBackStencilRef`, lives on CL8 which this build does not expose, so independent per-face *reference values* remain unreachable |
| 5. Composition swap chain | **implemented** | `CreateSwapChainForComposition` no longer returns `E_NOTIMPL`: it takes a headless branch with no `CAMetalLayer` and no presenter, and `Present` becomes "commit the command buffer and let the frame-latency waitable be signalled". Backbuffers are ordinary private render targets, and `GetBuffer(i)`, `ResizeBuffers`, `GetCurrentBackBufferIndex` behave. Arguments are validated as DXGI documents (`BufferCount >= 2`, FLIP_SEQ/FLIP_DISCARD, only three displayable formats), because titles use `E_INVALIDARG` to decide whether to fall back to an HWND chain |
| 6. VRS, Device11, CL8-9 | **deliberately not done** | See the two paragraphs below |

### Beyond item 5: tile contents now actually move

`CopyTiles` used to be a pure warning ("tiles are resident, there is nothing to move"), so a
tile pool save/restore channel read back stale data - the one difference a player could see.
It now walks the geometry `GetResourceTiling` reports (64KB tiles, a constant 1024-byte row
pitch, 64 rows) and issues a per-tile buffer<->texture `CopyTextureRegion`, for both `UseBox`
and `NumTiles` regions.

Measured (`dx12_tiles.exe`): a 256x256 RGBA8 reserved resource is 1x4 tiles; the pool is
filled with a row index, uploaded through `CopyTiles`, copied back to a readback buffer, and
verified byte by byte - **row order and tile bands both correct**:

```
  ok   tile upload kept the row pattern (texel y == y % 64)
  ok   every tile landed at its own 64 row band
```

Still missing: `UpdateTileMappings` records nothing (everything is resident, so
`TILE_RANGE_FLAG_NULL` does not make reads return zero), and queue-level `CopyTileMappings`
is still a no-op (use `CopyTiles` for the contents).

### Why VRS is out, and why Device11/12 and CL8/9 stay out

**VRS does not exist on the hardware; it is not a missing function.** Metal has no per-draw
or per-primitive shading rate at all. The only related object is `MTLRasterizationRateMap`,
and it is fixed on `MTLRenderPassDescriptor.rasterizationRateMap` - that is once per *pass*,
not once per draw - and on Apple silicon it is a sample-count grid meant for foveation. D3D12
TIER_1 needs the rate to change between draws inside one pass, which would force one render
pass per draw and cost more than it saves; TIER_2 needs a per-tile SRV image with no Metal
counterpart. Claiming a tier would make an engine's VRS branch compute the wrong thing, so
`NOT_SUPPORTED` stands and `RSSetShadingRate` / `RSSetShadingRateImage` / `DispatchMesh` now
warn once instead of on every frame.

A probe confirmed `newRasterizationRateMapWithDescriptor` does return an object on the M4, but
as above it cannot express what D3D12 asks for.

**Device11/12 and CL8/9 are gated by the headers.** `toolchains/wine/include/wine/windows/d3d12.idl`
stops at `ID3D12Device10` / `ID3D12GraphicsCommandList7`. Going further means editing the IDL
and regenerating the whole header set with widl; hand-rolling the vtables is worse, because one
slot off is a wild-pointer crash and no COM interface mistake shows up at compile time. So
`OMSetFrontAndBackStencilRef`, `RSSetDepthBias`, `RSSetDepthBounds`, `OMSetDepthBounds` and the
Agility SDK's `D3D12GetInterface` stay unreachable, and `OPTIONS16.DynamicDepthBiasSupported`
stays FALSE.

## Tessellation measured: the DXBC path works (2026-12-20)

Until now only "the HS/DS code path exists and compiles" was known. This is the first **end-to-end run**:
`tests/d3d12/dx12_tess_test.cpp` (`dx12_tess.exe`) compiles `vs_5_0` / `hs_5_0` / `ds_5_0` / `ps_5_0` on the
spot with `D3DCompile`, draws a `D3D_PRIMITIVE_TOPOLOGY_4_CONTROL_POINT_PATCHLIST` quad patch, and the domain
shader maps the unit square **onto a disc** (radius clamped to 1, everything outside the circle collapses onto
its boundary). The shape is its own oracle: a pass-through quad covers the frame corners, a tessellated disc
does not, and the covered area converges on pi/4 as the tess factor rises.

```
  ok   plain VS/PS pipeline was created
  ok   plain quad covers the frame (1.000)
  ok   hull/domain pipeline was created (tess factor 2)
  ok   hull/domain pipeline was created (tess factor 16)
  coverage: factor 2 = 0.713, factor 16 = 0.784 (a circle is 0.785)
  ok   the patch renders as a disc, not the full frame (0.784)
  ok   frame corners stay empty (domain shader mapped the square onto a disc)
  ok   a finer tess factor approximates the circle better (0.784 > 0.713)
  ok   the domain location is interpolated at the centre (uv 0.502 0.498)

8 checks, 0 failed
```

The numbers match the geometry: a quad-domain tess factor F turns the disc boundary into a 4F-gon inscribed
in the circle, with area 2F*sin(pi/2F) relative to the disc - F=2 gives 0.707 (measured 0.713), F=16 gives
0.784 (measured 0.784). The centre texel reads uv = (0.502, 0.498), so the domain location is genuinely
interpolated rather than a per-corner constant.

Conclusion: **the HS/DS route works** - the pipeline class (`MTLD3D12TessellationGraphicsPipelineStateImpl`
with airconv `SM50CompileTessellationPipelineHull/Domain`), the draw path (`is_tess` plus `threads_per_patch`
folded into the mesh pipeline's object/mesh threadgroup sizes) and the indirect path
(`control_point_count`) are all on one chain, and this run walked it end to end. On the DXIL side (what dxc
emits as `hs_6_x`/`ds_6_x`) the signature parsing and `hull_maximum_threads_per_patch` / `tessellation_domain`
exist in `airconv/dxil_converter.cpp`, but **there is no dxc on this machine**, so DXIL tessellation is
code-readable only and recorded as unverified.

Two real gaps remain and are stated as such: a pipeline with GS and HS **at the same time** (`Geo-Tess`) hits
`E_NOTIMPL` in the geometry pipeline class, and Stream Output (`SO`) is still `E_NOTIMPL` in all three PSO
classes.

## Engine-level run: how far Godot 4.4 got (2026-12-20)

Besides single programs like Radiance, this round tried a **complete third-party engine**: Godot 4.4 (official
arm64 Windows build) with `--rendering-driver d3d12`, running a scene with a shadow-casting sphere and a floor
(the project is three lines of tscn). The result in two parts:

1. **The engine gets past device creation.** Godot's log shows `D3D12 12_0 - Forward+ - Using Device #0: Apple -
   Apple M4`, so device, queue and descriptor initialisation all went through. The first failure was that
   **every compute pipeline** returned `E_INVALIDARG` (`Create(Compute)PipelineState failed with error
   0x80070057`); see "The stream-PSO predicate bug" below. After the fix that whole batch of errors is gone.
2. **It stops at DirectComposition, not at dxmt.** `swap_chain_resize` then failed in
   `DCompositionCreateDevice` - Wine's `dcomp.dll` returns `0x80004001 (E_NOTIMPL)` for that call (confirmed
   separately with a twenty-line probe), and Godot's D3D12 backend requires DComp unconditionally to host its
   swap chain. That is a Wine gap this backend cannot route around, so the Godot line stops there and the engine
   files were deleted rather than kept in the tree.

The net gain from this step is the real bug below plus its regression test, not "an engine runs".

### The stream-PSO predicate bug (real, fixed)

`CreatePipelineState` (stream pipeline state) decided "is this a compute pipeline" from **whether a subobject
appeared at all**:

```c
uint32_t incompatible_type = (1 << VS | 1 << AS | 1 << MS);
if (defined_type & incompatible_type) { return E_INVALIDARG; }   // before
```

Engines emit the **whole subobject set** and fill unused stages with `{nullptr, 0}` (Godot does exactly that: a
compute pipeline still carries VS/AS/MS subobjects). So "compute pipeline plus an empty VS subobject" was
rejected as an illegal combination. The predicate now looks at **whether the bytecode is non-null**:

```c
bool has_incompatible_shader = false;   // set only when a VS subobject has pShaderBytecode
if (has_incompatible_shader) { return E_INVALIDARG; }
```

`dx12_queues.exe` gained a regression case: emit the whole subobject set in Godot's shape (VS/PS/DS/HS/GS/AS/MS
all empty), create the compute pipeline and actually run a `Dispatch` that reads back 64 lanes. The old code
must fail that case (`E_INVALIDARG`); the new code passes.

## Implemented scope (relative to upstream `ca4f7fb`)

| Area | Content |
|---|---|
| Interface surface | `ID3D12Device` through Device10, `ID3D12GraphicsCommandList` through CL7 |
| Feature queries | 38 `CheckFeatureSupport` capability items (upstream had 18); format queries go through the real Metal format table |
| Creation entry points | `CreateCommandList1`, `CreateCommittedResource1/2/3`, `CreateHeap1`, `CreateReservedResource(1)`, `CreatePlacedResource2`, lifetime tracker, shader cache session |
| Capability flags | `OPTIONS1.WaveOps = TRUE` (airconv already supports SM6.0 wave ops), `ResourceBindingTier = TIER_3` |
| Feature negotiation | reports up to `D3D_FEATURE_LEVEL_12_0` (previously 11_1, which makes any DX12 game bail out during negotiation); `TiledResourcesTier = 1` and `ConservativeRasterizationTier = 1` are **declared** to satisfy the 12_0 specification, see below for the implementation |
| Command surface | render passes (incl. `ENDING_ACCESS_TYPE_DISCARD` → Metal `dontCare` store action), real `ExecuteBundle` concatenation, coarse enhanced barriers, `ResolveSubresourceRegion` region copies, `WriteBufferImmediate`, `AtomicCopyBufferUINT*` |
| Queries and debug | real timestamp implementation (boundary sampling + `resolveCounters`), pipeline statistics parsing chain, PIX debug markers end to end |
| Synchronisation | multi-fence waits `SetEventOnMultipleFenceCompletion` (one temporary event per fence + a bridge thread, ALL/ANY) |
| New APIs | shared handles (in-process fast path + real cross-process via KMT/bootstrap), PSO caching (in-memory library + `MTLBinaryArchive` disk archive + shader translation cache + library blob with an environment fingerprint) |
| Build | arm64ec cross build reliably produces `d3d12.dll` |

## How to self-test

Two windowless programs, both in the arm64ec build output (`build/tests/d3d12/`):

- `dx12_smoke.exe` — 11 API-level cases (device interfaces, feature queries, resources, clear and readback, triangle,
  timestamps, bundles, PSO library, shared handles, sharing by name, barriers). Exit code = number of failures.
- `dx12_render.exe` — prints the capability negotiation result first (feature level / shader model / tiers / MSAA /
  UMA), then draws a lit sphere with a gridded ground (Blinn-Phong specular, ambient term, depth buffer, distance
  fog); after readback it checks coverage, highlight presence, light direction, and that overall brightness is
  neither black nor blown out, and writes `dx12_render.ppm` (gamma corrected, directly viewable). Exit code is the
  failure count as well.

```
wine dx12_render.exe
wine dx12_smoke.exe timestamp      # only run cases whose name contains "timestamp"
```

The first check in `dx12_render` is `D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, ...)`: if that already fails
on a build, feature negotiation is not in place yet and no title will ever reach rendering.

## Shader translation cache (2026-12-20)

Creating a PSO splits into two halves: translating DXBC/DXIL to metallib (airconv, pure CPU) and Metal's own pipeline
compilation. `MTLBinaryArchive` only covers the second half, because it starts working at `newRenderPipelineState`;
the first half used to be redone on every launch, and a title with thousands of PSOs spent tens of seconds spinning
when entering a level.

Translation results are now persisted by content:

| Item | Description |
|---|---|
| Location | `%LOCALAPPDATA%\dxmt\shader-cache\<sha1>.metallib`; `DXMT_D3D12_SHADER_CACHE` changes the directory, `=0` disables it |
| Key | stage tag + every shader bytecode participating in the translation + the whole parameter chain (root signature blob, vertex layout, pixel formats, sample mask, `max_potential_tess_factor`, `strip_topology`, …) |
| Hit | `newLibrary(cached_bytes)` directly, skipping airconv; the Metal side still goes through the archive |
| Invalidation | the header carries a format version and a CRC32; truncated or foreign entries are dropped at load and recompiled; cache bytes that a Metal toolchain upgrade can no longer load also fall back to recompilation |
| Write | `.tmp` first, then `MoveFileEx` to replace, so a killed process never leaves half an entry |

The parameter-chain key is expanded field by field (`ShaderCacheKey::chain`) rather than hashing a whole struct, so
padding inside a struct cannot produce two entries for the same shader. Switches like `strip_topology` that turn one
shader into two variants are part of the chain, so the two variants each get an entry.

`ID3D12PipelineState::GetCachedBlob` changed from `E_FAIL` to returning this backend's content key (`MPSO` magic +
version + 40-byte sha1). It is not a "serialised pipeline" — this backend has no per-PSO state to serialise — but the
path where an engine stores the blob and passes it back through `CachedPSO` now works, instead of `E_FAIL` making the
engine disable its whole PSO cache. Blobs written by other drivers are recognised and ignored, and the state is
rebuilt from the description.

`MTLBinaryArchive` also moved from "requires `DXMT_D3D12_PSO_CACHE`" to on by default, at
`d3d12-pso-archive.bin` in the same directory; `DXMT_D3D12_PSO_CACHE=0` disables it and any other value changes the
path.

Division of labour: the translation cache makes **the first launch on a new machine** fast, the archive makes **the
second launch on the same machine** fast.

### Two pitfalls of the PSO archive (fixed 2026-12-20, verified on real hardware)

**Pitfall one: the archive never hit the disk.** With it enabled by default, the log only ever showed
`created a new archive for C:\users\...\d3d12-pso-archive.bin`, but the file never appeared; opening it reported
`Invalid URL`. The root cause was the path: Metal was given the Win32 form `C:\...`, while winemetal's path
resolution only accepts Unix absolute paths starting with `/` and treats everything else as a "relative name" under
`_CS_DARWIN_USER_CACHE_DIR` — so the archive went into a directory literally named
`<cache dir>/C:\users\caishengming\AppData\Local\dxmt\` with backslashes in it, and the path you checked was always
empty. The fix is `env::getUnixPath()` (via `wine_get_unix_file_name`) to convert to a Unix path before handing it to
Metal; when no Unix path is available it falls back to a bare file name and lets Metal place it in its own cache
directory.

**Pitfall two: writing `.tmp` + `MoveFileEx` yourself crashes the driver.** To survive "killed process leaves half an
archive", the first approach serialised to `<target>.N.tmp` and then renamed atomically. Measured: the second flush
already failed, Metal reported `文件 "d3d12-pso-archive.bin.1.tmp" 不存在` (it moves `.1.tmp` onto `.0.tmp` itself),
and the process then exited with `Unhandled exception 0x80000005`. Conclusion: `MTLBinaryArchive serializeToURL` does
its own file shuffling around the target URL, and wrapping another temporary name around it competes for the same
files. It now serialises straight to the target path: half an archive is harmless, because Metal rejects it on open
and we rebuild one.

**Observation switch**: `DXMT_D3D12_PSO_CACHE_FLUSH=<n>` lowers the write threshold from the default 64, so the write
can be observed in a self-test that only builds two or three PSOs.

Measured on real hardware (`dx12_render.exe`, M4, threshold 1):

| Run | Log | Disk |
|---|---|---|
| first | `created a new archive` → `wrote 1 pipelines` → `wrote 2 pipelines` | `d3d12-pso-archive.bin` created, 38,128 B |
| second | `opened existing archive` | same file reused, no growth |

Both runs ended with `RENDER TEST PASSED (0 failed checks)`. The first run also no longer falsely reports "was
rejected" — it now checks whether the file exists first and only WARNs when the file is there but cannot be opened
(the GPU or OS changed).

## Still stubs, explicitly unsupported

DXR (`CreateStateObject` / `AddToStateObject` / `DispatchRays`), mesh shaders (`DispatchMesh`), `SetPredication`,
meta commands, protected resource sessions, `OpenExistingHeapFromAddress` / `OpenExistingHeapFromFileMapping`.

Tiled resources are **emulated**, not really supported: `CreateReservedResource` allocates a committed resource
directly, so every tile is resident from the start; `UpdateTileMappings` / queue-level `CopyTileMappings` accept calls
but record nothing (`TILE_RANGE_FLAG_NULL` does not make reads return zero); `GetResourceTiling` derives a
self-consistent 64 KB geometry from the format (ensuring `tile count × 64 KB` covers the whole resource) so
application-computed pool sizes are not too small. The core value — saving VRAM — is absent; the goal is only that
the tier 1 call chain neither crashes nor returns errors.

`CopyTiles` is the exception and now **moves real data** (2026-12-20): it issues per-tile buffer<->texture copies over
the same 64 KB geometry, for both `UseBox` and `NumTiles` regions, so a tile pool save/restore path reads back correct
content (`dx12_tiles.exe` verifies row order and tile bands byte by byte).

Conservative rasterization is likewise declared: requesting `ON` in a PSO does not fail, but Metal has no matching
capability and it runs as ordinary rasterization, so polygon edges may miss sub-pixel slivers.

Limits of sharing and PSO caching:

- textures go through D3DKMT + bootstrap + mach port (the same chain as d3d11) and 1D/2D/3D can all be imported;
- buffers have no corresponding Metal shared handle, so both sides map the same named section and hand it to
  `newBufferWithBytesNoCopy`, which means they can only be opened by name;
- opening by name (`OpenSharedHandleByName`) relies on export records: `CreateSharedHandle` with a name writes the
  descriptor and export name into a temporary directory, and another process can read them and rebuild the resource,
  bypassing the `OBJECT_ATTRIBUTES` lookup that Wine does not export;
- anonymous shared handles are still only valid inside this process (cross-process needs a KMT global handle, and
  buffers have none);
- the PSO disk cache depends on `MTLBinaryArchive` and only hits on **the same GPU + the same OS build**, otherwise it
  falls back to compilation — which corresponds exactly to D3D12's `D3D12_ERROR_ADAPTER_NOT_FOUND` /
  `D3D12_ERROR_DRIVER_VERSION_MISMATCH`.

## How to build

`enable_d3d12` defaults to `false` upstream and this branch did not change that default:

```bash
meson setup build \
  --cross-file build-arm64ec.txt \
  -Denable_d3d12=true \
  -Dnative_llvm_path="$(brew --prefix llvm)" \
  -Dwine_install_path="$PWD/toolchains/wine" \
  --buildtype debugoptimized
meson compile -C build
```

Steps for obtaining the cross toolchain (llvm-mingw 20260908 + Wine 11.2 headers/import libraries) are in
`.github/workflows/local-d3d12-build.yml`; the machine also needs the Metal toolchain shipped with Xcode beta
(`xcrun --find metal` must resolve).

## Progress log

| Date | Content |
|---|---|
| 2026-12-19 | Feature negotiation raised to `FL_12_0`: the feature level ceiling moved from 11_1 to 12_0, and `TiledResourcesTier` / `ConservativeRasterizationTier` report 1 (required by the 12_0 spec); `CreateReservedResource(1/2)` now allocates committed resources, tile-mapping calls accept and do nothing, `GetResourceTiling` derives 64 KB geometry from the format; added `tests/d3d12/dx12_render_test.cpp` (capability probe + sphere/ground/Blinn-Phong lighting/depth test/PPM output) |
| 2026-12-19 | Null descriptors completed: the device allocates a zero buffer + a zero descriptor block (1024 entries, each pointer aimed at the zero buffer); empty descriptor tables / root CBV·SRV·UAV with VA 0 / `Create*View(nullptr)` are all redirected there, using the zero-buffer VA for buffer dimensions and resource id 0 for texture dimensions, so out-of-range Metal reads return 0 |
| 2026-12-19 | P0/P1 surface reviewed and completed: legacy `ResourceBarrier` changed from "ignored entirely" to deferred pass splitting (transition/aliasing/UAV all covered, with fences at encoder boundaries providing visibility), the enhanced `Barrier` splits passes the same way; fixed 12 out-of-range root parameter slot checks (`>` → `>=`); confirmed all 8 Set\*Root\* are implemented, descriptor heaps use GPU-resident buffers + VA (no argument buffer needed), one MTLCommandQueue per queue, and ExecuteIndirect already has a GPU resolver |
| 2026-12-19 | B gaps filled: shared buffers (named section + `newBufferWithBytesNoCopy`, both sides mapping the same physical memory), opening by name across processes (export records replace NT object lookup), 1D/3D texture import; smoke gained a `shared_by_name` case |
| 2026-12-19 | Plans A/B landed in the backend: device-level `MTLBinaryArchive` PSO cache (`DXMT_D3D12_PSO_CACHE`, wired into all four PSO creation sites, flushed every 64 entries); `ID3D12PipelineLibrary` blob v2 (environment fingerprint + FNV check + name table + archive bytes, returning the canonical error codes across GPU/OS); cross-process sharing (`D3DKMTCreateDevice` + shared allocation + `WMTBootstrapRegister` + `D3DKMTShareObjects` / `OpenResource2` + `Texture::import`), with `CreateSharedHandle` / `OpenSharedHandle` on two tracks |
| 2026-12-19 | Runtime smoke test landed (`tests/d3d12/dx12_smoke.cpp`, 10 windowless cases, PASS/FAIL/SKIP, exit code = failures); research notes recorded in `docs/RESEARCH-NOTES.md` (MoltenVK / vkd3d-proton / DXVK / the in-house d3d11: five-way comparison) |
| 2026-12-19 | Counter sampling now branches on capability (Apple uses pass boundaries with forced pass splitting, render uses per-stage indices); shared handles and the in-memory PSO library; `BeginRenderPass` DISCARD becomes Metal `dontCare`; multi-fence waits truly implemented |
| 2026-12-19 | Timestamp and pipeline-statistics queries truly implemented, `ExecuteBundle` really concatenates, coarse enhanced barriers, PIX debug markers end to end |
| 2026-12-19 | Interface surface through Device10 / CL7, 38 capability queries, creation entry points completed, format queries using the real Metal format table, arm64ec CI produces artifacts |
| 2026-12-20 | First local run: the render test passes (matrix convention + 256-byte CB stride), `SV_IsFrontFace` assertion fixed, winding / back-face culling probe (4 new assertions), and the "root descriptor table offset is broken" report falsified |
| 2026-12-20 | Shader translation cache (`%LOCALAPPDATA%\dxmt\shader-cache`, key covers the whole parameter chain, CRC32 + version check, atomic write); `GetCachedBlob` returns the content key and the `CachedPSO` replay path works; `MTLBinaryArchive` switched to on by default |
| 2026-12-20 | Textures/samplers working (12 assertions), new `dx12_caps2`: BC1/3/4/5 decode + BC2/6H/7 byte round trip, MRT, depth test, sRGB render target (60 assertions green); fixed BC footprint, copy offset and subresource block alignment |
| 2026-12-20 | Flaky zero timestamps localised to "empty encoder boundary sampling": blit 3/8, compute 3/8, no pass 0/8 (8 single runs each), so the carrier type is not the variable; added `DXMT_D3D12_COUNTER_CARRIER` and the `dx12_smoke <substring>` filter |
| 2026-12-20 | Flaky timestamps fixed with a 1x1 render-pass carrier (8/8 non-zero, blit now 5/8 for comparison); `dx12_smoke` 11/11; `dx12_queues.exe` added (COPY queue, async compute, partial upload, 9/9) |
| 2026-12-20 | PSO archive fixed on disk: Win32 paths converted to Unix before Metal (they used to write into a `<cache>/C:\...` directory, so the archive never landed); removed the self-managed `.tmp` + rename (it collided with Metal's internal file shuffling and crashed the driver) in favour of writing the target path directly with retries; added `DXMT_D3D12_PSO_CACHE_FLUSH`. Measured: first run writes 38,128 B, second run `opened existing archive`, render test 0 failures |
| 2026-12-20 | **First run of a real third-party DX12 application**: Radiance Benchmark (x86-64, ray marching + compute UAV + HWND swapchain) renders completely on this backend with 0 warn/err in the log and a shader-cache hit; the same exe on Wine's own vkd3d fails with `CreateDevice fallback (hr=0x80070057)`. Also fixed the log file stream not flushing (a killed real application lost the entire log), and ruled out RetroArch (PE without a `.reloc` section, rejected by Wine) as a regression entry point |
| 2026-12-20 | Tessellation verified end to end for the first time (`dx12_tess.exe`, 8/8): HS/DS go through airconv into a mesh pipeline, the domain shader maps the patch onto a disc, and coverage 0.713 (F=2) / 0.784 (F=16) matches the 2F*sin(pi/2F) geometry; DXIL tessellation is code-present but unverified (no dxc here), GS+HS and SO remain `E_NOTIMPL` |
| 2026-12-20 | Per-frame ledger `DXMT_D3D12_PROFILE` added (`=1` one line per Present, `=2` one line per command-list batch): pass/draw/dispatch/copy/clear/resolve/bundle/barrier counts, submit time, PSO and shader compile counts with compile time. Radiance measured: 0 draws and 0 render passes per frame, 2 compute dispatches, 0.113 ms mean submit, frame interval 90 ms in the menu rising to 670 ms — **the CPU side is not the bottleneck, the frame time is the compute kernel on the GPU** |
| 2026-12-20 | Shader optimisation switches measured: `DXMT_D3D12_SHADER_OPT=o2|o3` (LLVM's full module pipeline on top) and `DXMT_D3D12_FAST_MATH=1` (fast-math flags on every IRBuilder). On Radiance both are inside the +/-15 % run-to-run scatter; a deterministic probe `dx12_alu.exe` (410k threads x 128 iterations of a marcher-shaped loop) measures 28.7 ms default vs 28.8 ms with fast-math over 30 dispatches, i.e. about 30 cycles per iteration and no obvious waste. Conclusion: the global switches are not the lever; the next step is per-shader AIR inspection |
| 2026-12-20 | Engine-level attempt with Godot 4.4 (arm64): device creation and Forward+ init go through, the run finally stops at Wine's missing DirectComposition (`DCompositionCreateDevice` returns `E_NOTIMPL`), engine files deleted; the real bug it exposed is fixed - the stream PSO tested compute pipelines by subobject *presence*, so an engine's whole-subobject set with empty bytecodes was rejected with `E_INVALIDARG`; the predicate now checks the bytecode, with a regression case (`dx12_queues` 11/11) |

| 2026-12-20 | Six capability items landed and measured (`dx12_tiles.exe`, 20/20 green): SM 6.2 reporting with request clamping, enhanced barriers TRUE, writeable MSAA creation, independent front/back stencil masks, `CreateSwapChainForComposition` (headless composition chain), per-tile `CopyTiles` (byte-verified row order and tile bands); VRS plus Device11/12 and CL8/9 deliberately left out with the reason recorded |

## Conclusion

This is a D3D12 capability extension experiment that has been **debugged on exactly one M4 and only built/verified
there**. It can show "which D3D12 capabilities are reachable on the DXMT side, and at what cost"; it cannot be used
to claim "some game runs".

---

# DXMT

A Metal-based translation layer for Direct3D 11 and 10 which allows running 3D applications on macOS using Wine.

For the current status of the project, please refer to the [project wiki](https://github.com/3Shain/dxmt/wiki).

The most recent development builds can be found [here](https://github.com/3Shain/dxmt/actions).

## Build

See [DEVELOPMENT.md](docs/DEVELOPMENT.md)
