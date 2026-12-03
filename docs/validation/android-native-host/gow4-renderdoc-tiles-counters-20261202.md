# GoW4：RenderDoc PIL 逐 draw 计数器与 tile 分析的有效性（2026-12-02）

AYN Odin3（6edb0593，Adreno 830，Android 15）。回放同一份 GoW4 标题菜单 RDC（`build/validation/gow4-pil-odin3-20261130/capture-menu-3/capture.rdc`，SHA-256 `f193e0b1…aa49`，一帧 99 个 render pass、300 个 dispatch、2639 个 draw）。

- RenderDoc for Pico：`feature/fangfang/pil_test` `11ad25eb2` 加另一会话未提交的本地改动，主机 `renderdoccmd` 与回放端 build 都是 `1e94b634…`。
- 回放驱动：Turnip `06c35fb1`（`codex/shadps4-turnip-upstream-sync` `a52d6abf751`，含 PIL 抢占修复 `cd346516b4f` 与 LRZ 选择位修复），装在回放 APK 的 `files/turnip`，暂存目录 `build/validation/pil-counters-odin3-20261130/turnip-files-lrz-a52d6abf/`。
- 渲染模式靠 `debug.mesa.tu.debug` 切换：默认（本帧 99 个 pass 全部 sysmem）、`gmem`（尽量走 GMEM）、`gmem,forcecb`（再加并发 binning）。
- 每种模式跑三次回放：`analyze stages --draw-timing --draw-counters pico`；`analyze counters --counters pico`（2639 个 draw 全部 13 个计数器）；同样的标志开 Turnip u_trace（`debug.mesa.gpu.traces=print_json`），作为驱动自己记录的渲染模式、bin 和逐 tile 时间戳。PIL 和 u_trace 不能同时开（KGSL 每条 GPU 命令只接受一个 profiling 对象），所以 u_trace 是另一次回放，按 pass 顺序与 PIL 对齐（u_trace 里最后一轮回放中 pass 尺寸序列与 PIL 帧相同的那一段）。

脚本在 `build/validation/gow4-tile-counters-20261202/scripts/`：`run.sh`（一次回放，记 KGSL faultcount 和 logcat；环境变量 `MODE=counters|stagesonly`、`COUNTERS`、`DRIVER`、`INSTALL`、`UTRACE`）、`compare_counters.py`（两次 counters 运行逐 draw 对比，按渲染模式分组）、`compare_pass_counters.py`（stages 附带的 pass 级计数对独立 counters 运行）、`compare_tiles.py`（PIL rendering-stages 对 u_trace）、`unit_time.py`（按渲染模式比较单元 gpuTimeUs 与 surface 时长）、`draw_timing_bins.py` 与 `draw_timing_runs.py`（逐 draw GPU Duration 按 pass 求和，对 u_trace 的 draw 部分和 sysmem 回放，§7）。

## 结论摘要

| 项目 | sysmem | GMEM（`gmem`） | 并发 binning（`gmem,forcecb`） |
|---|---|---|---|
| 片元侧数量计数器（Fragments Shaded、片元指令等） | 可信，全屏 pass 精确等于宽×高 | 可信，总量与 sysmem 差 ≤0.12%（按模式分组最大 0.7%） | RenderDoc 改为按标签归属、Turnip drawcall trace 不再给 BV 发 surface 后可信：渲染过的 2448 个 draw 13 个计数器都有值，片元侧合计与 `gmem` 差 <0.01%；在所有 bin 里都被剔除的 191 个 draw 没有行，不出值（§8.4） |
| Vertex Instructions | 可信 | 计每个 bin 的实际顶点工作，不能跨模式比 | 只计 BR 上渲染的那一遍（binning 的顶点着色在 BV 上），合计为 `gmem` 的 0.70 倍，不能跨模式比 |
| 周期 / 百分比类计数器 | 只在同一次回放内可比 | 同左 | 同左 |
| 模式、bin 数与尺寸、bin / surface 时长、GMEM Load/Store | — | 可信 | 可信 |
| Binning stage | — | 可信 | 原驱动丢失，并发 binning 也不报；本地修复后 45 个 HW pass 的 concurrentBinning 都有 BV 上的 Binning stage，时长对 u_trace 中位 0.86（§8.3） |
| Render stage、单元 gpuTimeUs、热点排名 | 可信 | 原驱动：有 Load 的 bin 丢 Render，draw 时间不计入；Turnip `2500adbae43` 修复后可信（§6） | 原驱动同左，另有一个 command buffer 整体缺失；修复后同 GMEM（§8.3） |
| `--draw-timing` 逐 draw 时间 | 串行化，合计大于 pass 实际时间，只用于 pass 内排序（11-30） | 原驱动只记最后一个 bin；本地修复后按 bin 求和，与 sysmem 逐 draw 相关中位 0.88（§7） | 未单独测 |
| 稳定性 | 无故障 | `06c35fb1` 无故障；旧 r15 GPU hang 一次 | 原驱动一次 PIL 抢占故障（BV 忙）；中间版 GPU hang 一次；之后 `9ca4ce9a`、`95359d94`、`f3bcd2d1` 在 forcecb 下共 14 次回放无故障（§8.2、§8.5） |

## 1. 逐 draw 计数器

### 1.1 重复性

`stages --draw-counters` 附带的 pass 级合计（`stage-hotspots.json` 热点的 `details.drawCounters.pass`）与另一次 `analyze counters` 回放逐 draw 求和对比，6 个数量类计数器逐 pass 相差不超过 0.1%：sysmem 5 个 pass（117–380 draw），GMEM 2 个 14-bin pass（98、80 draw）。

### 1.2 绝对值

一帧里有 12 个“只有一个 `vkCmdDraw` 的 render pass”（全屏后处理，384×384 到 1920×1080），它们的 Fragments Shaded 全部正好等于宽×高（例如 1920×1080 为 2073600，480×270 为 129600）。

### 1.3 sysmem 与 GMEM 对比

默认（sysmem）对 `gmem`，2639 个 draw 逐个对比（`counters-default-vs-gmem.json`），按 `gmem` 时所在 pass 的模式分组：

