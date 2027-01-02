# BaldurFaceID：前摄 2D 刷脸解锁与 `sudo` PAM 原型

基于 Lenovo Legion Tab Y700 五代（`TB-323FU` / `baldur`）原生前置摄像头内核驱动 `Sm8750Camera`（`GC08A8`）+ macOS 原生 **Apple Vision** 人脸关键点检测，为本机提供两项便捷解锁能力：

1. **`BaldurLockScreen` 亮屏自动刷脸解锁**：通过 root 守护进程 `local.baldur.faceid`（UNIX Socket `/var/run/baldur-faceid.sock` + `getpeereid` UID 校验）在锁屏时拉起前摄识别，匹配即自动解锁；手动输入 PIN / 手势 / 密码时立即取消相机采集，解锁后 0 后台占用。
2. **终端 `sudo` 刷脸认证（`pam_baldur_faceid.so`）**：接入 macOS 原生 `/etc/pam.d/sudo_local`（系统升级不覆盖），自动跳过 SSH 会话与未录入用户，超时或相机不可用时返回 `PAM_IGNORE` 无缝回退密码，永不锁死 `sudo`。

> **安全边界提示**：本工具基于 2D 可见光前摄（非红外结构光、无 Apple SEP 硬件隔离），定位等同于安卓平板自带的 2D 刷脸——适合日常亮屏便捷解锁与本地 `sudo` 提权，**无法替代 Apple Pay、Keychain 主密码或系统级 Touch ID 令牌**；连续输错触发 `BaldurLockScreen` 强密码锁定时也会自动跳过刷脸。

## 前置条件

1. 打包 ESP 时开启摄像头驱动（`Sm8750Camera` 默认按需分配 DMA，不再与 USB OTG 冲突）：
   ```bash
   python3 tools/pack-baldur-esp.py --with camera
   ```
2. macOS 内已安装 Command Line Tools（提供 `clang`）。

## 安装与录入

在平板 macOS 终端执行：

```bash
cd tools/baldur-faceid
chmod +x install_faceid.sh uninstall_faceid.sh

# 仅安装锁屏刷脸与命令行工具：
sudo ./install_faceid.sh

# 如需同时开启终端 sudo 刷脸：
sudo ./install_faceid.sh --enable-sudo-pam
```

录入与实测：

```bash
# 录入 5 帧正面人脸（支持四向自动旋转检测）
sudo baldur-faceid enroll

# 单独测试识别分数与耗时
sudo baldur-faceid verify

# 查看摄像头驱动、模板与守护进程状态
baldur-faceid status
```

## 调优与卸载

配置文件位于 `/etc/baldur_faceid.conf`：
- `THRESHOLD=0.78`：余弦相似度阈值（范围 `0.50..0.98`，调高更严格，调低更宽松）。
- `TIMEOUT_MS=2500`：单次验证超时毫秒数。
- `REQUIRE_FRAME_DIFF=0`：设为 `1` 可要求连续两帧命中且存在微动差异。
- `LOCKSCREEN_ENABLE=1`：设为 `0` 可关闭锁屏自动刷脸（仅保留 `sudo`）。

卸载：
```bash
sudo ./uninstall_faceid.sh --purge-data
```
