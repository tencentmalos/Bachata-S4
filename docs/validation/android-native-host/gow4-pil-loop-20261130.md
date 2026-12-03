# Odin3《战神 4》：用 RenderDoc PIL 闭环定位并优化 GPU 热点

2026-11-30 晚，AYN Odin3（Adreno 830）。接着[标题菜单 GPU 热点](gow4-pil-hotspots-20261130.md)，用同一份 RDC（SHA-256 `f193e0b1…aa49`）在回放里验证候选优化，再回到实机复测。RenderDoc for Pico 为 `feature/fangfang/pil_test`（7a5812384、6acb72161、1e94b6342 之后的本地改动），回放驱动 Turnip pil-routes-15（`441733ce`，mesa-mirror `codex/shadps4-turnip-pil-counters@2373a4902c2`）。

结论：热点 compute shader 的主要开销在 DMA 常量读的逐 dword 页表查询。在 `get_bda_pointer` 里加每线程页缓存后，回放中 dispatch 少 3.2 ms（三轮），实机标题菜单 13.9 → 14.95 FPS（约 +7.5%），读 DMA 最多的几个 shader 实机快 24–40%，重新抓帧回放后每千组耗时降为 0.68 倍；不读 DMA 的对照 shader 不变。Internal Scale 坐标换算的假设在回放 A/B 中被否定（−0.1 ms），未改。

## 闭环流程

1. **抓帧**：`renderdoccmd analyze capture --device 6edb0593 --target <包名>`。
2. **定位**：`analyze stages --profiling --replay-driver turnip [--draw-timing]` 生成 `stage-hotspots.json`。pipeline 名就是 guest shader 哈希（`cs_0x…`、`fs_0x…`）。
3. **取 shader**：`analyze collect --events <EID,...> --shader-code [--constants]` 导出 SPIR-V、反汇编和 push constant 取值。
4. **回放内 A/B**：把改过的 shader 用 `analyze stages --plan <只含 replace 的计划>` 换进回放，在同一帧上计时。对照组用“同样方式重新编译、但未修改”的 shader，不能直接和原始 shader 比。
5. **比较**：`renderdoc-profile.py stages-diff --a <对照> --b <改动>`。同一份抓帧按 EID 对齐；修改后重新抓的帧按单元签名序列对齐。
6. **改 shadPS4 并实机复测**：按冷启动 A/B 测帧时间和 GPU 忙碌率（`scripts/measure_live.sh`），再用 `gpu_timing detail` 加新的 `dispatch_log summary`，按 `cs_<哈希>` 取实机的每 shader GPU 时间，和回放热点逐个对应。
7. **重新抓帧**：用新包抓同一画面，`stages-diff` 按序列对齐，看回放里的变化是否和预期一致。

本轮为闭环补上的环节：

- **RenderDoc CLI**：`counters/stages --plan`（只允许 `replace`/`build`，trace 前替换、结束后恢复）；`renderdoc-profile.py stages-diff`，两边单元数不同时给出 `pairedTotals`，状态为 `partial`；stage trace 拿到 0 个 surface 时最多重试 3 次。
- **RenderDoc CLI 的跨抓帧对比**：`stages-diff` 跨抓帧对齐时，dispatch 只比维度形状，render pass 不比 draw 数；`hotspotPipelines` 按 pipeline 取多帧平均，dispatch 按每千个工作组折算。
- **shadPS4**：`dispatch_log`（DebugBus，按 guest compute shader 哈希记录每次 dispatch 的 GPU 时间，需先开 `gpu_timing detail`，`summary` 按 `cs_<哈希>` 汇总，名字和回放里的 pipeline 名一致）；`renderdoc.cpp` 识别 Pico 版抓帧层 `libVkLayer_gfx.so`，抓帧开始带上 shadPS4 的调试标签。DebugBus `renderdoc_capture` 能拿到 API，但抓帧仍会超时，见文末。
- **实机测量脚本** `scripts/measure_live.sh`：第一段关掉 GPU 计时，测帧率和逐秒加权的 KGSL 忙碌率；第二段开粗粒度计时，读 `GPU.GuestFrame`；第三段开 detail，采 `dispatch_log` 和 `pass_log`。

## 回放内 A/B

基线：这一帧 GPU 约 43.2 ms，其中 dispatch 25.0 ms；11 个一维大 dispatch 合计 14.7 ms。同一帧连续回放两次，各类总时间相差不到 0.3%，单个单元相差约 1%。

### Internal Scale 坐标换算：无收益，不做

热点 compute shader 每次图像读都带一段换算：`textureQueryLevels`、`textureSize`、SRT 读取和浮点除法，是否生效由 push constant 在运行时决定。抓帧里这几个 dispatch 的 30 个图像绑定，最多只有 1 个缩放，渲染缩放 8/8。把实际取值折叠进 shader 后（只改这一处）：

