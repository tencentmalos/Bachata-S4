# Odin3《战神 4》标题菜单的 GPU 热点（RenderDoc PIL 回放）

2026-11-30，AYN Odin3（Adreno 830）。用 RenderDoc for Pico `feature/fangfang/pil_test@e6eb7a15d`（本地加了 stage→EID 归属和热点排序，未提交）回放 `com.shadps4.rdocstudy` 新抓的一帧：CUSA07413 01.36 标题菜单“新游戏”，8 个补丁开启，RDC 1.76 GB，SHA-256 `f193e0b1…aa49`。回放驱动为 Turnip `afe120131`（`vulkan.ad07xx.so` `103ba845…`），游戏运行驱动为 `5303ae67…`。RenderDoc 侧的完备度、时间核对和审查见 renderdoc-for-pico 仓库 `docs/odin3-turnip-pil-gow4.md`。

这些是设备上**回放**的 GPU 时间。stage 之间的空隙含回放自身的 CPU 录制时间，不是游戏帧时间。实机标题菜单约 71 ms/帧、GPU 忙碌约 74%（[11-29 记录](gow4-litep-pil-20261129.md)）；回放中这一帧的 stage 合计约 43.3 ms，量级一致，但两者不是同一次执行。

## 一帧的 GPU 时间去哪了

| 类别 | 个数 | GPU 时间 | 占比 |
| --- | ---: | ---: | ---: |
| Dispatch | 300 | 25.06 ms | 58% |
| Render pass（全部 sysmem，1 个 GMEM） | 99 | 15.41 ms | 36% |
| Copy / Fill | 150 | 2.82 ms | 6% |

三帧之间同一单元相差约 1–4%。

**compute 是大头。** 11 个一维 dispatch（6800 或 6822 个 workgroup）合计 14.7 ms，占全帧 GPU 时间的 34%：

| EID | GPU 时间 | 组数 | pipeline（guest shader） |
| ---: | ---: | --- | --- |
| 12831 | 2.91 ms | 6800×1×1 | `cs_0x36a43e99` |
| 12791 | 2.87 ms | 6822×1×1 | `cs_0xded513de` |
| 15982 | 2.19 ms | 6800×1×1 | `cs_0x5aaf6262` |
| 12867 | 1.91 ms | 64×64×1 | `cs_0xca36ee11` |
| 15943 | 1.86 ms | 6822×1×1 | `cs_0xafdbc1fc` |
| 15893 | 1.56 ms | 6822×1×1 | `cs_0xf028e7c5` |
| 15913 | 1.03 ms | 6800×1×1 | `cs_0xdf117b4c` |
| 16121 | 0.88 ms | 6800×1×1 | `cs_0xf6282446` |

时间来自 PIL，与 RenderDoc 逐 action timestamp 相差 3% 以内。这些 shader 由 shadPS4 翻译，优化方向可以是 shader 本身（翻译质量、LDS/原子、wave 占用），也可以是 guest 层面能否跳过或降频；本轮没有分析 shader 内容。

**render pass。** 最贵的 5 个合计 5.5 ms：

| EID 范围 | GPU 时间 | 目标 | 说明 |
| --- | ---: | --- | --- |
| 7100–7867 | 1.40 ms | 1280×720，5 个颜色目标 + D32S8 | G-buffer，117 个 draw；最贵的 draw 是 EID 7562（`fs_0x3b5bb927`、`vs_0x5f895df0`，16629 索引×5 实例），占该 pass 逐 draw 计时的 11% |
| 8769–10919 | 1.22 ms | 同上 | 332 个 draw，最贵的是 EID 9244（59736 索引） |
| 1319–3457 | 1.07 ms | 1280×720，仅深度 | 336 个 draw |
| 17772–19791 | 0.90 ms | 1280×720，仅深度 | 319 个 draw |
| 3465–6014 | 0.88 ms | 1280×720 | 380 个 draw |

8192×4096 阴影图集上的 11 个 pass 合计 1.77 ms。41 个 pass 不到 50 µs，合计 0.69 ms。

## Turnip 的渲染模式与 LRZ

用 Turnip u_trace 在同一 RDC 回放时，每帧 99 个 pass 的统计（这是回放时的决策，游戏运行时的 autotune 历史可能不同）：

