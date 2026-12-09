# EchoSync BLE OTA

## 已装旧固件的设备：首次经 USB 迁移

旧分区表只有 factory，不能通过 BLE 自行变成 A/B。以 ESP-IDF 5.2.3 从仓库构建，在 USB 连接下运行 `idf.py -p <串口> flash` 一次。它写 bootloader、分区表、factory 应用和空的 OTA 选择数据；**不要运行 `erase-flash`**，原 NVS 地址/大小不变，SD 录音也不在设备内部闪存上。事先备份原 bootloader、分区表和应用以便 USB 故障恢复。此布局适用于原设计的 8 MiB ESP32-S3；factory 安装镜像上限 1920 KiB，后来 BLE 更新用的两个应用槽各 3 MiB。

## 蓝牙升级

1. 保持设备插着 USB 并开机。更新客户端连接设备，订阅 OTA 控制特征；用本仓的脚本会显示提示。
2. 开机后按住 BOOT 约半秒再松开。授权绑定当前订阅连接，并只允许 60 秒内发起一次。BOOT 不要在接电/复位时按住，否则可能进入 USB 下载模式。电脑直连 USB 时也可用 `--arm-port COM13` 从 USB 串口授权，无需按键。
3. 传输 `build/EchoSync.bin`，不要传全量合并镜像。Windows 示例（替换 BLE 地址）：

   ```powershell
   python -m pip install bleak pyserial
   python tools/ble_ota.py 00:00:00:00:00:00 build/EchoSync.bin --arm-port COM13
   ```

4. 更新结束后设备自动重启。更新内容先写入非当前应用槽，检查长度、SHA-256、ESP 镜像和 `EchoSync` 项目名；成功后收尾录音再切换启动槽。新版启动后确认蓝牙和录音初始化才保留；未确认的镜像重启会回退。中途断开/撤销/超时不会切换启动槽。

## `hardware` 协议兼容范围

使用相同的 `00FF` 服务、`FF05` 控制（写/通知）和 `FF06` 数据（写/无响应写）特征。`START` 为 44 字节：命令 `0x01`、flags、`u16` 窗口、`u32` 原始大小、`u32` 线上大小、原始镜像的 32 字节 SHA-256。数据头为 `u32` 线上偏移；整窗等待 `ACK`，丢包后发 `SYNC` 并从 ACK 返回位置继续。多字节整数均为小端。支持原始镜像与 zlib 压缩，可请求更短连接间隔，未实现高速 PHY 参数切换。EchoSync 额外状态 `0x06` 表示未本地授权。现有 BLE 配网服务和 UUID 不变。

校验和用于防传输出错，不是厂商签名；设备没有在此次改动中启用 Secure Boot/签名验签。仅对可信客户端、可信应用镜像开展本地授权。未验证手机小程序界面；随仓脚本是可复现的 BLE 客户端。

## 固件发布与版本检查

- 固件版本采用 `v主版本.次版本.修订号`。发布时使 `CMakeLists.txt` 的 `PROJECT_VER`、Git tag 和固件内版本一致。
- 同一硬件固件 CDN 单独维护 EchoSync 的清单：<https://firmware.undersilicon.cn/firmware/echosync/latest/version.json>。其他设备继续使用原有清单。
- OTA 只使用清单中 `device=ECHOSYNC`、`kind=app` 的固件，并校验大小和 SHA-256；`kind=merged` 不可经 BLE 传输。旧设备首次迁移时不要将完整合并镜像直接覆盖到地址 0（NVS 区间会被包含在填充数据中），改用上面列出的 USB 分区迁移步骤。
- 完成升级和重连后，读取配置服务内只读 `0013` 确认当前启动版本。