| 第几轮 | dispatch 合计（对照 → 折叠） | 差 |
|---|---|---:|
| 1 | 26.88 → 26.80 ms | −0.08 ms |
| 2 | 26.88 → 26.77 ms | −0.10 ms |

驱动大概已经把这段换算优化掉了，不值得在翻译器里改。

### DMA 读的页翻译缓存：dispatch −3.2 ms

热点 shader 大量读取 `read_const_dynamic`：`cs_0x36a43e99` 和 `cs_0xded513de` 各 113 处，另外两个各 50 处。典型代码是灯光循环：对灯光掩码里的每一位，从 `ud_regs0` 给出的裸指针读一个 72 字节的灯光结构。shadPS4 把这类标量常量读翻译成按 dword 查 BDA 页表，每次都要读页表根、读页表项、判断缺页（带原子操作的分支），再读数据。

变体 `pcache`：每个线程缓存上一次翻译的页号和页基址，同一页直接复用。结果和原来一致；缺页不缓存。变体 `ro`：只把页表声明为 `restrict readonly`。

| 第几轮 | 对照 | pcache | ro |
|---|---:|---:|---:|
| 1，dispatch 合计 | 26.88 ms | 23.62 ms（−3.26） | 26.85 ms（−0.03） |
| 3，dispatch 合计 | 26.86 ms | 23.68 ms（−3.18） | — |

第 1 轮按 shader 分：`cs_0x36a43e99` 2.98 → 1.99 ms，`cs_0xded513de` 2.94 → 1.97 ms，`cs_0x5aaf6262` 3.23 → 2.65 ms，`cs_0xafdbc1fc` 2.51 → 2.05 ms，`cs_0xf028e7c5` 1.56 → 1.24 ms；`cs_0xdf117b4c` +0.07–0.10 ms。整帧 GPU 约 −7%。只加 `readonly restrict` 驱动不会合并这些读。第 2 轮的 control 和 pcache 两次都因为 PIL 一个 surface 都没返回而失败，见下节。

据此在 `spirv_emit_context.cpp` 的 `get_bda_pointer` 里加了每线程页缓存（两个 Private 变量），`ShaderBinaryVersion` 44。

**对照的陷阱。** 用 spirv-cross → glslang 往返重编、不做任何修改的“对照”，`cs_0x5aaf6262` 和 `cs_0xafdbc1fc` 就慢了 1.06 ms 和 0.66 ms（+48% / +35%），另外两个约 +3%。所以必须和同样方式编出的对照比，不能和原始 shader 比；回放里的绝对收益也要以实机复测为准。

**第一版实现生成了不合法的 SPIR-V。** 写成了 `OpSelectionMerge(...); OpBranchConditional(EqualU64(page, OpLoad(...)), ...)`：C++ 先发出 merge 指令，再在求参数时发出 load 和比较，`OpSelectionMerge` 不再紧挨分支。Turnip 的 `spirv_to_nir` 解析失败、返回空指针后没有检查，接着在 `nir_opt_access` 里读空指针的 0x70 字段，游戏启动 5 秒就崩溃（`Fatal signal 11 … shadPS4:Pipelin`）。打开 `debug.shadps4.shader_dump` 后用 `spirv-val` 校验 dump 出来的 SPIR-V，立刻定位到这一行。修正为先算条件，`ShaderBinaryVersion` 改为 46，避免预加载到坏缓存。修正后 35 个带页缓存的 shader 全部通过 `spirv-val`。教训：改了 SPIR-V 发射的代码，上机前先对 dump 跑 `spirv-val`；Turnip 遇到解析失败直接崩溃，而不是返回错误。

## 实机复测

主包 `com.shadps4.android`（EmuPSP 版 CUSA07413，8 个补丁、Precise 回读、streaming submit，配置与 rdocstudy 相同，测前测后哈希不变），游戏驱动 pil-routes-15，冷启动后等管线全部编译完再测。两个 APK 只差页缓存这一处：

- B：带页缓存，APK `8eab42b5…`，ShaderBinaryVersion 46；
- A：无页缓存，APK `4ced86c0…`，ShaderBinaryVersion 45。

按 B → A → B 顺序测，每轮第一段不开任何 GPU 计时，12 秒窗口内按 guest flip 计帧，KGSL `gpubusy` 逐秒采样后加权：

| 轮次 | FPS | ms/帧 | GPU 忙碌 |
|---|---:|---:|---:|
| B1 | 15.20 | 65.8 | — |
| B3 | 14.81 | 67.5 | 71.6% |
| B4 | 15.21 | 65.8 | 72.2% |
| A1 | 14.25 | 70.2 | 72.2% |
| A2 | 13.56 | 73.8 | 74.1% |
| B5 | 14.68 | 68.1 | 72.4% |
| B6 | 14.83 | 67.5 | 71.4% |

