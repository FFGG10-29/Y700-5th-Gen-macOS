<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
[English](README.en.md)

`baldur-bench cpu 5 8` 先跑单线程、再跑八线程，输出整数依赖链的百万次迭代/秒，数值越大越好。这是微基准，不是综合 CPU 得分。线程统一起跑，打印 checksum 防止编译器删除工作。

在 macOS 上，`BALDUR_BENCH_PHASE_MARKERS=1 baldur-bench cpu 5 8` 会在每个阶段开始和结束时向 stderr 写一行 JSON 并立即刷新。记录包含 `phase`（`start` 或 `end`）、`workers` 和 `capture_ns`，与遥测共用 `CLOCK_MONOTONIC` 纳秒时钟。按同一线程数的起止时间归类样本，切换线程数的空档单独统计。stdout 仍输出原有的两行结果。

在项目钉住的构建容器内运行 `python3 userland/bench/build.py OUTPUT`；设置 `MACOS_SDK`、`LD`（项目 darwin-ld）、`SIGNER`（rcodesign）。Linux 目标需要 aarch64 glibc 头文件和链接库，Clang 从 `/usr` 的交叉 GCC 工具链读取。输出 macOS arm64e、Linux aarch64 及 `cdhash.txt`；把该 SHA-256 CodeDirectory 的 20 字节摘要交给现有 `trust_bundle`，与原信任清单合并。两平台均用 Clang 21、`-O2`。Ubuntu 本机也可 `gcc -O2 -pthread baldur-bench.c -o baldur-bench`，但 GCC 与 Clang 结果不应混为同编译器对比。

`baldur-bench freq` 读取 Sm8750Thermal 的 SCMI 读回档位或 Linux cpufreq sysfs。这些是固件报告的档位，不是周期计数器测出的瞬时频率。

Sm8750Thermal 的 `kern.baldur_cpu.mode`：0 恢复启动档，1 固定档，2 负载 governor（默认）。`fixed0_khz`、`fixed1_khz` 选择固定频率；`cap0_khz`、`cap1_khz` 限上限。0 表示固件最高档；非零向下取可用档位，低于最低档时取最低档。所有模式保留温度保护。配置下一次采样生效，通常 100 ms，若固件要求更长间隔则遵守固件值。

默认 governor 按每簇的 CPU 需求调频。需求取两者中较大的一个：每核 100 ms 窗口的忙碌率，以及跟随线程的利用率。后者来自调度器的上下文切换回调，按 32 ms 半衰期衰减，做法同 Linux PELT；线程换核时利用率跟着走，所以在几个核之间迁移的单线程不会被误判为不忙。目标利用率 80%，达到 90% 时直接请求固件最高档，空闲时取最低档；没有电池模式限频、持续档上限或延迟降档。100 ms 和负载阈值是可调整的软件策略，不是硬件额定值。最高档来自本机 SCMI 表；固件仍可施加硬件保护。`ioreg -r -n Sm8750Thermal -l` 可读回每档停留时间（`cpu<d>-residency-ms`）、每核忙碌格数（`cpu-busy-ticks`）和跟随线程抬高档位的次数（`cpu<d>-task-raised-samples`）。

`baldur-bench frames 10` 在 macOS 读取 NativeGopDisplay 的 `frames-shown` 增量，需显示驱动导出该累计属性；没有属性时明确失败。它对应真正提交到显示硬件的新内容：DPU 目标在 vsync 锁存成功，或全部复制线程完成向面板缓冲的写入；切回面板缓冲时还须确认目标锁存。重复刷新、未锁存的原目标重显、未完成任务及失败复制不计数；成功重试只计一次。它不是完整面板扫描结束的计数，不能用 vblank 数代替。在 Linux 输出 DRM trace 命令；root 下可直接运行 `baldur-bench drmframes 10`，用 `trace_clock=mono` 采集 `drm:drm_vblank_event_delivered` 事件，输出与 macOS `trace capture` 同结构的帧间隔 p50/p95/p99 与长帧占比。

扩展子命令（两端同一源码、同一编译器）：

