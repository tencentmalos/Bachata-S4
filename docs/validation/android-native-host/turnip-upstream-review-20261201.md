# Turnip 上游迭代检查（2026-12-01）

只读检查：对照 freedesktop Mesa main，看我们的 Turnip fork 漏了哪些上游改动、哪些和我们的补丁重叠、合并会冲突在哪里。本次没有合并、没有改 fork 分支，也没有上机。

## 1. 基线

| 项 | 值 |
|---|---|
| 上游 | `https://gitlab.freedesktop.org/mesa/mesa.git` main = `d6767255ce2`（2026-12-01 11:01 UTC）。已拉到私有引用 `refs/upstream-check/main`（`references/mesa-turnip` 共用的对象库） |
| fork 最后一次合并上游 | `2b8ed3fc205` 合入上游 `31a6abbf998`（2026-10-08），位于 `codex/shadps4-xr-turnip` |
| fork 当前最新 | `codex/shadps4-turnip-pil-fix` = `cd346516b4f`（已推送）。`codex/shadps4-xr-turnip`、`a8xx-dde-merge`、`shadps4-kgsl-calibrated-timestamps`、`shadps4-turnip-pil`、`shadps4-turnip-pil-counters` 都是它的祖先 |
| fork 自有提交 | 61 个（`31a6abbf998..cd346516b4f`，不含合并），改动 49 个文件、+8141/−146 行，主要在 `src/freedreno/vulkan` |
| 镜像仓库注意 | `tencentmalos/mesa-mirror` 上的 `origin/main` 停在 `e1f3f372c4a`（2026-09-19），比 fork 已合入的上游还旧，**不能用它判断上游进度**，要直接从 freedesktop 拉 |

上游自 `31a6abbf998` 起新增 4046 个提交（不含合并），各目录分布：

| 目录 | 提交数 |
|---|---|
| `src/freedreno/vulkan` | 94 |
| `src/freedreno/ir3` | 73 |
| `src/freedreno/common` | 36 |
| `src/freedreno/registers` | 33 |
| `src/freedreno/decode` | 29 |
| `src/freedreno/fdl` | 4 |
| `include/drm-uapi` | 4 |
| `src/util/u_gralloc` | 1 |

## 2. 试合并结果

`git merge-tree --write-tree origin/codex/shadps4-turnip-pil-fix refs/upstream-check/main`：8 个文件有内容冲突，其余自动合并。

| 文件 | 上游改动来源 | 我们的改动来源 |
|---|---|---|
| `AGENTS.md` | 上游文档 | `fd6ba8f106b`（fork 说明重写） |
| `src/freedreno/common/freedreno_devices.py` | 29 个提交，含 gen8 VPC 缓存重构、QCTDD10982019、A830 改名 | `351a4847a04`（Swan 布局/FDM） |
| `tu_cs.cc` / `tu_cs.h` | `cc656a6ce1e`（32B rollover 只用于 IB1）、`e7959c6009d`（全量 C 风格转换改 C++ cast） | 命令流诊断（`csalign64k`、`ib2pagesplit`、`csbocache`、`cs_skip_head`、`TU_CS_HAZARD`）和 Swan 改动 |
| `tu_device.cc` | 16 个提交，含 calibrated timestamps、设备名加 "Turnip"、8/16 位访问、heap 预算 | PIL、A8XX 计算状态重发、`cmd_no_preempt`、关闭 calibrated timestamps（`6fc75c0620b`）等 |
| `tu_image.cc` | `34d4699a5cd`、`50623f710a3`（导入的深度图关 LRZ）、`e7959c6009d` | Swan 改动 |
| `tu_knl_kgsl.cc` | 11 个提交，含 FORCE_32BIT、calibrated timestamps、BDA capture/replay、wait_any、VA 大小回退 | 13 个提交，含退休时间戳查询、命令分配范围校验、诊断开关、PIL |
| `tu_queue.cc` | `4f6314dc9cb`、`e7959c6009d` | PIL、cmdaudit |

