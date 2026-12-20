# 本 Fork 的定位：D3D12 拓展，仅在 Apple M4 上调试，未做游戏实测

English version: [README.en.md](README.en.md)

本仓库是 [3Shain/dxmt](https://github.com/3Shain/dxmt) 的个人 fork，工作分支基于上游 main `ca4f7fb`。
它只做一件事：把树内本来处于实验状态的 D3D12 后端往前推，尽量接近 D3DMetal 的能力面。

**工作分支**：`local/d3d12-caps-debug`（D3D12 改动只在这条分支上）　·　**同一份声明**：`docs/FORK-D3D12-NOTICE.md`

`main` 跟随上游最新（当前 `f9bff57`），在它之上只多出本声明与那份文档。

## 三条前提（请先读完再评估任何结论）

1. **只针对 Apple M4 调试。** 查询/计数器/采样路径是按本机实测到的 Metal 能力写的。
   没有在 Intel Mac、AMD Mac、M1–M3、A 系列上验证过；换机器后行为可能完全不同。
2. **没有做过游戏实测。** 目前的验证只到编译级：
   - arm64ec 交叉构建通过（`.github/workflows/local-d3d12-build.yml`，产物 `d3d12-arm64ec`）
   - 改动涉及的翻译单元逐个用 mingw 编译通过
   - `src/dxmt/dxmt_command.metal` 用 `xcrun metal` 编译通过
   
   **仍然没有任何真实游戏在本分支上运行过**。仓内自带的三个无窗口测试已经在本机
   （Apple M4 + Wine 11.2 + arm64ec）实跑，结果见下节"本地实测结果"：`dx12_smoke` 10 通过 /
   11/11 全通过（timestamp 偶发读到 0 的缺陷已在本轮修掉，见"已知缺陷"），
   `dx12_render` 的十二项画面/绕序/纹理断言全部通过，
   `dx12_caps2`（压缩纹理 / 多渲染目标 / 深度 / sRGB）六十项断言全部通过。
   除此之外的运行时正确性、性能、稳定性仍然未知。
   本文档中的"已实现"只表示代码路径存在且能编译链接，不表示它在真实应用里表现正确。
3. **仅个人测试，非商用。** 不用于商业分发或商业产品；许可证与免责声明见 `docs/LOCAL-EXPERIMENT-NOTICE.md`。

另外，本仓库 `AGENTS.md` 规定不得用 AI 生成代码向上游提交贡献。**本分支的改动不会以 PR 形式推给上游**，
它的价值是作为设计参考由维护者人工判断（技术结论整理在 `docs/D3D12_ROADMAP.md`）。

## 本地实测结果（Apple M4，Wine 11.2，arm64ec）

不再依赖 GitHub Actions（该仓库的 Actions 被禁用，`workflow dispatch` 返回 422），
改用本机交叉构建：`toolchains/llvm-mingw`（clang 23）+ `toolchains/wine`（11.2）+ meson
`--cross-file build-arm64ec.txt`，`meson compile -C build` 200/200 目标通过。

`dx12_smoke.exe`（接口/能力/命令路径用例）：

| 用例组 | 结果 |
|---|---|
| device_interfaces / feature_support / rootsig / descriptor heaps | 通过 |
| pipeline_library（含 PS 根签名链接） | 通过 |
| bundle（含 Clear 重放、先设 RT 再录制） | 通过 |
| shared_handle / shared_by_name（name 导出 + 进程内句柄表） | 通过 |
| queries / timestamps | 通过（独立时间戳的偶发读 0 已修：改用 1×1 渲染 pass 承载，8/8 非 0） |

`dx12_queues.exe`（引擎形态用例：COPY 队列往返 / 异步计算跨队列围栏 / 局部纹理上传）：

```
  ok   COPY queue: 1024 bytes round-tripped through a staging buffer
  ok   COMPUTE queue: 64 lane dispatch reached a COPY queue readback intact
  ok   partial upload: 16x16 sub-rect landed at (8,8) with exact bytes
  ok   partial upload: texels outside the sub-rect untouched

9 checks, 0 failed
```

`dx12_render.exe`（纯 DX12 微型渲染器：球 + 地面网格 + 方向光 + 高光 + 距离雾 + 绕序探针 + 纹理 quad）：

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

实跑读回的那一帧（512×512，`dx12_render.exe` 自己导出的 PPM 转 PNG，未做二次 gamma）：

![dx12_render：DX12 后端在本机渲染出的一帧](docs/images/dx12_render.png)

画面内容与上面的断言一一对应：中间是受光球体（左上方高光，最亮 0.993），下面是正交网格地面，
左侧两组绿/品红 billboard 是绕序探针（绿=顺时针正面，品红=逆时针背面；右边一对开背面剔除后
品红消失），右下是采样蓝黄棋盘的 quad。没有阴影、没有后处理——这一帧只证明"顶点/像素管线、
深度、剔除、纹理、采样器在 Metal 上跑通了"，不证明任何画质。

最后四项是本轮新加的**纹理 / 采样器**用例：一张 8×8 的蓝黄棋盘纹理经 upload buffer +
`CopyTextureRegion`（`RowPitch = 256`）填入 default 堆纹理，转 `PIXEL_SHADER_RESOURCE` 后由一个
`Texture2D`/静态采样器（`s0`，POINT + CLAMP）在像素着色器里采样，画在一块面向相机的 quad 上。
断言除了数蓝/黄像素，还把纹理再拷回 readback 缓冲比对纹素本身——否则"纹理没上传"和"SRV 没绑上"
在画面上完全一样（都是黑的），这一轮就是靠这条才定位到问题。同时它也覆盖了
`D3D12_SRV_DIMENSION_TEXTURE2D`、根签名里的静态采样器、以及同一根签名上两个 descriptor table
（CBV 表 + SRV 表）共存。

中间四项是**绕序 / 剔除探针**：画面里放四块面向相机的 billboard，顺时针绕序
（D3D12 默认 `FrontCounterClockwise = FALSE` 下的正面）涂纯绿、逆时针涂纯品红；左边一对用
`CULL_MODE_NONE` 画，右边一对换成 `CULL_MODE_BACK` 的第二个 PSO 画。读回后统计像素：
不剔除时绿/品红都出现（`SV_IsFrontFace` 能区分两种绕序），开背面剔除后只剩绿色
（品红 0 像素，说明被剔除的确实是背面而不是正面）。这一条同时把"剔除方向是否反了"钉死了
——真实游戏的剔除全开，方向反了会整块画面消失。

这一轮里被实跑暴露并修掉的缺陷：

1. **null 根签名被当成 RTS0**：`pDesc->pRootSignature == nullptr` 时把 shader 自身的 DXBC 当根签名
   喂给 airconv，触发 `invalid root signature blob` 断言。改为只有 shader 真的内嵌 `[RootSignature]`
   时才链 rootsig 数据项（图形与计算两条路径都改）。
2. **bundle 里的 Clear 被丢掉**：`ExecuteBundle` 只处理 Render/Compute/Blit 三类 pass，Clear 落到
   `skipped`；而且外层循环遍历的 `encoder_lists_` 只存 Null 链表头，真实 pass 挂在 `head.next` 链上，
   所以拼接从来没生效过。改为双层链表遍历并补 `EncoderType::Clear` 分支。
3. **共享纹理不可共享**：`InitializeSharedAllocation` 分配的是普通纹理（mach port 恒为 0），
   且 Metal 只共享 private 存储的纹理。补 `Shared` + `CpuInvisible` 标志，并在 `D3DKMTShareObjects`
   不可用时回落到按名字导出 + 进程内句柄表；同时修掉 `d3d12_device.cpp` 里共享句柄编解码的位宽不匹配
   （magic 的 bit44 与 48 位掩码冲突，导致所有句柄都解析失败）。
4. **`SV_IsFrontFace` 在像素着色器里一读就断言**：`DCL_INPUT_PS_SGV` 分支无条件把系统值的
   `InterpolationMode` 喂给 `to_air_interpolation`，而编译器给 `SV_IsFrontFace` 填的常常是
   `D3D10_SB_INTERPOLATION_UNDEFINED`，落进 `default: assert(0)`，整个像素着色器无法编译。
   系统值本来就不参与插值，改为不查插值模式（`InputFrontFacing` / `InputSampleIndex` 直接定义）；
   顺带让 `D3D10_SB_INTERPOLATION_UNDEFINED` 回落到 `center_perspective`（D3DC 对未设置模式的
   约定）而不是断言。DXIL 路径本来就没这个问题。
5. **描述符堆写越界是静默的**：`CreateShaderResourceView` 之类的入口返回 `void`，而堆的
   `Add*View` 在索引越界时只返回 `E_INVALIDARG`，调用方拿不到，于是描述符写丢了、shader 读到 0。
   本轮给 SRV 路径加了一条 `ERR`（打印索引与堆容量）。踩到的具体情形是：堆开 5 项却往索引 5 写 SRV。
   D3D12 debug layer 会报这种错，dxmt 之前什么都不说。
6. **测试侧**：`line` 是编译器关键字。另外第一次给地面叠 `SV_IsFrontFace` 双面光照时地面整块变暗，
   原因是测试几何本身：地面四边形按默认绕序算出来是**背面**（`front == false` → 法线取反 → 只吃环境光）。
   把四边形绕序改成顺时针正面后画面恢复。这条不是后端缺陷，但它顺带解释了上一轮"地面变暗"的现象。

### `dx12_caps2.exe`：延迟渲染之前必须验的那几件事

第二个探针只问一个问题：一个 G-Buffer 渲染器依赖的路径，后端到底做对了没有。六十项断言全绿：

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
  （其余为各资源的创建与足迹自检）
```

跑完还会写出 `dx12_caps2.ppm`：把 BC 压缩纹理那张、深度那张、MRT 的 target 1、以及 sRGB 那张
拼成 2×2，一眼能看出四块 BC quad（红|蓝、红|蓝、暗红|更暗、橙|绿）、深度图（蓝底 + 中间红方块）、
uv 渐变、以及 188 的灰：

![dx12_caps2：四张目标拼成的 2×2](docs/images/dx12_caps2.png)

左上格是四块 BC quad（BC1 红|蓝、BC3 红|蓝、BC4 暗红|更暗、BC5 橙|绿），右上格是深度图
（蓝底 + 中间的红方块，深蓝就是被近处挡住的远处 quad），左下格是 MRT target 1 的 uv 渐变，
右下格是 sRGB 目标写 0.5 线性后落在 188 的那片灰。

它分别钉住：

- **压缩纹理（BC1/BC3/BC4/BC5）**：8×8 纹理按 `GetCopyableFootprints` 返回的布局装进 upload buffer，
  `CopyTextureRegion` 进 default 堆，用 POINT 采样画到屏幕四象限，逐个比对解码后的颜色。
  BC2 / BC6H / BC7 只验**字节级往返**（上传→纹理→回读，逐块 memcmp 一致）：块怎么解是 Metal 的事，
  块怎么搬是后端的事，两件事分开验才不会被"解码正确但搬运错误"混淆。
  BC4/BC5 用**等端点**编码（`r0 == r1`），这样任何 index 都解到同一个值，断言不依赖硬件的插值规则。
- **多渲染目标**：一个 PSO 两个 RT，`SV_Target0` 写纯色、`SV_Target1` 写插值 uv。两张图内容不同，
  所以"只往 RT0 写了"这种情况会被抓到（RT1 中心必须是 128,127,0 而不是 0）。
- **深度**：`D32_FLOAT` + `DepthEnable/DEPTH_WRITE_MASK_ALL/LESS`，先画远的蓝 quad 再画近的红 quad。
  中心必须是红（近的赢），近 quad 之外的角落必须是蓝（远的还在）。
- **sRGB 渲染目标**：`R8G8B8A8_UNORM_SRGB` 上写 0.5 线性，读回必须约 188——写侧由硬件编码，
  如果后端把 sRGB 当成 UNORM 建纹理，这里会读到 128。

这一轮修掉的后端缺陷（都在 BC 路径上，压缩纹理此前**完全不可用**）：

1. **`GetCopyableFootprints` 对 BC 格式直接放弃**：`MTL_DXGI_FORMAT_DESC.BytesPerTexel` 对 BC 是 0
   （一个块没有"单个纹素"），足迹计算读到 0 就 `ERR` 并返回 total = 0，应用拿不到布局，
   于是任何 BC 纹理都上传不了。改为对 BC 用 `BlockSize`（8 或 16 字节）参与行字节数计算。
2. **`CopyTextureRegion` 的 BC 偏移恒为 0**：buffer→texture 与 texture→buffer 两条路径都用
   `(x / 4) * BytesPerTexel` 算块偏移，同样因 `BytesPerTexel == 0` 而丢掉横向偏移，
   只有整行对齐的拷贝才"碰巧"对。改为 BC 走 `BlockSize`。
3. **`WriteToSubresource` / `ReadFromSubresource` 的块对齐判据错误**：判的是
   `box & (BlockSize - 1)`，也就是把 8 或 16 **字节的块宽**当成了**像素对齐要求**，
   于是 `x = 4` 这种合法块边界会被拒。改为按 4 像素对齐判。

顺带记两条测试侧踩到的坑，避免下次再花时间：

- **`D3D12_GRAPHICS_PIPELINE_STATE_DESC.SampleMask` 零初始化会把所有采样位掩掉**：`Clear*View` 照常生效，
  但所有 draw 一个像素都不写，看起来像是"后端不渲染"。本探针第一次跑出全黑就是这个原因，
  加一个"零绑定全屏三角形"对照用例才把它和真实缺陷分开。
- **BC 纹理必须在采样它的 draw **之前**完成上传**；先记 draw、后记 `CopyTextureRegion` 时，
  纹理仍是 `COPY_DEST`，采样读到的是空纹理，症状与"BC 完全没实现"一样。

## 已澄清的"疑似缺陷"（实验证伪，勿再据此改代码）

- **"同一描述符堆内把根描述符表重绑到非零偏移不生效"——结论错误，已证伪。** 当时看到第二个 draw
  读到第一个槽位的内容，把它记成了后端缺陷。后续二分证明：后端是对的，错在测试自己的
  `struct FrameCB` 只有 176 字节，而第二个 CBV 是按 256 字节步长创建的，`memcpy` 把第二条记录
  写在 +176，于是第二次 draw 拿到的是一个错位/越界的 CBV。决定性实验是让两个 CBV 指向**同一个**
  VA（仍分 `base` 与 `base + 32` 两张表）→ 画面立刻完整。修法是把 `FrameCB` 声明成
  `alignas(256)` 并按 256 字节步长放记录。**根描述符表偏移路径本来就是好的**，一个堆里放多个 CBV
  是已验证可用的。

## 已知缺陷（实测暴露，尚未修）

- **`D3DCompile` 失败路径会崩**：编译出错后紧跟 `libc++abi: Pure virtual function called!`，
  错误信息能打印出来但进程随后退出。
- ~~**独立 timestamp 采样会随机为 0**~~ → **已修（1×1 渲染 pass 承载）**。`EndQuery(TIMESTAMP)` 在没有打开 pass 时
  必须自己开一个"只挂边界采样"的一次性 pass，因为 Apple 只支持 encoder 边界采样。旧结论是"约 1/3 概率读 0"，
  本轮把它拆成了三个可测变量，每组 8 次、单跑 `dx12_smoke timestamp`：

  | 承载 pass | 非 0 的运行数 |
  |---|---|
  | 一次性 blit（原实现） | 3 / 8 |
  | 一次性 compute | 3 / 8 |
  | 不开 pass，采样留给下一个真实 pass | 0 / 8 |

  所以**承载类型不是变量**：blit 和 compute 打平，不开 pass 必为 0。失败时两条采样同时为 0（同一 command
  buffer 内全丢），成功的运行里两条都正常递增。结合设备能力（`AtStageBoundary` 是 YES，`AtBlitBoundary` /
  `AtDispatchBoundary` 都是 NO）就能推出根因：M4 上"空 encoder 的边界采样"整体不可靠，唯一被支持的点是
  渲染 pass 的 stage boundary。

  修法就是这个推断的直接结果：**用 1×1 单附件渲染 pass 承载**。设备惰性创建一张 1×1 RGBA8 渲染目标
  （`MTLD3D12Device::GetCounterCarrier()`），孤立时间戳到来时开一个只挂这张纹理的 pass
  （`loadAction = clear`、`storeAction = dontCare`、不画任何东西），采样钉在 pass 的 end 边界。
  同口径复测（每组 8 次）：

  | 承载 pass | 非 0 的运行数 |
  |---|---|
  | 一次性 blit（旧默认） | 5 / 8 |
  | 一次性 compute | 3 / 8 |
  | 不开 pass | 0 / 8 |
  | **1×1 渲染 pass（新默认）** | **8 / 8** |

  代价是每次孤立时间戳多一个空 pass 编码器（1 像素、不 store），实测对 `dx12_smoke` / `dx12_render` /
  `dx12_tiles` / `dx12_queues` 四套用例无影响（全绿）。开关改为 `DXMT_D3D12_COUNTER_CARRIER=render|blit|compute|none`，
  **默认 `render`**，其余取值保留给对比测量。

  更新后的 `dx12_smoke` 结果是 **11/11**，全文里"1 失败（timestamp 偶发）"的口径一并作废。

  之前的四组旧实验（往 pass 里塞 fill/copy 更糟、shared/private 存储模式无差别、采样钉在起始边界无改善）
  结论不变，且与此一致：都是同一个"空 encoder"问题的不同侧面。**已知影响**：只有孤立时间戳（列表里没有
  任何渲染/计算 pass 伴随）会踩到；正常游戏的逐 pass 时间戳走 Render/Compute 的 pass 边界，实测正确。

  两个调试用的开关随这次改动一起进来：`DXMT_D3D12_COUNTER_CARRIER=render|blit|compute|none` 选承载 pass
  （默认 render），`dx12_smoke.exe <子串>` 只跑名字匹配的用例，便于单点反复测。

## 真实 DX12 程序实测（2026-12-20）

除了自写的探针，这一轮第一次把**第三方的真实 DX12 程序**跑进本后端：Radiance Benchmark
（Gaming67，x86-64，光线步进 + compute 写 UAV 输出到背缓冲 + `CreateSwapChainForHwnd` + HDR 选项）。
运行环境：Apple M4 + FineWine `wine-12.0-rc1`，把 `d3d12.dll` / `dxgi.dll` / `winemetal.dll` / `winemetal.so`
放在 exe 同目录，`WINEPREFIX` 用测试瓶。

![真实程序：Radiance Benchmark 在本后端上渲染的一帧（光线步进、彩色灯光、动态碎屑、地面阴影）](docs/images/realapp_radiance.png)

画面是完整的：彩色砖块阵列、三处点光源的泛光、地面网格与阴影、被撞飞的碎屑、底部白色挡板，
标题栏显示 `FPS: 1 | HDR: ON`。日志在 debug 级别下只有归档命中与 `shader cache: first hit (...),
translation skipped` 两件事，**没有一条 warn/err**——说明这个程序用到的 DX12 面（D3D12 设备/队列/
命令列表/根签名/描述符堆/PSO/计算管线/UAV/交换链 present/fence）都在已实现范围内。

同一份 exe 在**不装我们的 DLL**（走 Wine 自带 vkd3d + MoltenVK）时直接失败：

```
Fatal error
CreateDevice fallback (hr=0x80070057)
```

窗口白屏、一帧都没有。也就是说这个程序在当前 Wine 的 vkd3d 上**连设备都建不起来**，
只有本后端能跑——这是"能跑"这件事最硬的对照。

帧率（同一程序、同一机器，只看趋势）：

| 内部分辨率 | FPS | Score |
|---|---|---|
| 854×480 | ~1.5 | 2800 |
| 1920×928 | ~0.4 | 1000 |

像素数差 4.35 倍、帧率差 3.75 倍，**基本线性**，所以瓶颈是光线步进本身的 GPU 负载，
而不是"每帧固定开销"（每帧固定开销会表现为两个分辨率帧率接近）。绝对帧率偏低是这种
"每像素几百步"的基准程序的正常量级，但也说明 compute 通路值得单独做吞吐标定（见 roadmap）。

这一轮从真实程序里学到、并已修掉的一条：

- **日志是文件流缓冲，真实程序被强杀/崩溃时整段丢光**。跑 Radiance 时日志文件停在 0 字节，
  因为 `Logger::emitMsg` 只 `<<` 不 flush，而真实程序很少优雅退出。已改成逐行
  `m_fileStream.flush()`：崩溃后仍能留下崩溃前的 trace。自写探针之所以没暴露这个问题，
  是因为它们都正常 `return 0` 退出。

同一轮里被排除掉的候选入口（记下来省下次的时间）：

- **RetroArch 1.22.2**：`retroarch.exe` 的 `ImageBase` 固定 `0x400000`，且 PE 里**没有 `.reloc` 段**；
  arm64ec 的 Wine 必须重定位它，于是 `failed to create main module ... status c0000018`
  （日志里 `Need to relocate module from 000000004000000, but there are no relocation records`）。
  这是 Wine/PE 侧的限制，与本后端无关，exe 本身连 main 都进不去。
- **Godot 4.4**（上一轮）：能进本后端，但它是 `CreateSwapChainForComposition`（DComp 合成交换链）
  加 16bit/SM 6.2 要求，属于要单独开工的两块，暂不作为回归入口。

## 逐帧账本：`DXMT_D3D12_PROFILE`（2026-12-20 新增）

帧率低是事实，"低在哪"以前只能靠猜。现在后端自己记账，两种粒度：

```sh
DXMT_D3D12_PROFILE=1 wine game.exe   # 每次 Present 打一行（有交换链的程序）
DXMT_D3D12_PROFILE=2 wine probe.exe  # 每次 ExecuteCommandLists 打一行（无交换链的探针用这个）
```

一行里包含：帧间隔与据此算出的 FPS、三类编码器的 pass 数、draw / dispatch / copy / clear /
resolve / bundle / barrier 的条数、命令列表条数与提交耗时、新建 PSO 数与着色器编译数与耗时。
计数是原子的（命令列表可以多线程录制），每打一行就清零，因此一行严格对应一帧。

实测（Radiance Benchmark，854×480，80 debris，同一台 M4）：

| 指标 | 数值 |
|---|---|
| 每帧 draw | **0** |
| 每帧 render pass | **0** |
| 每帧 compute dispatch | 2 |
| 每帧 blit pass | 1–2 |
| 平均提交耗时 | **0.113 ms**（最大 3.03 ms，只出现在首帧） |
| 帧间隔 | 菜单 90 ms（11 FPS）→ 开跑 670 ms（1.5 FPS） |

结论很干净：**这个程序每帧的 CPU 侧只花 0.1 ms，整帧时间都在 GPU 上**，而且是纯 compute
（零 draw、零 render pass，两个 dispatch 加一两次 blit）。所以 1.5 FPS 既不是后端编码慢，
也不是 pass 切分碎——是光线步进 kernel 自己的 GPU 时间。这条把优化方向从"CPU 提交/pass 合并"
直接改成了"compute kernel 的 MSL 质量（fast-math / half / 寄存器压力）"。

同一开关也用在自写探针上（`DXMT_D3D12_PROFILE=2`），例如 `dx12_render.exe` 的一批：

```
D3D12 batch=0 dt=0.00ms fps=0.00 | pass r=2 c=0 b=3 | draw=7 dispatch=0 copy=3 clear=2 resolve=0 bundle=0 bar=3 | lists=1 submit=2.65ms | pso=2 shader=0 compile=0.00ms
```

### 着色器优化开关的实测结论：不是杠杆（2026-12-20）

账本把"慢在哪"定位到 GPU 的 compute kernel 之后，第一个嫌疑当然是编译质量。为此加了两个开关：

| 开关 | 作用 |
|---|---|
| `DXMT_D3D12_SHADER_OPT=o2\|o3` | 在原有的精简 pass 管线之后，再跑一遍 LLVM 的默认整模块管线（含 LICM/展开/向量化） |
| `DXMT_D3D12_FAST_MATH=1` | 给 DXBC 转换器里每个 `IRBuilder` 打开 `FastMathFlags::getFast()`，即允许重结合、FMA 收缩、近似倒数与近似开方 |

Radiance（854×480、80 debris，每次清空缓存强制重编，取最后 20 帧中位数）：

| 配置 | 帧间隔中位数 | FPS |
|---|---|---|
| 默认 | 632 / 719.5 / 740.5 / 747.9 ms | 1.35–1.58 |
| `o2` | 719.1 ms | 1.39 |
| `o3` | 709.9 ms | 1.41 |
| `FAST_MATH=1` | 628.1 / 693.3 ms | 1.44–1.59 |
| `FAST_MATH=1 + o3` | 741.1 ms | 1.35 |

**跑一次的抖动就有 ±15%，比任何两个配置之间的差都大**——所以这两个开关在 Radiance 上分不出胜负。
这不是"没测出来"就完事，得有个确定性的尺子，于是补了一个专门的探针：

`dx12_alu.exe`（新增）跑一个固定网格、固定指令数的类 marching kernel（`length()` + 除法 + 依赖递进），
410k 线程 × 128 次迭代 × 30 个 dispatch，CPU 侧围绕 fence 计时：

| 配置 | 30 次 dispatch 总耗时 | 每次 dispatch |
|---|---|---|
| 默认 | 28.7 ms | 0.96 ms |
| `FAST_MATH=1` | 28.8 ms | 0.96 ms |

**两次完全一致**。按 M4 的 1280 条 FP32 lane 反推，每次迭代约 30 个周期——这正好是
`sqrt + 除法 + normalize` 在严格 IEEE 下的真实成本。也就是说：**这里的代码生成没有明显浪费，
问题不在全局开关上**。Radiance 的 670 ms/帧是它自己的每像素工作量（410k 像素、每像素几百次步进并带纹理采样），
而不是我们的 IR 少做了某个优化。

结论落在这里：全局优化开关留着（对将来的着色器可能有用、默认关闭零成本），但提速不能靠它；
真要再往下走，得把那条 kernel 的 AIR 抓出来逐项看（纹理采样路径、寄存器压力、是否有 spill），
那是逐着色器的活，不是一次开关的事。

## M4 实测到的那条硬边界

本机（Apple M4）ObjC 探针结果：

| 能力 | 结果 |
|---|---|
| `MTLCounterSamplingPointAtStageBoundary` | **YES** |
| `MTLCounterSamplingPointAtDrawBoundary` | NO |
| `MTLCounterSamplingPointAtDispatchBoundary` | NO |
| `MTLCounterSamplingPointAtBlitBoundary` | NO |
| `device.counterSets` | 只有 `timestamp`，**没有 `statistic`** |

由此决定的设计（细节见 `docs/D3D12_ROADMAP.md` §3.4.3）：

- 时间戳查询只能在 **pass 边界**落地，因此每个时间戳查询会结束当前 pass，代价是 pass 切分与状态重发；
- render pass 的边界索引是**分阶段**的（`startOfVertexSampleIndex` / `endOfFragmentSampleIndex`），
  compute/blit 才是编码器级索引；
- `PIPELINE_STATISTICS` 在 Apple Silicon 上**必然为 0**，代码里保留了完整 GPU 解析链但拿不到真值。

## 2026-12-20 能力推进（六项）

这一轮按"能不能让真实游戏跑起来"的优先级落了六项，全部在 M4 上跑过新写的
`dx12_tiles.exe`（20 项检查，0 失败）。逐项交代做了什么、验证到什么、哪一项**做不到**：

| 项 | 状态 | 落点与实测 |
|---|---|---|
| ① SM 6.2 / 16bit | **已上报** | `HighestShaderModel` 从夹在 6.0 改为 6.2；请求高于 6.2（如 6.6）按 D3D12 契约**夹紧**而不是返回 `E_INVALIDARG`（旧代码这一步直接把 Godot 4.4 挡在门外）。可用 `DXMT_D3D12_SHADER_MODEL=6.0/6.1/6.2` 降级做对照。实测：问 6.6 → 回 `0x62`，问 6.0 → 回 `0x60` |
| ② 增强屏障 | **已上报 TRUE** | `OPTIONS12.EnhancedBarriersSupported = TRUE`。`Barrier()` 把每个 group 折叠成一次粗粒度 Metal 内存屏障，texture/UAV group 额外置 `barrier_pending_` 触发编码器切分；只多同步不会少同步。layout / sync-before 作用域被忽略（Metal 纹理没有 layout），也不做 debug 层级校验 |
| ③ 可写 MSAA 纹理 | **已上报 TRUE（降级）** | Metal 不允许把多重采样纹理绑成 UAV，旧代码会因此让整个 `CreateCommittedResource` 失败。现在创建时剥掉 `ShaderWrite`（打一次 warn），资源建得出来；真往 MSAA 纹理写 UAV 的结果会被丢弃 |
| ④ 独立前后模板 | **已上报 TRUE（半实现）** | 每面的 `readMask`/`writeMask` 本来就翻译成 Metal 的 front/back 模板描述符，这半边是真的。另一半 `OMSetFrontAndBackStencilRef` 在 CL8 上，本构建没有 CL8（见下表），所以"每面独立的**参考值**"仍不可达 |
| ⑤ 合成交换链 | **已实现** | `CreateSwapChainForComposition` 不再返回 `E_NOTIMPL`：走无窗口（headless）分支，无 `CAMetalLayer`、无 presenter，`Present` 变成"提交命令缓冲 + 让帧延迟 waitable 被 signaled"，backbuffer 是普通私有渲染目标，`GetBuffer(i)`、`ResizeBuffers`、`GetCurrentBackBufferIndex` 都正常。参数校验按 DXGI 文档做（`BufferCount >= 2`、FLIP_SEQ/FLIP_DISCARD、仅三种可显示格式），因为标题正是靠 `E_INVALIDARG` 决定要不要退回 HWND 链 |
| ⑥ VRS / Device11 / CL8-9 | **明确不做，附原因** | 见下面两段 |

### ⑤ 之外：真把 tile 数据搬起来了

`CopyTiles` 以前是纯 warn（"tiles 全程常驻，没有可搬的东西"），所以 tile pool 的
保存/恢复通道读回来是旧数据——这是模拟方案唯一会被玩家看见的差别。现在按
`GetResourceTiling` 报的几何（64KB/瓦片、行距恒为 1024 字节、64 行）逐瓦片做
buffer↔texture 的 `CopyTextureRegion`，`UseBox` 与 `NumTiles` 两种区域都支持。

实测（`dx12_tiles.exe`）：256×256 RGBA8 = 1×4 瓦片，tile pool 里按行写入 `y` 值，
`CopyTiles` 上传 + 整张贴回读缓冲，逐字节校验 **行号与瓦片带都对**：

```
  ok   tile upload kept the row pattern (texel y == y % 64)
  ok   every tile landed at its own 64 row band
```

仍未做的：`UpdateTileMappings` 依旧不记录映射（全程常驻，`TILE_RANGE_FLAG_NULL`
不会让读回变 0），队列级 `CopyTileMappings` 仍是 no-op（内容搬运请用 `CopyTiles`）。

### ⑥ 为什么 VRS 不做，Device11/12 与 CL8/9 也先不做

**VRS 是硬件层面没有，不是我们没写。** Metal 根本没有 per-draw / per-primitive
shading rate；唯一相关的对象是 `MTLRasterizationRateMap`，而它固定在
`MTLRenderPassDescriptor.rasterizationRateMap` 上，也就是**每个 pass 一次**、不是
每个 draw 一次，且 Apple 硅上是给注视点渲染用的采样数栅格。D3D12 的 TIER_1 要求
同一个 pass 内换速率，只能"每 draw 一个 render pass"，代价大于省下的；TIER_2 要
per-tile 的 SRV 图像，Metal 没有对应物。报一个假的 tier 会让引擎的 VRS 分支算出
错误结果，所以维持 `NOT_SUPPORTED`，`RSSetShadingRate` / `RSSetShadingRateImage` /
`DispatchMesh` 改成只 warn 一次（不再每帧刷屏）。

探针已确认 `newRasterizationRateMapWithDescriptor` 在 M4 上能返回对象，但如上，
它表达不了 D3D12 的语义。

**Device11/12 与 CL8/9 是头文件闸门。** `toolchains/wine/include/wine/windows/d3d12.idl`
只到 `ID3D12Device10` / `ID3D12GraphicsCommandList7`，要往上就得改 IDL 再用 widl
重生成整套头；手写 vtable 布局风险更高（一个槽位错就是野指针崩溃，而这类
COM 接口错了不会在编译期暴露）。因此 `OMSetFrontAndBackStencilRef`、
`RSSetDepthBias`、`RSSetDepthBounds`、`OMSetDepthBounds`、Agility SDK 的
`D3D12GetInterface` 仍不可达，`OPTIONS16.DynamicDepthBiasSupported` 保持 FALSE。

## 曲面细分（tessellation）实测：DXBC 路径已可用（2026-12-20）

之前只确认"HS/DS 的代码路径存在、能编译"，这次第一次**实跑验证**：`tests/d3d12/dx12_tess_test.cpp`
（`dx12_tess.exe`）用 `D3DCompile` 现场编 `vs_5_0` / `hs_5_0` / `ds_5_0` / `ps_5_0`，画一个
`D3D_PRIMITIVE_TOPOLOGY_4_CONTROL_POINT_PATCHLIST` 的 quad patch，域着色器把单位正方形**映射到圆盘**
（半径钳制到 1，圆外区域压到边界上）。这个形状自带判据：直通 quad 会盖住四个角，细分出来的圆盘不会，
而且覆盖面积随 tess factor 逼近 π/4。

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

数值和几何推导对得上：quad 域 tess factor `F` 把圆盘边界变成 4F 段内接多边形，面积 2F·sin(π/2F)（相对真圆）：`F=2` → 0.707（实测 0.713）、`F=16` → 0.784（实测 0.784）。
中心像素 uv = (0.502, 0.498) 说明域位置是真的在插值，不是逐角常量。

结论：**HS/DS 这条路是通的**——pipeline 类（`MTLD3D12TessellationGraphicsPipelineStateImpl`，
airconv `SM50CompileTessellationPipelineHull/Domain`）、绘制路径（`is_tess` + `threads_per_patch`
折算成 mesh pipeline 的 object/mesh threadgroup）、间接绘制（`control_point_count`）都在同一条链上，
这次是把它们端到端跑了一遍。DXIL 侧（dxc 编出来的 `hs_6_x`/`ds_6_x`）的签名解析与
`hull_maximum_threads_per_patch` / `tessellation_domain` 在 `airconv/dxil_converter.cpp` 里也有，
但**本机没有 dxc**，所以 DXIL 细分只是代码可读、未实测——这一条如实记为未验证。

仍有两处真实缺口留在这里：GS 与 HS **同时存在**的管线（`Geo-Tess`）在几何管线类里直接
`E_NOTIMPL`，以及 Stream Output（`SO`）在三个 PSO 类里都还是 `E_NOTIMPL`。

## 引擎级实测：Godot 4.4 打到哪一步（2026-12-20）

除了 Radiance 这类单一程序，这一轮还拿**完整的第三方引擎**试了一次：Godot 4.4（官方 arm64 Windows
构建）跑 `--rendering-driver d3d12`，场景是一个带方向光阴影的球 + 地面（工程只有三行 tscn）。
结论分两段：

1. **引擎侧能进到设备创建之后。** Godot 日志里出现 `D3D12 12_0 - Forward+ - Using Device #0: Apple - Apple M4`，
   说明设备、队列、描述符那整套初始化走通了；第一版失败点是**所有计算管线**都返回 `E_INVALIDARG`
   （`Create(Compute)PipelineState failed with error 0x80070057`），见下面"流式 PSO 的判据错误"。
   修掉之后这一批错误全部消失。
2. **卡在 DirectComposition，不在 dxmt。** 之后 `swap_chain_resize` 在
   `DCompositionCreateDevice` 处失败——Wine 的 `dcomp.dll` 对这个调用直接返回 `0x80004001 (E_NOTIMPL)`
   （用一个二十行的探针程序单独确认过），而 Godot 的 D3D12 后端**无条件**要 DComp 来承载交换链。
   这是 Wine 侧缺口，本后端无法绕过；因此 Godot 这条路停在这里，测试用的引擎文件已删除，不留在仓库里。

这一步的净收益是下面这个真 bug 和它的回归用例，不是"跑通了引擎"。

### 流式 PSO 的判据错误（真 bug，已修）

`CreatePipelineState`（流式 PSO）在判断"这是不是计算管线"时，原来用的是**子对象是否出现过**：

```c
uint32_t incompatible_type = (1 << VS | 1 << AS | 1 << MS);
if (defined_type & incompatible_type) { return E_INVALIDARG; }   // 旧
```

引擎的写法是把**整套子对象都发一遍**，用不到的阶段填 `{nullptr, 0}`（Godot 就是这么干的：计算管线里
照样带 VS/AS/MS 子对象）。于是"计算管线 + 空 VS 子对象"被当成非法组合拒掉。判据改成**看字节码是否非空**：

```c
bool has_incompatible_shader = false;   // VS 子对象里 pShaderBytecode 非空才置位
if (has_incompatible_shader) { return E_INVALIDARG; }
```

`dx12_queues.exe` 里加了回归用例：按 Godot 的形状发一整套子对象（VS/PS/DS/HS/GS/AS/MS 全为空），
建计算管线并真跑一次 `Dispatch` 读回 64 个 lane。旧代码在这个用例上必失败（`E_INVALIDARG`），
新代码通过。

## 已实现的范围（相对上游 `ca4f7fb`）

| 方面 | 内容 |
|---|---|
| 接口面 | `ID3D12Device` 到 Device10，`ID3D12GraphicsCommandList` 到 CL7 |
| 特性查询 | 38 个 `CheckFeatureSupport` 能力项（上游 18 个），格式查询走真实 Metal 格式表 |
| 创建入口 | `CreateCommandList1`、`CreateCommittedResource1/2/3`、`CreateHeap1`、`CreateReservedResource(1)`、`CreatePlacedResource2`、lifetime tracker、shader cache session |
| 能力标志 | `OPTIONS1.WaveOps = TRUE`（airconv 已支持 SM6.0 wave），`ResourceBindingTier = TIER_3` |
| 特性协商 | 最高报 `D3D_FEATURE_LEVEL_12_0`（此前是 11_1，任何 DX12 游戏都会在协商阶段退场）；`TiledResourcesTier = 1`、`ConservativeRasterizationTier = 1` 是为了满足 12_0 的规范要求而**声明**的，实现见下 |
| 命令面 | 渲染通道（含 `ENDING_ACCESS_TYPE_DISCARD` → Metal `dontCare` 存储动作）、`ExecuteBundle` 真实拼接、粗粒度增强屏障、`ResolveSubresourceRegion` 区域拷贝、`WriteBufferImmediate`、`AtomicCopyBufferUINT*` |
| 查询与调试 | 时间戳真实现（边界采样 + `resolveCounters`）、流水线统计解析链、PIX 调试标记端到端 |
| 同步 | 多围栏等待 `SetEventOnMultipleFenceCompletion`（每围栏一个临时事件 + 桥接线程，支持 ALL/ANY） |
| 新 API | 共享句柄（进程内快路径 + KMT/bootstrap 真跨进程）、PSO 缓存（内存库 + `MTLBinaryArchive` 磁盘归档 + 着色器翻译缓存 + 带环境指纹的库 blob） |
| 构建 | arm64ec 交叉构建可从 CI 稳定产出 `d3d12.dll` |

## 怎么自测

两个无窗口程序，都在 arm64ec CI 产物里（`build/tests/d3d12/`）：

- `dx12_smoke.exe` —— 11 个 API 级用例（设备接口、特性查询、资源、清屏读回、画三角形、时间戳、
  bundle、PSO 库、共享句柄、按名共享、屏障）。退出码 = 失败数，0 表示全过。
- `dx12_render.exe` —— 先打印能力协商结果（feature level / shader model / 各 Tier / MSAA / UMA），
  再画一个受光球体加带网格的地面（Blinn-Phong 高光、环境项、深度缓冲、距离雾），读回后检查
  覆盖率、高光是否存在、光源是否在左侧、整体亮度是否既不黑也不过曝，并把结果写成
  `dx12_render.ppm`（gamma 校正过，可直接看）。退出码同样是失败数。

```
wine dx12_render.exe
wine dx12_smoke.exe timestamp      # 只跑名字里带 timestamp 的用例
```

`dx12_render` 的第一项检查就是 `D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, ...)`：
如果在当前构建上这一步就失败，说明特性协商还没拔到位，任何标题都不会走到渲染。

## 着色器翻译缓存（2026-12-20）

创建 PSO 的开销分两半：DXBC/DXIL 到 metallib 的翻译（airconv，纯 CPU），以及 Metal 自己的
pipeline 编译。`MTLBinaryArchive` 只覆盖后半段，因为它从 `newRenderPipelineState` 才开始工作；
前半段以前每次启动都在重跑，一个上千 PSO 的标题就是进关卡时几十秒的空转。

现在翻译结果按内容落盘：

| 项 | 说明 |
|---|---|
| 位置 | `%LOCALAPPDATA%\dxmt\shader-cache\<sha1>.metallib`，`DXMT_D3D12_SHADER_CACHE` 可改目录，`=0` 关闭 |
| 键 | 阶段标签 + 每个参与翻译的着色器字节码 + 整条参数链（根签名 blob、顶点布局、像素格式、采样掩码、`max_potential_tess_factor`、`strip_topology`…） |
| 命中 | 直接 `newLibrary(cached_bytes)`，跳过 airconv；Metal 侧仍走归档 |
| 失效 | 文件头带格式版本与 CRC32，截断/异构条目在加载时丢弃并重编译；Metal 工具链升级导致缓存字节不再可加载时同样回退重编译 |
| 写入 | 先写 `.tmp` 再 `MoveFileEx` 替换，进程被杀也不会留下半个条目 |

参数链的键是逐字段展开的（`ShaderCacheKey::chain`），不是把结构体字节整块哈希，所以结构体里的
padding 不会让同一个 shader 产生两个条目。`strip_topology` 这类"同一个 shader 两种变体"的开关也在
链里，两个变体各占一条。

`ID3D12PipelineState::GetCachedBlob` 从 `E_FAIL` 改成返回本后端的内容键（`MPSO` 魔数 + 版本 +
40 字节 sha1）。它不是"序列化的 pipeline"——本后端没有可序列化的每-PSO 状态——但引擎把 blob 存下来、
下次通过 `CachedPSO` 传回来这条链路现在是通的，不会因为 `E_FAIL` 让引擎把整条 PSO 缓存关掉。
别的驱动写的 blob 会被认出来并忽略，按描述重建。

`MTLBinaryArchive` 也从"必须设 `DXMT_D3D12_PSO_CACHE`"改成默认开启，路径同上目录下的
`d3d12-pso-archive.bin`；`DXMT_D3D12_PSO_CACHE=0` 关闭，设成别的值就是换路径。

两个缓存的分工：翻译缓存让**换机器后的第一次**也快，归档让**同一台机器的第二次**快。

### PSO 归档的两个坑（2026-12-20 修复，实机验证）

**坑一：归档从来没落过盘。** 默认开启后日志里一直只有一行
`created a new archive for C:\users\...\d3d12-pso-archive.bin`，但那个文件从未出现；打开时还会报
`Invalid URL`。根因是路径：交给 Metal 的是 Win32 拼法 `C:\...`，而 winemetal 的路径解析只认 `/` 开头的
Unix 绝对路径，其余一律当成"相对名字"拼到 `_CS_DARWIN_USER_CACHE_DIR` 下面——于是归档写进了
`<cache dir>/C:\users\caishengming\AppData\Local\dxmt\` 这么个名字里带反斜杠的目录，而你去看的路径
永远是空的。修复是 `env::getUnixPath()`（走 `wine_get_unix_file_name`）先转成 Unix 路径再交给 Metal；
拿不到 Unix 路径时退回一个裸文件名，让 Metal 自己放进它的缓存目录。

**坑二：自己写 `.tmp` + `MoveFileEx` 会把驱动写崩。** 为了抗"进程被杀留下半个归档"，最初的做法是先
序列化到 `<目标>.N.tmp` 再原子改名。实测第二次 flush 就失败：Metal 报
`文件 "d3d12-pso-archive.bin.1.tmp" 不存在`（它内部把 `.1.tmp` 往 `.0.tmp` 上搬），随后进程以
`Unhandled exception 0x80000005` 退出。结论是 `MTLBinaryArchive serializeToURL` 自己在目标 URL 周围
做文件搬运，外面再包一层临时名字等于跟它抢同一批文件。现在直接序列化到目标路径：半个归档无害，因为
打开时 Metal 会拒绝它、我们重建一个。

**观测开关**：`DXMT_D3D12_PSO_CACHE_FLUSH=<n>` 把写盘阈值从默认 64 调低，用来在只建两三个 PSO 的自测里
看到写盘动作。

实机记录（`dx12_render.exe`，M4，阈值设 1）：

| 运行 | 日志 | 磁盘 |
|---|---|---|
| 首次 | `created a new archive` → `wrote 1 pipelines` → `wrote 2 pipelines` | 生成 `d3d12-pso-archive.bin`，38,128 B |
| 第二次 | `opened existing archive` | 沿用同一份，未增长 |

两次都是 `RENDER TEST PASSED (0 failed checks)`。另外首次运行不再误报 "was rejected"——现在先看文件在不在，
只有文件存在却打不开（GPU 或 OS 变了）才 WARN。

## 仍是桩，明确不支持

DXR（`CreateStateObject` / `AddToStateObject` / `DispatchRays`）、mesh shader（`DispatchMesh`）、
`SetPredication`、meta command、protected resource session、
`OpenExistingHeapFromAddress` / `OpenExistingHeapFromFileMapping`。

tiled resources 是**模拟**而不是真支持：`CreateReservedResource` 直接分配一块 committed 资源，
所以每个 tile 从一开始就常驻；`UpdateTileMappings` / 队列级 `CopyTileMappings` 接受调用但不记录
任何东西（`TILE_RANGE_FLAG_NULL` 不会让读回变 0）；`GetResourceTiling` 按格式推一个自洽的 64KB
几何（保证 `tile 数 × 64KB` 覆盖整个资源），这样应用算出来的 pool 大小不会偏小。
省显存这个核心价值没有，只是让 tier 1 的调用链不崩、不返回错误。

`CopyTiles` 是例外，它已经**真搬数据**了（2026-12-20）：按同一套 64KB 几何逐瓦片做
buffer↔texture 拷贝，`UseBox` 与 `NumTiles` 两种区域都支持，因此 tile pool 的保存/恢复通道
读回来的内容是对的（`dx12_tiles.exe` 里逐字节校验过行序与瓦片带）。

conservative rasterization 同样是声明的：PSO 里请求 `ON` 不会失败，但 Metal 没有对应能力，
实际按普通光栅化执行，多边形边缘可能漏掉亚像素细缝。

共享与 PSO 缓存的边界：

- 纹理走 D3DKMT + bootstrap + mach port（与 d3d11 同一条链路），1D/2D/3D 都能导入；
- buffer 没有对应的 Metal 共享句柄，改为两边映射同一个命名 section 再交给
  `newBufferWithBytesNoCopy`，所以只能按名字打开；
- 按名字打开（`OpenSharedHandleByName`）靠导出记录：`CreateSharedHandle` 带名字时把描述符和导出名写进
  临时目录，另一个进程读到就能重建资源。绕开 wine 未导出的 `OBJECT_ATTRIBUTES` 查找；
- 匿名共享句柄仍只在本进程内有效（跨进程需要 KMT 全局句柄，buffer 没有）；
- PSO 磁盘缓存依赖 `MTLBinaryArchive`，只在**同一 GPU + 同一 OS build** 上命中，换了就退回编译——这正好
  对应 D3D12 的 `D3D12_ERROR_ADAPTER_NOT_FOUND` / `D3D12_ERROR_DRIVER_VERSION_MISMATCH`。

## 怎么构建

`enable_d3d12` 在上游默认是 `false`，本分支没有改这个默认值：

```bash
meson setup build \
  --cross-file build-arm64ec.txt \
  -Denable_d3d12=true \
  -Dnative_llvm_path="$(brew --prefix llvm)" \
  -Dwine_install_path="$PWD/toolchains/wine" \
  --buildtype debugoptimized
meson compile -C build
```

交叉工具链（llvm-mingw 20260908 + wine 11.2 头文件/导入库）的获取步骤见
`.github/workflows/local-d3d12-build.yml`；本机还需要 Xcode beta 提供的 Metal 工具链
（`xcrun --find metal` 必须能解析）。

## 进度记录

| 日期 | 内容 |
|---|---|
| 2026-12-19 | 特性协商拔到 `FL_12_0`：feature level 上限从 11_1 改成 12_0，`TiledResourcesTier`/`ConservativeRasterizationTier` 报到 1（12_0 的规范要求）；配套把 `CreateReservedResource(1/2)` 改成分配 committed 资源、tile 映射调用改为接受空转、`GetResourceTiling` 按格式推 64KB 几何；新增 `tests/d3d12/dx12_render_test.cpp`（能力探测 + 球/地面/Blinn-Phong 光照/深度测试/PPM 输出） |
| 2026-12-19 | null descriptor 补齐：设备建零缓冲 + 零描述符块（1024 项，每项指针指向零缓冲），空 descriptor table / VA 0 的 root CBV·SRV·UAV / `Create*View(nullptr)` 全部重定向过去，buffer 维度用零缓冲 VA、texture 维度用 resource id 0，Metal 越界读返回 0 |
| 2026-12-19 | P0/P1 面核对并补齐：legacy `ResourceBarrier` 从"完全忽略"改为延迟拆 pass（transition/aliasing/UAV 三类都覆盖，encoder 边界的 fence 提供可见性），enhanced `Barrier` 同样拆 pass；修 12 处根参数槽越界判断（`>` → `>=`）；核对确认 root signature 全 8 个 Set\*Root\* 已实现、descriptor heap 走 GPU-resident buffer + VA（无需 argument buffer）、每队列独立 MTLCommandQueue、ExecuteIndirect 已有 GPU resolver |
| 2026-12-19 | B 缺口补齐：共享 buffer（命名 section + `newBufferWithBytesNoCopy`，双端映射同一物理内存）、按名字跨进程打开（导出记录取代 NT 对象查找）、1D/3D 纹理导入；smoke 增加 `shared_by_name` 用例 |
| 2026-12-19 | 计划 A/B 后端落地：设备级 `MTLBinaryArchive` PSO 缓存（`DXMT_D3D12_PSO_CACHE`，四处 PSO 创建点全部接入，64 条落盘一次）；`ID3D12PipelineLibrary` blob v2（环境指纹 + FNV 校验 + 名字表 + 归档字节，跨 GPU/OS 返回规范错误码）；跨进程共享（`D3DKMTCreateDevice` + 共享分配 + `WMTBootstrapRegister` + `D3DKMTShareObjects`/`OpenResource2` + `Texture::import`），`CreateSharedHandle`/`OpenSharedHandle` 双轨 |
| 2026-12-19 | 运行时 smoke test 落地（`tests/d3d12/dx12_smoke.cpp`，10 个无窗口用例，PASS/FAIL/SKIP 三态，退出码=失败数）；调研笔记落档 `docs/RESEARCH-NOTES.md`（MoltenVK / vkd3d-proton / DXVK / 自家 d3d11 五路对照） |
| 2026-12-19 | 计数器采样改为按能力分支（Apple 用 pass 边界 + 强制拆 pass，render 用分阶段索引）；共享句柄与内存内 PSO 库；`BeginRenderPass` 的 DISCARD 落成 Metal `dontCare`；多围栏等待真实现 |
| 2026-12-19 | 时间戳/流水线统计查询真实现、`ExecuteBundle` 真实拼接、粗粒度增强屏障、PIX 调试标记端到端 |
| 2026-12-19 | 接口面到 Device10 / CL7、38 项特性查询、创建入口补齐、格式查询走真实 Metal 格式表、arm64ec CI 可产出 |
| 2026-12-20 | 本机实跑：渲染测试打通（矩阵约定 + 256 字节 CB 步长），`SV_IsFrontFace` 断言修复，绕序/背面剔除探针（新增 4 项断言），证伪"根描述符表偏移失效" |
| 2026-12-20 | 着色器翻译缓存（`%LOCALAPPDATA%\dxmt\shader-cache`，键覆盖整条参数链，CRC32 + 版本校验，原子写入）；`GetCachedBlob` 返回内容键、`CachedPSO` 回放链路打通；`MTLBinaryArchive` 改为默认开启 |
| 2026-12-20 | 纹理/采样器打通（12 项断言），新增 `dx12_caps2`：BC1/3/4/5 解码 + BC2/6H/7 字节往返、MRT、深度测试、sRGB 渲染目标（60 项断言全绿）；修 BC 足迹/拷贝偏移/子资源块对齐三处缺陷 |
| 2026-12-20 | 时间戳偶发为 0 定位到"空 encoder 边界采样"：blit 3/8、compute 3/8、不开 pass 0/8（各 8 次单跑），承载类型不是变量；新增 `DXMT_D3D12_COUNTER_CARRIER` 与 `dx12_smoke <子串>` 过滤 |
| 2026-12-20 | PSO 归档实盘修复：Win32 路径转 Unix 再交 Metal（原来写进了 `<cache>/C:\...` 这种目录，归档永不落盘）；去掉自管的 `.tmp`+改名（会跟 Metal 内部搬运撞车并崩驱动），改直接写目标路径 + 写失败重试；新增 `DXMT_D3D12_PSO_CACHE_FLUSH`。实机：首跑写出 38,128 B，次跑 `opened existing archive`，渲染测试 0 失败 |
| 2026-12-20 | **真实第三方 DX12 程序首跑**：Radiance Benchmark（x86-64，光线步进 + compute UAV + HWND 交换链）在本后端完整渲染，日志 0 warn/err、着色器缓存命中；同一 exe 走 Wine 自带 vkd3d 直接 `CreateDevice fallback (hr=0x80070057)` 建不起设备。顺带修掉日志文件流不 flush（真程序被强杀时日志全丢），并排除 RetroArch（PE 无 `.reloc`，Wine 拒绝加载）作为回归入口 |
| 2026-12-20 | 六项能力推进落地并实测（`dx12_tiles.exe`，20 项全绿）：SM 6.2 上报 + 请求夹紧、增强屏障 TRUE、可写 MSAA 纹理创建、独立前后模板掩码、`CreateSwapChainForComposition`（headless 合成链）、`CopyTiles` 逐瓦片真搬运（行号与瓦片带字节校验）；VRS 与 Device11/12、CL8/9 明确不做并记录原因 |
| 2026-12-20 | 引擎形态用例 `dx12_queues.exe`（COPY 队列往返 / 异步计算跨队列围栏 / 16×16 局部纹理上传）9 项全绿，说明队列与局部上传路径本身没有缺陷 |
| 2026-12-20 | 时间戳偶发读 0 修掉：承载 pass 改为 1×1 单附件渲染 pass（`GetCounterCarrier()` + `DXMT_D3D12_COUNTER_CARRIER` 默认 `render`），8/8 非 0（blit 对照 5/8）；`dx12_smoke` 从 10/11 变成 11/11，四套用例全绿 |
| 2026-12-20 | 曲面细分首次端到端实测通过（`dx12_tess.exe`，8 项全绿）：HS/DS 经 airconv 编成 mesh pipeline，域着色器把 patch 映射成圆盘，覆盖面积 0.713（factor 2）/ 0.784（factor 16）与 2F·sin(π/2F) 的几何推导一致；DXIL 侧细分代码存在但本机无 dxc 未实测，GS+HS 组合与 SO 仍是 `E_NOTIMPL` |
| 2026-12-20 | 加逐帧账本 `DXMT_D3D12_PROFILE`（`=1` 每 Present 一行，`=2` 每批提交一行）：pass/draw/dispatch/copy/clear/resolve/bundle/barrier 计数 + 提交耗时 + PSO/着色器编译数与耗时。Radiance 实测：每帧 0 draw、0 render pass、2 个 compute dispatch，平均提交 0.113 ms，帧间隔从菜单 90 ms 涨到 670 ms——**CPU 侧不是瓶颈，整帧时间在 GPU 的 compute kernel 上** |
| 2026-12-20 | 着色器优化开关实测：`DXMT_D3D12_SHADER_OPT=o2|o3`（追加 LLVM 整模块管线）与 `DXMT_D3D12_FAST_MATH=1`（每个 IRBuilder 打开 fast-math）。Radiance 上两者都在 ±15% 的跑次抖动内分不出胜负；新增确定性探针 `dx12_alu.exe`（410k 线程 × 128 次迭代的类 marching 循环）测得默认 28.7 ms / fast-math 28.8 ms（30 个 dispatch），即每次迭代约 30 周期、代码生成无明显浪费。结论：全局开关不是提速杠杆，下一步要逐着色器看 AIR |
| 2026-12-20 | 拿 Godot 4.4（arm64）打了一次引擎级实测：能过设备创建与 Forward+ 初始化，最终卡在 Wine 缺 DirectComposition（`DCompositionCreateDevice` 返回 `E_NOTIMPL`），引擎文件已删；顺带修掉它暴露的真 bug——流式 PSO 用“子对象是否出现”判断计算管线，导致引擎（整套子对象 + 空字节码）被 `E_INVALIDARG` 拒绝，改为按字节码是否非空判断，并加回归用例（`dx12_queues` 11 项全绿） |

## 结论

这是一个**只在一台 M4 上、只做过编译验证**的 D3D12 能力拓展实验。它可以用来说明"DXMT 侧哪些
D3D12 能力是可达的、代价是什么"，不能用来证明"某个游戏能跑"。

---

# DXMT

A Metal-based translation layer for Direct3D 11 and 10 which allows running 3D applications on macOS using Wine.

For the current status of the project, please refer to the [project wiki](https://github.com/3Shain/dxmt/wiki).

The most recent development builds can be found [here](https://github.com/3Shain/dxmt/actions).


## Build

See [DEVELOPMENT.md](docs/DEVELOPMENT.md)
