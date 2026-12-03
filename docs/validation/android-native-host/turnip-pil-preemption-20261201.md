# Turnip PIL 抢占故障 "Preemption Fault cur=2 next=0"：根因与修复（2026-11-30～12-01）

## 结论

- **故障**：RenderDoc 在 AYN Odin3（Adreno 830）上用 Turnip 回放 GoW4，并开启 PIL 逐 draw 计数器（`stages --draw-counters pico`）。只要有更高优先级的上下文在采集期间抢占回放，KGSL 约 10 秒后报 `Preemption Fault: cur=2 ... next=0`，随后 device lost。
- **性质**：这是我们自己 Turnip fork 里的 PIL 采集代码的 bug，与 Turnip 正常渲染路径无关。只有 Turnip 为 PIL 装上的 DBGC LOPC 采集（`qpTraceLowOverheadSampling`）才会触发。
- **根因**：DBGC 采样 producer 和它的触发器是全局 GPU 状态，抢占切换时不保存。原实现切走时停 producer，切回时在 PREAMBLE amble 里重写触发器和整套配置。在 PREAMBLE 里写 DBGC 触发器寄存器会让 HLSQ 卡住，于是 BR 在下一个 compute dispatch 的同步点一直等 `WFI_PEND_CTR` 归零，切出永远完成不了。
- **修复**：抢占保持开启。
  - 切走时停 producer。
  - 切回时只恢复流基址和写指针。
  - 由命令流在每个采样点之前检查 producer 是否停着，停着就 WFI 后重跑配置。
  - dispatch 结束标记之前再加一个 WFI。
  - 实现在 Turnip 分支 `codex/shadps4-turnip-pil-fix` = `cd346516b4f`（已推送到 `tencentmalos/mesa-mirror`；与验证用的 `29224d294ad` 只差一句注释），驱动 `37652c84`。Odin3 上 8917 次抢占切换，13/13 次完整发布 2932 EID，无 GPU 故障。
- **官方驱动（QGL）不是同一个 bug**，详见第 7 节：
  - QGL 的 LOPC 设计与我们不同，但我们在 Turnip 里复刻它的两个要素后，在 Odin3 上分别得到两种故障。QGL 自己的 LOPC 模式在抢占下没有实测。
  - Swan 上实测的是官方驱动的经典计数器模式：加抢占压力后出现 CP 写 GPU 页故障，机制不同，尚未定位。

## 1. 环境与身份

| 项 | 值 |
|---|---|
| 设备 | AYN Odin3，adb `6edb0593`，Adreno 830（gen8_0），SQE 固件 `0x01500081`，内核 6.6.87-android15，KGSL hwsched（GMU） |
| 回放 | RenderDoc for Pico `renderdoccmd analyze stages --profiling --replay-driver turnip --draw-timing --draw-counters pico`；回放 APK `com.picoxr.rdc.arm64` |
| 抓帧 | GoW4（CUSA07413）标题菜单，`build/validation/gow4-pil-odin3-20261130/capture-menu-3/capture.rdc`；7 个 command buffer、2932 个 draw/dispatch |
| Turnip | `tencentmalos/mesa-mirror` `codex/shadps4-turnip-pil-counters`（`2373a4902c2`，已推送）上的 PIL 实现；修复工作区 `C:/workspace/emulations/mesa-turnip-pil-fix` |
| 抢占压力 | `scripts/kgsl_preempt_pressure.c`：shell 用户建一个优先级 1（RB0）的 KGSL 上下文，每 2 ms 提交一个小 IB（若干 CP_NOP 和一次 CP_MEM_WRITE） |
| KGSL 超时 | gen8 `ADRENO_PREEMPT_TIMEOUT` = 10000 ms（Swan/Odin 同系 `graphics-kernel` `adreno.h:353`） |

## 2. 现象

- 最早出现在 `stages-merged-1`（11-30 20:56），当时误判为记录环写爆，后在 dmesg 里确认是抢占故障。dmesg 原文：
  ```
  adreno-gen8-gmu: Preemption Fault: cur=2 R/W=0x1078/0x11b5, next=0 R/W=0x28c/0x36e
  kgsl: status 00EC3495 ... BR: rb 107a/1144 ib1 00000044FEA94000/3401 ...
  ```