`e7959c6009d` 是全量机械改动，会在很多地方制造纯文本冲突，实际难点集中在 `tu_knl_kgsl.cc`、`tu_cs.*`、`tu_device.cc` 三处。

## 3. 和我们 fork 补丁直接相关的上游改动

| 上游提交 | 内容 | 与 fork 的关系 |
|---|---|---|
| `df911094d36` + `cc656a6ce1e` | `KGSL_MEMFLAGS_FORCE_32BIT` 是 bit 32，原来塞进 32 位 flags 被丢掉；改用 `IOCTL_KGSL_GPUOBJ_ALLOC` 真正传下去。同时发现"在 A8xx 上把着色器要读的数据（pipeline 子分配、driver params、描述符集）强制放进低 4 GiB 会让渲染和计算出错，原因不明"，所以只对可能作为 IB1 提交的 BO 限制 rollover | 和我们 09-28 的发现一致（`alloc64` 候选驱动修正这个位后 Swan 黑屏、着色器写地址 0）。我们的规避 `92c96071dc5`（校验命令分配范围、有限重试）可以考虑由上游方案替代，需上机验证 |
| `e4415d24616` | KGSL 实现 `VK_KHR_calibrated_timestamps`（`IOCTL_KGSL_READ_CALIBRATED_TIMESTAMPS`，可同时采设备、MONOTONIC、MONOTONIC_RAW） | 我们的 `6fc75c0620b` 是在没实现时干脆不宣告该扩展。合并后应以上游实现为准，需确认 Odin3/Swan 内核支持这个 ioctl。上游实现后，litep/RenderDoc 的 CPU-GPU 时间对齐可以用真校准替代估算 |
| `2ce86eedc5d`、`e1852a339be` | A8XX 每个 LRZ slice 有独立的快速清除位，原实现在位不够时清错；LRZ pitch 对齐改为 32 | 我们的 `04e1d665b27` 在 A8XX 上默认关掉了 LRZ 快速清除，`d39dca430ca`（`lrznoreuse`）、`fa9873b2cab` 也在 LRZ 附近打补丁。上游可能修掉了根因，合并后可以试着重新打开快速清除并做对照 |
| `1c87c601870` | `CP_REG_RMW` / `CP_REG_TO_MEM` / `CP_REG_TO_SCRATCH` 自带的等待并不等空闲，紧跟写之后的寄存器读可能读到旧值，在 A8XX 上所有读寄存器的包都见到过。在若干位置加 WFI，A8XX 上包括非对齐间接 dispatch | ① 我们的 A8XX 计算状态重发笔记里提到"非对齐间接路径仍有一次 WAIT_FOR_ME 未覆盖"，正是这里。② 新的 PIL 修复 `restart_stopped_scope` 用 `CP_COND_REG_EXEC` 读 `0x7d5`。scope 刚启动后紧接着的第一次检查可能读到旧值（停止），导致一次多余的重启；Odin3 验证 13/13 完整，没观察到问题，但值得复核 |
| `78fd465cef8` | gen8 上必须给未使用阶段的 `SP_xS_BASE` 写点东西，`SP_xS_CONFIG` 的变化才会生效，否则硬件按旧 BASE 取数，导致 UCHE 故障 | 和我们 A8XX 计算状态丢失（`SP_CS_*` 为 0、只有 `SP_CS_BASE` 保留）属于同一类"SP 配置锁存"问题，但机制不同；shadPS4 用到 GS/tess 时可能受影响 |
| `a1e9f888421` | KGSL 上 BO 异步销毁，回放按抓帧地址映射新 BO 时旧区间还被占着，导致 `VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS`；改用 `MAP_FIXED_NOREPLACE` | 直接关系到 RenderDoc 在 Turnip 上回放 BDA 抓帧（GoW4 回放就用 BDA） |
| `baa85bd0782` | KGSL `wait_any` 在没有 sync FD 时读未初始化的 `poll_fds`，触发除零 UB | 和我们的 KGSL 等待改动在同一函数附近 |
| `c88b6ebd383` | 修 bindless 描述符失效序列 | 已经以 `bbb3e82bc8d` cherry-pick 进 fork，合并时内容相同 |
| `cc656a6ce1e` 的说明 | 固件 bug 只影响"抢占恢复时恢复 IB1 状态" | 与我们关注的抢占相关故障同属一类固件行为，可作为背景资料 |

