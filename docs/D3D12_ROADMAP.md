# DXMT D3D12 路线图（草案）

面向上游提案的能力补齐计划。基线提交 `f9bff57`。本文只讨论 D3D12 后端，不涉及 D3D11/D3D10 与 DXGI 的既有行为。

## 1. 现状

| 维度 | 现状 |
|---|---|
| 设备接口 | 主干为 `ID3D12Device` ~ `5`；本分支已补到 `10`（`6/7` 为后台处理与 state object 入口，`8~10` 为 `DESC1` 资源创建/复制足迹的重载，全部转发到既有实现） |
| 命令列表 | 主干为 `~2`；本分支已补到 `7`（`3` 受保护会话、`4` render pass 与元命令/光追桩、`5/6` VRS 与 `DispatchMesh` 桩、`7` 增强屏障桩） |
| Feature Level | 上报上限 `11_1`（`FEATURE_LEVELS` 里 `min(max_level, 11_1)`） |
| Shader Model | 上报上限 `6.0`；`dxil_converter` 无版本门禁，实际能吃多少未定义 |
| Feature 查询 | 已实现 18 项，缺 `OPTIONS5/6/8..11/13..16`、`EXISTING_HEAPS`、`CROSS_NODE` 等 |
| 调试层 | `D3D12GetDebugInterface` 直接 `E_NOINTERFACE` |
| 已具备的底层能力 | root signature 1.0/1.1、descriptor heap（已用 `gpuResourceID`）、GS/TS 经 Metal mesh pipeline、mesh ICB（Apple9）、遮挡/时间戳查询、fence、swapchain、MSAA、`MTLBinaryArchive`、`MTLResidencySet` |
| Wave intrinsics | airconv 侧 `dxil_converter_base.cpp` 已完整降级 SM6.0 全部 wave op（lane index/count 走 `get_thread_index_in_simdgroup`/`get_simdgroup_size`，其余走 `air.simd_*` / `air.quad_shuffle*`）；本分支把 `D3D12_OPTIONS1.WaveOps` 从 0 改为 TRUE、lane 数上报 32 |
| 未具备 | DXR、mesh shader、VRS、tiled/reserved resources、enhanced barriers、bindless（tier 3）、别名堆、copy queue 时间戳、SM6.1+ 的 wave 子集（`WaveMatch`/`WaveMultiPrefix`/`QuadVote`） |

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

### 3.1.1 崩溃点清零（2026-12 已完成）

`IMPLEMENT_ME` 宏体是 `abort()`，一个标题只要走到这些路径就整个进程死掉。现在除 32 位专属分支（`#ifdef __i386__` 的 descriptor heap）外，`src/d3d12` 里已无 `IMPLEMENT_ME`。处理原则是"能真做就真做，不能真做就降级并 WARN"：

| 路径 | 处理 | 正确性代价 |
|---|---|---|
| `CopyTextureRegion`（缓冲→缓冲） | 真实现：整块一个 blit，pitch 不连续时按行 |
| `AtomicCopyBufferUINT/UINT64` | 转发 `CopyBufferRegion` 整个源缓冲 | 依赖区间被当顺序提示 |
| `SetMarker` | 空实现 | 无 |
| `SetPredication` | WARN 后忽略 | 被预测的绘制会无条件执行（多画，不少画） |
| `SOSetTargets` | WARN 后忽略 | 变换反馈不写出 |
| `ExecuteBundle` | WARN，bundle 内命令被跳过 | 缺几何 |
| `CopyTiles` / `UpdateTileMappings` / `CopyTileMappings` | WARN 后忽略 | 稀疏纹理本就不支持 |
| `GetResourceTiling`（device/buffer/texture） | 返回空 tiling | 无 |
| `CreateRenderTargetView`（PlaneSlice≠0、buffer） | 返回 `E_INVALIDARG` | 无（本来就是非法调用） |
| `GetCachedBlob` | 返回 `E_FAIL` + 空 blob | 无 |
| `GetCopyableFootprints`（未知 texel 尺寸） | 总字节报 0 | 调用方自行失败 |
| 交换链 `Get/SetRotation`、`Get/SetSourceSize`、`Get/SetBackgroundColor`、`GetRestrictToOutput` | 真实现（旋转只接受 identity） | 无 |

绑定层（`ID3D12GraphicsCommandList::ResourceBarrier`）仍然沿用主干的设计——编码器边界强制同步，屏障当优化提示忽略，增强屏障 `Barrier()` 同理。

### 3.1.2 创建入口与提示类 API（2026-12-18）

这一轮补的都是"引擎初始化阶段一定会撞到、撞到就当作致命错误"的路径，全部是前端语义，不需要新的 Metal ABI：

