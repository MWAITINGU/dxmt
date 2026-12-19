# 调研笔记：PSO 缓存 / 跨进程共享 / 运行时测试

本文档记录在动手实现三条"大更新"之前，对若干开源实现的阅读结论。目的是把"别人已经踩过的坑"落成我们自己的设计约束，而不是重新发明。

所有引用只摘录机制与函数名，代码实现为本项目自行编写；许可证影响见文末。

## 1. MoltenVK —— 反面对照：只缓存源码等于没缓存

文件：`MoltenVK/MoltenVK/GPUObjects/MVKPipeline.mm`，类 `MVKPipelineCache`（声明在 `MVKPipeline.h:471`）。

- 已实现 `VkPipelineCache` 的完整序列化：`writeData` / `writeDataImpl` / `readData`，用 cereal 归档。
- 头部是标准 `VkPipelineCacheHeaderVersionOne`：headerSize、headerVersion、vendorID、deviceID、**pipelineCacheUUID**；读取时 UUID 不匹配直接丢弃整个缓存并返回（`readData` 开头四道检查）。
- 但条目内容只有：`MVKShaderModuleKey` + 转换配置 + 转换结果信息 + **`compressedMSL`（压缩后的 MSL 源码）**。
- 也就是说，每个条目命中后仍需 `newLibraryWithSource:` 重新走 Metal 前端编译，**从不缓存 Metal 二进制**（上游 issue #1765 已把 `MTLBinaryArchive` 列为修法）。

结论：我们自己那份 "blob" 不能犯同样的错。PSO 缓存必须落到 `MTLBinaryArchive` 的二进制归档上，源码缓存只能作为 archive 不可用时的降级路径。

## 2. MTLBinaryArchive —— 二进制归档的实际能力与失效条件

- macOS 11+ / Apple3、Mac1 GPU family 起可用。`MTLBinaryArchive` 支持四个写入入口：`addRenderPipelineFunctionsWithDescriptor:`、`addComputePipelineFunctionsWithDescriptor:`、`addTileRenderPipelineFunctionsWithDescriptor:`、`addFunctionWithDescriptor:library:`，落盘用 `serializeToURL:error:`。
- 使用方式是"挂到 pipeline descriptor 上"：`MTLRenderPipelineDescriptor.binaryArchives = @[archive]`，Metal 在描述符匹配时线性查找，命中则跳过编译；不命中就正常编译（不会失败）。
- **失效条件**：同一 GPU + 同一 OS build。不匹配时 `newBinaryArchiveWithDescriptor:` 打开失败或条目全部不命中，运行时退回编译。
- WWDC20 数据点：某工程 1700 条 pipeline，冷启动 86s（全编译）→ 3s（archive 命中）。

与 D3D12 语义的对应关系（这是本项目能"免费"拿到规范行为的地方）：

| 场景 | D3D12 规定 | Metal archive 表现 |
| --- | --- | --- |
| 换了 GPU（adapter 不匹配） | `D3D12_ERROR_ADAPTER_NOT_FOUND` | archive 的 GPU 头不匹配，打开/命中失败 |
| 换了 OS build（驱动版本变化） | `D3D12_ERROR_DRIVER_VERSION_MISMATCH` | 同上 |
| 描述符/根签名不匹配 | 缓存视为无效，重新编译 | 条目不命中，走编译 |

## 3. vkd3d-proton —— cached PSO 的三段式与错误码模型

文件：`libs/vkd3d/cache.c`、`libs/vkd3d/state.c`（PSO 创建段 ~6360-6450）。

拿到的最有价值的不是它的代码，而是它的**分层决策顺序**：

1. 应用在 `D3D12_GRAPHICS_PIPELINE_STATE_DESC.cached_pso` 里给了 blob → `d3d12_cached_pipeline_state_validate()` 校验：blob 头里的 vendorID/deviceID/驱动版本号/state 描述/root signature 兼容 hash。不匹配返回 `D3D12_ERROR_ADAPTER_NOT_FOUND` 或 `D3D12_ERROR_DRIVER_VERSION_MISMATCH`（`d3d12.h` 规范错误码）。
2. blob 是 "dummy"（只有元数据、没有后端二进制）→ 忽略，当作没给（`d3d12_cached_pipeline_state_is_dummy`）。
3. 应用没给 blob（或给了 dummy）且存在**设备级磁盘缓存**（`device->disk_cache.library`）→ 从磁盘按 PSO 描述 hash 查（`vkd3d_pipeline_library_find_cached_blob_from_disk_cache`）。注释明确：磁盘条目只认自己算的 checksum，key 完全来自 PSO desc。
4. 都没有 → 现场编译，再把结果写回磁盘缓存与库。

blob 格式骨架（`struct vkd3d_pipeline_blob`，`cache.c:236-273`）：magic + 头大小 + 版本 + 32 字节 GPU/驱动 UUID + 数据 checksum + chunk 流；每个 chunk 8 字节头（type + size），另有 TOC 支持增量追加、按名字与按内部 hash 两套索引（`vkd3d_cached_pipeline_hash_name` / `_internal`）。

另外一条工程经验（注释里明说是从 Fossilize 抄的）：为了不让驱动在内存里囤几 GB PSO 二进制，它对每个 PSO 单独建一个 `VkPipelineCache`，用完即销毁。我们对应到 Metal 上的含义是：**archive 也要有明确的释放时机**，不能一个 archive 无限长大还常驻。

对我们 `ID3D12PipelineLibrary::Serialize` 的直接启示：现有实现"Serialize 只写 magic 头、重载得空库"是明显短板，应当升级成上面这个三段式（应用 blob → 设备磁盘缓存 → 现场编译），错误码用规范值。

## 4. DXVK —— 磁盘缓存的工程细节