## 4. 我们没有、值得合入的 A8XX / gen8 修复

| 上游提交 | 内容 | 影响 |
|---|---|---|
| `791d6d0fafe` | QCTDD10982019：第一代 A8XX 的 per-wave 私有内存（pvtmem）要按两倍分配 | **Odin3（A830）属于 `a8xx_gen1`，受影响**；Swan（A840，`a8xx_gen2`）不受影响。fork 里 A830 的私有内存一直按一半分配，着色器溢出到私有内存时可能互相覆盖。还没有证据把具体的 Odin3 渲染问题归到这里 |
| `5b2db4b8e3e` | A8XX 缓冲描述符元素数只用了 30 位，≥2^30 个元素会回绕；8 位 SSBO 一字节一元素，超过 1 GiB 的读返回 0，2 GiB SSBO 变成 0 个元素 | 如果 shadPS4 在 A8XX 上绑定超过 1 GiB 的 SSBO / texel buffer，会读到 0；是否命中需要查 shadPS4 实际绑定的大小 |
| `14656cee8c3`、`7638039f12d` | A8xx 上大的间接 draw（含 count 版本）可能引发 GPU 故障，拆成多个 `CP_DRAW_INDIRECT_MULTI` | shadPS4 会发间接 draw |
| `d6007622331`、`901c006e67b`、`342b904e1bf` | gen8 VPC GMEM 缓存按 GMEM 大小分档重写，并修正大/中档的尺寸笔误（65 KiB→64 KiB，102→1024） | 影响 A830/A840 的 GMEM 内缓存布局 |
| `712e23c1b30`、`2a1934e29b5` | A830 名称改为 "Adreno (TM) 830"，所有设备名前加 "Turnip " | 合并后 `deviceName` 会变成 "Turnip Adreno (TM) 830" 之类。shadPS4 只把它用于日志和身份串；RenderDoc / PIL 若有按设备名判断的地方需要回归 |
| `f6e1717e242` | gen8 `fibers_per_sp` 公式修正 | 上游说明无功能变化 |

## 5. ir3 编译器的正确性修复（所有 GPU）

- **`(ss)` 同步漏判**：
  - `046f0aea54f`：局部原子；
  - `923686d15f1`：`resinfo`/`resbase`；
  - `5d986098594`：非 ALU 写 uGPR。
  - 漏判会让着色器里的写后读、读后写冒险没有正确同步，表现为偶发的错误结果。
- **常量偏移溢出**（`2755d64a645`）：`load_const_ir3` 的向量分量越过 9 位常量偏移上限后回绕成负偏移，读到错误常量。
- **调度**（`9fe3d908e7f`）：修正"就绪地址用户"的判断。
- **preamble 分配**（`2860cb49867`）：不再按 `const_upload_unit` 对齐。
- `29db4909d4e`（RA 的 DOUBLE_ONLY 上限）只影响部分 A6xx，与我们无关。

## 6. 其它可能相关的 Turnip 通用修复