| 入口 | 改动 | 说明 |
|---|---|---|
| `CreateCommandList1` | 真实现 | 内部自建 allocator，按 X1 语义返回**已关闭**的命令列表；`Flags` 非 0 只 WARN，不影响创建 |
| `CreateCommittedResource1` / `CreateHeap1` / `CreateReservedResource1` | 真实现 | 与已有的 `CreateCommittedResource2` 一致：忽略 protected session 转入非保护路径（保护内容在 Metal 上没有对应物） |
| `CreateReservedResource` / `CreateReservedResource2` | 明确失败 | `TiledResourcesTier` 报 0，按 D3D 约定在这里返回 `E_INVALIDARG`，让引擎走非 tiled 回退而不是给一张空页表 |
| `Evict` | `S_OK` | 驻留（residency）只是提示，dxmt 的分配始终常驻；原来返回 `E_NOTIMPL` 会让引擎的预算裁剪循环直接中止 |
| `EnqueueMakeResident` | 真实现 | 立即以 `FenceValue` 信号 `pFence`；不信号会让等待该 fence 的线程永久阻塞 |
| `CreateLifetimeTracker` | 真实现 | 最小 `ID3D12LifetimeTracker`（`DestroyOwnedObject` 直接释放），引擎不会再因为 `E_NOTIMPL` 在初始化阶段中止 |
| `CreateShaderCacheSession` | 真实现 | 冷缓存语义：`StoreValue` 接受后丢弃、`FindValue` 恒 miss；`ShaderCacheControl` 保持 `S_OK` |
| `GetResourceAllocationInfo2` | 多 desc | 先把 `D3D12_RESOURCE_DESC1` 数组降为 `D3D12_RESOURCE_DESC`，再复用 `GetResourceAllocationInfo1` 的逐资源 offset/对齐累加，`pResourceAllocationInfo1` 逐项填充 |
| `CheckFeatureSupport` 的 `default` | `E_INVALIDARG` | 原来返回 `E_NOTIMPL`，但规范里"未知特性值"就是 `E_INVALIDARG`；`E_NOTIMPL` 被部分引擎当作致命初始化错误 |
| 新增 `OPTIONS17` | 两项均 FALSE | Metal 采样器只接受归一化坐标；写跟踪只有编码器边界 |
| 新增 `OPTIONS18` | `RenderPassesValid = TRUE` | render pass API 已被接受且不会让命令列表失效 |
| 新增 `SERIALIZATION` | tier 0 | 堆不可序列化 |
| 新增 `PROTECTED_RESOURCE_SESSION_TYPE_COUNT` / `_TYPES` | 0 个类型 | 与 `PROTECTED_RESOURCE_SESSION_SUPPORT = NONE` 自洽 |

至此 `D3D12_FEATURE` 枚举在 `mingw-w64 14` 头文件里的 38 个值只有 `D3D12_FEATURE_VIDEO_*` 系列（值 20~23）与 `QUERY_META_COMMAND` 仍走失败路径，前者是视频解码能力、后者是有意返回 `E_INVALIDARG`（无元命令实现）。

**编译验证状态（2026-12-19 已闭环）**：GitHub Actions 的 `local d3d12 build` 已经在 commit `822027d` 上跑通全流程（checkout → 拉 llvm-mingw 20260908 + wine-11.2 → `brew install llvm@15` → `meson setup --cross-file build-arm64ec.txt -Denable_d3d12=true` → `meson compile`），产物 `d3d12.dll` 为 **PE32+ Aarch64**、38.5MB（debugoptimized + 符号），workflow 里 195 个目标全部成功。这是这个分支第一次真正链接出 d3d12 模块；之前只到"编成 .o"。

本机的 `mingw-w64 16.2`（`x86_64-w64-mingw32-g++`，头文件带 `ID3D12Device10` / `ID3D12GraphicsCommandList7` 全量声明）已能把 `src/d3d12` 全部 21 个翻译单元编成目标文件（`-c -O1`，21/21 成功），这是本分支第一次拿到真实的编译结果。Wine 的 `wine-11.2` 安装树（`aarch64-windows` 静态库 + `winebuild`）也已就位，arm64ec 目标的完整链接由 `.github/workflows/local-d3d12-build.yml` 负责，`docs/**` 与 `*.md` 的改动不会触发重建。


### 3.2 wave intrinsics 映射

**2026-12 更新：这一节在主干上已经实现，不需要新写 converter。** 核对 `src/airconv/nt/dxil_converter_base.cpp` 后确认现行映射如下，全部走已经存在的 `AIRBuilder` 接口：

| DXIL | 实际使用的 AIR 接口 | 位置 |
|---|---|---|
| `WaveGetLaneIndex` | `CreateGetBuiltinID("get_thread_index_in_simdgroup")` | `EmitDxilOp` |
| `WaveGetLaneCount` | `CreateGetBuiltinID("get_simdgroup_size")` | 同上 |
| `WaveIsFirstLane` | `CreateSIMDIsFirst()` | 同上 |
| `WaveAnyTrue` / `WaveAllTrue` | `CreateSIMDAllAny(expr, any)` | 同上 |
| `WaveActiveAllEqual` | 专用 `EmitWaveActiveAllEqual` | 同上 |
| `WaveActiveBallot` | `CreateSIMDBallot` → i64 拆成 `uint2` | 同上 |
| `WaveReadLaneAt` / `QuadReadLaneAt` | `EmitReadLaneAt(Call, quad)` → `air.simd_shuffle` / `air.quad_shuffle` | 同上 |
| `WaveReadLaneFirst` | `CreateSIMDBroadcastFirst` | 同上 |
| `WaveActiveOp`（sum/product/min/max） | `CreateSIMDOp(simd_sum..)` | 同上 |
| `WaveActiveBit`（and/or/xor） | `CreateSIMDOp(simd_and..)` | 同上 |
| `WavePrefixOp` | `CreateSIMDOp(..., Prefix=true)` → `air.simd_prefix_exclusive_*` | 同上 |
| `WaveActiveBitCount` / `WavePrefixBitCount` | `CreateSIMDOp(simd_sum, zext(i1))` | 同上 |
| `QuadOp`（sum/min/max） | `EmitQuadOp` → 两次 `air.quad_shuffle_xor` | 同上 |
| `WaveMatch`（6.5）、`WaveMultiPrefix*`（6.5）、`QuadVote`/`IsHelperLane`（6.6） | 未实现（会走 `unsupported`） | — |
| 64 位 wave op | 显式 `unsupported`（`air.simd_*` 无 i64 形态） | — |

因此 A 档这一项只剩**上报**：`D3D12_FEATURE_D3D12_OPTIONS1` 里 `WaveOps=TRUE`、`WaveLaneCountMin/Max=32`、`TotalLaneCount=1024`，`Int64ShaderOps` 保持 `FALSE`（converter 明确拒绝 64 位）。已在 `d3d12_device.cpp` 落地。