| 计数器 | 总量 B/A | 逐 draw 完全相同 | 说明 |
|---|---|---|---|
| Fragments Shaded | 1.0010 | 2548/2639 | 14-bin pass +0.38%，其余各组 0.9998–1.0000 |
| Fragment Instructions | 1.0004 | 2141/2639 | |
| Frag ALU Full / Half | 1.0004 / 1.0012 | 2138 / 2477 | |
| Frag EFU | 1.0002 | 2402/2639 | |
| Vertex Instructions | 1.0434 | 1249/2639 | 随模式变化，见下 |
| Average Polygon Area | 0.9750 | 1923/2639 | |
| % Wave Context Occupancy、% Time ALUs/EFUs Working、% Instruction Cache Miss | 0.95、0.94、0.90、0.89 | | 时间/周期类，两次回放本来就不同 |

Vertex Instructions 按 `gmem` 下的模式：

| 模式 | draw | B/A |
|---|---|---|
| Direct（`gmem` 下仍为 sysmem） | 23 | 0.9992 |
| SW Binning，1 bin | 1255 | 1.0000 |
| SW Binning，2 bin | 27 | 2.0022 |
| HW Viz Binning，3 bin | 825 | 1.0122（逐 draw 无一相同） |
| HW Viz Binning，14 bin | 509 | 1.2690 |

解释：GMEM 下顶点着色器每个 bin 都要再跑一遍。SW binning 没有可见性流，每个 bin 重放全部图元，2 bin 正好翻倍；HW binning 每个 bin 只跑可见的图元，bin 越多重叠越多（3 bin +1%，14 bin +27%）。binning pass（BV）上的仅位置顶点着色看来没有计入：如果计入，HW 3-bin 的比值至少要高出几十个百分点（这是推断，没有直接拆分）。

**结论**：片元侧数量计数器在 sysmem 和 GMEM 下都可信，可以逐 draw 用。Vertex Instructions 计的是 GPU 实际做的顶点工作，GMEM 下等于各 bin 渲染阶段之和，不能跨模式比较；要看 API 层的顶点量，用 sysmem 回放。百分比和周期类计数器随每次回放的时序变化，只适合同一次回放内部做相对比较。

## 2. tile 分析（PIL rendering-stages 对 u_trace）

`gmem` 回放（`n2-gmem` 对 `n3-gmem-ut`，`tiles-n2-vs-n3.txt/.json`）：

| 项目 | 结果 |
|---|---|
| 渲染模式 | 99/99 一致：Direct↔sysmem 19，SW Binning↔tiled 35，HW Viz Binning↔tiled 45 |
| bin 数、bin 尺寸 | 99/99 一致（1、2、3、14 bin） |
| PIL 报出的 bin 数 = u_trace 的 tile（`draw_ib_gmem`）数 | 80/80 个 GMEM pass，共 308 个 bin |
| 每个 bin 的时长 PIL/u_trace | 中位 0.966（0.786–7.95） |
| pass 时长 PIL/u_trace | 按模式合计 0.92–1.05；小 pass 离散大（单个 2304×3840 Direct pass 带 3 个 Blit，PIL 136 µs 对 u_trace 6.6 µs） |
| 每个 tile 的 GMEM Load / Store | 中位 0.961 / 0.991；合计 Load 11878 对 11851 µs，Store 7953 对 7011 µs |
| Binning stage | 45 个 HW pass 都有，时长对 u_trace `binning_ib` 中位 0.959（0.669–1.086） |

**Render stage 在有 GMEM Load 的 bin 里丢失。** 308 个 bin 中，有 GMEM Load stage 的 292 个全部没有 Render stage，没有 Load 的 16 个全部有。丢掉的时间没有记到别的 stage 上，而是留在 bin 时长里成为空白：bin 时长减去各 stage 之和，对 u_trace 同一 tile 的 draw 部分（最后一个 load 结束到第一个 store 开始），中位 0.986（n=138，略去 draw 部分不到 2 µs 的 tile）。合计 PIL Render 731 µs，u_trace draw 部分 18731 µs。RenderDoc 文档里原先预计的是“load 在 Render 区间里，被重复计时”；实测不是重复，而是 Render 整个缺失（文档写那条时本帧还没有 GMEM pass）。

**后果：GMEM 下热点排名不可信。** `stage-attribution.json` 的单元 `gpuTimeUs`（热点排序用它）等于该单元各 stage 之和，因此 GMEM pass 的 draw 时间整段不见：

| 模式（`gmem` 回放） | pass | 单元 gpuTimeUs 合计 | surface 时长合计 |
|---|---|---|---|
| Direct | 19 | 352 | 523 |
| SW Binning | 35 | 1713 | 9285 |
| HW Viz Binning | 45 | 21780 | 33777 |

例如 EID 1319（1280×720，336 draw，SW 1 bin）单元只有 3 µs（Load 1 µs + Store 2 µs），surface 1127 µs；EID 7100（117 draw，HW 3 bin）单元 613 µs，surface 1921 µs，u_trace 1992 µs（其中 draw 部分 1303 µs）。surface 和 bin 的时长本身是对的。

GMEM 下 `--draw-timing` 的逐 draw 时间也对不上：两个有 draw timing 的 14-bin pass，draw 时间之和 113.5、101.6 µs，u_trace 同 pass 的 draw 部分 579.4、52.5 µs。没有查 draw timing 在多 bin 下怎么合并，暂不能用。

**结论**：tile 结构（模式、bin 数和尺寸、每个 bin 和每个 surface 的时长、GMEM Load/Store、Binning）可信；GMEM pass 的 Render stage、单元 gpuTimeUs、热点排名和逐 draw 时间不可信。原因与 Turnip 侧修复见 §6，修复后前三项可信，逐 draw 时间仍不可信。用原驱动时，GMEM pass 的 draw 时间用“bin 时长 − 各 stage 之和”估算，排热点用 surface 时长。sysmem（Direct）pass 不受影响，本帧默认回放 99 个 pass 都是 sysmem，此前 GoW4 热点结论（[gow4-pil-hotspots-20261130](gow4-pil-hotspots-20261130.md)）不受影响。

## 3. 并发 binning

上游 `5529f15f31b`（2026-05-06）起，Turnip 的并发 binning 默认全局关闭（drirc `tu_allow_concurrent_binning` 默认 false，`TU_DEBUG=forcecb` 打开），我们所有 fork 驱动（`04e1d665b27`、父仓引用 `afe120131`、`cd346516b4f`、同步分支）都包含这个提交。`gmem` 回放里 45 个 HW pass 的 u_trace `cbDisableReason` 都是 “globally disabled”，PIL 的 `concurrentBinning` 时间全为 0，两边一致。因此此前所有 Odin3 Turnip 数据（含 KH3、GoW4）都没有跑过并发 binning；[LRZ 选择位记录](a8xx-lrz-selectors-20261202.md)里“旧规避关掉快速清除会丢掉并发 binning”的代价实际上不存在。