| 类别 | 提交 | 内容 |
|---|---|---|
| 同步与查询 | `8a494f248a7` | 跨多个 command buffer 的 suspend/resume 渲染链丢失 flush |
| | `a21787b3a3d`、`62c89fff00a`、`98d1136247d` | 查询结果拷贝、遮挡查询可用性写入的等待顺序 |
| 描述符 | `09a0d20517e` | `tu_descriptor_set_create` 的 UAF |
| | `cd38201df6d` | 描述符池重置后的对齐 |
| | `0f5ba03ea0b`、`644e6dfa1cc` | 绑定顺序 |
| 着色器与特性 | `24d7df7bc96` | `terminate` 降为 `demote` |
| | `64adb6a1bf7` | 宣告 `VK_KHR_shader_maximal_reconvergence` |
| | `650e49e4f5f`、`55cfd6e78cb` | 8/16 位 UBO/SSBO/push constant 访问 |
| | `6f26f219568` | UBO 访问尺寸 |
| 内存 | `a5b7ecdf797` | 跨实例统计 heap 预算 |
| | `b10b47de3d9` | 内核不报 VA64 大小时回退到 256 GiB |
| autotune | `82faea4f58c`、`bda4a67701d`、`7c9b2268a84`、`ddccd844257` | RP 历史引用与延迟跟踪条目的生命周期 |
| XR / FDM | `b1972b07490` | 软件 multiview 时禁用分层 FDM 和 viewport index |
| MSAA 拷贝 | `64245a20b78` | 恢复 float16 的 3D 路径 |
| Perfetto | `458b5869369`、`0cb9cf787b9`、`93a4a452a72`、`8229ffbc13a` | KGSL 时钟同步重做 |

autotune 的延迟跟踪与抢占回调相关；上游的切回回调注释里写过"这种 amble 里放 WFI 会挂死"。

可以不管的：A6xx/A5xx/A635/A640/A722/A623 的专用修复，以及上游的应用配置（PC 版 Beat Saber、Sweet Surrender VR、Memories in Orbit、Uncharted 4 等）。

## 7. 上游没有、仍需 fork 自己维护的

- **PIL/LOPC 采集**：`tu_pil_scope.*`、`turnip_scope_readback.*` 及本次抢占修复。上游没有 DBGC LOPC 采集，也就没有对应的抢占处理。
- **A8XX 计算状态重发**：`1efc1d3f5c9`，抢占切回后 `SP_CS_*` 丢失的规避。上游没有同样的问题报告。
- **命令流诊断开关**：`cs_recycle`、`csalign64k`、`roalign64k`、`TU_CS_HAZARD`、`dde_check`、`cmdaudit` 等，以及 `cmd_no_preempt`。
- **Swan 适配**：QCOM Mapper 5 布局、编码器 Surface、FDM2、片元重心坐标扩展（`64817e11155`）。
- **KGSL 非阻塞等待**：退休时间戳查询（`be8ebc54c94`）。上游在 10-08 那次合并前已有等价实现，合并时取的是上游版本。

## 8. 建议

1. **从最新 fork 分支开一个合并分支**，例如 `codex/shadps4-turnip-upstream-1201`，合入 `refs/upstream-check/main`，解决第 2 节的 8 个冲突。
   - `tu_knl_kgsl.cc` 的分配路径改以上游的 `GPUOBJ_ALLOC` + IB1 限定为主，再看 `92c96071dc5` 还需不需要。
   - calibrated timestamps 用上游实现，撤掉 `6fc75c0620b`。
2. **合并后优先上机验证三件事**：
   - Odin3：A830 私有内存加倍后，GoW4/KH3 的渲染问题有无变化；
   - 重新打开 A8XX LRZ 快速清除做对照；
   - Swan：确认 32B rollover 新方案下不再出现 09-28 那种黑屏。
3. **复核 PIL 修复**：结合 `1c87c601870`，看 `restart_stopped_scope` 读 `0x7d5` 前是否需要等待，以及 scope 刚启动后第一次检查会不会误判。
4. 合并属于新开发，需要单独排期，并按惯例先推子仓、再由父会话决定父仓引用。

## 9. 同步分支（2026-12-01 晚，按用户要求执行）

