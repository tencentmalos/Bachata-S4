# A8XX LRZ：重新打开快速清除、当前缓冲选择位未初始化、u_trace 的 DISABLED（2026-12-02）

设备 Odin3（`6edb0593`，Adreno 830，3 个 slice）。Turnip 分支 `codex/shadps4-turnip-upstream-sync`，两个提交（同日已推送到 mesa-mirror；12-03 父仓子模块引用推进到含这两个提交的 `5d5be25add0`）：

| 提交 | 内容 |
|---|---|
| `b9ce4a0a84d` | 撤掉 fork 规避 `04e1d665b27`，A8XX 重新打开 LRZ 快速清除；`TU_DEBUG=lrzfc` 删除，`nolrzfc` 仍可关 |
| `a52d6abf751` | A8XX 首次使用 LRZ 时把 BV/BR 当前缓冲选择位写成 0；`tu_lrz_before_sysmem_br` 改用 A8XX 元数据偏移；`TU_DEBUG=lrznoselinit` 可关 |

背景与规避来历见 [bugs/a8xx-lrz-workaround-perf](../../../bugs/a8xx-lrz-workaround-perf/README.md)。

## 1. 重新打开快速清除：GoW4 回放

GoW4 标题菜单 RDC（`capture-menu-3`），回放 APK 的 PIL stages，同一驱动（`30af2c6f`，即 `060d8489785` 加快速清除改动），默认与 `TU_DEBUG=nolrzfc`（等于原规避）交替：

| 轮次 | 每帧 GPU（ms） |
|---|---|
| on-1（装驱动后第一轮） | 44.99 |
| off-1 | 43.45 |
| on-2 | 43.40 |
| off-2 | 43.47 |

- 同设置重复相差不到 20 µs；on-1 偏慢，按装驱动后首轮处理。快速清除开关在这个画面里没有可测差别。
- 四轮无新 GPU 故障（`gpufaults` 一直是 `0 36 0 0 0 0 0 0`）。
- 原因：3069 个 render pass 几乎全是 sysmem（"Too few draws to tune"、"Uses tessellation shaders"、放不进 GMEM），只有 30 个 tiled pass，且都是 "hw binning disabled"。原规避的代价（关并发 binning、整块 LRZ 清除）在这个画面里用不上。
- 整个关掉 LRZ（`nolrz`）也只让 render 慢 128 µs（0.8%）：1364 个带深度的 pass 因 "FS writes depth or has side-effects" 不用 LRZ，这是 shadPS4 着色器一侧的问题，另行跟进。

## 2. LRZ 当前缓冲选择位

### 2.1 测法

独立程序 [`tests/video_core/android_turnip_lrz_meta_probe.c`](../../../tests/video_core/android_turnip_lrz_meta_probe.c)：直接加载 Turnip HAL，把 D32 深度图绑到 host-visible 内存，内存先填固定值，每个 pass 提交并等待后比较 LRZ 缓冲、快速清除 flag 和元数据（`fd_lrzfc_layout<A8XX>`）的变化，并对深度数据算哈希。可指定填充值、改写选择位、比较方向和 `TU_DEBUG`。

### 2.2 结果

元数据布局（相对快速清除区起点 fc）与上游 `fd_lrzfc_layout<A8XX>` 一致：

| 位置 | 内容 | 实测 |
|---|---|---|
| fc+0x2000 / +0x2400 | buffer[0] / buffer[1]，每 slice 64 字节 | `dir_track`（+0）、`gras_lrz_depth_view`（+0x30，如 `0x01000001`）、`depth_clear_val`（+0x38，写入的就是清除值） |
| fc+0x2800 / +0x2c00 | bv_cur_buffer / br_cur_buffer，每 slice 64 字节 | **硬件只读、不初始化**；只在 LRZ_FLIP 时写，值为 `(x & 1) ^ 1` |
| fc+0x800 / +0x1800 | fc1_b / fc2_b | buffer 0 用 fc1，buffer 1 用 fc2 |