`gmem,forcecb`（`n4-gmem-cb` 阶段+计数器，`n5-gmem-cb-ut` u_trace，`c3-gmem-cb` 全量计数器）：

- 渲染模式和 bin 与 `gmem` 相同（HW 45、SW 35、Direct 19）。Render stage 的缺失规律也相同（有 Load 的 290 个 bin 全无 Render，无 Load 的 16 个全有）。
- **并发 binning 确实生效**：u_trace 里没有 `binning_ib`，45 个 HW pass 各有一个 `concurrent_binning_ib`（记录在该 pass 的 `start_render_pass` 之前），合计 4032 µs，其中 892 µs 与上一个 pass 的渲染重叠；`cbDisableReason` 为空。
- **binning 在 PIL 里消失。** 45 个 HW pass 的 Binning stage 全部没有了（`gmem` 时 45 个、合计 2931 µs），`concurrentBinning` 的 start/end 全为 0、stages 为空。PIL 既不报 BR 上的 binning，也不报 BV 上的并发 binning，这约 4 ms 的 BV 工作在 PIL 里看不到。HW pass 的 surface 时长合计 33777 → 32859 µs，bin 合计 30186 → 32440 µs。
- tile 结构其余部分仍与 u_trace 一致（`tiles-n4-vs-n5.txt`）：模式 99/99，bin 数和尺寸一致（2 个 pass PIL 报 2 个 bin、u_trace 有 3 个 tile），每个 bin 时长中位 0.988，Load/Store 中位 1.016/1.056，无 Render 的 bin 的空白对 u_trace draw 部分中位 1.011。
- **一次 GPU 抢占故障。** `n5-gmem-cb-ut`（forcecb 加 u_trace；u_trace 开着时 PIL 拿不到 surface，CLI 把 mode 1 trace 重试了 3 次）在其中一次 trace 时 device lost：GMU “Preemption Fault: cur=2 … next=0”，回放进程 ctx 16 ts 124，BV 忙（`gfx_bv_status 00CC0014`）、BR 空闲（`00880004`）。snapshot（`n5-kgsl_snapshot.bin`，SHA `30d5cf8f…`，gpu-snapshot 库在 `n5-snapshot/`）里 BR 最后一次切出停在 PIL 的“采样点前读 0x7d5”的 `CP_COND_REG_EXEC`（紧跟一个 261 组的 compute dispatch），BV 在一个没抓到的 IB2（`0x4505b1532c`）里。签名与 11-30 的 PIL 抢占故障同类（[专题](turnip-pil-preemption-20261201.md)）；那次的修复是在 BV 空闲（没有并发 binning）时验证的，这次是 BV 在跑并发 binning 时。只出现一次，`n4-gmem-cb`（forcecb，不开 u_trace，1 次 stages trace + 13 次计数器 trace）无故障，未分析根因。
- **逐 draw 计数器全部失效。** `--draw-counters pico` 的 13 个计数器都被整项丢掉（`eventsWithValues` 全 0），回放端日志：SDK 只拿到 6 个 command buffer、2001 个 draw（`gmem` 时 7 个、2932 个），标签错位（`label 6119 at the position of EID 6099`），按标签只对上 941/2932 个 EID；含 HW pass 的 command buffer 丢行最多（EID 6245 起的 807 个 draw 有一轮 0/807，EID 12691 起 422/531）。驱动已含 RenderDoc 文档里“并发 binning 拷贝前加 SYNC_THREADS”的修复（`076322fcde3`，在 `a52d6abf751` 里），问题仍在。Turnip PIL 代码注释写明 BV 只跑并发 binning、未采样的 BV 计数器会让 BV 跑过的执行被丢弃，但这里 BR 的计数器也一起丢了。上游默认不开并发 binning，这条路径此前没有被测过。全量 counters 运行（`c3-gmem-cb`）同样：47 个 Pico 计数器全部无结果（`gmem` 时 13 个有值、34 个无），2639 个 draw 一个值都没有；11 次 drawcall trace 中 9 次 SDK 只见 6 个 command buffer、2001 个 draw，2 次 7 个、2741 个。这组没有 GPU 故障。

## 4. 其它观察

- 记录环：`gmem` 下 531 个 draw 的 command buffer 写了 48639/65536 条 BR 记录（74%，每次采样 45 条），sysmem 下各 command buffer 不超过 21%。GMEM 每个 bin 重复采样，RenderDoc 的“每个 command buffer 最多用一半的环”的上限没有算进这部分；本帧还在环内，draw 更多或 bin 更多的帧可能写满（A830 写满会 device lost）。
- 旧回放驱动 r15（pil-routes-15 `441733ce`，不含 PIL 抢占修复）在 `gmem` 下 PIL trace 时 GPU hang 一次（KGSL “GPU hang detected”，ctx 14 ts 92，`r15-gmem/`、`r15-gmem.dmesg-gpu.txt`，snapshot 已存）。签名是 GPU hang（BR 忙、BV 空闲），不是上面那种 Preemption Fault，原因没有分析；`06c35fb1` 在 `gmem` 下 5 次回放无故障。
- u_trace 回放时 PIL 拿不到 stages（`n3-gmem-ut` 返回码 4），是预期的互斥。

## 5. 证据与设备状态

- 运行目录 `build/validation/gow4-tile-counters-20261202/`：`n1-default`、`n2-gmem`、`n4-gmem-cb`（stages + draw timing + draw counters）；`n3-gmem-ut`、`n5-gmem-cb-ut`（u_trace，约 50 MB / 10 MB，后者因 device lost 只有 4 帧多）；`c1-default`、`c2-gmem`、`c3-gmem-cb`（counters）；`counters-default-vs-gmem.json`、`tiles-n2-vs-n3.{txt,json}`、`tiles-n4-vs-n5.{txt,json}`；各运行的 `.summary`、`.logcat.txt`。故障证据：`r15-gmem/`（含 snapshot）、`r15-gmem.dmesg-gpu.txt`；`n5-kgsl_snapshot.bin`、`n5-gmem-cb-ut.dmesg-gpu.txt`、`n5-dmesg-full.txt`、`n5-snapshot/`（gpu-snapshot 库与报告）。
- 收尾（15:24）：回放 APK `com.picoxr.rdc.arm64` 的 `files/turnip` 装回 r15（`vulkan.ad07xx.so` `441733ce`，适配层 `a40f9b4a`），`debug.mesa.tu.debug`、`debug.mesa.gpu.traces`、`debug.mesa.gpu.tracefile` 为空，`debug.rdoc.turnip_replay` 为 0，cache 里的 utrace 文件已删；KGSL faultcount 本轮 0 → 2（r15 的 GPU hang 与 n5 的抢占故障各一次），两份 snapshot 都已取走。主应用和游戏配置未动，代码未改。