用户要求同步一次官方版，避免与上游差异过大，并新开分支专门用于同步。规则：两边都改了、功能相同的地方，直接采用官方实现。

- **分支**：`codex/shadps4-turnip-upstream-sync`，从 `codex/shadps4-turnip-pil-fix`（`cd346516b4f`）切出，独立工作区 `C:/workspace/emulations/mesa-turnip-upstream-sync`。
- **合并提交**：`23ab4a18910`，父提交为 `cd346516b4f` 和上游 `d6767255ce2`。
- **性能退化修复**：`060d8489785`（9.6）。分支已推送到 `tencentmalos/mesa-mirror`（远端 `codex/shadps4-turnip-upstream-sync` = `060d8489785`），父仓子模块引用未改。
- **合并后与上游的差异**：49 个文件，+8091/−130 行。合并前 fork 相对 `31a6abbf998` 是 49 个文件 +8141/−146 行。

### 9.1 采用上游实现的地方

| 位置 | 处理 |
|---|---|
| KGSL 分配（`tu_knl_kgsl.cc`） | 改用上游的 64 位 kgsl flags 和 `GPUOBJ_ALLOC` 路径，FORCE_32BIT 真正传给内核（`df911094d36`），去掉我们的 4 GiB 跨界校验与重试（`92c96071dc5`） |
| calibrated timestamps（`tu_device.cc`） | 按上游的 `has_gpu_timestamp` 条件宣告扩展（`e4415d24616`），删掉我们在 KGSL 上关闭该扩展的代码（`6fc75c0620b`） |
| 低 4 GiB 限制的范围（`tu_cs.cc`、`tu_device.cc`） | 只有 IB1 命令流带 `NO_32B_ROLLOVER`（`cc656a6ce1e`），pipeline 子分配器不再带 |
| bindless 描述符失效序列 | 我们早先 cherry-pick 的 `bbb3e82bc8d` 与上游 `c88b6ebd383` 内容相同，自动合并 |

### 9.2 为适配上游而改的 fork 代码

上游改动后，`NO_32B_ROLLOVER` 不再标记全部命令流，两个依赖它的诊断开关要跟着改：

- **`TU_DEBUG=cs_recycle`**：命令流 BO 改用新的 fork 标志 `TU_BO_ALLOC_CMD_STREAM` 标记，取代原来给 pipeline 子分配器加的 `TU_BO_ALLOC_IB_SUBALLOC`；回收缓存的匹配键扩成 64 位 kgsl flags。
- **`TU_DEBUG=csbocache`**：缓存槽额外按"是否 IB1"匹配，避免把不在低 4 GiB 的 BO 交给 IB1 命令流。

### 9.3 两边都保留的冲突

- 我们的 PIL KGSL 接口和上游的 calibrated timestamps 实现，两者在源码同一处新增，都保留。
- FDM 快照读取、`queue_submit` 结尾的改动保留我们的逻辑，转换写法改成上游的 C++ cast。
- 设备表采用上游版本（含 A830 的 `a8xx_gen1` 和私有内存加倍），再加上我们对 A840 的 `has_hw_bin_scaling = False`。
- `AGENTS.md` 保留 fork 版本，并补入上游列出的全部禁止 AI 改动的目录。

### 9.4 没有动的 fork 规避

**A8XX 默认关 LRZ 快速清除**（`04e1d665b27`）：据用户说明是为王国之心 III 的崩溃加的，但崩溃签名和复现方法都没留下，不能确定和上游修的分区快速清除（`2ce86eedc5d`）是同一个问题，先保留。用户指出这条规避有性能问题，需要换机制，已列为专项待办 [bugs/a8xx-lrz-workaround-perf](../../../bugs/a8xx-lrz-workaround-perf/README.md)。关掉快速清除会连带让所有带 LRZ 深度的 pass 失去并发 binning。

**以下是上游没有的功能，照旧保留：**
- PIL 采集和本次抢占修复
- A8XX 抢占后计算状态重发
- 命令流各类诊断开关
- Swan 适配
- 片元重心坐标扩展、FDM2

