# 战神4 新抓一帧复验当前 RenderDoc PIL 实现（2026-12-04，Odin3）

12-03 的 Turnip（`5d5be25add0`）与 RenderDoc for Pico（`feature/fangfang/pil_test` `3267143ad`）推送后，用**新抓的一帧**重新验证这套 PIL 实现是否符合预期。结论：**sysmem 与 GMEM 符合预期**，并发 binning（`forcecb`）在这一帧上两次回放都失败（PIL SDK 崩溃一次、GPU 抢占故障 device lost 一次），按用户要求本轮不继续排查。

## 1. 被测版本与抓帧

| 项 | 值 |
| --- | --- |
| 回放驱动 | Turnip `5d5be25add0` 树（`build/turnip-pil/pilcb-6`），`vulkan.ad07xx.so` `f3bcd2d1…` |
| 回放 APK | `com.picoxr.rdc.arm64` versionName `d2a00bd8f`（含当时尚未提交、现已是 `3267143ad` 的 `allowMissingRows`），特性等级 8 |
| 主机 CLI | `C:/workspace/renderdoc_for_pico/x64/Release/renderdoccmd.exe`（同一棵树，12-03 16:12 构建） |
| 游戏 | `com.shadps4.rdocstudy`，CUSA07413 01.36，标题菜单（“新遊戲/設定”），运行驱动 `5303ae67…`（Mesa 26.3.0-devel `git-6fc75c0620`） |

抓帧用文档里的老流程（`gpu_debug_layers` + `debug.shadps4.renderdoc_layer=1` + `analyze capture`），**这次不带 `--ident` 也选中了目标**：

```
frame 2239   1,737,017,526 B   SHA-256 eae6c1c2b7f70e219a0591f4e5dede84400c33797960e5c6de3c0df01ff8540c
```

这帧与 11-30 那帧（2278）内容不同，是同一个菜单的另一处：

| | 11-30 帧 2278 | 12-04 帧 2239 |
| --- | --- | --- |
| action / draw / dispatch | 3309 / 2639 / 300 | 1532 / 1358 / 20 |
| 带 stage 的 command buffer | 9 | 6 |
| 最大 dispatch | 一维 6800 组（14.7 ms/帧） | 160×90 组（0.88 ms） |

即这帧没有 11-30 那批最热的 compute dispatch，GPU 时间少得多（sysmem 13.6 ms 对 43.4 ms）。所以**只能和本帧内部比较，不能和 11-30 的数字直接比**。

## 2. 回放矩阵

`build/validation/gow4-pil-recheck-20261204/scripts/all.sh`：三种渲染模式 ×（u_trace 参照、完整 stages、逐 draw 全部 Pico 计数器），共 9 次，10:49–11:13。

| 运行 | `debug.mesa.tu.debug` | 结果 |
| --- | --- | --- |
| `ut-default` / `ut-gmem` / `ut-gmemcb` | 各模式 + u_trace | 参照 JSON 到手（u_trace 开着时 PIL 不出 stage，rc=4，已知） |
| `stages-default` | 空 | ok，4:05 |
| `counters-default` | 空 | ok，3:51 |
| `stages-gmem` | `gmem` | ok，4:01 |
| `counters-gmem` | `gmem` | ok，3:55 |
| `stages-gmemcb` | `gmem,forcecb` | **失败**：回放服务在 PIL SDK 里 SIGSEGV |
| `counters-gmemcb` | `gmem,forcecb` | **失败**：第 2 个指标后 `VK_ERROR_DEVICE_LOST` |

## 3. sysmem（默认）：符合预期

- 归属：111 个单元（48 render / 43 blit / 20 dispatch）全部 attributed，0 个 noStage、0 个 unattributed；6/6 command buffer 配对。
- 模式：47 个 Direct + 1 个 SW Binning，与 u_trace 完全一致（`compare_tiles.py`：模式、bin 数、bin 尺寸全对）。
- 时间：stage 合计 13 567 µs（render 9597 / dispatch 2832 / blit 1138）；PIL surface 时长 / u_trace pass 时长中位 0.956；唯一那个 tile 的 PIL render 87.0 µs 对 u_trace 87.8 µs。
- 与 RenderDoc 自己的逐 action timestamp：dispatch/blit 热点 corr 0.9988、中位比值 1.007。
- 逐 draw 计数器：13 个指标 × 1358 个 draw 全有值（34 个指标按既有原因不支持）。
- stages 里附带的 pass 合计与独立 `analyze counters` 运行的逐 draw 求和：9 个热点 pass 的 6 个数量型指标比值 0.9986–1.0005（`compare_pass_counters.py`）。
- `Fragments Shaded` 在真正全屏的单 draw pass 上正好等于宽×高：1920×1080（两个）、960×540、480×270 各 exact；其余单 draw pass 不是全屏四边形，数值远小于 w×h，属正常。