## 6. 修复：GMEM bin 丢 Render stage（Turnip `2500adbae43`，已推送 mesa-mirror）

**原因。** Turnip 把 render pass 的 GMEM Load 录在 `draw_cs` 开头的 GMEM 专用条件块里（`tu_emit_subpass_begin_gmem`），而 Render 的开始、结束标记包在 tile 调用 `draw_cs` 的前后（`tu6_render_tile`）。所以每个有 Load 的 bin 里，标记顺序是 Render 开始 → Load 开始/结束 → Render 结束，Load 嵌在 Render 里。PIL 不支持嵌套 stage，结果是 Load 保留、Render 整个丢失；没有 Load 的 bin 只有 Render 一对标记，所以一直正常。Store 标记在 `draw_cs` 之后的 `tile_store_cs` 里，不嵌套。

**改动**（`codex/shadps4-turnip-upstream-sync` 上的 `2500adbae43`，父提交 `a52d6abf751`，12-03 已推送 tencentmalos/mesa-mirror；7 个文件，+48/−3。验证用的驱动 `f4d81241` 由补丁 `build/turnip-pil/pilrender-1/pilrender.patch` 构建，与提交只差 `tu_pil_scope.cc` 中一行注释）：

- 新函数 `tu_pil_gmem_render_begin()`：在 rendering stages 模式下，把 Render 的开始标记放到 `draw_cs` 的 GMEM 条件块末尾，也就是所有 Load 和 unresolve 之后；同时置 `tu_render_pass_state.pil_render_in_draw_cs`（suspend/resume 合并时取或）。`tu6_render_tile` 看到这个标志就不再自己发 Render 开始标记，结束标记不变。
- sysmem 和 binning 执行 `draw_cs` 时会跳过这个条件块，所以 sysmem 与 Binning 不受影响。逐 draw 计数器模式（`pil_stages` 为假）本来就不发 Load 标记，这次也不改。
- GMEM resolve 之后在 `tile_store_cs` 里的重新载入，不再单独发 Load 标记，否则它会嵌在 Store 里。本帧没有这种情况。
- `TU_DEBUG=pilnestedloads` 恢复旧顺序，开启时打一条日志。

**验证**：驱动 `f4d81241`，同一份 RDC，`gmem` 回放，以 u_trace `n3-gmem-ut` 为参照；数据见 `tiles-p1-vs-n3.txt`、`tiles-p2-vs-n3.txt` 和 `scripts/unit_time.py`。

| 项目 | 修复前 `n2-gmem` | 修复后 `p1-gmem` | 开 `pilnestedloads`（`p2-gmem-nested`） |
|---|---|---|---|
| 有 Render stage 的 bin | 16/308 | 308/308（其中 113 个 0 µs） | 16/308 |
| PIL Render 合计 / u_trace draw 部分 | 731 / 18731 µs | 17577 / 18731 µs | — |
| 逐 bin Render / u_trace draw 部分（u_trace > 20 µs，n=128） | 中位 0 | 中位 0.963（0.147–1.557） | 中位 0 |
| 单元 gpuTimeUs / surface 时长，SW Binning | 0.184 | 0.905 | 0.185 |
| 单元 gpuTimeUs / surface 时长，HW Viz Binning | 0.645 | 0.948 | 0.642 |
| EID 1319（SW 1 bin，336 draw）单元 / surface | 3 / 1127 µs | 1087 / 1137 µs | 2 / 1111 µs |
| EID 7100（HW 3 bin，117 draw）单元 / surface | 613 / 1921 µs | 1877 / 1892 µs | 576 / 1889 µs |

- 113 个 0 µs 的 Render，u_trace 里对应的 draw 部分中位 0.21 µs（最大 1.25 µs），低于 PIL 的 1 µs 时间分辨率。
- Load、Store、bin、surface 时长和 Binning 仍与 u_trace 一致：逐 bin Load 中位 0.972、Store 0.989、bin 0.967。
- 修复后 GMEM pass 进入热点前列：EID 8769 和 7100（都是 HW 3 bin）排第 6、7，修复前它们不在前 14。
- 默认（sysmem）回放 `p3-default` 与修复前的 `n1-default` 一致，单元 / surface 都是 0.927。stages 附带的数量计数器与修复前相同。
- 三次回放 KGSL faultcount 都没变（保持 2）。

**当时未解决（12-03 续，见 §7、§8）：**

- GMEM 下 `--draw-timing` 的逐 draw 时间之和（`serialisedSumUs`）与 u_trace 的 draw 部分对不上：3-bin pass 为 0.64–0.73，两个 14-bin pass 为 0.20 和 2.29，SW 1-bin pass（EID 1319）为 2.0。当时写的“取决于 draw 边界标记”是错的：`--draw-timing` 用的是 Vulkan timestamp 查询，不经过 PIL 标记，原因见 §7。
- `gmem,forcecb` 没有用新驱动复测。该模式还有 Binning 丢失、计数器全部丢弃和抢占故障三个问题（前两个见 §8）。

收尾（18:50）：回放 APK 的 `files/turnip` 装回 r15（`441733ce`），`debug.mesa.tu.debug`、`debug.mesa.gpu.traces` 为空，`debug.rdoc.turnip_replay` 为 0；修复驱动的安装目录保留在 `build/validation/pil-counters-odin3-20261130/turnip-files-pilrender-1/`。Turnip 改动当时在子仓工作区，12-03 提交为 `2500adbae43` 并推送。

## 7. 修复：GMEM 下逐 draw 时间只记最后一个 bin（12-03，Turnip `556a22fbab6`，已推送 mesa-mirror）