- 内存填 0：硬件用 buffer[0] 和 fc1；填 `0xa5`：用 buffer[1] 和 fc2。只把 fc+0x2c00 那组改成 1，非并发 binning 的 sysmem pass 就换到 buffer[1]，所以 BR 读的是 br_cur_buffer。
- 只看 bit 0：`0xa5a5a5a5` 翻转后是 0，`2` 翻转后是 1。
- 比较方向的编码和 Mesa 的枚举相反：LESS 写 2，GREATER 写 1（`fd_lrz_gpu_dir` 是 LESS=1、GREATER=2）。
- LRZ 本身工作正常：LRZ 缓冲里的 16 位深度（清除 0.8125 → `0xd001`，z=0.25 → `0x4001`，后续 pass 的 0.5 只盖住更远的部分）都对。

### 2.3 选择位不一致会画错

1920×1080，`TU_DEBUG=gmem,forcebin,forcecb`（并发 binning 实际生效：每个清深度的 pass 两个选择位各翻转一次），5 个 pass：清 0.8125 + 画 0.25、载入 + 0.5、载入 + 0.125、清 0.6875 + 0.375、载入 + 0.25，每 pass 4 次 draw。各 pass 后深度数据的哈希：

| 初始选择位 bv/br | 驱动 | 第 1–5 个 pass |
|---|---|---|
| 0/0、1/1、2/2、`a5`/`a5` | 原驱动 | 27e9 3e4c 52d3 **2d15 d93a** |
| 0/1、1/0、`a5`/0 | 原驱动 | 27e9 3e4c 52d3 **e311 e311** |
| 0/1、1/0、`a5`/0 | 修复后 | 27e9 3e4c 52d3 **2d15 d93a** |
| 0/1 | 修复后 + `lrznoselinit` | 27e9 3e4c 52d3 **e311 e311** |

选择位不一致时，第 4 个 pass 深度不同，第 5 个 pass 的 draw 全部被 LRZ 剔掉（哈希不变）：BV 写一个 LRZ 缓冲，BR 拿另一个测试。整块内存填 `0xa5`、选择位分别为 `0xa5a5a5a5`/`0xa5a5a5a4` 时同样（原驱动错、修复后与一致情形相同）。默认设置（sysmem、无并发 binning）下修复前后哈希相同。全部测试无 GPU 故障。

旧规避下 A8XX 上带 LRZ 的 pass 都关了并发 binning，这个问题不会出现；重新打开快速清除后才会碰到。复用内存的深度图（shadPS4 经 VMA 子分配）大约一半概率初始不一致。

### 2.4 修复

`a52d6abf751`：
- 每个深度图记一个"待初始化"标记（A8XX 且有 LRZ 时置位）。render pass 的 LRZ 开始序列（`tu_lrz_tiling_begin`，每 pass 只判定一次，因为 sysmem 开始序列会按有/无并发 binning 各发一份）或 `tu_disable_lrz` 第一次用到它时，把所有 slice 的两个选择位写成 0。
- 只在首次使用时写：每个 pass 都写会破坏双缓冲（后一个 pass 的 BV 可能在 BR 还在读前一个 pass 的缓冲时就运行）。首次使用时没有别的 pass 在用这张图的 LRZ。
- 写入由执行这段序列的那个线程完成（并发 binning 时是 BV，否则是 BR），在它的 LRZ_FLIP 之前；BR 要等同一 pass 的 BV binning 完成后才翻转。
- sysmem 并发 binning 的两个可修补块各加 48 dword 预留。
- `tu_lrz_before_sysmem_br`（sysmem、载入深度、并发 binning 时把清除值从内存装进 `GRAS_LRZ_DEPTH_CLEAR`）原来写死 A7XX 偏移，在 A8XX 上读到的是 fc1 的 flag 位；改用 A8XX 偏移（slice 0）。**这条路径没有在测试里跑到。**

修复后 GoW4 回放（`5e50dc2c`）：四轮 43.4–44.3 ms，与修复前在同一噪声范围内（本次会话同设置两轮相差 0.77 ms），无 GPU 故障。

## 3. u_trace 的 lrzStatus 全是 DISABLED

GoW4 u_trace 里 899 个 `lrz=true` 的 pass，`lrzStatus` 也都是 DISABLED。这是诊断读法的问题，不是 LRZ 被关了：

