# Odin3《战神 4》标题菜单的回读等待与提交节奏

2026-11-29，同一 PID 19090、generation 1，CUSA07413 / 01.36。标题菜单选中“新游戏”，Kratos 和背景树木可见。未输入游戏按键。基线窗在 12.215 秒内成功呈现 171 帧，平均 71.432 ms（14.00 FPS）。慢帧中 Guest-1 和 GpuComm 的执行时间都增加，另外有一段可定位到 GPU 缓冲区回读的同步等待。每 100 draw 提前提交能让这台设备更及时地收到工作。

## 实机呈现与等待

LiteP 的帧标记为成功呈现。将 SDK 的 CNTVCT 按 PROF 头换算到纳秒，在 Perfetto 采样前后用同一设备的 CNTVCT / BOOTTIME 双锚点对时。两端偏移相差 109 ns，单次括读宽度 156–157 ns。取 8 个 CPU 调度数据的共同覆盖区间内完整的呈现周期 82561–82721。161 帧耗时 11.900 秒，平均 73.912 ms，中位数 66.965 ms，P95 100.043 ms，最大 116.370 ms。该窗同时运行 500 Hz 用户态 simpleperf，未固定 CPU 或 GPU 时钟。逐帧数据见 [呈现与线程调度 CSV](evidence/gow4-litep-pil-20261129/present-sched.csv)。

| 按呈现耗时分组 | 帧数 | 平均帧时间 ms | Guest-1 执行 / 就绪等调度 ms | GpuComm 执行 / 就绪等调度 ms | VkRecorder 执行 ms |
|---|---:|---:|---:|---:|---:|
| 全部 | 161 | 73.91 | 45.37 / 2.00 | 42.75 / 1.58 | 7.86 |
| 较快的一半 | 81 | 62.22 | 41.23 / 1.81 | 33.92 / 1.33 | 6.31 |
| 最慢的一成（含分位点） | 17 | 100.98 | 56.30 / 2.39 | 61.09 / 2.04 | 10.88 |

各线程可并行。Present 线程的驱动呈现调用平均 0.235 ms/帧。714 次呈现队列检查中，553 次就绪深度为 0，161 次为 1。无额外采样器的基线窗，KGSL 忙碌计数约 74.1%；同期开启调度与 simpleperf 的约 12 秒窗为 72.6%。忙碌率使用 11 组相邻整秒读数的 busy/total 加权，反映全设备。系统 Perfetto 导出有调度数据，所请求的 KGSL 提交/退休事件没有记录，无法给每帧算出 GPU 执行占比。

LiteP 每线程环形缓冲只有 1 MiB。以下按每条线程实际留存边界与调度窗口的交集重新选完整帧：

- **Guest-1，39 帧（82683–82721）**。46 笔与帧窗相交的 `Buffer.WaitCpuReadback` 合计平均 14.166 ms/帧，其中 13.990 ms 为调度记录中的睡眠。另有 `GNM.SubmissionGate` 平均 8.266 ms/帧，部分嵌在 HLE 提交函数内。
- **GpuComm，5 帧（82717–82721）**。`Buffer.CpuReadback` 15 笔，平均 21.695 ms/帧，其中嵌套的 `Vulkan.TimelineWait` 为 21.407 ms/帧。实际回读 0.819 MiB/帧。两个读请求地址 `0x1d61193590`、`0x1d61213690` 各出现 5 次，每次分别下载 444,928 和 79,552 字节。当前读回窗口 512 KiB。[ReadMemory 与 DownloadMemory](../../../src/video_core/buffer_cache/buffer_cache.cpp)
- **上传和绑定**。上述 5 帧记录到 637 笔上传，平均 49.68 MiB/帧。`Buffer.Upload` 在暂存内存复制完成后才开始计时。独立的 12 秒 simpleperf 共 10,963 样本、丢失 0，GpuComm 的 2,792 个样本中，455 个（16.30%）停在 `__memcpy_aarch64_nt`，调用栈可见 `UploadMemory` 和 `ObtainBuffer`。另一个 63 帧 page_heat 窗平均每帧上传 11,310 个 4 KiB 页次，其中 3,320 个页在至少 90% 的帧里都有上传。内容变动计数受成功读取及首次观测影响。热页诊断会额外读页、计算哈希，帧率比较使用关闭诊断的窗口。

同一回读会从 guest 线程同步送往 GPU 命令线程，因此两条线程的等待不能相加作为潜在收益。优先验证两个重复地址的数据生产者、最后写入的提交以及首个需要 CPU 可见数据的消费者，看能否提前完成所需传输并保持可见性。

## 提前提交的同进程对照

用现有 `upload_diag stream_submit N` 切换，每次留 2 秒过渡，再测约 12 秒。每窗约 2,397–2,413 次 host draw/呈现。表内帧数是成功呈现计数差，帧时间为设备单调时长除以此计数。测试结束恢复 100。

| draw 阈值，执行顺序 | 成功呈现 | ms/帧 | FPS | 队列提交/帧 | GPU busy |
|---|---:|---:|---:|---:|---:|
| 100 | 169 | 72.299 | 13.83 | 13.30 | 72.9% |
| 关闭 | 114 | 107.445 | 9.31 | 6.01 | 63.3% |
| 关闭 | 120 | 102.038 | 9.80 | 5.99 | 64.3% |
| 100 | 170 | 71.848 | 13.92 | 12.76 | 73.8% |