**原因。** `--draw-timing` 不走 PIL：RenderDoc 另做一次回放，在每个 action 前写一个 `TOP_OF_PIPE` timestamp、后写一个 `BOTTOM_OF_PIPE` timestamp（Turnip 在后者前加 WFI），取差值作为 GPU Duration（`vk_counters.cpp` 的 `VulkanGPUTimerCallback`）。Turnip 在 render pass 内把 timestamp 写进 `draw_cs`（`tu_CmdWriteTimestamp2`），GMEM 下每个 bin 都执行一遍，查询保留最后一个 bin 写的值；Turnip 注释说 Qualcomm 驱动也是这样。所以 GMEM 下一个 draw 的时间只是它在最后一个 bin 里的时间，HW binning 时在最后一个 bin 不可见的 draw 只剩约 0.8 µs 的固定开销（`TU_DEBUG=piltslastbin` 回放 `t2-gmem-lastbin` 里单 draw pass 都是 0.8 µs）。

**改动**（`codex/shadps4-turnip-upstream-sync` 上的 `556a22fbab6`，父提交 `2500adbae43`，12-03 晚已推送 tencentmalos/mesa-mirror，单独编译通过；当时的补丁 `build/turnip-pil/pilts-3/pilts.patch`，驱动 `b391ede4`；这部分在最终补丁 `build/turnip-pil/pilcb-5/pilcb.patch` 里未变）：

- 只在加载 PIL 的回放里生效：RenderDoc CLI 的 `--profiling` 会给 `debug.mesa.tu.debug` 加 `pil_readback`，Turnip 这时才有 `pil_scope`。只处理主 command buffer 自己在 render pass 里写的、不跨 suspend/resume 的 timestamp；secondary 和 suspend/resume 的 pass 照旧。
- `draw_cs` 里 GMEM 下只把当前 bin 的时间写进查询槽新增的 `bin` 字段（和原来一样只有一条 `CP_REG_TO_MEM`），sysmem 下照原样写结果，binning pass 不写。
- tile 循环前把结果设为 pass 起点；每个 bin 开始前把 `bin` 字段设为 bin 起点，bin 结束后结果 += `bin` − bin 起点。两个 timestamp 之差就是它们之间的时间按 bin 求和；被 IB2 提前返回（最后一个可见 draw 之后）跳过的 timestamp，这个 bin 贡献 0。这些簿记都在两个 timestamp 之间的区间以外。
- `TU_DEBUG=piltslastbin` 恢复旧行为，开启时打一条日志。
- 第一版（驱动 `b2e59a2f`，回放 `t1-gmem-ts`）把累加直接放在 `draw_cs` 里紧跟 timestamp，`CP_MEM_TO_MEM` 和等待写入落进了区间，每个 draw 每个 bin 多约 2 µs，14-bin pass 被开销淹没，所以改成上面的做法（驱动 `50994273` 起）。

**验证。** `analyze counters --counters 1 --profiling`（每个 action 的 GPU Duration），`gmem` 下分别用修复（`t4-gmem-ts2`）和 `piltslastbin`（`t2-gmem-lastbin`），默认 sysmem（`t3-default`）作逐 draw 参照，u_trace `n3-gmem-ut` 作每个 pass 的 draw 部分参照（`draw_timing_runs.py`）：

| | 旧行为（最后一个 bin） | 修复（按 bin 求和） | sysmem 回放 |
|---|---|---|---|
| 31 个多 bin GMEM pass：合计 / u_trace draw 部分 | 0.43 | 2.16 | 1.25 |
| 同上：逐 draw 与 sysmem 的相关系数（每 pass 一个，中位） | 0.22 | 0.88 | — |
| 12 个单 bin GMEM pass：合计 / u_trace | 1.96 | 2.01 | 1.97 |
| 同上：逐 draw 相关系数中位 | 0.97 | 0.97 | — |
| EID 12881（14 bin，98 draw，u_trace 579 µs）：合计，相关 | 113.6 µs，0.01 | 2261.9 µs，0.97 | 1116.8 µs |
| EID 8769（HW 3 bin，332 draw，u_trace 1287 µs）：合计，相关 | 946 µs，0.41 | 4248 µs，0.90 | 2974 µs |

- 合计大于实际时间是串行化本身（每个 draw 之后 WFI），sysmem 下也一样，所以逐 draw 时间仍只用于 pass 内排序。
- 例外：14 个 bin、draw 都很小的 pass（38 个 draw 合计 30–100 µs），合计是 u_trace 的 7–23 倍，逐 draw 相关系数约 0：每个 draw 在每个 bin 都有约 1 µs 的固定开销（WFI 和 CP 处理 draw 状态）。这类 pass 在 sysmem 下同样被开销主导（比值 2.3–8.9），排序没有意义。
- `stages --draw-timing --draw-counters pico`（`p4-gmem-ts`）：热点 GMEM pass 的 `serialisedSumUs` 对 u_trace draw 部分为 2.0–3.8（EID 13565 为 6.2），SW 1-bin pass 2.0。其它结果不变：308/308 bin 有 Render，单元/surface HW 0.948、SW 0.904，13 个计数器 2639 个 draw 都有值。
- 默认回放 `p9-default`（最终驱动）与修复前 `p3-default` 相同：549/550 单元有 stage，单元/surface 0.927，stage 总时间差 0.07%。

## 8. 修复：并发 binning 下 PIL 丢 Binning、整个 command buffer 和逐 draw 计数器（12-03，Turnip `5d5be25add0`、RenderDoc `3267143ad`，均已推送）

Turnip 提交 `5d5be25add0`（`codex/shadps4-turnip-upstream-sync`，父提交 `556a22fbab6`，即 §7，12-03 晚已推送 tencentmalos/mesa-mirror），树与测试用的补丁相同：最终驱动 `f3bcd2d1`，补丁 `build/turnip-pil/pilcb-6/pilcb.patch`（SHA-256 `ee28acc8…`，`2500adbae43` 之上，连同 §7 共 8 个文件 +277/−14），安装目录 `build/validation/pil-counters-odin3-20261130/turnip-files-pilcb-6/`；它与下午的 `95359d94`（`pilcb-5`）只差 §8.4 那一处。RenderDoc 侧的改动见 §8.4。上午的做法（PIL 跟踪时改成串行 binning，驱动 `b391ede4`，`TU_DEBUG=pilcb`）已撤掉：现在 PIL 跟踪不改变 binning 方式，报告的是 BV 上真实的并发 binning。

### 8.1 原因

用只含 §7 的驱动复测（`p5-gmem-cb`，驱动 `50994273`）问题照旧：没有 Binning stage 和 concurrentBinning，stages 帧里一个 command buffer 的 stage 整体缺失（479/550 单元有 stage），13 个计数器全部丢弃。有两个独立的原因。