## 4. GMEM：符合预期，两处修复都在起作用

`stages-gmem` 111/111 attributed，模式分布 HW Viz Binning 3 bin ×33、SW Binning 1 bin ×6、SW Binning 2 bin ×3、HW Viz Binning 14 bin ×3、Direct ×3；`compare_tiles.py` 与 u_trace 的模式、bin 数、bin 尺寸全部一致。

**GMEM Render stage（`2500adbae43`）**：153 个 bin **全部**有 Render stage（其中 122 个时长非零，31 个是 u_trace 里 draw 部分只有 0.16–1.09 µs 的 bin）。各项与 u_trace 的比值：

| 量 | n | 中位 |
| --- | --- | --- |
| 逐 bin 时长 | 153 | 0.987 |
| 逐 bin GMEM Load | 95 | 1.002 |
| 逐 bin GMEM Store | 95 | 0.985 |
| 逐 bin Render / u_trace draws（>20 µs） | 92 | 0.996 |
| Binning stage / u_trace `binning_ib` | 36 | 0.936 |
| surface 时长 / u_trace pass | 48 | 0.873 |

单元 gpuTimeUs / surface 时长：HW Viz Binning 0.953、SW Binning 0.977、Direct 0.952（12-02 修复前 HW 0.645、SW 0.184）。

**逐 draw 时间按 bin 求和（`556a22fbab6`）**：`--draw-timing` 的串行化求和 / u_trace 全部 bin 的 draw 时间，≤3 bin 的 pass 为 1.20–3.31（1 bin 的 sysmem 式 SW Binning pass 本身就是 1.79–2.89，差距来自串行化本身），不再是修复前那种“只记最后一个 bin”的 0.4 倍以下；14 bin 的两个 pass 为 8.7 和 12.7，仍被每 bin 约 1 µs 的固定开销主导，与 12-03 的结论一致。

**计数器 sysmem ↔ GMEM**（`compare_counters.py`，1358 个 draw 全部可比）：

| 指标 | GMEM/sysmem |
| --- | --- |
| Fragments Shaded | 1.0001 |
| Fragment Instructions | 1.0009 |
| Fragment ALU (Full) / (Half) | 1.0004 / 1.0005 |
| Fragment EFU | 1.0001 |
| Vertex Instructions | 1.0084 |
| % Time ALUs / EFUs Working、% Instruction Cache Miss 等 | 0.84–0.95（周期/百分比类，只在同一次回放内可比） |

片元侧数量计数器仍然与渲染模式无关；Vertex Instructions 这帧只多 0.84%（11-30 那帧多 27%），因为这帧的多 bin pass 少、draw 也少。

## 5. 并发 binning（`forcecb`）：这帧两次都失败

**`stages-gmemcb`（11:10:28–11:11:33，rc=3）**：trace 跑到一半，回放服务进程在 PIL SDK 里崩溃：

```
F libc: Fatal signal 11 (SIGSEGV), code 1 (SEGV_MAPERR), fault addr 0x0 in tid 8092 (QPrf/VKProc)
  #00 pc 0x1632cc  libQProfilerInterface.so (BuildId d2245f0153175b3671dcb0c6d580c899ef643694)
  #01 pc 0x164c30  #02 pc 0x169ddc  → __pthread_start
```

崩溃前最后的日志是驱动的 `PIL: surfaces are described on BV too, for concurrent binning`，以及 RenderDoc 侧连续几十条 `PIL VulkanTraceProcessor: Adding compute stage/draw to an existing surface, surfaceIdx=33, submissionId=542`。worker 随后报 `This replay offers no Pico counters for --draw-counters`（即 stage trace 没出结果）。`gmem` 的同一步正常，`h2`（11-30 帧、同驱动）也正常，所以这是这帧 + forcecb 才出现的新情况。

**`counters-gmemcb`（11:11:34–11:13:47，rc=4）**：前两个指标的 trace 正常产出，并且两次都打出新加的告警

```
Turnip PIL: no row for 78 of 1372 events, which get no values
  (with concurrent binning, draws culled from every bin have none)
```

即 `3267143ad` 的按标签匹配 + 允许缺行这条路径本身是工作的（11-30 那帧是 191/2932，这帧是 78/1372）。但第 2 个指标之后 GPU 掉了：

```
vk_core.cpp(511): VK_ERROR_DEVICE_LOST
kernel: adreno-gen8-gmu: Preemption Fault: cur=2 R/W=0x4b8/0x5f9, next=0 R/W=0x1bed/0x1ccf
kernel: kgsl: Fault id:2 and GX is ON; icoxr.rdc.arm64[8521]: ctx 14 ts 242 policy 2
        status 00880005  gfx_br_status 00880004  gfx_bv_status 00880004
        BR: rb 04be/0588 ib1 ...4434FD1000 ib2 ...43F968C040
        BV: rb 04be/0588 ib1 ...4434FD1000 ib2 ...43F968B000
```

