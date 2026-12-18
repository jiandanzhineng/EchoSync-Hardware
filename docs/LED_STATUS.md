# EchoSync 状态指示灯说明

## 硬件

- GPIO: `BOARD_BLINK_GPIO` (GPIO 38，低电平点亮)
- 每次启动的前 10 秒，无论 LED 开关是否开启，都按设备状态正常显示。期间可通过 BLE 或网页修改设置，读回的是保存的开关值。
- 10 秒结束时按最新设置运行：关闭则熄灭，开启则继续显示。运行中切换开关或插拔 USB 不会重新计时。

## 闪烁逻辑

| 优先级 | 状态 | 行为 | 周期 | 说明 |
|---|---|---|---|---|
| 1 | 启动满 10 秒且 LED 关闭 (`led_enabled=false`) | 常灭 | — | 启动前 10 秒跳过此项 |
| 2 | 电池电压低 (`battery_low`) | 常亮 | — | 电池电压低于 `BATTERY_LOW_THRESHOLD_MV` (3300mV) |
| 3 | 忙碌 | 快闪 | 334ms (≈3 Hz) | USB 在位 **且** 以下任一：<br>• WebDAV 连接测试中<br>• WebDAV 自动上传中<br>• WiFi STA 连接中<br>• SNTP 校时中 |
| 4 | 录音中 | 中速闪 | 1000ms (1 Hz) | 正在录制音频 |
| 5 | 空闲 | 慢闪 | 2000ms (0.5 Hz) | 无上述活动 |

## 状态判定细节

### 忙碌状态
仅当 **USB 在位** 且以下任一条件成立时进入快闪：

- `webdav_test_running` — 正在测试 WebDAV 连接
- `webdav_auto_running` — 正在自动上传文件
- `wifi_sta_connecting` — 正在连接 WiFi
- `wifi_sntp_syncing` — 正在同步 NTP 时间

### 录音状态
`audio_recording=true` 时中速闪烁。

注意：录音中如果同时触发忙碌条件（如上传），会优先显示快闪。

### 空闲状态
允许显示灯效、电池正常、不在忙碌也不在录音。电池供电时同样适用。

## 控制接口

### BLE
- Characteristic: `LED Enable` (`10cd0004-8a31-4a60-9188-42f47f55ae10`)
- 读：获取开关设置（`1`=开, `0`=关），不是 GPIO 瞬时电平
- 写：`"1"` / `"true"` / `"on"` 打开，`"0"` / `"false"` / `"off"` 关闭

### 网页
- 通过 WebSocket 下发 `led_enabled` 字段

## 相关常量

| 宏 | 值 | 说明 |
|---|---|---|
| `BOARD_BLINK_GPIO` | GPIO 38 | LED 引脚 |
| `BOARD_LED_BUSY_TOGGLE_MS` | 167 | 忙碌闪烁半周期 |
| `BOARD_LED_RECORDING_TOGGLE_MS` | 500 | 录音闪烁半周期 |
| `BOARD_LED_IDLE_TOGGLE_MS` | 1000 | 空闲闪烁半周期 |
| `BATTERY_LOW_THRESHOLD_MV` | 3300 | 低电量阈值 |
