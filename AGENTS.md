# AI Agent 安全操作规范（Lenovo Legion Tab Y700 5th Gen / `TB-323FU` / `baldur` · 个人纯 macOS Fork）

本仓库为面向个人设备的 `baldur`（`TB-323FU`）纯 macOS 深度优化 Fork。任何操作本仓库或辅助刷机的 AI 助手必须遵守以下边界：

1. **严禁修改底层引导与硬件校准分区（救砖红线）**：
   - 禁止对 `xbl*`、`abl*`、`tz*`、`aop*`、`devcfg*`、`uefisecapp*`、`persist`、`devinfo`、`oemowninfo` 执行任何写入或擦除操作；
   - LUN0 上位于 `userdata` 之前的所有原厂保护分区（含 `super`、`vbmeta*` 等）默认保持不动，除非已完整备份 9008 底包与原始 GPT 并经用户明确确认。
2. **解锁 BL + 纯 macOS 单系统 + A/B 双槽救砖**：
   - 允许在个人已解锁 BL 设备上使用 `fastboot flash` / `fastboot set_active` 更新 `macos_esp`、`boot_b` 等分区；
   - **必须保留 A/B 双槽机制**：建议 `boot_a` 固定保留已知稳定的 macOS UEFI（或极简 Recovery / Linux 维护镜像），`boot_b` 用于日常测试与迭代，配合 `tries=1` 或 `fastboot set_active` 实现安全回退；
   - 严禁 12GB / 16GB 内存版本的 UEFI 与 `macos_esp` 混刷，也严禁向非本机刷写来源不明的 `efisp`。
3. **SPMI v8 写操作必须满足 XPU 安全门控**：
   - SM8850 SPMI Arbiter v8 最大外设数为 `8192`（Bus0=2048，不可写死 `< 2048`）；
   - 对任意 PMIC 寄存器发起写入前，必须确认 `chnl_owner == 0`（EE 0），且先在 `chnls + 0x200 * apid` 上执行只读 `ExtReadL` 校验其 `TYPE/SUBTYPE` 与 `obsrvr + 0x20 * apid` 一致。
4. **保持诊断回传**：保留 `baldur-diag-flush.sh` 将诊断日志落盘至 LUN0 `macos_nvram`（`sda16`），严禁添加强制自动重启参数 `baldur-reset-after`。
5. **禁止提交专有二进制**：严禁向公开 Git 仓库提交 Apple SDK、macOS 镜像、KDK 或闭源厂商固件大文件。
6. **统一代号规范**：本项目设备代号为 `baldur`（`TB-323FU`），新增驱动、LaunchDaemon/Agent、boot-arg 与文档均使用 `baldur` / `Baldur` 命名。