- `cur=2 next=0` 的含义：RB2（回放）切到 RB0（高优先级）的切出没能在 10 秒内完成。
- 用压力工具可以稳定复现。对照组 `preempt-ctl-2`（routes-20，2 ms 压力）在第 1865 次提交挂住，此前同一次运行里已有 58 次采集区间内的切出成功。快照（`preempt-ctl-2-snapshot.{bin,db}`）显示：
  - BR 停在 IB1 `0x44FEEDA000` 偏移 11934 的同步点，前面依次是：
    1. 一个 20×12×1 的 `CP_EXEC_CS`；
    2. PIL dispatch 结束标记与采样；
    3. CS 状态 IB2；
    4. `CACHE_CLEAN`；
    5. WFI。
  - `CP_SQE_STAT` 显示 BR 在固件 `0x74a`，即 fxn1865：在 `0x749`–`0x74c` 循环轮询 `@WFI_PEND_CTR == 0`。
  - RBBM status `00EC1405`：HLSQ 和 UCHE 忙，各 slice 空闲。
- 规律：出问题的那次执行，前面一定已有过一次"切走 + 切回"。也就是说，触发条件是 scope 先在切回的 PREAMBLE 里被重新配置过，之后再遇到 compute dispatch，并在它的同步点被抢占。

## 3. 背景：PIL LOPC 采集与抢占 amble

### 3.1 采集机制

- Turnip 在每个被采集的 command buffer 里：
  - 配置 DBGC：写触发器 `0x701`–`0x704`、`0x707`–`0x70a`、`0x70f`、`0x7a1`–`0x7ac`，选择寄存器 `0x710`–`0x716`、`0x7ad`–`0x7c3`、`0x7c5`–`0x7d3`，时间戳触发 `0x742/0x743 = 0x12`，模式 `0x7a0/0x700`；
  - 写 scoping 命令 `0x7d5/0x754` 启动 producer：start = `(batch<<8)|0x10`，stop = 1；
  - 用 `CP_SCOPE_CNTL` 打 marker 和采样点。
- 采样方式：
  - draw：先打 Begin marker（mailbox `id|3<<22`），再写 mailbox `id|1<<22`；A830 在 draw 完成经过触发的 cluster 时自动采样。
  - dispatch：开始和结束各有一个显式 marker 加采样。结束采样要等 dispatch 跑完。
- 记录格式：每条 16 字节，类型 1 计数器 / 2 mailbox / 3 时间戳。主机侧 PIL SDK（openpil 也是如此）按 batch 把计数器、时间戳与 mailbox 配对，对抢占没有任何特殊处理。因此记录流跨切换必须保持连续、不被别人写进去。
- `CP_SCOPE_CNTL` 操作码（payload [31:28]，由 Odin3 SQE 反汇编确认）：

  | 码 | 含义 |
  |---|---|
  | 0 | 抢占控制（bit0 = 禁止抢占） |
  | 1 | 采样 |
  | 2 | mailbox |
  | 3 | marker |
  | 4 | start mode |
  | 5 | clear mode |
  | 6 | drain（事件 0x88） |
  | 7 | 写指针 |
  | 8 | 保存写指针（等空闲） |
  | 9 | 恢复写指针（等空闲） |

### 3.2 抢占时的处理

- 抢占时 CP 执行 `CP_SET_AMBLE` 注册的回调：
  - POSTAMBLE（切走）：原实现 `stop_vertex_scope(..., final=false)`，依次是 marker `0x70001`、drain、保存写指针，最后写 `0x754/0x7d5 = 1` 停 producer。
  - PREAMBLE（切回）：原实现依次是重绑流基址、WFI、`CP_WAIT_FOR_ME`、`emit_vertex_config`（121 dword 整套配置，含触发器和条件 start）、恢复写指针、marker `0x70002`。