B 五轮平均 14.95 FPS（66.9 ms），A 两轮平均 13.9 FPS（72.0 ms），约 +7.5%。两种情况下 GPU 忙碌率都在 72% 左右，即每帧 GPU 工作变少后，帧率随之上升。B2 在 detail 计时开着的情况下测得，已剔除。粗粒度计时的 `GPU.GuestFrame`（每帧 47–54 ms）包含 GPU 上的等待，波动太大，不用来判断。

第三段打开 `gpu_timing detail` 和 `dispatch_log`，每个 dispatch 的平均 GPU 时间（timestamp 会扰动 tile 渲染，只用于横向比较）：

| shader | A1 / A2 | B1 / B3 / B4 | 变化 |
|---|---|---|---:|
| cs_0x36a43e99 | 3.83 / 3.83 ms | 2.54 / 2.45 / 2.77 ms | 约 −34% |
| cs_0xded513de | 3.87 / 3.81 | 2.42 / 2.56 / 2.84 | 约 −35% |
| cs_0x5aaf6262 | 2.88 / 2.91 | 2.23 / 2.17 / 2.45 | 约 −24% |
| cs_0xafdbc1fc | 2.48 / 2.46 | 2.06 / 2.12 / 2.40 | 约 −15% |
| cs_0xf028e7c5 | 2.04 / 2.11 | 1.23 / 1.26 / 1.43 | 约 −40% |
| cs_0xdf117b4c | 1.38 / 1.37 | 0.92 / 0.93 / 1.04 | 约 −32% |
| cs_0xca36ee11（不读 DMA，对照） | 2.53 / 2.53 | 2.53 / 2.53 / 2.87 | 不变 |

按 shader 加总，实机每帧约省 5 ms GPU，比回放里的 3.2 ms 多。回放的对照组是 GLSL 往返重编的版本，`cs_0xdf117b4c` 在回放里反而慢了 0.07–0.10 ms，实机却快了 0.45 ms；回放 A/B 适合判断方向，幅度以实机为准。

### 重新抓帧

用 B 抓同一画面（1.9 GB），回放 stage trace 后和原始帧做 `stages-diff`。两帧的结构不同：原始帧 9 个 command buffer、549 个单元，新帧 8 个、390 个，间接 dispatch 的组数也变了（6800 → 6569）。所以按 `hotspotPipelines` 比，取各自 3 个可比较帧的平均值，并按每千个工作组折算：

| shader | 原始帧（A） | 新帧（B） | 每千组耗时比 |
|---|---:|---:|---:|
| cs_0x36a43e99 | 2.95 ms | 1.93 ms | 0.68 |
| cs_0xded513de | 2.92 | 2.06 | 0.68 |
| cs_0xf028e7c5 | 1.58 | 1.10 | 0.68 |
| cs_0x5aaf6262 | 2.23 | 1.75 | 0.81 |
| cs_0xafdbc1fc | 1.89 | 1.87 | 0.96 |
| cs_0xca36ee11（对照） | 1.94 | 2.00 | 1.03 |

新帧被选中的那一帧整体比另外两帧慢约 12%（所有单元都慢）。如果只看这一帧，对照会显示 +14%，所以必须用多帧平均。新帧第一次 trace 又丢了一个 command buffer，重跑后完整。

## 过程中发现的 PIL 问题