剩余注意点：
- Apple GPU 固定 32 lane，运行时真值仍由 `get_simdgroup_size` 在 shader 里查；上报值是给引擎做静态假设用的。
- Intel/AMD Mac 的 SIMD-group 宽度不一定是 32，需按 GPU family 分支（`supportsFamily(Apple7)` 之后可取 32，其他建议保持 `WaveOps=FALSE`）。
- SM6.0 的 wave op 只保证 compute 可用；fragment 段 wave op 属 6.6，不要顺手打开。
- `WaveGetLaneIndex` 在非 compute stage 上没有意义，`unsupported` 更安全。

### 3.3 bindless（B 档关键路径）

**2026-12 更新：无需新写代码，只改上报。** 追溯 `src/airconv/dxbc_binding_rootsig.cpp:GetBufferDescriptor` 可见现有实现就是 bindless 形态：

```
idx  = (Index - range.lower_bound + offset_in_table) * stride
desc = load(heap_base + idx)
```

`Index` 是运行期 LLVM 值，`heap_base` 来自根参数的 64 位描述符表地址，堆本体是 app 自己指定大小的 `MTLBuffer`（`d3d12_descriptor_heap.cpp` 里 `descriptors_.resize(pDesc->NumDescriptors)`），既没有 1M 上限，也没有"一个表只能静态绑定一次"的限制。所以 `ResourceBindingTier 3` 是诚实的，`D3D12_OPTIONS.ResourceBindingTier` 已改为 `TIER_3`。

仍然成立的约束，需要在使用方文档里写清：

- 堆内容是**GPU 执行时**读取的，不是 set 时快照。所以"每帧往同一位置写描述符再 draw"必须改成环形缓冲（这是原生 D3D12 的 volatile descriptor 语义，不是本后端的限制）。
- 空描述符（`nullptr` 描述符）依赖 app 写进去的 id=0，本后端不做额外校验。
- `ResourceDescriptorHeap[idx]` / `SamplerDescriptorHeap[idx]`（SM6.6 的 heap-direct 访问）走的是另一条路径，`ProgrammableSamplePositions` 之外它还需要 64 位描述符地址直接来自根参数；当前没有实现，报的是 SM6.0，因此不会被使用。

### 3.4 mesh shader（B 档）

- AS → Metal object function，MS → mesh function；`groupshared` payload 走 threadgroup memory
- `DispatchMesh` → `drawMeshThreadgroups`
- 间接绘制只能走 mesh ICB，`supportsFamily(Apple9)` 之外保留现有 CPU 逐条填充 fallback
- 目前 `D3D12_MESH_SHADER_TIER_NOT_SUPPORTED` 保持不变，直到 `ExecuteIndirect` 的两条路径都在真实标题上验证过

### 3.4.1 调试标记（PIX 事件）后端垂直切片（2026-12-19 已完成）

这条链路此前是"前端空实现 + 后端无能力"：`ID3D12GraphicsCommandList::SetMarker` / `BeginEvent` /
`EndEvent` 在 `src/d3d12/d3d12_command_list.cpp` 里只是 TODO，`winemetal.h` 里连一个标记命令都没有，
所以在 PIX / RenderDoc 里抓到的帧无法和标题自己的绘制阶段对上。现在端到端打通：

| 层 | 文件 | 内容 |
| --- | --- | --- |
| ABI | `src/winemetal/winemetal.h` | 渲染/计算两个命令枚举尾部各追加 `InsertDebugSignpost` / `PushDebugGroup` / `PopDebugGroup`；新增共享 POD `wmtcmd_debug_marker`（`type` + `next` + 内联 `char label[64]`） |
| unix 解码 | `src/winemetal/unix/winemetal_unix.c` | 两个 `encodeCommands` 的 switch 各加三个 case，直接调编码器自身的 `pushDebugGroup:` / `popDebugGroup` / `insertDebugSignpost:`（`MTLCommandEncoder` 协议自带，不需要先拿 `commandBuffer`），标签用 `NSString initWithBytes:` 在局部 `@autoreleasepool` 里构造；每个编码器维护 `debug_group_depth`，多余的 pop 丢弃、收尾时把未配对的 push 全部关掉 |
| 前端 | `src/d3d12/d3d12_command_list.cpp` | `EmitDebugMarkerCommand()` 按当前编码器类型写入渲染或计算命令流；`FlushPendingDebugMarkers()` 在 `StartCommandListPass()` 里补发此前排队的标记，`ResetState()` 清空 |

三处设计取舍：

1. **标签内联而不是传 `obj_handle_t`**。命令流是 POD，录制完成后由队列重放，句柄要额外管理生命周期；
   代价是名字截断到 63 字节（`WMT_DEBUG_MARKER_NAME_LENGTH`），PIX3 的阶段名远短于此。
2. **标记走渲染/计算命令流而不是命令缓冲区级接口**。dxmt 没有持有 `MTLCommandBuffer` 的命令列表，
   编码器才是重放单位；`MTLCommandEncoder` 协议本身就有 `pushDebugGroup:`/`insertDebugSignpost:`，
   无需绕到命令缓冲区。组必须严格配平（多余的 pop 会让整条命令缓冲区中止），所以解码端自己记账。
3. **没有编码器时排队**。标题常在第一次绘制之前就 `BeginEvent`，直接丢弃会让整组事件丢失；
   排队到第一个渲染/计算 pass 再补发。若整份命令列表没有任何 pass，标记随之丢弃并 `WARN`。

已知限制：以 blit pass（缓冲拷贝、查询解析）为主的命令列表里发出的标记会延迟到下一个渲染/计算 pass，
在时间线上位置略有偏移；`BeginEvent` 跨命令列表、或编码器在中途切换时，配对在编码器边界被截断——
未关闭的组由解码端在编码器收尾时补 pop，多余的 pop 直接丢弃，不会中止命令缓冲区。