`counter-results.json` 因此是空的（0 event / 47 个指标都没有结果）。KGSL faultcount 3 → 4，快照已取回（`kgsl/f4-snapshot.bin`，`f4.sqlite` 为解析结果）。快照里 BR/BV 都停在 PIL 的采样配置 IB 上（`CP_COND_REG_EXEC` 读 `0x7d5` + 两个 `CP_SCOPE_CNTL`），抢占签名 `cur=2 next=0` 与 12-02 的 `n5`（forcecb + u_trace）相同。

这帧的 u_trace（`ut-gmemcb`）里确实有大量 `concurrent_binning_barrier`，所以不是 forcecb 没生效。**按用户要求，本轮不继续排查 forcecb。**

## 6. 结论

- 当前主干的 PIL 实现在 **sysmem 和 GMEM 两种模式下符合预期**：stage 归属、tile 结构、逐 bin 时间、GMEM Load/Store、Binning、逐 draw 计数器、按 bin 求和的逐 draw 时间，都与 u_trace / RenderDoc 自己的 timestamp 一致，和 12-02/12-03 在另一帧上的结论可以互相印证。
- **并发 binning 还不能算稳定**：同一套驱动和 APK 在 11-30 那帧上 12-03 跑了 8 次 forcecb 都没事，换一帧后 stages 和 counters 各失败一次（PIL SDK 空指针、GPU 抢占故障）。两个失败都发生在 BV 也参与 PIL scope 的路径上，还没定位。

## 7. 证据与设备状态

- `build/validation/gow4-pil-recheck-20261204/`：`capture-1/`（RDC + 抓帧回执）、9 次回放输出与 logcat、`scripts/`（`all.sh`、`run.sh`、从 12-02 复制的分析脚本，新增 `check_stages.py`、`fullscreen_frags.py`）、`kgsl/`（抢占故障快照与解析）、`shots/`（抓帧前后截图）、`all.log`。
- 收尾：回放 APK 的 `files/turnip` 装回 r15（`441733ce`，`restore-r15/`），`debug.mesa.*` 清空，`debug.rdoc.turnip_replay=0`，`gpu_debug_*` 全局设置与 `debug.shadps4.renderdoc_layer` 已删除/清空，游戏会话已 Stop（进程仍在后台，回放服务仍在运行），faultcount 4。

## 8. 后续：PIL 采集时默认关并发 binning（同日）

按用户要求先回到原来的行为：**只要这个进程是为 PIL 采集跑的，就默认不用并发 binning**，不再去查上面那两个失败。

Turnip `cf080c5b5c4`（`codex/shadps4-turnip-upstream-sync`，已推送 mesa-mirror；驱动 `62dfc1f9`，树同 `build/turnip-pil/pilserial-1/pilserial.patch`）：`tu_init_dri_options()` 在 `TU_DEBUG_START(PIL_READBACK)` 且 drirc/`forcecb` 允许并发 binning 时把 `allow_concurrent_binning` 置回 false，并打一条 `PIL: binning serially while profiling, concurrent binning is off (TU_DEBUG=pilcb keeps it on)`；新开关 `TU_DEBUG=pilcb` 走回 `5d5be25add0` 的 BV scope 路径。不加载 PIL 的进程（包括所有游戏运行）与 PIL 之外的 `forcecb` 都不受影响；`5d5be25add0` 的代码保持原样，只是在 PIL 下默认不再进入。

同一帧复测三次，全部通过，faultcount 保持 4：

| 运行 | 结果 |
| --- | --- |
| `s-stages-gmemcb`（`gmem,forcecb`） | ok，4:05；111/111 归属，模式与 bin 数和 `gmem` 完全相同，`cbDisableReason` 全部是 `globally disabled`；153/153 个 bin 有 Render，逐 bin Load 0.987、Store 0.985、Binning 0.917（对 `ut-gmem`） |
| `s-counters-gmemcb`（`gmem,forcecb`） | ok，3:50；13 个计数器 × 1358 个 draw 全有值，**没有缺行告警**（所有 draw 都在 BR 上执行），与 `counters-gmem` 逐项比值 0.996–1.015，数量型 ≤0.07% |
| `s-stages-gmem`（对照） | ok，4:09；111/111，stage 合计 30 344 µs（原 `stages-gmem` 30 895 µs），日志里没有 serially 这一行（`gmem` 本来就没开并发 binning） |

也就是说 `forcecb` 在 PIL 回放里现在等价于 `gmem`：拿不到并发 binning 的 tile 数据，但 stages、tile、逐 draw 计数器都稳定。想测并发 binning 要显式加 `pilcb`，那条路径的两个失败仍未定位。
