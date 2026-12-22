# EchoSync BLE 配置接口文档

## 概述

EchoSync 录音笔内置 BLE GATT Server，供手机、小程序或 nRF Connect 读写设备配置。为兼顾户外电池调参便利性与续航，BLE 启停采用以下内置保活策略：

- **插电常开（USB VBUS 在位）**：持续以快速广播间隔开放连接；若在已连接状态下拔掉 USB，不会强制断连，而是平滑切入电池空闲计时；若未连接且已超过开机 3 分钟窗口，拔掉 USB 后立即停止广播。
- **开机 3 分钟广播窗口（180 秒）**：即使纯电池供电，从开机 BLE 协议栈就绪起 3 分钟内保持广播，超时且未连接则自动停广播省电。
- **连接保活**：在电池模式下已建立的 BLE 连接不会因超过开机 3 分钟窗口而断开。
- **断连 30 秒宽限期**：在电池模式下发生主动或意外断连后，额外开放 30 秒重新广播窗口方便补改参数；30 秒内无人重连则停止广播。
- **10 分钟无操作自动断开（600 秒）**：在电池模式已连接状态下，若连续 10 分钟无任何 GATT 读/写活动，固件主动断开连接并直接停广播（不再触发 30 秒宽限）。
- **电池模式广播间隔优化**：无 USB 时广播间隔自动放宽至 `100ms ~ 150ms` 以降低功耗，插电时恢复快速广播。
- **低电量红线最高优先级**：一旦触发低电量待休眠（`sleep_pending`），无条件立即断开 BLE 连接并停止广播，绝不阻塞进入深睡。

- 广播名：固定 `EchoSync-XXXX`（MAC 后两字节）或 `EchoSync`，不随配置中的自定义设备名变化
- 广播内容：当前固件只广播设备名，不在广告包中携带自定义 Service UUID
- 连接方式：不需要配对/加密（调试阶段）
- 数据编码：除 GATT UUID 外，所有配置值均按 **UTF-8 文本**读写；数值字段写入十进制字符串，不写 HEX/二进制
- 写入处理：固件会裁剪首尾空白（WiFi Password 除外）；必填字段写空会被拒绝，可清空字段在下表单独标注

> 本文档已按当前固件 `components/ble_config/ble_config.c`、`components/config_store/config_store.c` 以及实机 BLE 连接测试校准。

## Service

| 属性 | 值 |
|---|---|
| UUID | `10cd0000-8a31-4a60-9188-42f47f55ae10` |
| 类型 | Primary Service |
| 名称 | EchoSync Configuration Service |

### UUID 字节序说明

当前固件中 `BLE_UUID128_INIT(...)` 的字节数组会被 BLE 工具显示为反向后的标准 UUID。因此客户端、小程序、nRF Connect、Bleak 等工具应使用本文档中的 `10cd....-...-...-...-...55ae10` UUID。

旧文档中的 `10ae557f-f442-8891-604a-318a????cd10` 是固件宏入参的字节顺序，不是客户端实际看到的 GATT UUID。

## Characteristics 一览

所有 characteristic 均为自定义 128-bit UUID，命名空间统一为：

```text
10cd????-8a31-4a60-9188-42f47f55ae10
```

其中 `????` 为序号。