- 固件行为（SQE `0x01500081` 反汇编）：
  - 固件从不自己写 `0x754/0x7d5`。
  - op4 置 `$14` bit27–28 = 2，只有 op5 能清掉。
  - 抢占保存时，把 `$14` bit26–28 和 `$13` 存到抢占记录 `+0x630/+0x62c`；恢复时从 `+0x630` 读回 `$14`（`0x28e1`）。也就是说，固件按 CP 保存/恢复 scope 簿记，但 DBGC producer 和触发器本身不在保存范围内。
  - `CP_WAIT_FOR_ME`（`0x8c7`）和 scope drain（`0x1613`–`0x161f`）都会调 fxn1865 等 `WFI_PEND_CTR`；`PREEMPT_COOKIE != 0`（即在切换中）时，drain 还会追加 `WAIT_FOR_IDLE`。

## 4. 定位过程

所有压力实验都开着抢占，压力 2 ms。各轮驱动均为 `refs/wip/*` 私有提交，构建为 `build/turnip-pil/pil-routes-N`。"发布"指 RenderDoc 匹配器在一帧内凑齐全部行并 `published 2932 EIDs`，13 次是一次 stages 跑完全部 13 个指标。

### 4.1 排除的方向

| 轮次 / 开关 | 改动 | 结果 |
|---|---|---|
| routes-18（`e54a6a6f6d5`） | `CP_SCOPE_CNTL(disable_preemption)` 包住整个 scope | 2/2 正常；加 `TU_DEBUG=pil_preempt` 恢复抢占后照样故障。只是规避，用户否决 |
| routes-21 | 切回 amble 去掉 WFI / WAIT_FOR_ME | 同位置故障，WFI 不是原因 |
| routes-22 | 切回 amble 去掉 marker/采样 | 同位置故障 |
| routes-25 `TRIGOFF=0x7a5,0x7a9` | 关掉 SP 触发器 | 故障（264 次切出后） |
| routes-26 `DISPATCH=0x4` | dispatch 前后不打任何 PIL 包 | 故障：挂在一个"干净" `CP_EXEC_CS` 之后的 WAIT_FOR_ME |
| routes-27 `AMBLE=0x5f` | 切回时先恢复写指针、再 start | 同位置故障，顺序不是原因 |

### 4.2 收敛到"切回 PREAMBLE 里写 DBGC 寄存器"

| 轮次 / 开关 | 切走 | 切回 | 结果 |
|---|---|---|---|
| `AMBLE=0x13`/`0x17` | 停 producer | 只恢复写指针（+重绑基址） | 无故障（632 次切出），但 producer 之后一直停着，每次采样只剩 1 条记录，发布 0 |
| routes-33 `BACKCFG` 0x1/0x9/0x3/0x11 | 不停，清零触发器 | 写配置的不同部分，每组都含触发器/选择寄存器 | 全部故障 |
| routes-34 `SWITCH=0x3` | 不停，但清零触发器 | 只重写触发器 + `0x742/0x743` | 原样 Preemption Fault（status `00FE1507`，BR SQE `0x74b`）：**只在 PREAMBLE 里写触发器就足以卡死**，与选择寄存器、start 无关 |
| routes-34 `SWITCH=0x1` | 不停，清零触发器 | 什么都不写 | 9742 次切换无故障；但触发器之后一直关着，发布 0。**切走侧写触发器是安全的** |
| routes-35 `SWITCH=0x14 BACKCFG=0x4` | 停 | 只写条件 start | 9838 次无故障，但 producer 没有恢复，发布 0 |
| routes-41 `SWITCH=0x54 BACKCFG=0x1c` | 停 | 先恢复写指针，再条件 start + op4 + marker | 9039 次无故障、无解析失败，但行大量缺失（531→14）：**PREAMBLE 里的 start 不生效**，固件随后恢复了停止状态 |

### 4.3 "producer 跨切换一直跑"也不行