1. **读得太早**：probe 开 u_trace（`debug.mesa.gpu.traces=print_json`）时，提交完成后内存里 buffer[0].dir_track 是 2，同一 pass 的 `lrzStatus` 却是 DISABLED（0）。u_trace 在 pass 结束时直接读内存，LRZ_FLUSH 是异步事件，没有等它写回。
2. **只读 buffer[0]**：硬件用哪个缓冲由内存里的选择位决定，修复前约一半的图用 buffer[1]。
3. **方向编码相反**：即使读到了，A8XX 的 2 会被解码成 GREATER。

u_trace 这一项暂未修改。要修需要在读之前等 LRZ 写回（`tu_lrz_before_sysmem_br` 里用的是 CACHE_CLEAN + WFI + WAIT_FOR_ME），按选择位读对应缓冲，并按 A8XX 编码解码。

## 4. KH3 复测（新驱动 APK）

驱动由干净提交 `a52d6abf751` 在 WSL 编出（`06c35fb1`，`source_dirty=false`），APK `7b34b98b`（主仓源码与原装 B `8eab42b5` 相同，只换驱动；日志确认加载 `git-a52d6abf75` 并打出选择位初始化的提示）。Odin3，KH3 设置未改（internal scale 0.75、stream submit 开、FSR1），存档 Continue 进玩具总动员。

| 轮次 | 内容 | 结果 |
|---|---|---|
| 1 | 冷启动 → 按圈进场景（约 4 分钟）→ 跑跳 5 分钟 → 两次战死后“继续”重新读档 → 再跑跳 5 分钟，共约 20 分钟 | faultcount 一直 36，进程不变，约 60 FPS，场景截图正常 |
| 2 | 冷启动 + u_trace（`print_json`，gzip 280 MB）→ 进场景 → 移动+攻击 2 分钟 | faultcount 不变，截图正常 |

第 2 轮 u_trace 统计（`utrace_passes.py`、`utrace_events.py`）：
- 4,328,083 个 render pass，98.8% 是 sysmem；sysmem 中带深度且开 LRZ 的 2,195,011 个。
- tiled pass 53,251 个，**全部** "hw binning disabled"，没有一个开并发 binning。sysmem pass 只有后面有开并发 binning 的 GMEM pass 时才会在提交时打开并发 binning（`resolve_cb_control_patchpoints`），所以 KH3 里整局都没有并发 binning。
- `slow_clear_lrz` 0 次（快速清除关闭时 `tu_lrz_clear` 走 `tu6_clear_lrz`，必然产生这个事件），即 LRZ 清除全部走了快速清除。

结论：
- 重新打开快速清除（`b9ce4a0a84d`）在 KH3 的这个场景里被大量使用，两轮都没有 GPU 故障或崩溃。
- KH3 不开并发 binning，选择位修复（`a52d6abf751`）在 KH3 里用不到，这次复测验证不到它。
- 原始崩溃的签名、场景都没有记录（可能在片头或新游戏 loading），不能断定与这次覆盖的是同一情形。

其他：
- 中途系统“USB 的用途”对话框（`com.odin.settings`）抢了焦点，DebugBus 手柄输入 not_focused；点“取消”关闭，未改 USB 模式。
- 这个 APK 上 `adb screencap` 全黑，截图改用 DebugBus `screenshot game`（`files/host/screenshots/`）。

### 4.1 KH3 为什么没有并发 binning

第 2 轮 u_trace 按 `forceRenderModeReason`、尺寸、bin 数、draw 数统计（`utrace_modes.py`，结果 `run2-utrace/modes.txt`；GPU 时间是每个 pass 首尾时间戳之差）：

| 渲染方式 | 原因 | pass 占比 | GPU 时间占比 | 平均 draw |
|---|---|---|---|---|
| sysmem | Too few draws to tune（少于 5 个 draw，autotune 不判断，默认 sysmem） | 90.0% | 77.7% | 1.3 |
| sysmem | autotune（BANDWIDTH 算法）选 sysmem | 7.2% | 19.7% | 15.7 |
| tiled | — | 1.2% | 2.0% | 10.4 |
| sysmem | Can't fit attachments into gmem（无附件的 pass） | 1.5% | 0.6% | 1.0 |

