# DXMT D3D12 路线图（草案）

面向上游提案的能力补齐计划。基线提交 `f9bff57`。本文只讨论 D3D12 后端，不涉及 D3D11/D3D10 与 DXGI 的既有行为。

## 1. 现状

| 维度 | 现状 |
|---|---|
| 设备接口 | 主干为 `ID3D12Device` ~ `5`；本分支已补到 `7`（`6/7` 为 `SetBackgroundProcessingMode`、`AddToStateObject`、`CreateProtectedResourceSession1`） |
| 命令列表 | 主干为 `~2`；本分支已补到 `4`（`3` 只有 `SetProtectedResourceSession`，`4` 为 render pass + 元命令/光追桩） |
| Feature Level | 上报上限 `11_1`（`FEATURE_LEVELS` 里 `min(max_level, 11_1)`） |
| Shader Model | 上报上限 `6.0`；`dxil_converter` 无版本门禁，实际能吃多少未定义 |
| Feature 查询 | 已实现 18 项，缺 `OPTIONS5/6/8..11/13..16`、`EXISTING_HEAPS`、`CROSS_NODE` 等 |
| 调试层 | `D3D12GetDebugInterface` 直接 `E_NOINTERFACE` |
| 已具备的底层能力 | root signature 1.0/1.1、descriptor heap（已用 `gpuResourceID`）、GS/TS 经 Metal mesh pipeline、mesh ICB（Apple9）、遮挡/时间戳查询、fence、swapchain、MSAA、`MTLBinaryArchive`、`MTLResidencySet` |
| 未具备 | DXR、mesh shader、VRS、tiled/reserved resources、enhanced barriers、bindless（tier 3）、别名堆、copy queue 时间戳、wave ops 上报 |

结论：底层（Metal 侧）已经具备做 12_0 级实现的大部分材料，缺的是**接口面**和**着色器前端上限**，不是架构。

## 2. 目标分档

三档独立验收，后一档不阻塞前一档合入。

**A 档：12_0 基础档**（目标：非光追 DX12 游戏可启动并渲染）
- `OPTIONS5..16`、`EXISTING_HEAPS`、`CROSS_NODE`、`DISPLAYABLE`、`COMMAND_QUEUE_PRIORITY`、`PROTECTED_RESOURCE_SESSION_SUPPORT` 全部按实际能力应答，不再返回 `E_NOTIMPL`
- `ID3D12Debug` 空实现（引擎初始化路径依赖）
- `ID3D12GraphicsCommandList3..7`、`ID3D12Device6..10`（头文件已声明，无需新头）
- wave intrinsics 完整映射，`WaveOps=1`，lane 数按 GPU family 上报
- `BeginRenderPass/EndRenderPass` 映射到已有的 pass 边界跟踪
- 增强屏障 API 前端 → 现有 state 转换（`EnhancedBarriersSupported` 此时才可置 TRUE）

**B 档：12_1 功能档**（目标：UE5 一类引擎不降级）
- bindless（`ResourceBindingTier 3`）：descriptor heap 存 `gpuResourceID`，shader 侧动态索引
- tiled/reserved resources（Metal 稀疏纹理），`TiledResourcesTier` 1~2
- `MTLHeap.makeAliasable()` ↔ `AliasingBarrier`
- mesh shader（AS→object function、MS→mesh function）
- PSO 库与 `MTLBinaryArchive` 打通，首帧编译时间

**C 档：光追档**
- DXR 1.0（BLAS/TLAS/SBT）+ tier 1.1 inline raytracing（Metal ray query）

## 3. 逐项方案

### 3.1 能力查询与接口面（A 档主体）

所有 `CheckFeatureSupport` 分支必须满足两个约束：结构体大小严格校验；**能报就报，不能报就报 NOT_SUPPORTED，绝不返回 `E_NOTIMPL`**。引擎普遍把 `E_NOTIMPL` 当致命错误，而把 NOT_SUPPORTED 当"走降级路径"。

`E_NOTIMPL` 只保留给真正未知的枚举值（此时按 D3D 规范应返回 `E_INVALIDARG`）。

接口补齐的顺序建议：`CommandList3`（`SetSamplePositions`/`ResolveSubresourceRegion`/`SetViewInstanceMask`）→ `CommandList4`（`BeginRenderPass`/`EndRenderPass`/`SetPipelineState1`/`DispatchRays` 桩）→ `CommandList5/6`（VRS、`DispatchMesh`）→ `CommandList7`（`Barrier`）。设备侧 `Device6..10` 基本都是 `CreateCommittedResource2`、`GetCopyableFootprints1/2`、`CreateShaderCacheSession` 这类薄封装，按现有 `device_child` 模式平移即可。

### 3.2 wave intrinsics 映射

| DXIL | MSL |
|---|---|
| `WaveGetLaneIndex` | `thread_index_in_simdgroup` |
| `WaveGetLaneCount` | `threads_per_simdgroup` |
| `WaveReadLaneAt` | `simd_shuffle` |
| `WaveActiveAllTrue/AnyTrue` | `simd_all/simd_any` |
| `WaveActiveBallot` | `simd_ballot` + 拆两组 32 位 |
| `WaveActiveCountBits` | `simd_popcount(simd_ballot(x))` |
| `WavePrefixSum/Product` | `simd_prefix_exclusive_sum` 等 |
| `WaveActiveSum/Min/Max` | `simd_sum/simd_min/simd_max` |
| `WaveMatch`（6.5） | ballot 位图循环（无原生对应） |
| `QuadRead*` | `quad_*` |