**BV 的 scope 没有结束，整个 command buffer 的结果被丢掉。** PIL 的 scope 在 command buffer 开头启动、末尾结束，SDK 路径两处都用提交时才决定的线程选择（`tu7_set_thread_both_patchpoint`）：后面还有并发 binning 的 pass 就让 BR、BV 都执行，否则只让 BR 执行。开头的那处后面有并发 binning pass，BV 启动了 scope；末尾那处后面没有，BV 不执行结束。诊断版驱动（`467ed13f`，回放 `d1-gmem-cb`）在读回时打印的状态：

```
submit 448 rows 10: BR count 11668 ended 1 | BV count 4294967295 ended 0 first 00000008
```

BV 的记录数停在初始的 `UINT32_MAX`，`pack_v33()` 认为这次执行无效，把它的结果全部丢弃，PIL 把这个 command buffer 报成 “Pre-recorded (non-instrumented)”。受影响的是第一个 pass 就在 BV 上做 binning 的 command buffer：stages 回放里 EID 6245 起 34 个 surface 的那个，计数器回放里 807 个 draw 的那个（每轮 0/807 行）。此前写的“SDK 丢行”“PIL 不认 BV 记录”都是这一条造成的。

**BV 上没有 surface，PIL 没处放 BV 的 stage。** `libQProfilerInterface.so`（SHA-256 `cb559f02…`）按“标记缓冲类型”分开保存解析结果，共 5 种类型，每种一套 command buffer、surface、draw、bin 列表（`sub_19D6D4` 里按 `544 + 264 × 类型` 取）。类型由每条流开头的 `{5, 6, submission, 33, 类型, 1}` 标记选定（`sub_19C384`，超过 4 报 “Received an invalid marker buffer type”）；`pack_v33()` 本来就给 BR 流写类型 0、BV 流写类型 1。一个 command buffer 解析完后，PIL 把类型 0 的第 n 个 surface 和类型 1 的第 n 个 surface 配对，类型 1 surface 的 stage 成为类型 0 surface 的 `concurrentBinningData`，没有 stage 就留空。Turnip 只在 BR 上发 surface 包，BV 流里的 Binning stage 没有所属 surface。系统驱动（`vulkan.adreno.so` 512.800.72，SHA-256 `aee38d33…`）也写同样的类型 6 标记，三条流分别是 0、1、2；库里没有类型 19 的标记。此前写的“Turnip 在 BV 上没有这类标记”是错的，缺的是 surface。

上午在 `pack_v33()` 里另加一条类型标记的尝试（驱动 `d2f00822`，回放 `c1-gmem-cb`）让 PIL 解析时 SIGSEGV，已撤回。

### 8.2 改动

只在实例允许并发 binning 时生效（`TU_DEBUG=forcecb`；上游默认不允许，这时 BV 没有可记录的东西，代码路径与之前完全相同）：

- **两个 pipe 都执行每个 command buffer 的 scope 启动和结束**，不再用提交时的线程选择。
- **结束改成串行**：先 `CP_THREAD_CONTROL` 带 `SYNC_THREADS` 同步两个 pipe（KGSL 在切页表前后也这样用），BV 单独排空自己的记录流，再同步一次，然后 BR 排空自己的流并停掉两个 pipe 共用的 producer（`0x754`、`0x7d5`）。BV 不写这两个寄存器。
- **每个 surface 也发给 BV**：`tu_pil_surface()` 用 `THREAD_BOTH` 把同一个 surface 包分别发给 BR 和 BV，顺序相同，不管这个 pass 最后是否在 BV 上 binning，这样 PIL 的按序配对成立。`TU_DEBUG=pilnobvsurfaces` 只在 BR 上发 surface，用于对照，开启时打一条日志。
- **BV 的 surface 只在 rendering stages trace 里发**（`pilcb-6`）：drawcall trace 只用 BR 流生成行，BV surface 没有用处，而且会让 PIL 丢掉整个 command buffer，见 §8.4。

中间版（驱动 `bba0d6f1`，回放 `d2-gmem-cb`）只同步一次、让两个 pipe 同时结束，GPU 挂死：KGSL “gpu timeout ctx 20 ts 72”，BV 忙（`gfx_bv_status 00CC0014`）、BR 空闲，faultcount 2 → 3。snapshot（`d2-kgsl_snapshot.bin`，SHA-256 `86856f73…`，gpu-snapshot 库在 `build/gpu-snapshot/d2-pilcb3/`）里 BV 的取指停在上一个 command buffer 的读回 IB 末尾，BR 已经进入下一个 command buffer 的开头。与“BR 停掉 producer 时 BV 还在排空”相符，但没有直接证据；改成串行后同样的回放不再挂死（下面 6 次 forcecb 回放）。

### 8.3 stages 结果（`gmem,forcecb`，最终驱动）

| 回放 | 单元有 stage | BR 上的 Binning stage | 有 concurrentBinning 的 surface | 说明 |
|---|---|---|---|---|
| `p5-gmem-cb`（修复前） | 479/550 | 0 | 0 | 一个 command buffer 整体缺失 |
| `e1-gmem-cb` | 549/550 | 0 | 45（全部 HW pass） | 每个都有一个 BV 上的 Binning stage |
| `e6-gmem-cb-full`（加 `--draw-timing --draw-counters pico`） | 549/550 | 0 | 45 | 同上 |
| `e5-gmem-cb-nobvsurf`（`pilnobvsurfaces`） | 549/550 | 0 | 0 | BV 的 stage 没有归属，command buffer 不再缺失 |
| `e2-gmem`（串行 binning） | 549/550 | 45 | 0 | 与修复前相同 |
| `e3-default`（sysmem） | 549/550 | 0 | 0 | 与修复前相同 |

与 u_trace（`n5-gmem-cb-ut`，同样的标志，另一次回放）对比（`tiles-e1-vs-n5.txt`）：

- 45 个有 `concurrent_binning_ib` 的 pass 正好是 PIL 有 concurrentBinning 的 45 个。时长比（PIL / u_trace）中位 0.86，范围 0.66–1.06，合计 3554 µs 对 4032 µs。
- 时序关系一致：PIL 里 45 个并发 binning 中有 6 个与更早 pass 的渲染在时间上重叠，u_trace 里同样是 6 个；binning 结束到本 pass 第一个 stage 开始的间隔，PIL 中位 5 µs（4–735），u_trace 4.1 µs（3.6–781）。
- 其它 tile 数据不变：308/308 bin 有 Render，每 bin 时长比中位 0.933，surface 时长比中位 0.847，模式和 bin 数全部一致。
- `e2-gmem` 对 `n3-gmem-ut`：BR 上的 Binning stage 对 `binning_ib` 中位 0.972，每 bin 0.965，与修复前一致。