- tiled pass 全是只占 1 个 bin 的小目标，主要是 1200×675 的纯深度 pass。上游在 bin 数不超过 2 时认为硬件 binning 没用（`binning_useful`），关掉它；并发 binning 又以硬件 binning 为前提。所以 "hw binning disabled" 是上游的正常判断。
- 能分成 3–4 个 bin 的大 pass（如 1200×675 的 8 附件 G-buffer）都走了 sysmem，所以整局没有可开并发 binning 的 GMEM pass。

一帧的 pass 序列（`utrace_seq.py`，`run2-utrace/seq-tail.txt`）：
- 游戏本身切得碎：数十个单 draw pass 在“1200×675 纯深度”和“6 MRT + 深度”之间交替（像 UE4 贴花，先写模板、再写 G-buffer），UI 在“1440×810 深度”和“2 目标 + 深度”之间交替，后处理 mip 链每级 1 个 draw。
- 模拟器也在切：8 附件 G-buffer 被切成 1、64、2 个 draw 等几段，中间夹着一个 7 附件的单 draw pass，又跨到下一个 command buffer 接着画 17 和 5 个 draw；被切开后的每段都要载入全部附件（每像素 36 字节），BANDWIDTH 算法自然选 sysmem。部分切口在 command buffer 边界（KH3 开了 stream submit，每 100 个 draw 提交一次），其余切口之间没有 u_trace 事件，可能是 barrier 或 HLE。

第 3 轮的 shadPS4 自身计数（`gpu_memory status`，累计值，含约 5 分钟 loading 和 30 秒战斗；`run3-passes/gpumem-idle/before.txt`）：
- pass 2,907,511 个：游戏换目标的 natural 2,732,320（94%），同一组目标被打断后重开的 resumed 175,191（6%：buffer_upload 116,028、sampled_image 38,553、flush 20,575）。
- 每 pass 的 draw 数：1 个的 2,120,770（73%）。
- 这一轮原计划的场景内窗口没有测成：采样时有人按了电源键（logcat “Going to sleep due to power_button”），设备灭屏、会话进入 Paused，两次快照完全相同。随后按用户要求重启了 Odin3（重启前 uptime 35 天，load average 约 11.6）。

第 4 轮（重启后，`run4-scene/`）只取场景内：
- `gpu_memory` 两个约 12 秒的窗口（静止 728 帧、战斗 725 帧，60 FPS）：每帧约 213 个 pass；natural 89.8%，resumed 10.2%（sampled_image 5.7%、buffer_upload 3.8%、flush 0.7%）。每 pass 1 个 draw 的占 71%，2–7 个占 22%，8 个以上只占 7%。缓冲区上传提前到 pass 之前（hoist）成功 3.65 万次、因冲突失败 5.69 万次。
- `pass_log` 两段各 3000 个 pass（`passlog_stats.py`）：
  - 主 G-buffer（1200×675，7 个颜色附件 + 深度）每帧约 15 个实例、约 1780 个 draw，其中约 10 个实例是在 flush（提交 command buffer）之后重开的，即 stream submit 每 100 个 draw 提交一次把它切开；另有少量在缓冲区上传之后重开。
  - 贴花组（G-buffer 的 4 个颜色附件 + 深度）全是单 draw，和纯深度 pass 交替，约三分之一在 sampled_image 之后重开（采样冲突）。
  - 192×192 RGBA32F 的 pass 大多在缓冲区上传之后重开。
  - 重开的 pass 约占载入像素的 26–28%。

第 5 轮（`run5-utrace-ab/`）同一局里用 `upload_diag stream_submit` 切换：每 100 个 draw 提交 → 关闭 → 每 100 个 draw 提交，各 25 秒，同时开 u_trace（`utrace_gbuffer.py`）：
- 三段都是 60 FPS 左右，GPU 忙碌率 81–83%，faultcount 0（第 4 轮另做的两轮交替也无故障；攻击循环让画面不稳定，这些帧率不能当性能对比）。
- 三段里能分 3–4 个 bin 的 pass 全部是 sysmem：主 G-buffer 都由 BANDWIDTH 判为 sysmem；关闭分段提交那一段，每个实例平均也只有约 81 个 draw，说明 flush 之外还有别的切口。

BANDWIDTH 算法（`tu_autotune.cc` `bandwidth_algo`）比较两种估算：
- sysmem：只算 draw 写回的带宽，即平均采样数 × 每个采样写的字节数；
- GMEM：算附件的载入加写回（每像素字节数 × 像素数），再乘 1.1，加上一成的 draw 带宽。