文件：`src/dxvk/dxvk_shader_cache.cpp` / `.h`（现代版本已从"pipeline cache"转向 IR/着色器磁盘缓存）。

可抄的细节：

- 双文件布局：一个 LUT（索引）文件 + 一个二进制数据文件；`LutHeader` 里有 magic `{'D','X','V','K'}` 与**构建版本字符串**，版本不符整份丢弃（日志明说 "Discarding old cache"）。
- 每个条目带 checksum，读回时校验（"Checksum mismatch for cached shader"）。
- 写盘在后台线程 + 写队列（`m_writeQueue`），不阻塞主线程；条目带 useCount 做淘汰。
- 拿不到缓存路径就警告并禁用缓存（`DXVK_SHADER_CACHE_PATH`）。

我们的 blob 头可以照这个骨架：magic + 格式版本 + 环境指纹（GPU 名 + OS build + 我们的构建号）+ 条目表（名字 / 内部 hash / checksum / archive 内索引）+ 数据区。

## 5. dxmt 自己的 d3d11 —— 跨进程共享已有全链路，不用重新设计

文件：`src/d3d11/d3d11_texture_device.cpp`。

创建侧（`CreateSharedHandle` 段，~400-470）：

1. `texture->allocate(flags | TextureAllocationFlag::Shared)` 拿到 `allocation->machPort`；
2. `MakeUniqueSharedName()` 生成名字 → `WMTBootstrapRegister(name, mach_port)` 把 mach port 注册到 bootstrap server；
3. 组 `SharedResourceData { char mach_port_name[54]; dimension; union{desc1d/2d/3d}; mutex_handle; }` 塞进 `D3DKMT_CREATEALLOCATION.pPrivateRuntimeData`；
4. `D3DKMTCreateAllocation2`（`ExistingSysMem` + `CreateShared`，NTHANDLE 时开 `NtSecuritySharing`）得到 `hResource` / `hGlobalShare`；
5. 交给 `D3DKMTShareObjects` 生成可命名 NT handle（`\Sessions\<id>\BaseNamedObjects\` 前缀 + `OBJ_CASE_INSENSITIVE`）。

打开侧（~540-600）：`D3DKMTQueryResourceInfo`（先查 private data 大小）→ `D3DKMTOpenResource2` → 读回 `SharedResourceData` → `WMTBootstrapLookUp(name, &mach_port)` → `newSharedTextureWithHandle:`（winemetal 侧 `_MTLDevice_newSharedTexture` 的 `mach_port` 分支）。

为什么 d3d12 能直接复用：`machPort` 是 `Texture`（`src/dxmt/dxmt_texture.hpp:151`）这一层的通用字段，`TextureAllocationFlag::Shared = 5` 也是通用的，d3d12 的资源与 d3d11 同源。差异只在 D3D12 的 API 形状：`CreateSharedHandle(pObject, pAttributes, Access, Name, *pHandle)`、`OpenSharedHandle(handle, riid, **ppv)`、`OpenSharedHandleByName(name, access, *pHandle)`。

方案：双轨。进程内命中合成 handle 表（现有路径，最快，零拷贝）→ 未命中再走 D3DKMT + bootstrap 真跨进程路径。这样 11on12 之类的同进程场景不受影响，跨进程也能用。

## 6. 对本项目三条计划的修订

### A. PSO 磁盘缓存（`MTLBinaryArchive`）

- winemetal 增加 archive 封装：创建/打开（`newBinaryArchiveWithDescriptor:` + `url`）、四个 add 入口、`serializeToURL`。
- PSO 创建时把设备级 archive 挂到 descriptor 的 `binaryArchives`；命中即省编译。
- `ID3D12PipelineLibrary`：`StorePipeline` 记录 名字→archive 条目；`Serialize` 输出 blob（magic + 版本 + 环境指纹 + 条目表 + archive 序列化数据）；`Deserialize` 反向恢复。
- `cached_pso` 校验走 vkd3d 的三段式与规范错误码。
- 验收：同一 exe 二次启动，PSO 编译计数为 0（用我们的日志计数器）。

### B. 跨进程共享

- 移植 d3d11 五步到 d3d12；`SharedResourceData` 复用（注意 d3d12 描述结构不同，dimension 枚举值也不同，需要在 private data 里加一个 API 标记字段，避免 d3d11/d3d12 互相误解 —— 这一条是 d3d11 现有实现没有的，我们要加）。
- 验收：两个进程（或 fork 出的子进程）共享同一纹理，父写子读回像素一致。

### C. 运行时 smoke test

- 无窗口、离屏、逐 case 打印 `[PASS]/[FAIL]/[SKIP]`，退出码 = 失败数。
- 覆盖：设备与接口 QI、CheckFeatureSupport 各 tier、committed/placed 资源、根签名+PSO、清屏+读回像素、时间戳 resolve、bundle、PSO 库、共享句柄。
- 参考 dx11 测试的 meson 写法（`cpp.find_library('d3dcompiler_47')` 运行时编 HLSL）。

顺序建议仍是 **C（先有度量）→ A（收益最大、语义最贴）→ B（复用现成链路，风险最低）**。

## 7. 许可证

- MoltenVK：Apache-2.0。本项目**不复制**其代码，仅参考机制。
- vkd3d-proton：LGPL-2.1。**不复制代码**，只参考 API 语义与决策顺序（这些属于 D3D12 规范本身）。
- DXVK：zlib。同上，仅参考格式设计思路。
- Metal / MTLBinaryArchive：Apple 官方 API，按 SDK 许可正常调用。

本项目为非商用个人测试 fork，不向上游提交由 AI 生成的代码（见 `AGENTS.md`）。若日后需要移植具体代码片段，须逐段核对许可证并保留版权头。