`WaveOps` 上报要注意功耗/正确性两侧：Apple GPU 固定 32 lane；Intel/AMD Mac 需按 family 分别取值。上报之前必须先让 converter 在所有 stage 上都正确实现，否则 `WaveGetLaneCount` 返回 fake 值会静默算错。

### 3.3 bindless（B 档关键路径）

现有 `d3d12_descriptor_heap.cpp` 已经在用 `gpuResourceID`，说明数据通路已经存在，缺的是"整张堆可被 shader 动态索引"：

- descriptor heap 后端存储改为 `MTLBuffer`，元素为 `{resource_id, secondary_id, format}` 三元组
- shader 侧 `ResourceDescriptorHeap[idx]` 翻译成"从 buffer 读 id → 用 `gpuResourceID` 反查资源"
- 空描述符（null descriptor）必须返回 id=0 且 shader 侧安全退化，这是 D3D12 规范要求
- typed→untyped 重解释沿现有 `Unsupported` 路径收敛，不要在这一步扩散

### 3.4 mesh shader（B 档）

- AS → Metal object function，MS → mesh function；`groupshared` payload 走 threadgroup memory
- `DispatchMesh` → `drawMeshThreadgroups`
- 间接绘制只能走 mesh ICB，`supportsFamily(Apple9)` 之外保留现有 CPU 逐条填充 fallback
- 目前 `D3D12_MESH_SHADER_TIER_NOT_SUPPORTED` 保持不变，直到 `ExecuteIndirect` 的两条路径都在真实标题上验证过

### 3.5 DXR（C 档，单独立项）

- BLAS/TLAS → `MTLAccelerationStructure`（一一对应）
- raygen → compute kernel；miss/hit/anyhit/intersection → intersection function
- SBT → `MTLIntersectionFunctionTable` + hit group 组合
- callable shader 无原生对应，用 compute 间接派发模拟（这是最大不确定项）
- tier 1.1 inline raytracing → Metal ray query

工作量估计：A 档 4~6 周，B 档 2~3 个月，C 档 4~6 个月。均以单人全职计。

## 4. 明确不做的取舍

- **不在 A 档结束前把 `FEATURE_LEVELS` 报到 12_1**。谎报会让引擎直接走 SM6.6 全量路径，问题从"启动失败"变成"渲染错误"，更难定位。`GetFeatureLevel()` 当前原样回传请求值（`D3D12CreateDevice` 只拒绝 <11_0）已经足够应付"硬检查 12_0"的标题。
- **不继续扩大 `FORMAT_SUPPORT` 的 `0xffffffff`**。现状是"全支持"，属于欠账，应随每档收敛，否则后续 tiled/MSAA 实现会踩到自己埋的雷。
- **不重写 allocator/residency 层**。`MTLHeap` + `MTLResidencySet` 已够用。
- **不把 vkd3d 路径并进 dxmt**。两条路径在 Wine 层按标题选择即可，混进同一 DLL 会污染抽象。

## 5. 验收方式

每档合入前需要满足：

1. `d3d12.log` 中不再出现 `CheckFeatureSupport: unhandled feature`
2. 指定的 sample 集跑通（A 档：DirectX-Graphics-Samples 的 HelloTriangle/ExecuteIndirect/Compute；B 档：MeshShader 与 SparseResources 示例）
3. 至少一个真实标题能从启动跑到可交互
4. 无新增的 `E_NOTIMPL` 调用路径

## 6. 风险

- `dxil_converter` 的上限是全局风险：它比 device 上报的能力重要得多，且没有版本门禁，任何"报得比实现多"的改动都会以编译失败形式爆发
- Metal 侧缺 `double`、缺真正的 conservative raster、缺 callable shader，这三项决定了无法 100% 对齐 12_1/12_2
- callable shader 的模拟方案若验证失败，DXR 只能做到"部分标题可跑"

## 7. 可借鉴的实现与许可证

| 项目 | 许可证 | 可借鉴内容 |
|---|---|---|
| Wine `d3d12` | LGPL-2.1+ | 接口桩、feature 表、参数校验顺序 |
| vkd3d / vkd3d-proton | LGPL-2.1+ | D3D12→底层 API 的状态机、descriptor 语义 |
| DXVK | zlib | 描述符/绑定模型、PSO 缓存策略 |
| MoltenVK | Apache-2.0 | Metal 能力探测矩阵、feature 降级表 |
| DirectX-Headers | MIT | 结构体定义、枚举常量 |
| metal-cpp | Apache-2.0 | Metal 绑定层写法 |

dxmt 自身为 LGPL-2.1+，上述许可证均可兼容。**引用具体代码时必须保留原始版权头并注明来源**；纯思路/常量表借鉴需在提交信息中说明。

> 注意：本项目 `AGENTS.md` 规定不得使用 AI 生成用于提交的代码。本路线图与实验分支仅用于本地验证与方案讨论，正式补丁需人工撰写。