| 轮次 / 开关 | 做法 | 结果 |
|---|---|---|
| routes-31 `preempt-vendor-1` | 照 QGL：切走不停；切回重写配置（条件 start 被跳过） | 压力上下文（ctx 4）`gpu timeout`，status `00CC1005`，BR 在 SQE `0x74b`；只切换了 858 次，压力工具就退出 |
| routes-34 `SWITCH=0x0` | 切走不停、不清触发器；切回只恢复基址/写指针 | 压力上下文 ctx 4、随后 systemui ctx 8 `gpu timeout`（`00EC1415`）；"发布 2932"出现在压力上下文挂掉之后，不能说明数据完整；抢占期间有解析失败 |
| routes-36/39/40 | 切走清触发器、producer 继续跑，命令流里再武装 | 不卡，但每帧缺整段 command buffer，解析失败 45–46 次（`Failed to parse SCOPE buffer at offset 184/292/400`） |

触发器保持武装时，另一个上下文的 draw 也会触发采样，producer 用另一个上下文的页表写本录制的记录，导致对方挂死、本方记录流被写坏。触发器清零时，producer 仍在跑，流同样会被写坏。结论：切走时必须停 producer。

### 4.4 在命令流里重启

| 轮次 | 做法 | 结果 |
|---|---|---|
| routes-28 `AMBLE=0x9f` | 切回不重启，下一个 dispatch 前在命令流里重启 | 无故障，但 draw 行缺失，发布 0 |
| routes-29 `preempt-fix-2` | 每个 draw/dispatch/stage 行前在命令流条件重启 | 11492 次无故障；每组缺 1–11 行，发布 0 |
| routes-42 | + dispatch/stage **结束标记**前也重启 | 10051 次无故障；7 个 CB 基本完整，13 次中 1 次完整发布 |
| routes-43～46 | BV 用内存标志、去掉切走 marker、draw 包前再重启 | 无明显改善（最好 4/13） |
| routes-47（诊断） | 扫描记录环找缺失行 | 缺的全是"有 Begin、缺结束记录"的 dispatch |
| routes-48 | dispatch 结束标记前加 WFI | **8684 次，13/13 发布** |
| routes-49 | 最小组合 = routes-42 + dispatch 结束前 WFI | **8943 次，13/13 发布** |

routes-47 缺行的原因：dispatch 结束采样要等 dispatch 完成，这个等待点本身可以被抢占。如果在这里切走，切走 amble 会停掉 producer；而重启检查已经执行过了，切回后这次采样就丢了。在重启检查之前先 WFI，切换就会落在检查之前。

## 5. 根因

1. DBGC LOPC producer 和触发器是全局 GPU 状态，抢占不保存它们。固件只按 CP 保存/恢复 scope 簿记（`$13/$14`）。
2. **原故障**：原实现切回时在 PREAMBLE amble 里重写 DBGC 触发器（连同整套配置）。在 A830 / SQE `0x01500081` 上，这会让 HLSQ 卡住。之后在 compute dispatch 的同步点，BR 在 fxn1865 里永远等不到 `WFI_PEND_CTR` 归零，切出无法完成，KGSL 10 秒后报 `Preemption Fault cur=2 next=0`。只写触发器就会卡（`SWITCH=0x3`），不写任何 DBGC 寄存器就不卡（`AMBLE=0x13`）。至于为什么写触发器会让 HLSQ 卡住，属于硬件/固件内部，没有进一步证据。
3. 在 PREAMBLE 里 start 已停的 producer 也没用：固件在 PREAMBLE 之后按切走时保存的状态恢复（`SWITCH=0x54`）。
4. 让 producer 跨切换一直跑同样不行（4.3）：别的上下文会挂死，本方记录流被写坏。

## 6. 修复

提交 `cd346516b4f`（分支 `codex/shadps4-turnip-pil-fix`，父 `270d7e5b7c2`，取代禁抢占的 `e54a6a6f6d5`；代码与验证用的 `refs/wip/pil-final` = `29224d294ad` 相同，只改正了一句注释），只改 `tu_cmd_buffer.h` +4 行、`tu_pil_scope.cc` +59/−8 行，代码与 routes-49 相同，没有实验开关。