### 3.4.2 查询、屏障与 bundle 的实装（2026-12-19，Tier1 + Tier2）

这一轮把"能跑但不准"的几类 API 从 WARN/桩改成真实现，仍然全部走 Metal，不引入 Vulkan。

| 能力 | 之前 | 现在 | 位置 |
|---|---|---|---|
| 时间戳查询 | `E_NOTIMPL` | `MTLCounterSampleBuffer` 时间戳采样 + `resolveCounterRange` 解析；`EndQuery(TIMESTAMP)` 在编码器上 `sampleCountersInBuffer` | `d3d12_command_list.cpp: EmitTimestampSample / FlushPendingTimestampSamples / EndQuery / ResolveQueryData`；`d3d12_query_heap.cpp` 槽位与采样缓冲 |
| 时钟校准 | 假值 | `MTLDevice sampleTimestamps:` 直通；`GetTimestampFrequency = 1e9` | `winemetal_unix.c: _MTLDevice_sampleTimestamps`；`d3d12_command_queue.cpp: GetClockCalibration` |
| 增强屏障 `Barrier()` | 纯 WARN | 每个屏障发一次粗粒度 `memoryBarrierWithScope`（资源/缓冲区取并集），仍保留一次性 WARN 说明未做细粒度 hazard 跟踪 | `d3d12_command_list.cpp: Barrier / EmitMemoryBarrier` |
| `ExecuteBundle` | 直接丢弃 | 把 bundle 的 Render/Compute pass 拼到父 list 命令链尾部（`SpliceCommandHead`），无 PSO 或类型不符的 pass 跳过并计数；结束后作废图形 PSO / 根参数 / 顶点缓冲的脏状态 | `d3d12_command_list.cpp: SpliceCommandHead / ExecuteBundle` |
| `ResolveSubresourceRegion` 单采样源 | 忽略区域整体 resolve | 走新的 blit 命令 `copyFromTexture:...sourceOrigin:sourceSize:toTexture:...`，支持 slice/level/偏移 | `winemetal.h: wmtcmd_blit_copy_texture_region`；`winemetal_unix.c` blit 解码器 |
| 管线 `GetCachedBlob` | 尾部不可达 `return E_NOTIMPL` | 删除死代码，统一返回 `E_NOTIMPL` 一次 | `d3d12_pipeline_graphics.cpp` / `d3d12_pipeline_compute.cpp` |
| 电源/驻留提示 | `E_NOTIMPL` | `SetStablePowerState` / `SetResidencyPriority` 返回 `S_OK`（Metal 无对应语义，纯提示） | `d3d12_device.cpp` |

**已知限制（都写进代码注释，不要当成 bug）**

1. `PIPELINE_STATISTICS` 仍填 0：`MTLCommonCounterSetStatistic` 需要 GPU 侧差分与 kernel 归约，本轮只保证"不崩、有确定值"。
2. 时间戳按"`MTLCounterResultTimestamp` 单位 = 纳秒"假设，配合 `GetTimestampFrequency = 1e9`；没有运行时打印实测，换设备后需核对。
3. `ResolveSubresourceRegion` 的 MSAA 源仍整体 resolve 后再裁，因为缺"跨提交存活的临时纹理"。
4. 区域拷贝不做格式重解释：`Format` 与资源像素格式不一致时只 WARN，按资源格式复制。
5. `SetPredication` 仍是 WARN 忽略：Metal 无条件渲染，要真正条件化必须在 GPU 上跑 runtime 编译的 compute（比较 + 参数改写）或 ICB 参数改写，成本远高于收益，暂不做。
6. `ExecuteBundle` 只支持"bundle 内是纯图形或纯计算"的常见形态，且 bundle 里若改了根签名，父 list 的脏状态会被作废而不是精确恢复。

### 3.4.3 计数器与查询的真实能力边界（2026-12-19，Tier3）

第一版把时间戳当成"在 draw 边界采样"来写，这在 Apple GPU 上不成立。本机实测（Apple M4，macOS 27 SDK 头文件 + 现网设备）：

| 能力 | 结果 |
|---|---|
| `MTLCounterSamplingPointAtStageBoundary` | **YES** |
| `MTLCounterSamplingPointAtDrawBoundary` | NO |
| `MTLCounterSamplingPointAtDispatchBoundary` | NO |
| `MTLCounterSamplingPointAtBlitBoundary` | NO |
| `device.counterSets` | 只有 `timestamp`（单个计数器 `GPUTimestamp`），**没有 `statistic`** |

也就是说：

1. **采样缓冲必须挂到 pass descriptor 上**，否则 `sampleCountersInBuffer`/`resolveCounters` 不产生样本。之前只发了采样命令、没挂附件，等于空跑。现在 `EncoderData` 记录每个 pass 用到哪些采样缓冲（最多 4 个），队列在创建 render/compute/blit 编码器时把它们挂上去。
2. **Apple GPU 只能在编码器边界采样**，而且 render pass 的边界索引是按阶段的（`startOfVertexSampleIndex` / `endOfFragmentSampleIndex`），不是"整个编码器一个值"；compute/blit pass 才有 `startOfEncoderSampleIndex` / `endOfEncoderSampleIndex`。`SupportsPerCommandCounterSampling()` 在初始化时用 `supportsCounterSampling:` 判定；为 false 时：
   - 时间戳请求变成"本 pass 的结束采样索引"（render 用 fragment 阶段末尾，compute/blit 用编码器末尾），随后 `ClosePassForCounterSample()` 立刻结束当前 pass，让样本落在查询点附近；
   - 没有 pass 在录制时的请求延后为下一个 pass 的开始采样索引（render 用 vertex 阶段开头）；
   - 每结束一个 pass 就要付一次 encoder 创建 + 状态重发（`PreDraw`/`PreDispatch` 会把 PSO、根参数、视口等重新下发），所以高频时间戳会明显变慢；
   - 为 true 的机型（Intel/AMD Mac）仍走原来的 per-draw/per-dispatch 采样命令，样本落在精确调用点。
