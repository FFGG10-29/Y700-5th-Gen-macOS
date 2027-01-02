# AI Agent 安全操作规范（Lenovo Legion Tab Y700 5th Gen / `TB-323FU` / `baldur` · 锁 BL 双系统 Fork）

本仓库为面向个人设备的 `baldur`（`TB-323FU`）**锁 BL（`efisp`）+ 128 GiB Android（ZUI / ColorOS）+ macOS 双系统**深度优化 Fork。任何操作本仓库或辅助刷机的 AI 助手必须严格遵守以下硬性红线：

1. **严禁修改受保护的 AVB / 系统与硬件校准分区（救砖与防红屏红线）**：
   - 禁止对 `recovery`、`dtbo`、`vbmeta`、`vbmeta_system`、`vendor_boot`、`super`、`xbl*`、`abl*`、`tz*`、`aop*`、`devcfg*`、`uefisecapp*`、`persist`、`devinfo`、`oemowninfo` 执行任何写入或擦除操作；
   - LUN0 上位于 `userdata` 之前的所有原厂保护分区（原厂 ZUI 为 `#1..#15`，ColorOS 17 为 `#1..#13`）必须保持一字节不动。
2. **保持 BL 锁定（`efisp`）+ A/B 双槽安全回退（128 GiB Android + macOS 双系统）**：
   - 严禁建议或执行 `fastboot flash` / `fastboot boot`（设备保持锁 BL / Verified Boot `green`）；
   - 严禁向本机刷入上游 `superturtlee/gbl_root_canoe` 或来源不明的 `efisp`（避免永久掉 Google 远程密钥 / Widevine L1）；
   - 严禁 12GB / 16GB 内存版本的 UEFI 与 `macos_esp` 混刷；
   - 重打包 `boot_b` 的 SM8850 UEFI 镜像必须以**当前现役 Android 系统（ZUI 或 ColorOS）现场备份的 `boot_a`** 为底座，禁止跨系统/跨版本复用旧 `boot_a` 备份；
   - 分区采用 `tools/baldur-partition.sh --android-gb 128 --apply`（保留 128 GiB 给槽位 A Android `userdata`，剩余空间分配给 `macos` + `macos_esp` + `macos_nvram`）；
   - 日常更新仅通过 Android Root 写入 `macos_esp`：通过 `adb shell -T` 将压缩镜像送入 `baldur-arm-once.sh --update-esp-stdin`，由脚本统一执行固件预检、单次启动设置和失败回退；只有成功退出且输出 `ARMED_OK` 才允许重启，详见 [刷机指南](docs/FLASHING_AND_DUALBOOT.md)。
   - 双系统选单采用**双端自动续期**机制，实现每次开机/正常重启进入 `macos_esp` 图形选单（`BaldurBootGui.efi`）：
     - **Android 端**：安装 `tools/baldur-boot-gui/deploy_dualboot_gui.sh install --remember`，由 KernelSU 模块 `dualboot_bootmenu` 每次进 Android 自动预置下一次启动进入槽位 B 选单（`IBootControl` + `baldur-set-tries1`，`tries=1, successful=0`）；
     - **macOS 端**：`unixnu.toml` 默认携带 `baldur-menu=1`（`tools/pack-baldur-esp.py` 默认开启，可用 `--without restart-menu` 关闭），正常重启且 Data 同步完成后由 `NativeRamBlock` 自动为 `boot_b` 续期一次以再次进入选单；崩溃或强制长按重启仍自动回退槽位 A Android，严禁在锁 BL 下将 `boot_b` 写死为永久 `successful=1`。
3. **SPMI v8 写操作必须满足 XPU 安全门控**：
   - SM8850 SPMI Arbiter v8 最大外设数为 `8192`（Bus0=2048，不可写死 `< 2048`）；
   - 对任意 PMIC 寄存器发起写入前，必须确认 `chnl_owner == 0`（EE 0），且先在 `chnls + 0x200 * apid` 上执行只读 `ExtReadL` 校验其 `TYPE/SUBTYPE` 与 `obsrvr + 0x20 * apid` 一致。
4. **保持诊断回传**：保留 `baldur-diag-flush.sh` 将诊断日志落盘至 LUN0 `macos_nvram`（`sda16`），严禁添加强制自动重启参数 `baldur-reset-after`。
5. **禁止提交专有二进制**：严禁向公开 Git 仓库提交 Apple SDK、macOS 镜像、KDK 或闭源厂商固件大文件。
6. **统一代号规范**：本项目设备代号为 `baldur`（`TB-323FU`），新增驱动、LaunchDaemon/Agent、boot-arg 与文档均使用 `baldur` / `Baldur` 命名。