- **切走**（POSTAMBLE）：保持原样，drain、保存写指针、写 `0x754/0x7d5 = 1` 停 producer。
- **切回**（PREAMBLE）：只做 `bind_vertex_stream`（流基址）和 `scope_cursor(reload)`（写指针）。去掉 WFI、`CP_WAIT_FOR_ME`、`emit_vertex_config` 和 marker `0x70002`。
- **命令流重启** `restart_stopped_scope`：插在每个采样点之前，包括 draw 行开始（`tu_pil_draw_boundary`）、dispatch 开始/结束标记和 stage 标记（`tu_pil_stage_boundary`）。代码只在 BR 上执行：
  ```c
  CP_COND_REG_EXEC(REG_COMPARE_IMM, 0x7d5 == start, 1 dword)   // producer 在跑：只执行下面的 NOP 头，跳过整块
  CP_NOP(6)
  WFI; CP_WAIT_FOR_ME
  IB(本录制的配置 IB)                                         // 与 scope 初始启动完全相同
  ```
  记录环已写满（`pil_ring_full`）时不重启。配置 IB 和 start 值在 `scope_context_boundary` 开始 scope 时记到 `cmd->pil_restart` / `pil_restart_start`，scope 结束时清空。
- **dispatch 结束前 WFI**：`if (end && cmd->pil_restart.size) tu_cs_emit_wfi(cs);` 放在重启检查之前，让可能的切换落在检查之前。
- 命令空间预留从 6 增加到 32 dword。

各部分为什么必需，见第 4 节对照：去掉结束标记前的重启，每个 CB 丢 1–11 行（routes-29）；去掉 WFI，大约一半重放丢 1 行（routes-42/44/45）；BV 标志、去掉切走 marker、draw 包前再重启都不需要（routes-49 = 最小组合）。

**代价**：每个采样点多一个条件块（不重启时只执行判断和跳过）；真的被抢占过时，多一次 WFI 和配置重放；每个 dispatch 结束前多一个 WFI，只在 PIL 采集期间才有。

## 7. 官方 UMD（QGL）是否也有这个问题

结论分三层。

### 7.1 不是同一个 bug

原故障来自我们的 Turnip 实现：切走停 producer、切回在 PREAMBLE 里重配。

QGL 的做法不同。静态分析对象是 bug_reports 归档的 `0855.0.14` `vulkan.adreno.so`（build id `e308d26a…`，SHA `718f23ec…`，IDA 工作区 `qcom-vk-0855-0-14`）：

- `sem_qgl_cmd_begin_monitor` → `sub_2ffae0` 生成 monitor 启动命令。
- `sub_300390` 生成抢占 amble：
  - 切走 = marker `0x70001` + 采样 + drain + 保存写指针，**不写 `0x754/0x7d5`，即不停 producer**。
  - 切回 = 重绑基址 + memcpy 一份 121 dword 的配置模板（`sub_2ff930` 生成，与 Turnip `emit_vertex_config` 逐项相同，含触发器和以 `0x7d5==start` 为条件的 start）+ 恢复写指针 + marker `0x70002` + 采样。
- 调用者 `sub_145860` 用 `CP_COND_REG_EXEC`（分 BR/BV）加 `CP_SET_AMBLE` 安装 PREAMBLE/POSTAMBLE。
- 非 LOPC 的旧路径 `sub_300710` 则直接用 `WAIT_FOR_ME + CP_SCOPE_CNTL{disable_preemption} + CP_BARRIER` 禁抢占。

所以在 QGL 里 producer 从不停，切回时条件 start 被跳过，不存在"切回时重启 producer"这一步。

注意：这份 `0855.0.14` 与 Swan 上实际安装的驱动不是同一个文件（Swan `/vendor/lib64/hw/vulkan.adreno.so` SHA 为 `7ccb48eb…`，版本 512.855.0）。

### 7.2 但按我们的实验，QGL 的 LOPC 设计在 A830 开抢占时也站不住

QGL 设计有两个要素，我们在 Turnip 里逐一复刻后在 Odin3 上都出了故障：

- **producer 跨切换一直跑**（`preempt-vendor-1`、`SWITCH=0x0`）：触发器在另一个上下文的 draw 上照样采样，并用对方页表写记录。压力上下文和随后的 systemui `gpu timeout`（status `00CC1005`/`00EC1415`，BR 在 SQE `0x74b`），本方记录流解析失败。
- **切回 PREAMBLE 里写触发器**（QGL 模板里有，`SWITCH=0x3` 只写这部分）：原样触发 `Preemption Fault cur=2`。在 `preempt-vendor-1` 里没看到它，是因为压力上下文先挂了（只切换了 858 次）。