3. **`resolveCounters` 的落点必须 256 字节对齐**，而 D3D12 只要求 8 字节。所以解析先写进 `gpu_heap_buffer_` 的 256 对齐暂存区，再用 blit 拷到调用方给的非对齐偏移。
4. **PIPELINE_STATISTICS 在 Apple Silicon 上必然为 0**：没有 `statistic` 计数器集。代码里仍然保留了完整路径（blit `resolveCounters` 取原始样本 → 内置 kernel `cs_pipeline_statistics_resolve` 做差分并写成 `D3D12_QUERY_DATA_PIPELINE_STATISTICS` 布局 → blit 拷到目标），在暴露 `statistic` 集的 Intel/AMD Mac 上生效。
5. 统计计数器字段映射（Metal `MTLCounterResultStatistic` → D3D12）：

| D3D12 字段 | 来源 |
|---|---|
| `VSInvocations` | `vertexInvocations` |
| `HSInvocations` | `tessellationInputPatches` |
| `DSInvocations` | `postTessellationVertexInvocations` |
| `CInvocations` | `clipperInvocations` |
| `CPrimitives` | `clipperPrimitivesOut` |
| `PSInvocations` | `fragmentInvocations` |
| `CSInvocations` | `computeKernelInvocations` |
| `IAPrimitives` | `clipperInvocations`（近似，Metal 无 IA 计数器） |
| `IAVertices` / `GSInvocations` / `GSPrimitives` | 恒 0（Metal 无对应阶段计数器） |

**代价与限制**

- 边界采样意味着"每个时间戳查询会切一次 render pass"。D3D12 语义下这是合法的（load/store action 会保留附件内容），但对高频查询的标题有实测性能影响；这类用法本身是调试档。
- 同一 pass 内连续两个查询会被折叠成该 pass 的 start/end 两个样本，中间点无法区分。
- `fragmentsPassed` 目前没有映射到任何 D3D12 字段（D3D12 无对应项）。

### 3.6 共享句柄与 PSO 缓存（已从“仅进程内”升级，见 3.6.2）

D3DMetal 里这两块是真实现，DXMT 侧只能做到"进程内等价"：

**`CreateSharedHandle` / `OpenSharedHandle` / `OpenSharedHandleByName`**

Metal 资源无法像 D3D12 那样跨进程移交，但实际调用场景绝大部分是**同一进程内拿第二个引用**（D3D11On12 互操作、引擎把交换链图像分享给第二个 device）。实现方式：

- 设备维护一张进程级表，`CreateSharedHandle` 把对象（resource / heap / fence）的强引用存进表，回一个**合成 handle**；
- 合成 handle 高位带 magic（`0xD3D1` 前缀），低位是表内 token。这样即使应用误调 `CloseHandle`，也不会命中真实的 kernel 对象；
- `OpenSharedHandle` 校验 magic 后 `QueryInterface` 出请求的接口；`OpenSharedHandleByName` 走名字表。

**限制**：跨进程不成立（Wine 里的真实共享内存段没接）；`OpenSharedHandle` 返回的对象仍绑定在**原始设备**上，若应用试图把它用在另一个 `ID3D12Device` 上，D3D12 本应返回一个属于新设备的包装对象——目前直接给原对象。

**`CreatePipelineLibrary`**

Metal 的 PSO 不能序列化成 D3D12 blob，所以库只缓存**活对象**：

- `StorePipeline(name, pso)` 存引用；`LoadGraphicsPipeline` / `LoadComputePipeline` 命中就返回同一个 PSO，不重新编译——这正是引擎第二次启动跳过编译的用法；
- `GetSerializedSize` / `Serialize` 只写一个带 magic 的头部；把这个 blob 重新喂给 `CreatePipelineLibrary` 会得到一个空库，未命中的 `Load*` 返回 `E_INVALIDARG`（等于 cache miss，应用回退到从描述创建）。
- 因此**磁盘缓存不生效**，每次进程启动都要重新编译着色器。要真正做到这一点需要把 Metal 二进制归档序列化，属于独立项目。

### 3.6.2 实现进度（A/B 两条已落地）

**A. PSO 磁盘缓存（`MTLBinaryArchive`）**

- 设备级归档：`DXMT_D3D12_PSO_CACHE=<路径>`（绝对路径直用，相对名落在 `~/Library/Caches`，与 `cache.c` 同一套解析）。启动时先尝试打开已有归档，被 Metal 拒绝（换 GPU / 换 OS build）就新建一个。
- 四处 PSO 创建点（`d3d12_pipeline_compute.cpp:92`、`d3d12_pipeline_graphics.cpp:619/921/1155`）统一走 `MTL3D12Device::AttachPipelineArchive`：`binaryArchives` 查命中，`binary_archive_for_serialization` 让 Metal 把新编译的 pipeline 追加进归档。
- 每新增 64 条落盘一次（`FlushPipelineArchive`），设备析构再落一次。
- `ID3D12PipelineLibrary` blob 升级到 v2：`{magic, version, header_size, environment_hash, name_table_size, archive_size, archive_hash}` + 名字表 + 归档字节。`environment_hash` = GPU 名 + OS 版本三元组；不匹配返回 `D3D12_ERROR_DRIVER_VERSION_MISMATCH`（换 GPU 时本应是 `D3D12_ERROR_ADAPTER_NOT_FOUND`，两者都按 cache miss 处理，调用方回退创建）。
- 打开 blob 时把归档字节写回 `/tmp` 再 `newBinaryArchive` 恢复，并注册成**只查不写**的 lookup 归档（`AddPipelineArchiveLookup`），因此 `LoadGraphicsPipeline` 未命中而需要从描述重建时，仍然走归档命中。
- Metal 只能把归档写到文件，没有内存序列化 API，所以 blob 的生成/恢复各过一次 `/tmp`（wine 的 `Z:` 映射）。

