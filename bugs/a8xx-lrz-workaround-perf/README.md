# A8XX LRZ 规避的性能问题（待专项处理）

状态：**处理中**。2026-12-01 用户指出，Turnip fork 现在对 A8XX LRZ 的规避会带来性能问题，需要换一种机制。本文记录现状、代价的来源和后续方向。

**2026-12-02 进展**（[记录](../../docs/validation/android-native-host/a8xx-lrz-selectors-20261202.md)）：
- 同步分支本地提交 `b9ce4a0a84d` 撤掉 `04e1d665b27`，A8XX 重新打开快速清除。GoW4 回放无差别、无故障（这个画面几乎全是 sysmem）。
- 发现并修复（`a52d6abf751`）：LRZ 的 BV/BR 当前缓冲选择位放在图像内存里，硬件不初始化。复用内存的深度图两者可能不一致，开并发 binning 后 LRZ 用错缓冲、剔掉不该剔的 draw。旧规避关了并发 binning，所以以前不出现。
- 同一提交修正 `tu_lrz_before_sysmem_br` 写死的 A7XX 偏移。
- u_trace 的 lrzStatus 全是 DISABLED 是诊断读法问题（读得早、只读 buffer[0]、A8XX 方向编码相反），不是 LRZ 被关。
- KH3 复测（同日，APK `7b34b98b`，驱动 `06c35fb1` = 干净的 `a52d6abf751`）：两次冷启动进玩具总动员，合计约 22 分钟，无 GPU 故障、无崩溃、画面正常。u_trace 显示 KH3 的 433 万个 pass 里 98.8% 是 sysmem，219 万个 sysmem pass 用 LRZ，`slow_clear_lrz` 为 0，即快速清除被大量使用；GMEM pass 全部 "hw binning disabled"，整局没有并发 binning，选择位修复在 KH3 里用不到。原始崩溃签名未知，不能断定覆盖了同一情形。
- 两个提交同日已推送 mesa-mirror。2026-12-03 父仓子模块引用推进到含这两个提交的 `5d5be25add0`：此后从源码构建的 shadPS4 APK 默认打开 A8XX LRZ 快速清除、初始化选择位。
- KH3 没有并发 binning 的原因见[记录 §4.1](../../docs/validation/android-native-host/a8xx-lrz-selectors-20261202.md)：pass 普遍很小（约 90% 是游戏自己换目标），autotune 几乎全选 sysmem；GMEM pass 只占 1 个 bin，上游不开硬件 binning；主 G-buffer 被 stream submit 等切开，关掉 stream submit 后仍是 sysmem。要在 KH3 里产生并发 binning，可试 `debug.mesa.tu.autotune.flags=big_gmem`。
- 待做：在开并发 binning 的场景验证选择位修复；`tu_lrz_before_sysmem_br` 路径。

## 1. 现有规避

都在 Turnip fork（`tencentmalos/mesa-mirror`，当前同步分支 `codex/shadps4-turnip-upstream-sync`）：

| 提交 | 内容 | 默认 |
|---|---|---|
| `04e1d665b27`（2026-10-09，经 `malos/main` 合入 `8724e42d30b`） | A8XX 上关闭 LRZ 快速清除，`TU_DEBUG=lrzfc` 才打开 | **默认生效** |
| `fa9873b2cab`（2026-10-09） | render pass 里发出过 LRZ 读改写（`GRAS_SC_BIN_CNTL.force_lrz_dis` 或关 LRZ 写）时关闭并发 binning | **默认生效** |
| `d39dca430ca`（2026-10-16） | `TU_DEBUG=lrznoreuse`：载入深度的 pass 不沿用上一个 pass 的 LRZ 状态 | 诊断开关，默认关 |

**来源**：据用户（2026-12-01）说明，`04e1d665b27` 是为**王国之心 III（KH3，CUSA15072）的崩溃**加的。

仓库里没有这次崩溃的记录：提交说明和合并说明都没写，[KH3 问题汇总](../kh3-cusa15072/README.md)里也没有对应条目，具体的崩溃签名、设备和复现方法都没留下。能对上的只有时间：
- 该提交是 2026-10-09 合入的，正是 KH3 开始在 Odin3（A830）上运行的时候；
- 汇总表 #8 写到"合并版（含 LRZ 修复）过 loading"。

所以设备很可能是 Odin3，复现场景可能在片头或 loading 附近，但都没有核实。后续处理要先在 KH3 上把这次崩溃复现出来，并保存签名。

## 2. 代价来自哪里

上游 Turnip 的 `tu7_emit_concurrent_binning_start` 有一条：

> LRZ can only be cleared via fast clear in BV. Disable CB if we can't use it.