这是用 Turnip 复刻得出的推断，**不是对 QGL 本身的实测**。我们没有在抢占压力下实测过 QGL 自己的 LOPC 模式，原因有二：

- RenderDoc 在官方驱动上的 draw trace 故意不传 `qpTraceLowOverheadSampling`（`QComCounters.cpp:146–149`，A840 上该模式的逐 draw CLOCKS 不对），官方驱动走的是经典计数器模式；
- GoW4 这帧是 Turnip 上抓的，官方驱动缺 `VK_KHR_maintenance8` 等能力，回放不了（`swan-system-base-1`）。

PIL 自己的默认选项会带上 LowOverheadSampling。所以用默认选项采集的工具（而不是 RenderDoc）在 QGL 上会走 LOPC 路径，这条路径在抢占下的表现仍待实测。

### 7.3 官方驱动在 Swan 上实测：经典计数器模式下也有抢占相关的页故障，机制不同

证据在 `build/validation/swan-pil-preempt-20261201/`。设置：

- Swan（`PB3110PGL6240001G`，Adreno 840）；
- 官方系统驱动（`--replay-driver system`，`7ccb48eb`）；
- SPR 抓帧 `spr-xulixiang-20261107.rdc`，28 个 EID；
- `--draw-counters pico`；
- 同一个压力工具，2 ms。

| 运行 | 抢占次数 | GPU 故障 | 发布 |
|---|---|---|---|
| `swan-spr-base-1`（无压力） | 3222 | 无 | 28/28 |
| `swan-spr-press-1` | 8019 | 两次 CP 写转换故障：压力上下文 ctx 51 写地址 `0x0`，回放 ctx 52 写地址 `0x18` | 28/28 |
| `swan-spr-press-halt-1` | — | 压力工具没起来，作废 | 28/28 |
| `swan-spr-press-halt-2`（`ft_pagefault_policy=0x2` halt） | 7966 | 回放 ctx 52 ts 100 写 `0x91f69c7c060`（未映射），CP；已抓快照 | 28/28 |
| `swan-spr-press-halt-3` | 7868 | 无 | 28/28 |

- 有效的 3 次压力运行中 2 次出现 CP 写页故障，无压力的 1 次没有。GPU 没有挂死，数据照常发布。
- 快照 `swan-pil-pf-halt-2-snapshot.{bin,db}` 解码出官方驱动在这个模式下的做法：
  - 主 IB 里，每个采样序列用 `CP_SCOPE_CNTL 1`（禁抢占）→ `CP_BARRIER` → `CP_UNKNOWN_0x4b`（17 dword，引用每管线地址寄存器 `0x833/0x834`）→ `CP_SCOPE_CNTL 0`（恢复抢占）包住。也就是只在采样这一小段禁抢占，draw 本身仍可抢占。
  - BV POSTAMBLE（`0x4052a57e14`，410 dword）是 `CP_BARRIER` + `0x4b` + 66 条 `CP_REG_TO_MEM_OFFSET_REG`，存 RBBM 性能计数器（`0x1c6`–`0x336`）和 GBIF_PERF_CNT_LO_2/3，最后 `CP_REG_TO_MEM` 存 `0x833`。即切走时给全部计数器拍快照。
  - 对应的 PREAMBLE（411 dword）未被快照捕获。
- 是哪条命令写到了 `0x0/0x18/0x91f69c7c060` 没有定位。写地址像"空基址 + 偏移"或高位被破坏的地址；amble 里用基址寄存器做 `REG_TO_MEM_OFFSET_REG` 是嫌疑之一，但没有证据。
- Swan 上没跑过"只开压力、不跑 PIL"的对照。压力工具在 Odin3 上跑过上万次提交都没出过页故障，但不能完全排除它在 Swan KGSL 上的影响。

### 7.4 不改官方 UMD 能做什么

QGL 的 amble 逻辑是 UMD 生成的命令，不改驱动（或二进制补丁）就修不了它本身。能做的只有绕开：要么不用有问题的模式，要么让被测的 command buffer 不在采集区间内被抢占。