- **抢占故障导致 device lost。** `stages --draw-counters pico` 跑到第 22 个指标时 GPU device lost，47 个计数器全无值。Turnip 计数器会话从 dmesg 查到 `adreno-gen8-gmu: Preemption Fault`：回放在 ring 2 上被 ring 0 的工作抢占，抢占没能按时完成。我在提交 6acb72161 的说明和本文初稿里把它写成“lane 累加写爆记录环”，这个说法不对。lane 确实在累加：SDK 每次开始 trace 都多加一对 clock lane（CP:1 + ALWAYSON:0），旧的不清掉。但驱动会合并相同的计数器，每次采样写的记录数并没有增加。真正的风险在于，驱动对一次请求最多接受 256 个 lane，同一个回放服务里跑约 125 次 trace 之后，所有请求都会被拒。这三件事（清除 lane 累加、抢占故障、按实测的每次采样记录数确定环大小）交给了 Turnip 计数器会话。

  **先做的规避（Turnip 本地分支 `codex/shadps4-turnip-pil-fix`，未推送；用户不接受禁止抢占作为最终修复，根因修复见本条末尾）：** `63f75fa70cb` 按实测每次采样的记录数检查环，写爆的结果丢弃；`270d7e5b7c2` 让重复的 lane 共用计数器，到预算时停止本次 scope；`e54a6a6f6d5` 在 PIL scope 期间禁止抢占该 command buffer。用这三个提交编出的驱动 `build/turnip-pil/pil-routes-18` 在同一帧上跑了三次 `stages --draw-counters pico`（证据 `build/validation/pil-counters-odin3-20261130/r18-stages-*`）：两次正常完成，13 个已验证的计数器都对 2639/2639 个 draw 有值，549 个单元归属到 9/9 个 command buffer，帧 GPU 时间 43.38/43.27 ms；对照组用同一驱动加 `TU_DEBUG=pil_preempt` 保留抢占，再次 device lost（worker exit 4，dmesg 有 Preemption Fault）。干净的抢占故障样本是 `stages-merged-1`（20:56）、`lane-test-2`（21:44）和对照 `r18-stages-ctl`（22:21）；21:47:58 那次 routes-16 与 shadPS4 崩溃重叠，不作证据。

  **根因与开着抢占的修复（Turnip 本地分支 `codex/shadps4-turnip-pil-fix` 已换到 `cd346516b4f`，即已验证的 `refs/wip/pil-final` `29224d294ad` 改正一句注释，父 `270d7e5b7c2`，取代 `e54a6a6f6d5`；已推送到 `tencentmalos/mesa-mirror`，父仓子模块引用未改）：** DBGC LOPC producer 与采样触发器是全局 GPU 状态，抢占不保存它们，固件只按 CP 保存/恢复各自的 scope 状态。原设计在切回 PREAMBLE 里重写触发器和配置，会让 HLSQ 卡住，下一个 compute dispatch 同步点 BR 一直等 WFI_PEND_CTR，报 “Preemption Fault cur=2 next=0”（只写触发器也会卡）；QGL 的做法是让 producer 跨切换一直运行，在 Turnip 里照搬后别的上下文的 draw 也会触发采样，并用对方页表写本录制的记录（Odin3 上对方上下文 GPU timeout；Swan 上官方驱动那次走的是经典计数器模式，出现的 CP 写页故障是另一种机制，见专题记录第 7 节）；在 PREAMBLE 里重新 start 也无效，固件随后会恢复为停止状态。修复：切走时停 producer，切回只恢复流基址和写指针；命令流在每个采样点（draw、dispatch、stage 开始/结束标记）前读 0x7d5，若已停止则 WFI 后重跑配置 IB；dispatch 结束采样前先 WFI（它会等 dispatch 完成，也是抢占点）。驱动 `37652c84`（包 `build/validation/pil-counters-odin3-20261130/turnip-files-routes-50`）：在每 2 ms 提交一次的优先级 1 上下文压力下 8917 次切换，13/13 次发布 2932 EID、无故障；无压力时同样 13/13。WFI 不是原因（保留/去掉 WFI 的两组都卡在 IB1 偏移 11934，即带 PIL 结束采样的 compute dispatch 之后的同步点切出），回调里什么都不做也照样卡死。完整根因、逐轮对照、修复与官方驱动对照见[专题记录](turnip-pil-preemption-20261201.md)；逐轮原始笔记在 Turnip 会话的共享笔记 `turnip-pil-counters-notes.md`。Odin3 收尾已装回 routes-15（`441733ce`）。
- **stage trace 偶发丢数据。** 9 次 stage trace 里，2 次各丢了一个 command buffer（分别少 182、81 个单元），2 次 SDK 报 “Timed out while waiting for final trace data” 后一个 surface 都没有。驱动日志显示数据已经写出。RenderDoc 侧加了重试，`stages-diff` 对缺失单元给出 `partial` 和 `pairedTotals`，不再拿不同范围的总时间比较。
- **DebugBus `renderdoc_capture` 仍不能用。** 识别 `libVkLayer_gfx.so` 之后已经能拿到 API，请求会进入 armed 状态，但最后以 `capture_deadline_exceeded` 结束，没有生成文件。抓帧改用 `renderdoccmd analyze capture`。新抓帧里有 2493 次 `vkCmdInsertDebugUtilsLabelEXT` 和 2405 对 Begin/End 标签，原始抓帧里一次都没有，说明 shadPS4 已经开始写 pass 和 marker 标签。标签文本（应为 `shadps4.pass #N …`）要等下次回放导出 action 列表时核对。

## 证据

本地 `build/validation/gow4-pil-loop-20261130/`：各轮 `stages` 输出与 diff、导出的 shader（`collect-hot-cs/`）、变体与计划（`ab-scale/`、`ab-dma/`）、脚本（`scripts/`）、A/B 两个 APK（`apk/`）。