### 9.5 编译与上机回归

**编译**
- 用 `wsl_turnip_pil.sh 23ab4a18910… upstream-sync-1` 编译通过：`vulkan.ad07xx.so` `0e75a20d…`，`TURNIP_SOURCE_PASS`，`dirty=False`。
- 安装包在 `build/validation/pil-counters-odin3-20261130/turnip-files-upstream-sync-1`。
- 编译配置与之前相同，版本串变为 `Mesa 27.0.0-devel (git-23ab4a1891)`。
- 文件从 18.18 MB 降到 12.74 MB，主要是 `.rodata` 从 8.61 MB 降到 3.07 MB（上游自身变化）；`.text` 4.29 → 4.35 MB。

**上机**
- 父会话确认 Odin3 空闲后进行。用 GoW4 标题菜单的 RDC，跑 `stages --draw-timing --draw-counters pico`，与 routes-50（`37652c84`，基于 `29224d294ad`）同一套脚本对照。

| 运行 | 驱动 | 抢占切换 | GPU 故障 | 发布 | 每帧 stage 时间（render / dispatch / blit / 总计，µs） |
|---|---|---|---|---|---|
| `sync-press-1`（2 ms 压力） | `0e75a20d` | 9563 | 无，压力上下文正常提交完 | 13/13 × 2932 EID | 16089 / 29689 / 2846 / 48624 |
| `sync-nopress-1` | `0e75a20d` | 91 | 无 | 13/13 × 2932 EID | 15950 / 26339 / 2809 / 45098 |
| `preempt-final-1`（对照，2 ms 压力） | `37652c84` | 8917 | 无 | 13/13 | 15870 / 28882 / 2863 / 47615 |
| `nopress-final-1`（对照） | `37652c84` | 98 | 无 | 13/13 | 15515 / 25058 / 2827 / 43400 |

**结论**
- **正确性与抢占**：同步后的驱动在抢占压力下照样无故障、数据完整，PIL 抢占修复在上游代码上仍然有效。
- **性能退化**：无压力下每帧 GPU stage 时间 43.4 → 45.1 ms（+3.9%）。几乎全部集中在三个单元，其余单元变化都在 ±1–2% 内：

  | 单元 | 旧驱动 | 新驱动 | 变化 |
  |---|---|---|---|
  | `cs_0x36a43e99`（EID 12831，DispatchIndirect 6800×1×1） | 2914 µs | 3571 µs | +23% |
  | `cs_0xded513de`（EID 12791，DispatchIndirect 6822×1×1） | 2873 µs | 3540 µs | +23% |
  | render pass EID 16386 | 541 µs | 719 µs | +33% |

  这两个 shader 是 GoW4 帧里最热、读 DMA 最多的 compute shader。
- **原因与修复**：见 9.6。当时列的嫌疑（SSBO/texel buffer 尺寸读取、A830 私有内存加倍、非对齐间接 dispatch 前的 WFI）都不是原因。

**设备收尾**：Odin3 已装回 r15（`441733ce`），压力工具已删，`debug.mesa.tu.*` 全空，`gpufaults` 与回归前相同（`0 35 0 0 0 0 0 0`）。

### 9.6 性能退化的定位与修复（2026-12-01 夜）

**结论**：退化来自上游 `5d986098594`（ir3: fix is_ss_producer for non-ALU instruction writing uGPR）的副作用。修复提交为 `060d8489785`，在同步分支 `codex/shadps4-turnip-upstream-sync` 上，已推送到 `tencentmalos/mesa-mirror`。修复后无压力每帧 stage 总时间回到 r15 的水平（43370 µs，r15 为 43400 µs）。

**现象落在寄存器数上**：用 `renderdoccmd analyze shader --disassembly-target KHR_pipeline_executable_properties` 取驱动自己报告的 ir3 统计。两个慢 shader 都从 32 个寄存器、每核 6 个 wave 变成 48 个寄存器、4 个 wave；指令主体基本不变：