- `baldur-bench wakeup [s=10] [interval_us=1000] [stress=0]`：cyclictest 式周期性绝对时间唤醒延迟（macOS `mach_wait_until`，Linux `clock_nanosleep(TIMER_ABSTIME)`），支持空闲（`stress=0`）与满载（`stress=8`）。
- `baldur-bench stream [mb=64] [iters=10] [threads]`：标准 McCalpin STREAM（Copy、Scale、Add、Triad）多线程内存带宽测试，输出中位数与最佳值（MB/s）。
- `baldur-bench storage <dir> [mb=256] [rand_ops=4000]`：在指定目录的临时文件上测 1 MiB 顺序写/读与 4 KiB 随机读/写（macOS `F_NOCACHE`，Linux `O_DIRECT` + `fsync`），完后删除临时文件。
- `baldur-bench trace <on|off|dump|capture [s=10] [prefix]|analyze <gpu.bin> <disp.bin>>`：开关并读取 `Sm8750Gpu` 与 `NativeGopDisplay` 的默认关闭时间戳环（`machdep.baldur_trace_{gpu,display}[_on]`），输出 JSON 格式的帧间隔与每帧各段耗时分解（提交、GPU 渲染、等栅栏、翻页锁存、GPU 频率）。
- `baldur-bench touchlat [samples=50] [settle_ms=150]`：触摸移动注入到首个上屏帧锁存的延迟（macOS `machdep.baldur_touch_inject` `move_abs` 到首个 `kBaldurTraceShown`；Linux `uinput` 移动到首个 `drm_vblank_event_delivered`）。
- `baldur-bench telemetry [s=10]` 输出 CPU 各簇频率驻留增量，每秒采集一次 GPU 和电池读数，包含起止两个端点。Linux 保持原有的 sysfs 输出。
  - macOS 的每条样本分别记录 BaldurPower（`capture_ns`）、AppleSmartBattery（`apple_capture_ns`）和 AGXAccelerator（`gpu_capture_ns`）的采集时间。`metrics` 列出各指标的来源、尝试次数、有效和无效次数及拒绝原因。数值 0 表示实际读到零，`null` 表示读数不可用。
  - `pack_temp_mc`（毫摄氏度）和电池起止温度（摄氏度）只取自 `BaldurPower.PackTemperatureCentiC`，例如 2500 对应 25.00 °C。基准测试要求 `TelemetryValid` 为真、刷新时间与上次有效采样时间相同、距采集时刻 0 至 10 秒。这项检查无法证明各字段原子更新。`repeated_refresh_markers` 统计可读的 `LastRefreshUptimeMS` 中重复出现的次数。
  - BaldurPower 提供原始电流（µA）和物理接入指示 `ExternalOnline`。每条样本的 `supply_observations` 保留 Apple 的物理接入指示 `AppleRawExternalConnected` 和策略状态 `ExternalConnected`，两个物理指示均可用时还会记录差异 `raw_external_conflict`，仅供诊断。发布失败后，Apple 可能仍保留旧值和 `TelemetryValid=true`。因此样本外层的对应三项均为 `null`，有效次数为零。若没有更具体的失败原因，记录为 `apple_freshness_unverified`。缺乏依据的电池汇总值、实测负载、纯电池供电判定及耗电量均输出 `null` 并注明原因。
  - `gpu_requested_mhz` 记录驱动就绪时的缓存频率请求。`gpu_active_mhz` 还要求驱动报告 GX 已开启，且请求值为正、未超过驱动报告的上限。GX 为零也可能是 GMU 不可读。驱动就绪时，`gpu_busy_pct` 要求 `BaldurGpuDcvs=1`，`gpu_ifpc_pct` 要求 `BaldurGpuIfpc=1`。只要对应采样器已开启，即使 GX 关闭，读到的零值也有效。采样器关闭时，对应百分比输出 `null`，拒绝原因计入 `sampler_disabled`。`gpu_ifpc_enabled` 仍可报告零。停滞和 SMMU 故障增量只使用相邻的有效计数，遇到缺读、驱动离线或计数回退时重新建立基线。
- `baldur-bench modes [WxH]`（macOS）：列出主屏的全部显示模式（含 HiDPI 档位），带 `WxH` 时把当前会话切到该尺寸的 HiDPI 模式；要在控制台用户的会话里运行。

比较时固定分辨率、刷新率、供电、温度起点、线程数、工具版本和操作脚本；每种配置至少三次，保留每次结果并报告中位数。先测 mode=0，再测 mode=2，最后用相同二进制工作负载测 Ubuntu；另记温度及频率读回。帧数在相同操作时间窗内独立测，不与 CPU 压力测试同时跑。
