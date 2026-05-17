# EchoSync 状态指示灯说明

## 硬件

- GPIO: `BOARD_BLINK_GPIO` (GPIO 38)
- LED 可通过 BLE 或网页端实时开关

## 闪烁逻辑

| 优先级 | 状态 | 行为 | 周期 | 说明 |
|---|---|---|---|---|
| 1 | LED 关闭 (`led_enabled=false`) | 常灭 | — | 通过 BLE Characteristic `LED Enable` 或网页端关闭 |
| 2 | 电池电压低 (`battery_low`) | 常亮 | — | 电池电压低于 `BATTERY_LOW_THRESHOLD_MV` (3300mV) |
| 3 | 忙碌 | 快闪 | 334ms (≈3 Hz) | USB 在位 **且** 以下任一：<br>• WebDAV 连接测试中<br>• WebDAV 自动上传中<br>• WiFi STA 连接中<br>• SNTP 校时中 |
| 4 | 录音中 | 中速闪 | 1000ms (1 Hz) | USB 在位，正在录制音频 |
| 5 | 空闲 | 慢闪 | 2000ms (0.5 Hz) | USB 在位，无上述活动 |

## 状态判定细节

### 忙碌状态
`status_led.c:65` — 仅当 **USB 在位** 且以下任一条件成立时进入快闪：

- `webdav_test_running` — 正在测试 WebDAV 连接
- `webdav_auto_running` — 正在自动上传文件
- `wifi_sta_connecting` — 正在连接 WiFi
- `wifi_sntp_syncing` — 正在同步 NTP 时间

### 录音状态
`status_led.c:68` — 仅当 **USB 在位** 且 `audio_recording=true` 时中速闪烁。

注意：录音中如果同时触发忙碌条件（如上传），会优先显示快闪。

### 空闲状态
USB 在位、LED 开启、电池正常、不在忙碌也不在录音。

## 拔电行为

设备拔电后 USB 不在位，WiFi/BLE 均关闭，LED 也随之熄灭。LED 仅在 USB 供电时工作。

## 控制接口

### BLE
- Characteristic: `LED Enable` (`10ae557f-f442-8891-604a-318a0400cd10`)
- 读：获取当前状态（`1`=开, `0`=关）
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
