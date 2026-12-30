# 解决 MacBook 扩展/镜像屏幕到 Y700 五代（macOS）黑屏

在 MacBook（实测 `Mac17,9` / Apple M5 Pro / macOS 27.0.1 `26A434`）通过「系统设置 → 显示器 → `+`」将 **Y700 五代（`TB323FU` / `Mac17,11` / macOS 27.3 `26C5035r`）** 作为扩展/镜像外接显示器时，连接可成功建立且零丢包，但平板屏幕全黑。

---

## 一、根因（双端实时日志验证）

1. **发送端默认走 AVConference UDP 镜像并强制编码 HEVC 4:4:4**
   - 即使接收端（Y700）写入 `receiverSupports444 = false`，只要 `/info` 仍通告 `hasUDPMirroringSupport = True`，MacBook 仍走 `APEndpointStreamScreenUDP`。
   - 该路径下 `VCHardwareSettingsMac` 忽略 `receiverSupports444 = false`，发送端 `VTEncoderXPCService` 强制使用 **`HEVC_Main444_AutoLevel`**（分 4 条 `2300 × 368` tile）。
2. **Y700 Iris VPU 硬解不支持 4:4:4，解码帧数恒为 0**
   - `Sm8750VideoCaps.h` / `Sm8750VideoHEVC.h` 仅允许 HEVC profile `1/2/3`（Main / Main10 / Main Still Picture），`Sm8750VideoAVC.h` 仅允许 8-bit 4:2:0。
   - Y700 `avconferenced` 报错：
     ```text
     <<<< ParavirtualizedVideoDecoder >>>> VTVideoDecoderStartSession failed for 2300 x 368 with error -12910
     [ERROR] VideoDecoder_NewFormat_InitDecoder:1150 VCPDecompressionSessionCreate: error=-12910
     [ERROR] _VideoReceiver_DecodeFrame:2453 VideoPlayer_DecodeFrame failed (80040011)
     videoRxAvgFrameRate=57.33, packetReceived=1456, decodedFrameCount=0, decodedFullFrameCount=0
     ```
3. **不能在平板端关闭 `AVConfBasedMirroringReceiverAllowAllDevices`**
   - 关闭后 `/info` 中的 `hasUDPMirroringSupport` 消失，macOS 27.0.1 发送端的 `AirPlayXPCHelper` / `DisplaysExt` 会在读取 `/info`（200 OK）后报 `-6723 kCanceledErr` 并把平板从显示器列表隐藏。

---

## 二、解决方案

保持平板端 `hasUDPMirroringSupport` 可见，**在发送端（MacBook）强制回退经典 TCP `APEndpointStreamScreen` + 4:2:0**，同时在接收端（Y700）默认写入 `receiverSupports444 = false`（已加入 `xnu-kit/image/project-links.sh`）。

### 1. Y700 五代（接收端）
```bash
chmod +x tools/baldur-airplay-fix.sh
sudo tools/baldur-airplay-fix.sh receiver
```
> 注：平板上监听 `:7000` AirPlay 接收端的是 `ControlCenter`，脚本会自动重启 `cfprefsd` 与 `ControlCenter`。

### 2. MacBook（发送端）
```bash
chmod +x tools/baldur-airplay-fix.sh
sudo tools/baldur-airplay-fix.sh sender
```
写入的偏好项（`/Library/Preferences/com.apple.airplay.plist`）：
- `AVConfBasedMirroringSenderAllowAllDevices = false`
- `AVConferenceBasedScreenMirroring = 0`
- `senderSupports4k60444 = 0`

> 注：开启 SIP 的真实 Mac 上 `launchctl kickstart -k system/com.apple.AirPlayXPCHelper` 会被拦截（错误 150），**重启一次 MacBook** 即可让 `AirPlayXPCHelper` 加载新配置。

---

## 三、实机验证结果（修复前后对比）

| 指标 | 修复前（AVConference UDP） | 修复后（经典 TCP `APEndpointStreamScreen`） |
| :--- | :--- | :--- |
| 协议路径 | `APEndpointStreamScreenUDP` | **`APEndpointStreamScreen`**（经 USB-C NCM `en1`） |
| 协商编码与格式 | `HEVC_Main444_AutoLevel`（`2300 × 368` tile） | **`avc1`（HW decoder），`420f`，`1662 × 1080`** |
| 解码结果 | `error -12910`，**`decodedFrameCount = 0`** | **`decoded 2036, dropped 0`**（`duration 83404 ms`） |
| 平均解码耗时 | — | **`mean 0.004 s`（4 ms）** |
| 黑帧计数 | 全黑 | **`black frames: 0, replaced by black frames: 0`** |

---

## 四、回滚

```bash
sudo tools/baldur-airplay-fix.sh uninstall
```
（MacBook 需重启，`Y700` 可重启 `ControlCenter` 或重启。）