### 8.4 计数器（drawcall trace）：RenderDoc 按标签归属

**为什么缺行。** 修好 command buffer 丢失之后，`analyze counters`（`d4-counters-gmem-cb`、`d5-counters1-gmem-cb`）和 `e6` 的 `--draw-counters` 仍然把 13 个计数器全部丢弃：

- PIL 返回 2741 行，期望 2932 行（7 个 command buffer）：946/949、740/807、92/104、422/531，其余齐全。
- 导出 Turnip 交给 PIL 的 v33 结果（`TU_PIL_DUMP`，`d5-pildump/`，用 `scripts/v33_streams.py` 解码）：BR 流里每个 draw 都有 Begin 记录，但只有 946、740、92、422 个 draw 有 Render 阶段的 Draw 记录，正好等于 PIL 返回的行数。缺的 3、67、12、109 个 draw 只有 binning 阶段的 Draw 记录，在 BV 流里。Draw 记录是 draw 在管线里完成时由硬件采样产生的；这些 draw 在所有 bin 里都被可见性流剔除，BR 上没有执行。
- 串行 binning（`d6-counters1-gmem`，`d6-pildump/`）时同样这些 draw 在 BR 上也没有 Render 阶段的 Draw 记录，但 binning 在 BR 上，binning 阶段的 Draw 记录在 BR 流里，PIL 给出全部 2932 行。
- PIL 生成结果行时只读类型 0（BR）的列表（`sub_164D90`，日志 “Processing %zu drawcalls in commandBuffer”）；类型 1 的 draw 汇总后留在类型 1 自己的列表里（`sub_1A14C0`）。所以只在 BV 上执行过的 draw 没有行。
- RenderDoc 这边（`renderdoc/driver/ihv/qcom/SwanPILResults.h` 的 `Evaluate`）按位置把行对到期望的 EID，再用标签核对；第一处缺行之后标签全部错位（`label 6119 at the position of EID 6099`），整帧作废。

数据本身没有丢：并发 binning 下这 191 个 draw 确实没有在 BR 上执行。2741 行每一行都带 `QProfilerDrawcallID` 标签，所以改的是 RenderDoc 的归属方式。

**RenderDoc 改动**（`C:\workspace\renderdoc_for_pico`，`feature/fangfang/pil_test`；先合入 `origin/main` `744a84fb7`（合并提交 `d2a00bd8f`），之后三个提交：`3ec62445a`（adb 路径）、`a4b04879b`（合并前的本地改动：stages trace 空结果重试、counters/stages 的 `--plan`、`renderdoc-profile.py stages-diff`）、`3267143ad`（下面的按标签归属），12-03 晚已推送 code.byted.org `pico/renderdoc-for-pico`，代码与设备上测的构建逐文件相同；详细记录在该仓库 `docs/odin3-turnip-pil-gow4.md` 末节）：

- `SwanPILResults::allowMissingRows`：带标签的帧里，一行按标签在自己的 command buffer 里从上一个匹配位置往后找事件，跳过的事件没有行、不出值。标签仍要按录制顺序出现；乱序、重复、别的 command buffer 的标签、类型不符、指标不全照旧使整帧作废。无标签的帧和多次提交的 command buffer 仍是严格的按位置匹配。
- 只在 Turnip 上打开（Swan 测试路径不变）。有缺行时加一条回放告警 `Turnip PIL: no row for N of M events ...`，主机在 `messages.json` 里能看到。
- 单元测试 `SwanPILResults_tests.cpp` 新增 8 个 section；独立编译运行 80 个断言通过，关掉按标签查找的负对照 4 个断言失败。
- 合入主干后回放特性等级改为 8（主干占了 5、6，分支原来的 5、6 改为 7、8），主机 `renderdoccmd`（`dd0049f8…`）和回放 APK（`a628747c…`，build `d2a00bd8f`）一起重新构建，APK 覆盖安装到 Odin3（同一签名），原 APK 备份在 `rdoc-build/backup/com.picoxr.rdc.arm64-1e94b634.apk`。
- 合并后另修一处：主干把 `--adb` 的默认值改成 RenderDoc 自己用的 adb（`AdbPath()`），分支的 `AdbToFile()` 还直接用空的 `o.adb`，`analyze turnip --install` 报 `Cannot launch child`。

**驱动侧又发现一处（`pilcb-6`）。** 用 `pilcb-5` 跑全部 Pico 计数器（`f2-counters-gmem-cb`），9 个计数器有 2448 个 draw 的值，另外 4 个（Fragment Instructions、Fragment ALU Instructions(Full)、ALU / Fragment、% Instruction Cache Miss）只有 2079 个，少了 531-draw command buffer 的 422 行。这 4 个指标的 trace 里 PIL 报 “Invalid packet data type” 和 “Failed to parse SCOPE buffer”，丢掉整个 command buffer。导出这两种指标的 v33 结果（`g-pildump-6000019/`、`g-pildump-6000021/`，`scripts/v33_counts.py`）：Fragment Instructions 每次采样 40 条记录，BR 流 50349 条；这时 BV 流里一个 surface 包（9 对数据）丢了几对（两次导出都是 16、13 + 1 对，应为 18），位置在 BR 逐 draw 采样期间。改用 `TU_DEBUG=pilnobvsurfaces` 同一指标（`g2-m21-gmem-cb-nobvsurf`）2741 行齐全，没有解析失败。drawcall trace 里 PIL 只用 BR 流生成行，BV 的 surface 包没有用处，所以 `pilcb-6` 只在 rendering stages trace 里给 BV 发 surface。BV 流为什么丢数据对（BR 采样时 BV 写 always-write 邮箱被打断？）没有查清；stages trace 每次采样的记录少，`h2` 没有出现。

**结果**（GoW4 标题菜单 RDC，回放 APK 与主机均为 `d2a00bd8f` 加本地改动）：