关闭时每帧提交数和 GPU 忙碌率同时下降，恢复 100 后两者回升。当前菜单里，提交切分会影响 CPU 录制与 GPU 执行的重叠。另测阈值 `100 / 50 / 25 / 25 / 50 / 100`，平均帧时间分别为 `72.744 / 70.890 / 70.094 / 63.798 / 68.983 / 69.053` ms。25 的两次测量相差 6.30 ms，端点 100 也有漂移，现有窗口不足以确定最佳阈值。

## RenderDoc for Pico 的 PIL 回放

复用同一台 Odin3 之前抓取的标题菜单 RDC 第 913 帧，核对源文件 SHA、PIL 的阶段顺序、提交序号以及 RDC 的 action 序列。捕获来自独立包 `com.shadps4.rdocstudy`，有 1,657 draw、145 dispatch。实机与回放均为标题菜单，操作数和进程不同，两者无逐帧时钟对应关系。

| PIL mode 1 阶段 | 次数 | 已标记区间总长 | 主要事件 |
|---|---:|---:|---|
| Render | 52 | 10.085 ms | 同一组 1280×720 附件累计 6.991 ms。以 EID 7184、8850 开始的两个渲染段分别为 1.390、1.230 ms |
| Dispatch | 145 | 4.233 ms | EID 11764、11702 为 0.858、0.505 ms。独立 Vulkan GPU Duration 计数为 0.865、0.520 ms |
| Blit | 39 | 1.008 ms | 35 次 CopyBuffer、2 次 FillBuffer、2 次 CopyImage |

上述 236 个区间互不重叠，合计 15.326 ms，首尾跨度 38.914 ms。另有一个 GMEM Store 标记在导出的微秒精度下为 0。EID 3593 的 Blit 结束到 EID 3745 的 Render 开始之间，在未额外插桩的回放服务测得 18.476 ms。既有 10 次有效计时回放中空档中位数 19.163 ms。在其中 6 次逐 chunk 计时里，CPU 重录 Vulkan 命令缓冲的中位数为 13.956 ms，内含 push descriptor 8.003 ms。该空档不能直接记在实机 GPU 帧预算上。

## 版本、数据与复查边界

- 实机原包 SHA-256 为 `812d80810969aab50f8bdbf506809e9b994b3f6ad53f92fe804f28236147a57d`，运行驱动为 `5303ae6731308b7121f3e8e4e5ad8aead51016801484481e11dd539aabf5a76e`。按运行时查询，日志地址、720p tile bounds、关雾、reduction page、关 local GI、关 bloom、关 SSAO/SSR、关粒子/60 FPS 共 8 个包已启用。实际帧率见上表。
- 本次先提交并发布 [Turnip PIL 源码](https://github.com/tencentmalos/mesa-mirror/commit/afe120131cf0bc8f7d8a345a983eb24de3a2a77b)。NDK 29 / API 33 从干净子仓构建驱动 `d3915f71fa6ab270b740b729fb34cb60fa73bb66fe01f0642b4706d4e0df9642`，Android host 完成绑定，FEX session 链接通过，静态 C++ 运行时依赖测试 9/9。实机沿用已装 APK；上述 PIL 回放使用带诊断的 `083e984661b3470c9e426a24d3be4f3c1bd6387d109493a94e32f46869b70628`。
- 实机主窗口 PROF `f55f14b1871b633c8ee93f247bdd6c5a2bd6df89b38d8cf8f05b11ba84cb080d`，Perfetto `86385d36a5cbd50753ebe81552516c211a0820cb34ad646e1e66f609f741fd17`，simpleperf `3db6d79ace2bbd55748727c44a12c448a324983e38c4e8168a7098991ea28432`。LiteP MCP 导出并核验 PROF；其索引器拒绝带 framed 后缀的 SDK 身份，改用 LiteP 源码中的 PROF v4 Foundation 解码器，核对内嵌 layout 2 和原始 sidecar。主窗口丢块、截断、配对错误均为 0。按线程字节留存会产生开口边界。单独的细采样流报告 15 个丢块标记，未用于耗时归因。AYN root 适配器未识别本机，调度数据由 Android 系统 Perfetto 采集。
- RDC SHA-256 为 `45ca087ed554b70f70141ec48cefd6d14dcab00bcbe16a2bd85d60e221b56bd1`。本地 RenderDoc 工作区 `artifacts/odin3-menu-gap-timing.fm5ZslJ2/original-gui/` 留存 PIL 原始导出，父目录留存多次回放计时；`artifacts/odin3-turnip-sparse-20261128.eY32m9/menu-native-counters/` 留存独立 GPU 计数。实机原始数据、时钟锚点、解析脚本及各次对照读数保存在本地 `build/validation/gow4-litep-pil-20261129/`。收尾同 PID、同 generation，后台暂停，ring 开，fine/streaming/page_heat 关。

两处重复回读地址的 GPU 写入范围、guest 首读指令与页隔离 A/B 见[后续实机验证](gow4-readback-producers-20261129.md)。