| 模式与原因 | pass 数 |
| --- | ---: |
| GMEM（tiled） | 1 |
| sysmem，autotune 选择（包括两个 G-buffer pass） | 40 |
| sysmem，draw 太少不做 tune | 39 |
| sysmem，用了 tessellation（shadPS4 的 rect/quad 路径；都是 1–3 个 draw 的小 pass） | 11 |
| sysmem，附件放不进 GMEM（2048–3072 的阴影 tile） | 8 |

99 个 pass 的 LRZ 全部关闭，其中 44 个的原因是“FS writes depth or has side-effects”。G-buffer 和深度 pass 没有 LRZ，early-Z 剔除只能依赖硬件的逐像素测试；值得查这些 fragment shader 为何被判为有副作用（翻译出的 discard/demote、深度导出或存储写入）。

## 怎么复现

本文的数据是用当天上午的 CLI 测的（`debug.rdoc.turnip_replay=1` 手动设置，`analyze capture` 要传 `--ident 48920`）。当天下午 RenderDoc for Pico 的主 checkout 补全了这条流程（未提交，见该仓库 `docs/odin3-turnip-pil-gow4.md`「2026-11-30 下午的补全与 Odin3 验证」），之后按下面的方式用：

```sh
renderdoccmd analyze turnip --device 6edb0593 --install "$TURNIP_DIR" --out turnip   # 卸载过回放 APK 后才需要
renderdoccmd analyze stages --capture capture.rdc --device 6edb0593 --start-server --profiling \
  --replay-driver turnip --draw-timing --draw-counters pico --out stages
renderdoccmd analyze capture --device 6edb0593 --target com.shadps4.rdocstudy --out capture
```

- `$TURNIP_DIR` 放 6 个文件：适配器 `librenderdoc_turnip.so`、4 个 adrenotools hook（由本仓库 `cmake/renderdoc/` 构建）和回放驱动 `build/turnip-pil/<提交>/vulkan.ad07xx.so`。
- 回放驱动由 `--replay-driver` 每次起服务时选，不再手动设 `debug.rdoc.turnip_replay`；`debug.mesa.tu.debug` 仍要含 `pil_readback`。

抓帧：

1. 给 `com.shadps4.rdocstudy` 打开 GPU debug layer，设置 `gpu_debug_layer_app=com.picoxr.rdc.arm64`、`gpu_debug_layers=VK_LAYER_RENDERDOC_Capture`，并设 `debug.shadps4.renderdoc_layer=1`。
2. 启动游戏。
3. 用上面的 `analyze capture` 触发。不带 `--ident` 时会选中注册了 Vulkan 的那个目标。

注意：

- **shadPS4 只要进过后台就会停在会话菜单。** 回到前台不会自己继续，要在菜单里点 Resume，或按一次返回键关掉菜单，不能点 Stop。抓帧前用 DebugBus `debug_status` 确认 stage 是 Running、`guest_flip` 在增长。
- **会抢前台的界面都会让游戏暂停。** 上午的回放服务带 Loader 界面，CLI 下午改为无窗口服务，并且只在 PICO 设备上熄屏（Profiling Mode 原来每次 trace 都熄屏）。AYN 的防残影刷新仍会抢前台。
- **shadPS4 的 DebugBus `renderdoc_capture` 在这条路径上不可用。** 它报 `RenderDoc API not loaded`：Pico 版把抓帧层改名为 `libVkLayer_gfx.so`，`renderdoc.cpp` 只找 `libVkLayer_GLES_RenderDoc.so`。

## 证据与设备状态

本地 `build/validation/gow4-pil-odin3-20261130/`：

- RDC 与各次 `stages` 输出；
- u_trace 与 logcat；
- 对齐和汇总脚本（`scripts/`）；
- 回放 APK 私有文件的备份（`device-backup/`）。

收尾时设备上的状态：

- 回放 APK 换成本机构建的 `e6eb7a15d`，因签名不同经用户同意卸载重装，原私有文件已按 SHA 恢复。
- 回放驱动为 `103ba845`，原诊断驱动保留为 `vulkan.ad07xx.so.diag-083e9846`。
- `com.shadps4.rdocstudy` 的 GPU debug layer 全局设置已被 RenderDoc 的清理还原为空。
- `debug.shadps4.renderdoc_layer` 与 u_trace 的两个属性已恢复为空。
- `debug.rdoc.turnip_replay=1`、`debug.mesa.tu.debug=pil_readback` 保持原样。
- 带抓帧层启动的游戏进程仍在后台暂停，回放服务仍在运行。