| 序号 | 名称 | UUID | 权限 | 写入格式 | 说明 |
|---|---|---|---|---|---|
| `0001` | Device Name | `10cd0001-8a31-4a60-9188-42f47f55ae10` | R | - | BLE 标识名固定为 `EchoSync`；该 characteristic 只读，写入会被拒绝 |
| `0002` | Audio Gain | `10cd0002-8a31-4a60-9188-42f47f55ae10` | R/W | Text decimal | 录音软件增益 Q8；允许 `256`、`512`、`1024`、`1536`、`2048`，对应 1.0x、2.0x、4.0x、6.0x、8.0x；默认 `1024` |
| `000d` | AGC Enable | `10cd000d-8a31-4a60-9188-42f47f55ae10` | R/W | Text bool | 自动增益控制开关；读出 `0`/`1`；写入支持 `0`、`1`、`false`、`true`、`off`、`on`；默认 `1` |
| `000e` | AGC Target | `10cd000e-8a31-4a60-9188-42f47f55ae10` | R/W | Text decimal | AGC 目标电平；允许 `4096`（Loud/低增益）、`8192`（Normal）、`16384`（Quiet/高增益）；默认 `8192` |
| `0003` | Slice Seconds | `10cd0003-8a31-4a60-9188-42f47f55ae10` | R/W | Text decimal | 录音分片间隔秒数，范围 `60`~`86400`；默认 `300` |
| `0004` | LED Enable | `10cd0004-8a31-4a60-9188-42f47f55ae10` | R/W | Text bool | 读出 LED 开关设置 `0`/`1`；写入支持 `0`、`1`、`false`、`true`、`off`、`on`；默认 `1`。启动前 10 秒正常显示灯效，之后按最新设置运行 |
| `0005` | Unix Time | `10cd0005-8a31-4a60-9188-42f47f55ae10` | R/W | Text decimal | Unix 时间戳秒数，非负十进制字符串；写入后立即更新 PCF8563 RTC，来源标记为 BLE；RTC 无效时读取返回 `invalid` |
| `0007` | WiFi SSID | `10cd0007-8a31-4a60-9188-42f47f55ae10` | R/W | Text | WiFi 名称，0~32 字节；写空字符串会清空 SSID 并同时清空 WiFi 密码；写入后触发 WiFi 重新加载配置 |
| `0008` | WiFi Password | `10cd0008-8a31-4a60-9188-42f47f55ae10` | R/W | Text | WiFi 密码，0~64 字节，保留首尾空白；允许读取当前保存值；写空字符串会清空密码；写入后触发 WiFi 重新加载配置 |
| `0009` | WebDAV URL | `10cd0009-8a31-4a60-9188-42f47f55ae10` | R/W | Text | WebDAV 根地址，0~255 字节；空值表示未配置；非空时必须以 `http://` 或 `https://` 开头且不能包含空白 |
| `000a` | WebDAV Username | `10cd000a-8a31-4a60-9188-42f47f55ae10` | R/W | Text | WebDAV 用户名，0~64 字节；写入后通知 WebDAV 客户端配置变更 |
| `000b` | WebDAV Password | `10cd000b-8a31-4a60-9188-42f47f55ae10` | R/W | Text | WebDAV 密码，0~64 字节；允许读取当前保存值；写空字符串会清空密码；写入后通知 WebDAV 客户端配置变更 |
| `000c` | Upload Dir | `10cd000c-8a31-4a60-9188-42f47f55ae10` | R/W | Text | WebDAV 上传目录，默认 `/`；写空字符串会归一化为 `/`；非空时必须以 `/` 开头，仅允许 ASCII 字母、数字、`/`、`-`、`_`、`.`，最长 127 字节 |
| `0006` | Status | `10cd0006-8a31-4a60-9188-42f47f55ae10` | R | Text | 只读状态摘要，管道分隔文本，例如 `ready | connected | EchoSync | rtc updated from ble` |
| `000f` | Device IP | `10cd000f-8a31-4a60-9188-42f47f55ae10` | R | Text | 当前设备 IP；STA 已联网时返回 STA IP，无可用 IP 时返回 `0.0.0.0` |
| `0010` | PCM Profile | `10cd0010-8a31-4a60-9188-42f47f55ae10` | R/W | Text decimal | PCM 录音档位 `1`~`6`；1~4 为 16-bit 防削波直听（16/24 kHz、2x/3x），5~6 为 24-bit 1x 无压缩后期专用（16/24 kHz）；下段录音生效 |
| `0011` | Voice Only | `10cd0011-8a31-4a60-9188-42f47f55ae10` | R/W | Text bool | 只保存人声（VAD 触发录音）；`0` 连续录音，`1` 只保存人声 |
| `0012` | Opus Enabled | `10cd0012-8a31-4a60-9188-42f47f55ae10` | R/W | Text bool | `1`（默认）实时保存 Ogg Opus；`0` 恢复 WAV 档位。下一段生效。 |
| `0013` | Firmware Version | `10cd0013-8a31-4a60-9188-42f47f55ae10` | R | Text | 当前启动固件的版本，例如 `v1.0.0`。旧固件可能没有此特征。 |
| `0014` | Battery | `10cd0014-8a31-4a60-9188-42f47f55ae10` | R | Text | 电池电量与供电状态，格式 `pct=76|mv=3945|usb=0|low=0`，采样无效时返回 `invalid|usb=0|low=0`。旧固件可能没有此特征。 |

## 完整 UUID 对照表