**B. 跨进程共享**

- 设备在构造时用 `adapter->GetLocalD3DKMT()` + `D3DKMTCreateDevice` 拿 `local_kmt_`；拿不到就只保留进程内路径。
- `D3D12_HEAP_FLAG_SHARED` 的纹理走 `Texture::allocate(Shared)` → `allocation->machPort` → `WMTBootstrapRegister` → `D3DKMT_CREATEALLOCATION(CreateShared|CreateResource, ExistingSysMem)`，`D3D12SharedResourceData{mach_port_name, dimension, desc, mutex_handle, api_marker}` 放进 private runtime data。`api_marker` 是 d3d11 结构里没有的字段，用来把两种记录区分开。
- `CreateSharedHandle`：资源有 `shared_global_` 时走 `D3DKMTShareObjects`（带 `\Sessions\<id>\BaseNamedObjects\` 前缀 + `OBJ_CASE_INSENSITIVE`），否则回退进程内合成 handle。
- `OpenSharedHandle`：先按合成 handle magic 查表；不是就按 KMT 全局句柄走 `D3DKMTQueryResourceInfo` → 校验 marker/size → `D3DKMTOpenResource2` → `WMTBootstrapLookUp` → `CreateSharedTexture`（`Texture::import(mach_port)`）。
- **共享 buffer**：Metal 没有共享 buffer 句柄，改传内存——创建侧 `CreateFileMappingA` 一个命名 section 并
  `MapViewOfFile`，指针交给 `Buffer::setHostPointer` 走 `newBufferWithBytesNoCopy`；打开侧
  `OpenFileMappingA` + `MapViewOfFile` 包同一段物理内存。双端写立即可见，无需拷贝。
- **按名字跨进程打开**：`CreateSharedHandle` 带名字时把 `D3D12SharedNameRecord{magic, version, api_marker,
  dimension, desc, export_name}` 写进 `%TEMP%\dxmt-d3d12-shared\<FNV64(name)>.bin`；
  `OpenSharedHandleByName` 先查进程内名字表，未命中就读记录并按维度分派（buffer → section，纹理 →
  bootstrap port），重建出的资源再塞回进程内表生成 handle。这样绕开了 wine 没导出的
  `OBJECT_ATTRIBUTES` 名字查找，跨进程成立。
- **1D/3D 纹理导入**：`OpenSharedHandle` 不再限制 2D，`PopulateWMTTextureInfo` 本来就按
  `D3D12_RESOURCE_DIMENSION` 选 `texture_type`，导入路径直接复用。
- 仍缺：匿名共享句柄跨进程（需要 KMT 全局句柄，buffer 侧没有）；导出记录没有失效清理，靠名字哈希覆盖。

### 3.6.1 render pass 的存储动作与多围栏等待

两处 D3D12 语义在 Metal 侧有直接对应物，之前是忽略的：

**`D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_DISCARD` → `MTLStoreActionDontCare`**

- `BeginRenderPass` 记录每个附件是否可丢弃（`render_pass_discard_rtv_mask` / `render_pass_discard_dsv`）；
- `EndRenderPass` 时只在**当前仍打开的那个编码器**上把 store action 改成 dontCare —— 因为一个 D3D12 pass 可能被屏障拆成多个 Metal pass，中间的 pass 必须保留内容（后面的 pass 要 load）；
- 带 resolve 的彩色附件仍用 store：Metal 不允许 resolve 源使用 dont-care。
- 收益是 Apple Silicon 上省掉 tile memory 回写，属于真实带宽收益，不是语义装饰。

**`SetEventOnMultipleFenceCompletion`**

- 单个围栏直接转发到 `ID3D12Fence::SetEventOnCompletion`；
- 多个围栏时每个围栏各建一个手动重置事件，再由一个桥接线程 `WaitForMultipleObjects`（按 `D3D12_MULTIPLE_FENCE_WAIT_FLAG_ANY` 决定 ANY/ALL）后 `SetEvent` 到调用方的事件，最后关闭临时事件。
- Metal 每个队列只有一个 fence，没有"多围栏合一"的等待对象，这个桥接是唯一可行的等价实现。

### 3.6.3 P0/P1 面核对结果

按"能不能跑起一个 DX12 游戏"逐项核对代码，结论如下（P0 = 不解决就起不来，P1 = 能起来但画面错）。

**P0-1 交换链与 DXGI：已完整，无需改动**

`MTLD3D12CommandQueueImpl` 直接实现 `IMTLSwapChainFactory`，所以 DXGI 不需要认识 `ID3D12CommandQueue`
类型，而是对传入的 `pDevice` 做 QI——这是 dxmt d3d11/d3d12 共用交换链的做法。交换链本身到
`IDXGISwapChain4`：`GetCurrentBackBufferIndex`、`ResizeBuffers1`（忽略 d3d12 的 per-buffer queue 参数）、
`SetColorSpace1`/`SetHDRMetaData`、全屏进出、back buffer 是 `ID3D12Resource`。`SwapEffect` 不做校验，
FLIP_DISCARD 直接接受。

**P0-2 root signature：全 8 个 Set*Root* 已实现**

descriptor table / root CBV / root SRV / root UAV / 32-bit constants（单个与批量）/ root signature 本身
都在，写入 `rootarg_*_staging_` 的固定 qword 槽（`SlotQwordOffsets`），`EncodeRootArgument` 每次 draw 把
整块 staging 拷进 GPU heap。static sampler 单独编码进 `SM50_BINDING_INDEX_STATIC_SAMPLERS`。

本轮修掉的真实 bug：12 处 `Index > ParameterSlots` 应为 `>=`（`ParameterSlots` 是数量，不是最大索引），
否则应用传最大合法索引时会越界读写 staging。

**P0-3 descriptor heap → shader 访问：不需要 argument buffer**

descriptor heap 本身就是 GPU-resident buffer，`GetGPUDescriptorHandleForHeapStart` 给的是这块 buffer 的
VA。descriptor table 的基址（`BaseDescriptor.ptr`）直接写进 root argument 槽，shader 侧
（`airconv` 的 rootsig binding）从这个 VA 内联索引 32 字节描述符。动态偏移天然成立，`SetDescriptorHeaps`
因此是 no-op。这条路比 Metal argument buffer 更省：没有每 draw 重建 argbuf。

**P1-4/P1-5 屏障：本轮的主要改动**

原来 `ResourceBarrier` 是**空函数**（注释写着"强制全同步、忽略屏障"），能"不崩"靠的是每个 encoder
边界都 `waitForFence(fence_)/updateFence(fence_)`。问题在于 Metal 把 render target 内容留在 tile memory
里直到 encoder 结束，而 D3D12 代码经常在"同一个 pass"里写完再读回（RT → SRV → RT），忽略屏障就会读到
旧内容。

现在：transition / aliasing / UAV 三类屏障都置 `barrier_pending_`，在**下一个 draw/dispatch/blit 之前**
拆 pass（`EndCommandListPass`），可见性由既有 fence 机制提供。延迟到工作命令才拆，是为了让连发的屏障
只付一次拆分。`OMSetRenderTargets` 本来就无条件拆 pass，所以 RT 切换一直是安全的。enhanced `Barrier`
（CL7）保持"发一条 coarse `memoryBarrier`"，本轮也让它拆 pass。

**P1-6 ExecuteIndirect：已有完整实现**

GPU 侧 compute resolver（`d3d12_command_signature.cpp`）+ Metal ICB，可选的 count buffer、动态 index
buffer 参数、mesh 路径的 CPU 展开（`ExecuteIndirectMeshUnroll`）都在。

**P1-7 多队列：已具备**

每个 `MTLD3D12CommandQueue` 各自 `newCommandQueue` + residency set + fence + inflight command buffer
池，所以 COPY/COMPUTE/DIRECT 三个队列本来就是独立 Metal 队列，可以真并发。

**仍未做（写在明处的边界）**

- ~~**null descriptor table**~~ **已实现**：设备在初始化时建两块 4KB 的零缓冲——
  `null_buffer_`（全零，供访问）与 `null_descriptor_block_`（1024 个 32 字节描述符，每个的 resource 指针都
  指向 `null_buffer_` 的 VA）。`Set*RootDescriptorTable` 收到空 handle、`Set*RootConstantBufferView` /
  `ShaderResourceView` / `UnorderedAccessView` 收到 VA 0 时都改写为这两块里的地址。descriptor heap 侧
  （`Create*View(nullptr, ...)`）同样处理：buffer 维度写零缓冲的 VA，texture 维度保持 resource id 0
  （Metal 的 null texture，读返回 0）。Metal 对越界 buffer 读返回 0，所以 shader 无论怎么索引都拿到 0
  而不是 fault。
- **同一 encoder 内的 buffer RAW**：靠拆 pass 覆盖，代价是 GPU 侧的 tile memory 反复 load/store；真正的
  优化是在 encoder 内对具体资源发 `memoryBarrierWithResource`，需要资源级 barrier 追踪。
- **Metal heap 的真 aliasing**：`AliasingBarrier` 现在保证顺序（前一个使用完成），但没有用
  `makeAliasingTexture`/`useHeap` 让 Metal 知道两块内存在同一 heap 上重叠。
- `SetPredication`、mesh `DispatchMesh`、DXR 仍是桩。
- tiled resources 从"桩"变成"模拟"（见 §3.6.4），它仍然是能力缺口，只是不再拒绝调用。

### 3.6.4 特性协商：把 12_0 说出来，并把代价写清楚

此前 `D3D12_FEATURE_FEATURE_LEVELS` 的最高值被夹在 `FL_11_1`。这是一个规范上诚实的回答，但
现实中不存在 FL 11_1 的 D3D12 设备，所以任何按特性级别协商设备的标题都会在这里退场，后面的
实现写得再全也没有机会被调用。

改法：

| 项 | 之前 | 现在 | 代价 |
|---|---|---|---|
| `MaxSupportedFeatureLevel` | `FL_11_1` | `FL_12_0` | 无实现代价，纯粹是协商 |
| `TiledResourcesTier` | 0 | 1 | 12_0 强制要求；Metal 无页表，见下 |
| `ConservativeRasterizationTier` | 0 | 1 | 12_0 强制要求；Metal 无保守光栅 |
| `CreateReservedResource(1/2)` | `E_INVALIDARG` | 分配 committed 资源 | 不省显存 |
| `UpdateTileMappings` / `CopyTileMappings` | WARN 忽略 | 接受，空转 | 映射无效 |
| `CopyTiles` | WARN 忽略 | WARN 丢弃 | tile pool 保存/恢复读到旧内容 |
| `GetResourceTiling` | 全 0 | 按格式推 64KB 几何 | 与参考驱动的 shape 不完全一致 |
| `GetResourceTiling` 之外 | — | — | `MaxGPUVirtualAddressBitsPerResource` 仍是 48 |

`GetResourceTiling` 的几何是"自洽优先"：tile 固定 64KB、64 texel 高，宽度由 `8192 / bits_per_texel`
得出，保证 `总 tile 数 × 64KB ≥ 资源实际字节数`。参考驱动对同一格式给出的 shape 可能不同
（例如块压缩格式按 4×4 块计算），但应用只用这些数字来算 tile pool 大小和 tile 索引，用本实现
自己的 shape 算出来的结果是一致的。**宁可多分配，不少分配**。

保守光栅化的近似：请求 `ON` 的 PSO 仍然创建成功，但 Metal 侧按普通光栅化执行。语义差异是多边形
边缘的亚像素细缝（本该被保守光栅覆盖的像素没被覆盖），对阴影体积、描边这类用法可见。

`ConservRaster` 传 `D3D12_CONSERVATIVE_RASTERIZATION_MODE_ON` 时**不报 WARN**（每帧刷屏无意义），
差异只写在这里和 README。

### 3.6.5 渲染测试 `dx12_render`

`tests/d3d12/dx12_render_test.cpp`，无窗口，两段：

1. **能力探测**：`FEATURE_LEVELS`、`SHADER_MODEL`、`D3D12_OPTIONS`（各 Tier、ROV、typed UAV、
   heap tier、VA 位宽）、`GPU_VIRTUAL_ADDRESS_SUPPORT`、`ROOT_SIGNATURE`、`MSAA 4x`、`ARCHITECTURE`。
   每一项都打一行，用来和上面那张表对照。
2. **渲染**：512×512 R8G8B8A8 + D32_FLOAT，一张 CBV descriptor table 的根签名，程序化 UV 球
   （64×32 段，平滑法线）+ 16×16 的地面 quad，VS/PS 走 `row_major` 矩阵 + Blinn-Phong
   （diffuse + specular + ambient + 距离雾），地面在 PS 里画世界空间网格线，用第二份常量缓冲
   的 `params.w` 切换表面。深度测试开着，剔除关掉（绕序不参与测试）。

   读回后检查四件事：非背景像素占比 > 15%、存在 max luma > 0.9 的高光、球所在的中段左半比右半亮
   （光源在左上）、全图平均亮度在 0.04~0.75 之间。结果另存 `dx12_render.ppm`（gamma 校正），
   可以直接看。

这四条没有一条是"正确"的充分条件，但一起失败说明后端连最基本的"画一个受光物体"都做不到。
真正的正确性判定仍然只能用真实游戏。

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

### 5.1 本机（Mac）验证本分支的具体步骤

本分支的改动没有在开发机上编译过（开发机只有 Homebrew，缺 meson/ninja/mingw-w64/LLVM15/Wine），所以第一件事是**先编译**：

```bash
# 国内网络下先换 bottle 源，否则 ghcr.io 几乎拉不动（实测中科大镜像 5.7MB/s）
export HOMEBREW_BOTTLE_DOMAIN=https://mirrors.ustc.edu.cn/homebrew-bottles
export HOMEBREW_API_DOMAIN=https://mirrors.ustc.edu.cn/homebrew-bottles/api