| 办法 | 怎么做 | 能解决什么 | 代价与限制 |
|---|---|---|---|
| 不用 LOPC 模式 | 启动 trace 时不传 `qpTraceLowOverheadSampling`（RenderDoc 在官方驱动上已是如此，`QComCounters.cpp:146–149`） | 避开 7.2 推断的 LOPC amble 问题 | 经典模式开销大；Swan 上经典模式在抢占下仍有 7.3 的页故障 |
| 采集期间关掉 IB 中途抢占 | root 写 debugfs `/sys/kernel/debug/kgsl/kgsl-3d0/preemption/preempt_level` 为 0（只在提交边界切换；`adreno_debugfs.c:600`，hwsched 下会给 GPU 重新上电），或写 sysfs `/sys/class/kgsl/kgsl-3d0/preemption` 为 0 整个关掉抢占（`adreno_hwsched.c:2181`）；采完改回原值 | 被测 command buffer 不会在 scope 中途被切走，两种 amble 路径都不会在采集区间内执行 | 需要 root，全系统生效：采集期间高优先级上下文（Swan 上的 XR 合成/timewarp、systemui）要等当前 command buffer 跑完，会掉帧、卡顿。Odin3 上 10-12 的计算状态实验用过 `preempt_level=0` 且确实生效；但它能否消除 Swan 经典模式的页故障，还没测 |
| 提高被测进程的 GPU 优先级 | Swan 普通 App 可用 ByteGPU 动态优先级（`gprio_dyn_gen5`，bug_reports `swan_gpu_context_priority.md`，范围 4–15）；Vulkan `VK_QUEUE_GLOBAL_PRIORITY_REALTIME` 需要 QGL 设置 `allowRealtimePriority`，并受 KGSL 限制（Swan 日志里出现过 `context prio has been restricted from 4 to 8`） | 只能减少比它低的上下文造成的抢占 | 拿不到最高一级，合成器等系统上下文照样会抢占，不能根治 |
| 减少抢占源 | 熄屏、停掉无关的 GPU 应用后再采 | 降低出现概率 | Odin3 熄屏无压力时一次 stages 仍有约 98 次抢占，不可靠 |

QGL 设置（`qgl_config.txt` / `setprop` 覆盖，不改二进制）里没有找到控制 PIL 采集抢占的项。0855.0.14 设置表里与抢占相关的只有 `LPACENABLED`、`allowRealtimePriority` 和 `EnablePriorityReset`。

想彻底修，只能改 UMD 生成的 amble：按第 6 节的方式切走时停 producer，切回只恢复流，由命令流在采样点前重启。这需要高通改驱动，或者我们对 `vulkan.adreno.so` 打二进制补丁，后者等于改了 UMD。

**一句话**：我们的 Preemption Fault 是 Turnip 自己的实现问题，官方驱动不会以同样方式触发。但官方驱动的 PIL 采集在抢占下也不干净：它的 LOPC 设计按我们的复刻会出故障，它的经典模式在 Swan 上实测有 CP 写页故障。后两点都还没有对官方驱动本身做到根因级的确认。

## 8. 未覆盖与限制

- 只在 Odin3（A830，SQE `0x01500081`）上验证。Swan（A840）上没有用这个 Turnip 修复跑 GoW4：Swan 的 shadPS4 与回放环境是另一套，GoW4 rom 已拷到 Swan，未继续。
- 只验证了 GoW4 标题菜单这一帧的重放，没有在游戏实时运行中采集。
- 压力模型是单个优先级 1 上下文每 2 ms 提交一次。更复杂的混合（多个上下文、BV/LPAC）没测。
- 硬件层面"PREAMBLE 里写 DBGC 触发器为什么会让 HLSQ 卡住"没有解释，只有现象证据。修复绕开了它，而不是解释了它。
- BV 侧没有独立的重启：重启块只在 BR 执行、读全局 `0x7d5`。routes-49 的 13/13 说明当前帧够用，但 BV binning 采样跨切换的完整性没有单独验证。

## 9. 证据与复现

