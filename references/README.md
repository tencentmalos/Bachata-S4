# Reference source checkouts

这些目录均以 **Git submodule / gitlink（mode 160000）**加入主仓；不是复制进主仓历史的源码目录，也不会自动加入当前 CMake 构建。

2026-09-19：按用户要求保存全部未提交源码。FEX 与 Bachata-S4 已先推送各自分支，再更新下表/gitlink；详见 [本轮交付记录](../docs/validation/android-native-host/git-delivery-20260919.md)。下面 2026-09-07 叙述为历史上下文。

## 固定版本与用途

| 路径 | 精确提交与来源 | 用途 |
|---|---|---|
| `mesa-turnip` | [5d5be25add0ac1c7e2e18cb377f13e07bed2cd6a](https://github.com/tencentmalos/mesa-mirror/tree/5d5be25add0ac1c7e2e18cb377f13e07bed2cd6a) | Android host 从此子仓构建 Turnip。分支 `codex/shadps4-turnip-upstream-sync`：在原 PIL 分支（`afe120131`，Odin3 / Adreno 830 的 RenderDoc PIL 命令、队列与阶段采样，`pil_probe`、`pil_readback` 显式启用）上加入 PIL 抢占修复，合入上游 Mesa `d6767255ce2` 并修复同步带来的 compute shader 退化（[审查与同步](../docs/validation/android-native-host/turnip-upstream-review-20261201.md)），撤掉 A8XX 关 LRZ 快速清除的规避并初始化 LRZ 选择位（[记录](../docs/validation/android-native-host/a8xx-lrz-selectors-20261202.md)），以及 PIL 的 GMEM Render stage、按 bin 求和的 timestamp 和并发 binning 记录（[记录](../docs/validation/android-native-host/gow4-renderdoc-tiles-counters-20261202.md)）。KGSL 校准时间戳和既有规避见 [10 月发布记录](../docs/validation/android-native-host/git-publish-20261030.md)。 |
| `Bachata-S4-android` | [67dbf4e5b54b0467bf8a93de3de0a557a71f9f43](https://github.com/zFitness/Bachata-S4/tree/67dbf4e5b54b0467bf8a93de3de0a557a71f9f43) | 本次选定的 Android 前端、session、输入、打包与配套历史核心 |
| `shadps4-arm64` | [be6bc2e9c60799e071dd2fafa6216e8d80ec619c](https://github.com/zenithblue-oss/shadps4-arm64/tree/be6bc2e9c60799e071dd2fafa6216e8d80ec619c) | ARM64/FEX guest/HLE/线程回调移植参考；没有 Android Gradle 工程 |
| `FEX` | [3f1f30a060b633980ed8e7674eb8d8997457edad](https://github.com/tencentmalos/FEX/tree/3f1f30a060b633980ed8e7674eb8d8997457edad) | 当前 Android FEX 依赖，含已有 opt-in 调试/执行探针与 FXRSTOR TOP 修复；原始上游审计基线仍为 50e6eee95 |
| `Bachata-S4` | [bd230a27c427fed4f39f882f5b933820ceb1df69](https://github.com/tencentmalos/Bachata-S4/tree/bd230a27c427fed4f39f882f5b933820ceb1df69) | SG8275 bring-up 参考；在原 `16e850602` 上删除五个阻止 Windows 检出的 `*:Zone.Identifier` 元数据文件，并忽略该模式。分支 `fix/windows-invalid-zone-identifier-paths`；未改运行时代码，本轮未重跑该工程 |
| `dynarmic-citron` | [a593d9262388e3216985b982e400f19ef9ce9749](https://github.com/tencentmalos/dynarmic/tree/a593d9262388e3216985b982e400f19ef9ce9749) | citron 所用 Dynarmic 的源码计量/API 对照 |
| `dynarmic-azahar` | [96a803e921ba19bde0fbb315264971fd268fb2ed](https://github.com/tencentmalos/dynarmic/tree/96a803e921ba19bde0fbb315264971fd268fb2ed) | azahar 所用 Dynarmic 的源码计量/API 对照 |
| `ps4-pkg-tools` | [45baedaa29b8da42b3c6fe912800d2fa4119834b](https://github.com/xXJSONDeruloXx/ps4-pkg-tools/tree/45baedaa29b8da42b3c6fe912800d2fa4119834b) | 既有 PS4 内容格式/导入参考 |
| `AstroQuest` | [9ff3e43060b0a25aaa498566caa32649f06966bf](https://github.com/bigmak94/AstroQuest/tree/9ff3e43060b0a25aaa498566caa32649f06966bf)（v0.18） | PSVR《ASTRO BOT Rescue Mission》的 Quest 3 / PCVR 移植，GPL-2.0；核心 `shadps4-arm64-main` 由 `100bfd8` 导入 zenithblue-oss shadps4-arm64 `be6bc2e`（与上面 `shadps4-arm64` 同一基线），`git -C references/AstroQuest diff 100bfd8 9ff3e43 -- shadps4-arm64-main` 即其全部核心改动；2026-10-06 加入，对照见 [AstroQuest 对照](../docs/astroquest-vr-comparison-20261006.md)，引入规划见 [spec](../docs/specs/astroquest-reference-import-20261006.md) |
| `bloodborne_pc` | [3c57da4198ad62039f63f33bfd205b9916518acf](https://github.com/deadinside28/bloodborne_pc/tree/3c57da4198ad62039f63f33bfd205b9916518acf)（0.51） | bbport：血源（CUSA03173 v1.09）专用运行时 + 图形翻译器的官方仓库，GPL-2.0；图形核心 vendored 自 shadPS4 `b4e7ae7`（`gpu/VENDOR.txt`），改动带 `bbport:` 注释。参考两阶段绘制流水线、运动向量与时域超分输入、新内存模型；2026-10-12 加入，复核见 [bbport 参考与复核](../docs/bbport-reference-20261012.md)。Windows fork 与 Paleblood 只记录链接，未引入 |
| `opengnm` | [4b295ca54c82c83acf308d1c646a2dfa9ae57350](https://github.com/PS4-OpenGNM/opengnm/tree/4b295ca54c82c83acf308d1c646a2dfa9ae57350) | PS4 GNM 库的重写（`sceGnm*`/`sceGpa*` 接口与官方 SDK 兼容），MIT。参考 Gnm 命令编码、draw/dispatch/事件包、查询与标签内存布局等细节；2026-10-15 按用户要求加入，只作源码阅读，不参与构建；GNM/GnmRHI 资料汇总见 [docs/gnm](../docs/gnm/README.md) |
| `Madeira` | [ca3183ea3dfb0fd706aff1bea2abb871b5d27aec](https://github.com/willfaust/Madeira/tree/ca3183ea3dfb0fd706aff1bea2abb871b5d27aec) | 在 iPhone（iOS 26，无越狱，借调试器开启 JIT）上用 FEX + ARM64EC Wine + DXMT/Metal 运行 Windows PC 游戏的单进程应用，GPL-3.0-or-later。参考其在移动端单进程内嵌 FEX 的方式（JIT 启用、地址空间、线程与信号）；2026-10-03 克隆，2026-10-18 登记为固定版本，只作源码阅读，不参与构建；嵌套 submodule（FEX `ios-port-2607`、wine、dxmt 等）不需要初始化 |

版本事实截至 2026-09-07。实际 checkout 以主仓提交中的 gitlink 为准；更新时同步本表。Android 的官方来源映射及版本不一致见 [基线选择](../docs/android-foundation-selection.md)。上述七个提交已通过对应 GitHub 仓库 commit API 检查可取得。`AstroQuest`（2026-10-06 加入）同样经 commit API 确认；它带有自己的嵌套 submodule（`shadps4-arm64-main/externals/*`），源码阅读不需要初始化。`bloodborne_pc`（2026-10-12 加入）的固定提交是 0.51 标签指向的提交，经 commit API 确认；它的嵌套 submodule（FSR-Vulkan、imgui、LibAtrac9）同样不需要初始化。

两份模拟器参考使用的 FEX runtime pin 仍是 `f2b679f6028ce1c38875233aecfcf5d3f8ebecec`，与独立 FEX 子仓不同。这是有意保留的比较维度，不能直接交叉替换。

Android、ARM64 和 FEX 的 `.gitmodules` URL 已切换为 `tencentmalos` 自有仓，并建立独立开发分支；
上表保留原始出处和 SHA，不代表仍向上游推送。详见 [归属与分支](../docs/subrepository-ownership.md)。
新增 `foundation/` 是主仓根目录的正式构建依赖，详见 [Foundation 接入](../docs/foundation-integration.md)，不计入这七个 references。

## 初始化与复现

在新 clone 中只检出参考源码，不递归下载全部外部依赖：

```sh
git submodule update --init references/Bachata-S4-android references/shadps4-arm64 references/FEX references/Bachata-S4 references/dynarmic-citron references/dynarmic-azahar references/ps4-pkg-tools references/AstroQuest references/bloodborne_pc references/opengnm references/Madeira
```

已有工作区先检查子仓状态；上面的命令可能切换子仓 HEAD。修改 `.gitmodules` 的来源后，可按需运行 `git submodule sync -- references/Bachata-S4`，注意它会同步本地 origin URL。

复现 host C++ 传输测试只额外需要 GoogleTest 所在的现有依赖：

```sh
git submodule update --init externals/cpp-httplib
python3 scripts/analysis/run_android_arm64_contract_tests.py
```

源码计量不需要 FEX/Android 的完整编译依赖。若浅克隆缺少旧 FEX 对象，先取得该提交：

```sh
git -C references/FEX fetch origin f2b679f6028ce1c38875233aecfcf5d3f8ebecec
python3 scripts/analysis/compare_cpu_core_size.py --output /tmp/fex-dynarmic-source-size.json
```

构建某个参考项目时，再按其构建说明初始化嵌套依赖。FEX 的递归子模块可能包含较大的预编译测试数据；单纯源码阅读不需要下载这些数据。

## 边界与维护

- Android 子仓旧本地分支 `codex/android-foundation` 保留；可推送开发线现为 `origin/codex/android-fex-v0-frontend`。fresh clone 默认 detached HEAD；按归属表显式 fetch/switch，先提交/推送子仓，再更新主仓 gitlink。
- 主仓无法保存子仓未提交的文件。既有 SG8275 子仓中的独立本地改动未纳入这次参考基线提交，也未被覆盖。
- `externals/dear_imgui` 是遗留的本地独立 checkout，不在当前主仓构建与 gitlink 清单内；本次未收编、删除或修改它。当前 ImGui 依赖是 `.gitmodules` 中的 `externals/imgui`。
- 完整 citron/azahar 工程不是本仓子模块；本仓固定了用于规模对比的两个 Dynarmic 版本，Android/XR 架构对照使用相应外部源码引用。
- 阅读和遵守各子仓自己的贡献说明；尤其 FEX 源码用于审计，不生成其禁止的 AI 代码贡献。

总体入口：[开发资料](../docs/README.md)、[AGENTS.md](../AGENTS.md)。