G-buffer 被切开后每段都要“载入 36 字节 + 写回 36 字节/像素”，draw 覆盖要超过约 2 倍全屏 GMEM 才划算，KH3 达不到，所以选 sysmem 是这个算法下的正常结果。

结论：
- KH3 里 tiled pass 只占 1 个 bin，上游不开硬件 binning；能分多个 bin 的大 pass 被 autotune 全部判为 sysmem。所以 KH3 整局都没有并发 binning，选择位修复在 KH3 里测不到。
- pass 碎主要是游戏自己换目标造成的（约 90%）；模拟器打断约占 10%，但打断的正是最大的 G-buffer pass（主要是 stream submit 的 flush），被打断后的每一段都更不容易被选为 GMEM。
- 关掉 stream submit 不会让 G-buffer 走 GMEM，也就不能靠它测到并发 binning。没有证据表明让 KH3 的大 pass 走 GMEM 会更快。
- 要在 KH3 里强制产生并发 binning，可以设 `debug.mesa.tu.autotune.flags=big_gmem`（即 `TU_AUTOTUNE_FLAGS`，10 个以上 draw 的 pass 走 GMEM），这次没有做。

## 5. 未完成

- 选择位修复需要在开并发 binning 的游戏或场景里验证（GoW4 菜单和 KH3 都没有并发 binning）；可以在 KH3 上设 `debug.mesa.tu.autotune.flags=big_gmem` 强制大 pass 走 GMEM。
- `tu_lrz_before_sysmem_br` 的 A8XX 偏移没有专门测试；要构造"sysmem pass 载入深度且运行时开了并发 binning"的情形（同一次提交里后面跟一个开并发 binning 的 GMEM pass）。
- 选择位初始化只覆盖 render pass 和 `tu_disable_lrz`。如果一张图第一次用在 `vkCmdClearDepthStencilImage`，这次清除不写选择位，等到第一个 render pass 再写；该清除可能落在另一个缓冲上，后面第一个载入深度的 pass 会因深度视图不符而不用 LRZ（不会画错）。
- `fa9873b2cab`（LRZ 读改写的 pass 关并发 binning）和 `lrznoreuse` 未动。
- A7XX 也有同样的选择位，未验证，修复只对 A8XX 生效。

## 6. 现场

- KH3 复测：`build/validation/lrz-kh3-20261202/`（`kh3run.sh`、`kh3play.sh`、`attackloop.sh`、`gpumem.sh`、`passlog.sh`、`streamab.sh`、`wsl_turnip_clean.sh`，解析 `utrace_*.py`、`passlog_stats.py`；`run1-default/`、`run2-utrace/`、`run3-passes/`、`run4-scene/`、`run5-utrace-ab/` 含截图、logcat、u_trace、pass_log 与统计；原装 APK 备份 `backup/base-installed.apk`，`8eab42b5`）。驱动 `build/turnip-pil/lrz-a52d6abf/`，主机构建脚本 `build/run-host-build-lrzsel.cmd`。
- 设备：14:15 按用户要求重启过一次；主包 `com.shadps4.android` 现为 `7b34b98b`（新驱动），游戏已停，`upload_diag stream_submit` 已恢复为 100（会话已结束，下次启动按游戏配置），`debug.mesa.gpu.traces`/`tracefile`、`debug.mesa.tu.debug` 为空，cache 里的 u_trace 文件已删。
- probe 输出：`build/validation/lrz-a8xx-20261202/`（`probe-*.txt`，`show.py` 解析）。
- GoW4 回放：`build/validation/pil-counters-odin3-20261130/lrz-*`、`lrzsel-*`，脚本 `scripts/lrz_ab.sh`，对比 `lrzdiff-*.json`。
- 驱动：`build/turnip-pil/lrzfc-1`（`30af2c6f`）、`build/turnip-pil/lrzsel-1`（`5e50dc2c`，与提交 `a52d6abf751` 只差一句注释）。
- 收尾：回放 APK 装回 r15（`441733ce`），`/data/local/tmp/lrzprobe` 已删，`debug.mesa.tu.debug`、`debug.mesa.gpu.traces`、`debug.mesa.gpu.tracefile` 为空，`gpufaults` 未变。