- Odin3 运行目录：`build/validation/pil-counters-odin3-20261130/`。每轮有 `preempt-*.run.txt`（摘要）、`*.logcat.txt`、`*-dmesg.txt`，故障时还有 `*-snapshot.{bin,db}`。关键几轮：
  - `preempt-ctl-2`（原故障，含快照）
  - `preempt-switch3-1`（只写触发器即故障，含快照）
  - `preempt-vendor-1`、`preempt-switch0-1`（producer 跨切换运行，对方挂死）
  - `preempt-fix-2`、`preempt-restart2-1`、`preempt-diag-1`
  - `preempt-dispwfi-1`、`preempt-min-1`、`preempt-final-1`、`nopress-final-1`（修复）
- 复现命令：
  - 构建：`MSYS_NO_PATHCONV=1 wsl -d Ubuntu -u root -- bash build/validation/gow4-pil-odin3-20261130/scripts/wsl_turnip_pil.sh <提交全哈希> pil-routes-N`
  - 一轮带压力的运行：`PRESSURE_US=2000 bash scripts/preempt_run.sh <安装目录> <名字> ""`。它会排空旧快照、起压力工具、安装驱动、跑 `stages`、在故障计数变化时拉快照和 dmesg。
- 修复驱动包：`build/validation/pil-counters-odin3-20261130/turnip-files-routes-50`（`vulkan.ad07xx.so` `37652c84…`）。
- Swan 官方驱动对照：`build/validation/swan-pil-preempt-20261201/`（`swan_run.sh`、`swan-spr-*`、`swan-pil-pf-halt-2-snapshot.*`）。
- QGL 静态分析：bug_reports `qualcomm_gpu_driver/versions/0855.0.14/modules/vulkan.adreno.so/e308d26a…_718f23ec/`（ELF 走 LFS）；本机解出的副本在 `D:/workspace/umd-0855-0-14/vulkan.adreno.so`。
- 逐轮笔记：共享笔记 `turnip-pil-counters-notes.md`（PIL 计数器会话组）。

## 10. 状态

- 12-01 晚经用户批准，Turnip 本地分支 `codex/shadps4-turnip-pil-fix` 已换到 **`cd346516b4f`**（父 `270d7e5b7c2`），并经用户批准推送到 `tencentmalos/mesa-mirror` 的同名分支（远端核对为 `cd346516b4f`）。相对已推送的 `codex/shadps4-turnip-pil-counters`（`2373a4902c2`），新增 `63f75fa70cb`、`270d7e5b7c2`、`cd346516b4f` 三个提交。父仓 `references/mesa-turnip` 的子模块引用尚未改到这里，由父会话决定。
  - 它与 `29224d294ad` 的唯一差别是改正了一句注释和提交说明。原文 "Swan's QGL, which keeps it running: GPU page faults" 把 Swan 的页故障归到了 producer 跨切换运行上；按 7.3，那次 Swan 运行走的是经典计数器模式，这个归因不成立。
  - 改正后的注释行数不变，代码不变。
  - 用 `cd346516b4f` 重编得到 `build/turnip-pil/pil-routes-51`（`vulkan.ad07xx.so` `eabb73ec…`，安装包 `turnip-files-routes-51`）。它与已验证的 routes-50（`37652c84…`）文件大小、`.text`/`.rodata`/`.data*`/`.eh_frame` 大小都相同；不同的只是编进去的版本串 `Mesa 26.3.0-devel (git-29224d294a)` → `(git-cd346516b4)`，以及由此带来的只读数据排布和 Build-ID 变化。该构建没有重新上机。
- 旧分支指向保留在 `refs/backup/pil-fix-disable-preempt`（`e54a6a6f6d5`），`refs/wip/pil-final`（`29224d294ad`）也保留。
- 工作区替换前的未提交实验改动备份在 `build/validation/pil-counters-odin3-20261130/mesa-worktree-uncommitted-before-replace.patch`。
- Odin3 已恢复到 routes-15 驱动（`441733ce`），`debug.mesa.tu.*` 全空，两台设备上的压力工具已删除，Swan `ft_pagefault_policy` 已恢复为 `0x0`。