| 回放 | 驱动 | 有值的计数器 | 有值的 draw | 说明 |
|---|---|---|---|---|
| `f1-counters1-gmem-cb`（Fragments Shaded） | `95359d94` | 1 | 2448 | 没有行的 191 个 draw 在 `gmem` 回放里 Fragments Shaded 全是 0；共有的 2448 个里 2375 个逐个相等，合计差 0.007% |
| `f2-counters-gmem-cb`（全部 Pico） | `95359d94` | 13 | 9 项 2448，4 项 2079 | 见上 |
| `h1-counters-gmem-cb`（全部 Pico） | `f3bcd2d1` | 13 | 13 项都是 2448 | 一条告警 “no row for 191 of 2932 events”，没有解析失败 |
| `f3-counters-gmem`、`h3-counters-gmem` | 两版 | 13 | 2639 | 与合并前 `e4` 一致，没有缺行告警 |
| `f4-counters-default` | `95359d94` | 13 | 2639 | 没有缺行告警 |
| `f5-stages-gmem-cb`、`h2-stages-gmem-cb` | 两版 | — | — | 549/550 单元有 stage，45 个 HW pass 有 BV 上的 Binning stage；`h2` 对 `n5` 中位 0.90，合计 3568 对 4032 µs（`tiles-h2-vs-n5.txt`）；122 个 surface 里 114 个带主干新加的 `events` |
| `h4-stages-default` | `f3bcd2d1` | — | — | 549/550，与修复前相同 |

`h1` 对 `f3`（同一批 2448 个 draw，`scripts/cb_counters_compare.py`）：Fragments Shaded、Fragment Instructions、三项 ALU/EFU 指令、ALU / Fragment、EFU / Fragment 合计差不到 0.01%，逐 draw（值 > 1000 的 draw）相对差中位 0、p99 ≤0.6%；Average Polygon Area 差 0.9%。Vertex Instructions 只有 0.70 倍：binning 的顶点着色在 BV 上，PIL 的行只算 BR 上渲染时的那一遍；被剔除的 191 个 draw 在串行 binning 下有顶点指令（占合计 3.1%），并发 binning 下没有行。所以顶点侧计数量不能在并发与串行 binning 之间比较；百分比类照旧只在同一次回放内可比。

代价：有缺行的 trace 等不到期望行数，每个指标的轮询要等满 3 秒无新数据才结束，13 个指标的回放从 4 分 00 秒变成 4 分 40 秒。

### 8.5 稳定性

最终驱动和上一版（`9ca4ce9a`：并发 binning 的路径相同，另带诊断日志和一个多余的守卫字，不允许并发 binning 时也让 BV 参与 scope）在 `gmem,forcecb` 下共 6 次回放（3 次 stages、2 次 counters、1 次 stages + draw timing + 13 次计数器 trace）无故障；`gmem` 3 次（其中 2 次用最终驱动）、默认 1 次无故障。KGSL faultcount 保持 3（原来的 2 加上 §8.2 中间版那一次）。晚上 RenderDoc 换成新构建后又跑了 12 次，全部无故障：`95359d94` 下 forcecb 6 次（`f1`、`f2`、`f5`、`g-dump-6000019`、`g-dump-6000021`、`g2-m21-gmem-cb-nobvsurf`），`gmem` 和默认各 1 次（`f3`、`f4`）；`f3bcd2d1` 下 forcecb 2 次（`h1`、`h2`），`gmem` 和默认各 1 次（`h3`、`h4`）。faultcount 仍为 3。没有在 RB0 抢占压力下测并发 binning；12-02 `n5` 那次抢占故障（forcecb + u_trace，BV 忙）没有重测。

### 8.6 证据与收尾

- 回放目录（`build/validation/gow4-tile-counters-20261202/`）：`d1-gmem-cb`（诊断）、`d2-gmem-cb`（挂死，另有 `d2-dmesg-gpu.txt`、`d2-kgsl_snapshot.bin`）、`d3-gmem-cb`、`d4-counters-gmem-cb`、`d5-counters1-gmem-cb`、`d6-counters1-gmem`（上一版 `9ca4ce9a`），`e1`–`e6`（`95359d94`，旧 RenderDoc），`f1`–`f5`、`g-dump-*`、`g2-*`（`95359d94`，新 RenderDoc），`h1`–`h4`（`f3bcd2d1`，新 RenderDoc）；`tiles-d3-vs-n5.*`、`tiles-e1-vs-n5.*`、`tiles-e2-vs-n3.*`、`tiles-h2-vs-n5.txt`；v33 导出 `c1-pildump/`、`c2-pildump/`、`d5-pildump/`、`d6-pildump/`、`g-pildump-6000019/`、`g-pildump-6000021/`；RenderDoc 构建日志与原回放 APK 备份 `rdoc-build/`。
- 脚本：`scripts/cb_eval.py`（每次回放的 surface 模式、Binning stage、concurrentBinning 统计）、`scripts/v33_streams.py`（解码 v33 导出：每条流的类型、surface、阶段标记、逐 draw 记录）、`scripts/v33_counts.py`（每个结果两条流的记录数）、`scripts/cb_counters_compare.py`（两次 counters 运行逐计数器比较有值的 draw 和合计）。
- 逆向导出：`qprofiler-re/`（`libQProfilerInterface.so` 的伪代码）、`qgl-re/`（系统驱动）。
- 各版驱动：`build/turnip-pil/pilcb-1`（`d2f00822`，错误的类型标记）、`pilcb-2`（`467ed13f`，诊断）、`pilcb-3`（`bba0d6f1`，挂死）、`pilcb-4`（`9ca4ce9a`）、`pilcb-5`（`95359d94`）、`pilcb-6`（`f3bcd2d1`，最终）。
- 收尾（16:50，同 15:50 那次一样）：回放 APK 现在是新构建 `d2a00bd8f`（特性等级 8，要配本机 `C:\workspace\renderdoc_for_pico\x64\Release\renderdoccmd.exe` 使用，旧主机连不上），`files/turnip` 装回 r15（`441733ce`，`restore-r15-install-5`），调试属性为空，`debug.rdoc.turnip_replay` 为 0，设备上的 v33 导出目录已删，faultcount 3。之后 Turnip 提交为 `556a22fbab6`、`5d5be25add0`，RenderDoc 提交为 `3ec62445a`、`a4b04879b`、`3267143ad`，都已推送；父仓子模块引用随后推进到 `5d5be25add0`（`.gitmodules` 分支改为 `codex/shadps4-turnip-upstream-sync`）。
- 下午收尾（15:50）：回放 APK 的 `files/turnip` 装回 r15（`441733ce`，`restore-r15-install-4`），`debug.mesa.tu.debug`、`debug.mesa.tu.pil.dump`、`debug.mesa.gpu.traces` 为空，`debug.rdoc.turnip_replay` 为 0，设备上的 v33 导出目录已删，faultcount 3，snapshot 已取走。Turnip 改动在子仓工作区，未提交；父仓子模块引用未改。