| EID | 驱动 | Registers used | Max Waves | Instruction Count | Preamble |
|---|---|---|---|---|---|
| 12831（`cs_0x36a43e99`） | r15 | 32 | 6 | 13715 | 937 |
| 12831 | 同步分支 `23ab4a18910` | 48 | 4 | 13724 | 977 |
| 12831 | 修复后 `060d8489785` | 32 | 6 | 13703 | 935 |
| 12791（`cs_0xded513de`） | 修复后 | 32 | 6 | 13722 | 935 |

ir3 的 RA 先算全程最大寄存器压力，再取"同样 wave 数下最多能用的寄存器数"作为分配预算（`calc_target_full_pressure`）。在 A830 上，压力不超过 32 vec4 时预算是 32（6 wave），超过一点就跳到 48（4 wave），RA 随后在 48 里轮转分配，所以寄存器数一下子变成 48。从最终反汇编按物理寄存器做的线性活跃度估算，主体峰值约为 r15 的 115 个分量对新驱动的 116 个分量（循环内的真实值更高）：差别只有一点，刚好跨过 32 vec4 的档位。`nopreamble` 时两个驱动都是 32 个寄存器。

**二分**：
- 先排除：只回退 ir3 sched 系列、22 个 ir3 后端提交、`nir_opt_preamble` 的 speculated 标记、divergence 系列、A830 设备参数、私有内存加倍、非对齐间接 dispatch 前的 WFI、`a84e5bacf90`，寄存器都还是 48。
- 再用纯上游做 `git bisect`：范围 `31a6abbf998..d6767255ce2`，限定 `src/compiler src/freedreno`，共 557 个提交。每步取上游提交，加上 fork 的片元重心坐标扩展（`64817e11155`，否则这份 RDC 回放不了），在 WSL 编译后装进 Odin3 回放 APK，读 EID 12831 的寄存器数。
  - 两端：`31a6abbf998` 32 个，`d6767255ce2` 48 个，与 r15 和同步分支一致。
  - 共 10 步，每步约 2 分钟（编译加上机）。`487a121bf7c` 回放时 GPU 设备丢失，跳过：那是没有 fork 的 A8XX 修复的上游中间版本，KGSL `Fault id:2`，`gpufaults` 第二项由 35 变为 36；与本修复无关，快照被下一轮回归开始时清掉了。
  - 结果：第一个坏提交是 `5d986098594`，它的父提交 `923686d15f1` 是 32 个寄存器。
  - 日志与脚本：`build/validation/pil-counters-odin3-20261130/bisect-log.txt`、`bisect-steps.txt`、`scripts/bisect_step.sh`、`scripts/exp_step.sh`、`scripts/shader_regs.sh`。

**机理**：
- `5d986098594` 把 `is_ss_producer` 里"写 shared/uniform 寄存器"的判断限定为 ALU 指令，本意是让 `ldc.u` 这类写 uGPR 的非 ALU 指令不再被加上多余的 `(ss)`。
- 副作用是 meta 指令（input/split/collect/phi）写 shared 寄存器时，也不再算 `(ss)` 生产者。
- legalize 跳过 meta 指令，postsched 对 meta 也提前返回，所以 `(ss)` 的插入没有变；变的是 RA 之前的调度器：它用 `is_ss_producer` 估算 `(ss)` 延迟、限制同时在途的 `(ss)` 生产者数（为了控制寄存器压力）。meta 指令不再计入后，指令顺序变了，最大压力多出一点，跨过了档位。
- 这个 shader 里真正的非 ALU uGPR 写只有 preamble 里的一条 `ldc.u`；改变的主要是 meta 指令。