brew install meson ninja mingw-w64 llvm@15
export PATH="$(brew --prefix llvm@15)/bin:$PATH"

cd /path/to/dxmt
meson setup build --cross-file build-win64.txt -Denable_d3d12=true -Dbuildtype=debug
meson compile -C build
```

`-Denable_d3d12=true` 不能省，D3D12 默认不参与构建，而且**只在交叉构建下生效**（原生构建用的 `include/native/directx` 子模块只到 `ID3D12Device1`/`ID3D12GraphicsCommandList2`，`src/meson.build` 会跳过并打印 warning）。

另外本机的实测结论：只装 Command Line Tools 是不够的，`src/airconv/shaders/*.metal` 需要 `xcrun metal`，必须在 Xcode 16+ 里才能找到（`sudo xcode-select -s /Applications/Xcode.app`）。缺 Xcode 时原生构建会在 165 个目标里的第 2 个就停在 `xcrun: error: unable to find utility "metal"`。
若报 `ID3D12Device10` / `ID3D12GraphicsCommandList7` 未定义，说明交叉编译用的 Wine 头太旧，把 `src/d3d12/d3d12_device.hpp` 里的基类降到 `ID3D12Device9` / `ID3D12GraphicsCommandList6` 即可，其余代码不需要动。

编译通过后按能力逐项验：

| 验证目标 | 做法 | 期望 |
|---|---|---|
| 能力查询不炸 | 任意 D3D12 sample 启动 | `d3d12.log` 里没有 `unhandled feature`，`OPTIONS5..16` 都是具体值而非 `E_NOTIMPL` |
| 调试层 | `D3D12GetDebugInterface(IID_PPV_ARGS(&debug)); debug->EnableDebugLayer();` | 返回 `S_OK`，不崩 |
| 接口面 | 对 device/command list `QueryInterface` 到 `ID3D12Device10` / `ID3D12GraphicsCommandList7` | 返回 `S_OK` |
| wave ops | 跑一个 compute shader，用 `WaveActiveSum` + `WaveGetLaneIndex` 做归约，和 CPU 结果比对 | 结果一致；`WaveLaneCountMin` 读到 32 |
| render pass | 用 `BeginRenderPass` 画一帧 | 画面与走普通 `OMSetRenderTargets` 一致 |
| 屏障 | `ID3D12GraphicsCommandList7::Barrier` 传 `D3D12_BARRIER_GROUP` | 不 abort，资源内容正确 |

wave ops 是这批改动里唯一会让**已有标题行为发生变化**的（其他都是补接口面）；如果某个标题升级后画面反而错了，先把 `WaveOps` 改回 `FALSE` 复现，用二分定位是哪类 wave op 用法出问题。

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