即 render pass 有 LRZ 深度视图而快速清除不可用时，关闭并发 binning（原因字符串 "LRZ fast clear disabled"）。

fork 在 A8XX 上默认关掉快速清除，所以**所有带 LRZ 深度视图的 render pass 都失去并发 binning**：BV 不能提前做 binning，只能由 BR 串行完成。

此外：
- 没有快速清除后，LRZ 清除走普通清除路径，而不是只写 flag 位；
- `fa9873b2cab` 在 LRZ 读改写的 pass 里也关并发 binning。

已有的旁证（KH3，[gnm/kh3-gnmrhi-emulation.md](../../docs/gnm/kh3-gnmrhi-emulation.md) §3.1、§3.3）：
- 记录过"带深度的 pass 已经没有并发 binning"，原因正是上面这条。
- 当时 `nolrz`（整个关掉 LRZ）的五轮录像帧数不低于开 LRZ 的。但场景没有严格对齐，只能说明没有明显变慢。

**还没有直接的性能对照数据**：同场景下"fork 默认"与"`TU_DEBUG=lrzfc`"的帧时间和 GPU 时间都没测过。用户指出的性能问题，需要在专项里用这组对照量化。

## 3. 与上游的关系

2026-12-01 的上游同步（[turnip-upstream-review-20261201.md](../../docs/validation/android-native-host/turnip-upstream-review-20261201.md)）带进了：

- **`2ce86eedc5d` tu/lrz: Fix partial LRZ fast-clear on A8XX**：A8XX 每个 LRZ slice 有独立的快速清除位（每 128 字节 1 位，slice 补齐到 256 位，层补齐到 512 位）。原实现在 flag RAM 不够时清错了 slice；修复后放不下的 slice 不使用 flag。
- **`e1852a339be`**：A8XX 的 LRZ pitch 对齐由 64 改为 32。
- 上游已有的另一条关闭并发 binning 的条件 "partial LRZ fast clear"：flag RAM 只覆盖一部分时，未覆盖部分要由 BR 用 blit 清。

如果 KH3 当初的崩溃正是这个"分区快速清除清错"引起的，那么同步之后可以重新打开快速清除，代价随之消失。但崩溃签名没有留下，现在无法确认二者是同一个问题。上游修复的说明里，症状是 "Conan Exiles" 渲染出错，没有提到崩溃。

KH3 的闪黑（[bugs/kh3-cusa15072](../kh3-cusa15072/README.md)、[gnm/kh3-gnmrhi-emulation.md](../../docs/gnm/kh3-gnmrhi-emulation.md) §3.1）与 LRZ 有关：
- LRZ 开着时，9 轮 37486 帧里确认 8 次；
- 关掉 LRZ 后，5 轮 27039 帧里 0 次。

那组数据是在快速清除已经关闭的前提下测的，所以 KH3 闪黑和快速清除无关，是另一个 LRZ 问题（怀疑 LOAD 深度时沿用了过期的 LRZ 状态，对应 `lrznoreuse`）。

## 4. 后续方向

1. **复现 KH3 原始崩溃**：用 10-09 之前的 Turnip（`04e1d665b27` 之前的 `codex/shadps4-xr-turnip`），或者在当前驱动上设 `TU_DEBUG=lrzfc`，在 Odin3 上跑 KH3 的片头 / loading / 场景，保存 KGSL snapshot、dmesg 和崩溃签名，补进 [KH3 问题汇总](../kh3-cusa15072/README.md)。
2. **验证上游修复是否覆盖它**：在同步分支 `codex/shadps4-turnip-upstream-sync` 上用 `TU_DEBUG=lrzfc` 重新打开快速清除，用同一复现做对照。若不再崩溃，删掉 `04e1d665b27`。
3. **若上游没覆盖**：找出真正出错的情形，只在该情形下规避，不要全局关快速清除。可选做法：
   - 只对 flag RAM 不完全覆盖的图像关闭快速清除（上游已对这种情形关闭并发 binning）；
   - 按图像或按 pass 做 LRZ 失效；
   - 按游戏开关。
4. **`fa9873b2cab`**：评估是否仍需要，能否收窄到确有问题的读改写情形。
5. **KH3 闪黑**：独立跟进 `lrznoreuse` 实验（见 `docs/gnm/kh3-gnmrhi-emulation.md` §3.3），不要和快速清除混在一起。
6. **量化性能代价**：用 PIL / RenderDoc stages 的逐 pass 时间对比"默认"与"`lrzfc`"，包括并发 binning 开/关的 pass 数，以及 render pass 的 GPU 时间。

## 5. 现场

- 本条只有文字记录，没有 `evidence/`。
- 并发 binning 关闭的原因字符串可以从 Turnip 的 `tu7_cb_disable_reason` 日志读到，后续测量时一并采集。