**修复**（`060d8489785`，`src/freedreno/ir3/ir3.h`）：`is_ss_producer` 对 meta 指令恢复原来的判断（`is_alu(instr) || is_meta(instr)`），对 `ldc.u` 等真正的非 ALU 指令保留上游的改法。
- 带 fork 注释说明原因。
- 没有加开关：这只是把调度器对 meta 指令的处理恢复到上游改动之前，不是针对硬件或驱动问题的规避。
- 编译：`wsl_turnip_pil.sh 060d8489785… upstream-sync-2`，`vulkan.ad07xx.so` `9ea4d7f8…`，`TURNIP_SOURCE_PASS`，`dirty=False`，安装包在 `turnip-files-upstream-sync-2`。

**回归**（同一份 RDC、同一套脚本，`stages --draw-timing --draw-counters pico`；对照脚本 `scripts/compare_hotspots.py`）：

| 运行 | 驱动 | 抢占切换 | GPU 故障 | 每帧 stage 时间（render / dispatch / blit / 总计，µs） |
|---|---|---|---|---|
| `nopress-final-1`（r15 对照） | `37652c84` | 98 | 无 | 15515 / 25058 / 2827 / 43400 |
| `sync-nopress-1`（修复前） | `0e75a20d` | 91 | 无 | 15950 / 26339 / 2809 / 45098 |
| `sync2-nopress-1`（修复后） | `9ea4d7f8` | 87 | 无 | 15510 / 25055 / 2805 / 43370 |
| `preempt-final-1`（r15 对照，2 ms 压力） | `37652c84` | 8917 | 无 | 15870 / 28882 / 2863 / 47615 |
| `sync-press-1`（修复前，2 ms 压力） | `0e75a20d` | 9563 | 无 | 16089 / 29689 / 2846 / 48624 |
| `sync2-press-1`（修复后，2 ms 压力） | `9ea4d7f8` | 9932 | 无 | 16138 / 30037 / 2851 / 49026 |
| `sync2-press-2`（修复后，2 ms 压力） | `9ea4d7f8` | 9315 | 无 | 16115 / 29343 / 2865 / 48323 |

无压力时的主要单元（中位数，µs）：

| 单元 | r15 | 修复前 | 修复后 |
|---|---|---|---|
| `cs_0xded513de`（EID 12791） | 2874 | 3538（+23.1%） | 2879（+0.2%） |
| `cs_0x36a43e99`（EID 12831） | 2916 | 3575（+22.6%） | 2905（−0.4%） |
| render pass EID 16386 | 534 | 718（+34.5%） | 557（+4.3%） |
| render pass EID 16360 | 257 | 379（+47.5%） | 255（−0.8%） |
| render pass EID 16373 | 202 | 250（+23.8%） | 200（−1.0%） |

- 三个单 draw 的 render pass（EID 16360/16373/16386）也一起恢复。
- 有压力时两个 shader 都回到 r15 的数值（3403/3406 µs 对 3400；3717/3692 对 3705）。总时间的差别来自被抢占撞上的单元：同一驱动两次之间单个 dispatch 可差一倍，例如 EID 11915 为 216/619 µs。所以有压力的总时间只用来确认没有故障、数据完整。
- 四次运行都是 13/13 发布，没有 device lost。

**设备收尾**：Odin3 已装回 r15（`441733ce`），压力工具已删，`debug.mesa.*` 全空。`gpufaults` 为 `0 36 0 0 0 0 0 0`，比回归前多的一次来自上面跳过的二分探针 `487a121bf7c`。

## 10. 复现

```sh
cd C:/workspace/emulations/mesa-turnip-pil-fix   # 与 references/mesa-turnip 共用对象库
git fetch --no-tags https://gitlab.freedesktop.org/mesa/mesa.git +main:refs/upstream-check/main
git log --no-merges --oneline 31a6abbf998..refs/upstream-check/main -- src/freedreno/vulkan
git merge-tree --write-tree --name-only origin/codex/shadps4-turnip-pil-fix refs/upstream-check/main
```