```text
Service:          10cd0000-8a31-4a60-9188-42f47f55ae10

Device Name:      10cd0001-8a31-4a60-9188-42f47f55ae10
Audio Gain:       10cd0002-8a31-4a60-9188-42f47f55ae10
AGC Enable:       10cd000d-8a31-4a60-9188-42f47f55ae10
AGC Target:       10cd000e-8a31-4a60-9188-42f47f55ae10
Slice Seconds:    10cd0003-8a31-4a60-9188-42f47f55ae10
LED Enable:       10cd0004-8a31-4a60-9188-42f47f55ae10
Unix Time:        10cd0005-8a31-4a60-9188-42f47f55ae10
WiFi SSID:        10cd0007-8a31-4a60-9188-42f47f55ae10
WiFi Password:    10cd0008-8a31-4a60-9188-42f47f55ae10
WebDAV URL:       10cd0009-8a31-4a60-9188-42f47f55ae10
WebDAV Username:  10cd000a-8a31-4a60-9188-42f47f55ae10
WebDAV Password:  10cd000b-8a31-4a60-9188-42f47f55ae10
Upload Dir:       10cd000c-8a31-4a60-9188-42f47f55ae10
Status:           10cd0006-8a31-4a60-9188-42f47f55ae10
Device IP:        10cd000f-8a31-4a60-9188-42f47f55ae10
PCM Profile:      10cd0010-8a31-4a60-9188-42f47f55ae10
Voice Only:       10cd0011-8a31-4a60-9188-42f47f55ae10
Opus Enabled:     10cd0012-8a31-4a60-9188-42f47f55ae10
Firmware Version: 10cd0013-8a31-4a60-9188-42f47f55ae10
Battery:          10cd0014-8a31-4a60-9188-42f47f55ae10
```

## 数据格式详解

### 通用 Text 规则

- 写入值均使用 UTF-8 文本，不需要末尾 `\0`
- 固件会裁剪首尾空白（WiFi Password 除外）
- 数值字段必须写十进制 ASCII 字符串，例如 `1024`、`300`、`1778980074`
- 不要使用 nRF Connect 的 BYTE ARRAY (HEX) 写数值字段；当前固件会按文本解析，写 4 字节小端整数会被拒绝

### Audio Gain

```text
实际增益 = 写入值 / 256

允许值：
  256  -> 1.0x
  512  -> 2.0x
  1024 -> 4.0x（默认）
  1536 -> 6.0x
  2048 -> 8.0x
```

读取时返回十进制文本，例如 `1024`。

### AGC Enable

```text
读取：
  0 -> 关闭
  1 -> 开启

写入可用：
  开启：1 / true / on
  关闭：0 / false / off
```

`true`、`false`、`on`、`off` 大小写不敏感。

### AGC Target

```text
4096  -> Loud，低 AGC 增益，适合强信号
8192  -> Normal，默认
16384 -> Quiet，高 AGC 增益，适合弱信号
```

### Slice Seconds

```text
范围：60 ~ 86400 秒

示例：
  60    -> 1 分钟
  300   -> 5 分钟（默认）
  600   -> 10 分钟
  3600  -> 1 小时
  86400 -> 24 小时
```

### LED Enable

```text
读取：
  0 -> 启动前 10 秒正常指示，之后关闭
  1 -> LED 正常指示

写入可用：
  开启：1 / true / on
  关闭：0 / false / off
```

### Unix Time

```text
格式：Unix epoch 秒数的十进制字符串
示例：1778980074
```

写入后固件立即调用 RTC 服务更新 PCF8563。无 WiFi 环境下可由手机或小程序获取当前时间后写入。

读取时：

- RTC 有效：返回当前 Unix 时间戳文本，例如 `1778980116`
- RTC 无效：返回 `invalid`

### Status

`Status` 返回 UTF-8 文本，不是 JSON。格式由当前状态拼接而成：

```text
<ready> | <ble-state> | <device-name> | <last-status>[ | err:<last-error>]
```

示例：

```text
ready | advertising | EchoSync
ready | connected | EchoSync | rtc updated from ble
ready | connected | EchoSync | wifi ssid saved
ready | idle | EchoSync | err:adv start failed
```

### WiFi 与 WebDAV 字段

- `WiFi SSID` 写空字符串会清空 SSID，并联动清空 WiFi 密码
- `WiFi Password` 允许回读当前保存的明文密码
- `WebDAV URL` 可写空字符串表示未配置；非空必须为 `http://...` 或 `https://...`
- `WebDAV Password` 允许回读当前保存的明文密码
- `Upload Dir` 写空字符串会保存为 `/`

### Device IP

`Device IP` 为只读文本：

- STA 已联网：返回 STA IP，例如 `192.168.1.23`
- 设备不提供 WiFi 热点；手机通过 BLE 配网。
- 当前无可用 IP：返回 `0.0.0.0`

## nRF Connect / 小程序发送方式

所有字段都使用 **Text / UTF-8 字符串** 写入。

| Characteristic | nRF Connect 写入方式 | 示例写入值 |
|---|---|---|
| Device Name | - | 固定 `EchoSync`，不可写 |
| Audio Gain | TEXT | `1024` |
| AGC Enable | TEXT | `1` |
| AGC Target | TEXT | `8192` |
| Slice Seconds | TEXT | `300` |
| LED Enable | TEXT | `1` |
| Unix Time | TEXT | `1778980074` |
| WiFi SSID | TEXT | `MyWiFi` |
| WiFi Password | TEXT | `mypassword` |
| WebDAV URL | TEXT | `http://192.168.1.100:8080` |
| WebDAV Username | TEXT | `admin` |
| WebDAV Password | TEXT | `admin123` |
| Upload Dir | TEXT | `/recordings` |

小程序示例：把字符串编码为 UTF-8 字节数组后写入 characteristic。例如 Unix Time 写入 `1778980074` 时，发送字节为：

```text
31 37 37 38 39 38 30 30 37 34
```

## 配网流程建议

```text
1. 扫描 BLE 设备
   - 设备必须 USB 供电
   - 当前广告包主要靠 localName 识别，固定 EchoSync
   - 不要只依赖广告包里的 Service UUID 过滤；当前固件没有广播自定义 Service UUID

2. 连接设备
   - 连接后枚举 GATT services，确认存在：
     10cd0000-8a31-4a60-9188-42f47f55ae10

3. 读取 Status (0006) 确认连接正常
   - 可选：读取所有可读 characteristic 回显当前配置

4. 用户填写配置
   - WiFi SSID (0007) + WiFi Password (0008)
   - WebDAV URL (0009) + Username (000a) + Password (000b) + Upload Dir (000c)
   - 其他参数：增益、AGC、分片时长、LED 开关

5. 逐个写入 characteristic
   - 所有字段都按 TEXT 写入
   - 写入后设备立即保存到 NVS 或更新 RTC，并触发对应模块

6. 可选：写入 Unix Time (0005) 校时
   - 适用于无 WiFi 或需要手动校准 RTC 的场景

7. 断开 BLE 连接
   - 设备继续在后台维持 WiFi 连接、录音和 WebDAV 上传
```

## 注意事项

1. **VBUS 门控**：设备仅在 USB 供电时开启 BLE 广播。如果搜不到设备，先确认已插电源。
2. **UUID 使用客户端显示值**：小程序、nRF Connect、Bleak 使用 `10cd....` UUID，不使用旧文档的 `10ae....` 字节顺序。
3. **广播包不含 Service UUID**：扫描阶段建议先按设备名匹配，连接后再用 GATT service UUID 验证。
4. **所有值都是文本**：数值字段不要写 HEX 小端；写错格式会返回 ATT 错误。
5. **密码字段可读**：WiFi Password 和 WebDAV Password 会回读当前保存的明文密码，客户端应避免在无授权 UI 中展示。
6. **写入立即生效**：WiFi/WebDAV 配置写入后实时触发重连/更新；Unix Time 写入后立即更新 RTC。
7. **NVS 持久化**：除 Unix Time 直接写 RTC 外，配置项会保存到 NVS，断电不丢失。

## 实机校验记录

2026-05-17 使用 Windows + Bleak 对设备 `EchoSync` (`E0:72:A1:AC:84:1A`) 校验：

- 发现实际 Service UUID：`10cd0000-8a31-4a60-9188-42f47f55ae10`
- 枚举到 `0001`、`0002`、`000d`、`000e`、`0003`、`0004`、`0005`、`0007`、`0008`、`0009`、`000a`、`000b`、`000c`、`0006`、`000f`
- `Unix Time` 读取返回 ASCII 文本，例如 `1778980073`
- 向 `Unix Time` 写入 4 字节 little-endian 会返回 `Invalid Attribute Value Length`
- 向 `Unix Time` 写入 UTF-8 文本 `1778980074` 成功，读回递增后的 `1778980075`
- `Status` 写入后返回 `ready | connected | EchoSync | rtc updated from ble`

## 版本历史

| 日期 | 版本 | 说明 |
|---|---|---|
| 2026-05-17 | 1.2 | BLE 标识名固定为 `EchoSync`；WiFi/WebDAV 密码改为可读写；新增 Device IP 只读 characteristic |
| 2026-05-17 | 1.1 | 按当前固件与实机测试修正 UUID、文本格式、Status 格式；新增 AGC Enable / AGC Target；修正各字段范围与约束 |
| 2026-05-12 | 1.0 | 初版 |
