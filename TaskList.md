# EchoSync 任务清单（ESP-IDF v5.2.3）

这份清单已按甲方任务书与当前代码真实状态重整，不再把项目描述为“基础链路待打通”，而是聚焦“核心链路已闭环、剩余风险待收口”。

## 0. 需求映射说明

任务书中的部分表述应按验收目标理解，而不是逐字绑定实现路径：

* [x] 录音链路当前使用 ESP-IDF I2S 驱动实现，未引入 ESP-ADF；现阶段只要录音稳定、后续可继续演进音频压缩，就不把“必须使用 ADF”当成阻塞项。
* [x] SD 卡当前通过 SDMMC 挂载并稳定读写；甲方关注的是“文件可稳定存取”，不把 “FatFs 通过 SPI 挂载” 作为当前必须逐字对齐的验收点。
* [x] WebDAV 当前支持标准 HTTP/1.1 上传，支持 HTTP/HTTPS；任务书已明确“不强制 HTTPS”，因此当前不把 HTTPS 或证书策略当成主阻塞项。
* [x] 本轮文档对齐口径中，ESP-ADF 与 SD 挂载方式视为“非阻塞实现差异”；BLE 侧现已补齐 WebDAV `URL / Username / Password / upload_dir` 配置能力。
* [x] WebDAV 测试上传的产品语义已收口为“每次 WebDAV 配置变更后，在 WiFi / SD / USB 条件满足时自动排队一次 `success_connection.txt` 测试上传”；这与任务书“首次完成配置后自动触发一次”的措辞不完全一致，但用户反馈链路已实现。

## 1. 当前版本能力摘要

已完成或当前确认可接受：

* [x] 迁移到 ESP-IDF 5.2.3
* [x] 目标芯片为 ESP32-S3
* [x] RTC、SD、录音、BLE、WiFi、WebDAV、网页调试与设置页均已接入统一状态与配置模型
* [x] 录音任务可自动启动、持续运行、按分片时长滚动生成文件
* [x] 录音文件生命周期已实现 `.part -> .wav -> READY -> uploading claim -> success delete / fail release`
* [x] 插电后可保留 SoftAP 调试入口，同时尝试 STA 联网并执行 SNTP 校时
* [x] WebDAV READY 文件自动上传 worker 已落地；当前前置条件为 `USB 在位 + STA 已连接 + SD 已挂载 + WebDAV 配置有效`，上传成功后删除本地文件，失败保留重试
* [x] 低电量基础保护链路已接入：ADC 低压判定后请求停录，录音安全收口后进入 Deep Sleep，并支持 USB 插入唤醒
* [x] LED 已实现总开关、低压常亮、插电忙碌快闪、离电录音慢闪的基础产品逻辑
* [x] 已具备 `/` 调试页、`/settings` 统一设置页、`/tasks` 任务与内存页
* [x] 已补上传性能观测：`total / connect / send / response / sd_wait / writes / avg_write / max_write / slow_writes`
* [x] 录音默认基线已切到 8 kHz / 16-bit / mono PCM WAV，以降低单文件体积与上传等待时间

当前应重点关注的未收口项：

* [ ] 低电量保护、Deep Sleep 与插电唤醒的上板验收与边界验证
* [ ] LED 行为与任务书剩余差异收口，尤其是“低电量”判定口径
* [ ] 长时间稳定性验证：分片连续性、断电/重启恢复、长时间联网与自动上传
* [ ] 插电录音抗干扰验证与电流麦声确认

## 2. 统一配置存储（NVS）

优先级：高。该部分已基本收口。

覆盖配置：

* [x] WiFi SSID / Password
* [x] WebDAV URL / Username / Password / upload_dir
* [x] LED enable
* [x] 录音分片时长
* [x] 音频增益
* [x] 设备名

当前实现状态：

* [x] 新增 `config_store` 组件，统一管理默认值、读取、保存和校验
* [x] NVS 初始化已从 WiFi 模块中移出，由 `config_store_init()` 统一负责
* [x] WiFi、BLE、WebDAV、录音参数、LED 与网页设置共用同一套配置模型
* [x] 密码类字段只写不回显，状态页只展示“已配置/未配置”

剩余事项：

* [ ] 若后续配置继续扩展，再决定是否引入显式 `version` 升级策略

## 3. RTC 与时间策略

当前策略：

* [x] 无网络校时时，启动使用编译时间覆写 RTC，作为现阶段可接受的兜底时间来源
* [x] BLE 可写 Unix 时间戳到 RTC
* [x] WiFi 联网成功后可通过 SNTP 校时并回写 RTC

当前实现状态：

* [x] RTC 组件提供统一时间服务 API
* [x] `app_state` 已接入 `ready / valid / time / source / last error`
* [x] 网页调试页显示 RTC 当前时间、来源与最近错误
* [x] BLE 写入 Unix 时间后会更新 RTC，来源标记为 `ble`
* [x] SNTP 成功后会更新 RTC，来源标记为 `sntp`
* [x] 录音文件命名已优先使用 RTC 时间，冲突时自动避让

剩余事项：

* [ ] 上板继续验证 BLE 校时、SNTP 校时与 RTC source 切换的长时间观感和异常路径

## 4. SD 卡与文件系统基础

优先级：高。该部分核心能力已完成。

当前实现状态：

* [x] SD 卡插入检测、SDMMC 4-bit、挂载/卸载状态已打通
* [x] 网页显示 `inserted / mounted / capacity / free / last error`
* [x] 挂载成功后会执行测试文件写入、读取、删除自检
* [x] `sd_card` 组件提供统一 `session / lock` API
* [x] 录音、上传、删除均通过统一 SD 访问边界操作文件
* [x] 已扫描录音目录并统计现有录音文件数量

剩余事项：

* [ ] 按任务书要求实现“SD 满时循环覆盖最旧文件”策略
* [ ] 继续上板验证多线程并发读写场景不会导致 SD 崩溃

## 5. 文件状态与互斥规则

优先级：最高。该部分已从“待接入”进入“已闭环、待继续验证”。

当前文件生命周期：

```text
*.part -> RECORDING
close + WAV header finalize -> READY .wav
claim next ready -> UPLOADING
PUT success -> delete local file
PUT fail -> release claim and retry later
```

当前实现状态：

* [x] 新增 `components/file_state` 作为文件生命周期层
* [x] 录音先写入 `*.part`，仅在 WAV header 回填成功后改名为 `*.wav`
* [x] 当前录音文件路径在内存中 claim，避免被当成 READY 文件参与上传
* [x] READY 文件可被上传 worker claim，防止同一文件被并发处理
* [x] 上传成功后仅删除已关闭的 READY 文件
* [x] 上传失败时 release claim，文件保留，下轮继续重试
* [x] 网页状态页已显示 `ready / partial` 文件数量

剩余事项：

* [ ] 继续验证断电、异常重启、删除失败等边界场景下的恢复一致性

## 6. INMP441 录音采集与 WAV 写入

当前方向：

* [x] 使用 ESP-IDF I2S 驱动 + DMA + FreeRTOS 任务完成录音
* [x] 当前默认基线为 8 kHz / 16-bit / mono PCM WAV

当前实现状态：

* [x] I2S 初始化、PCM 读取、WAV 写入链路已经可工作
* [x] 录音任务会自动尝试启动，不再依赖 BOOT 键手动触发
* [x] 软件增益来自 `config_store`，网页修改后可实时生效
* [x] 已统计 `clipped samples / peak / average / sound detected`
* [x] 录音进行中会周期性 `fflush + 回写 WAV header`
* [x] 正常停止与分片切换时都走 `.part -> .wav` 收口
* [x] 异常重启后，挂载扫描会尝试修复遗留 `.part` 并转成可播放 `.wav`
* [x] 过小的残留 `.part` 会被清理

剩余事项：

* [ ] 继续上板做断电/重启场景验证，确认恢复窗口符合预期
* [ ] 按任务书要求验证插电录音时是否存在电流麦声或明显射频干扰
* [ ] 若后续仍要进一步减体积，再评估 12 kHz 或 ADPCM，而不是现在立即引入复杂编码链路

## 7. 录音分片机制

当前实现状态：

* [x] 分片时长来自 `config_store.record_slice_seconds`
* [x] 达到分片时长后会 finalize 当前段并自动开启下一段
* [x] 文件命名继续走 RTC 优先策略与冲突避让
* [x] 网页状态页显示当前录音文件名、录音时长与分片时长

剩余事项：

* [ ] 上板长时间运行验证切片连续性、边界稳定性和文件名序列一致性

## 8. 网页调试面板与设置页

该部分已从“调试辅助”进展到“主要观测入口”。

当前实现状态：

* [x] `/` 调试页已按 `Summary / Time / Power / Storage / Audio / System` 分区展示
* [x] 页面显示 RTC、USB/VBUS、电池、SD、音频、BLE、WiFi、模块与内存信息
* [x] 页面显示 READY / partial 文件数量、当前录音文件、录音时长与分片进度
* [x] 页面显示最近一次上传结果、删除结果、上传性能与自动上传状态
* [x] 页面显示 WiFi `SoftAP / STA / IP / SNTP / last error`
* [x] `/settings` 已升级为统一设置页，可维护 `device name / audio gain / slice seconds / LED / WiFi / WebDAV`
* [x] `/tasks` 已提供任务、栈与内存调试页面
* [x] 页面不回显密码等敏感配置

剩余事项：

* [ ] 上板联网页面，验证移动端布局与长时间自动刷新观感

## 9. BLE GATT 配置

优先级：中高。核心配置能力已完成。

当前实现状态：

* [x] NimBLE GATT Server 已接入固件
* [x] 仅在 `USB/VBUS present` 时进入可发现/可连接状态，拔掉 USB 后停止广播并断开连接
* [x] BLE 标识名固定为 `EchoSync`，`device name` 只读不可改；已支持写入 `audio gain / slice seconds / LED enable / unix time / WiFi SSID / WiFi Password / WebDAV URL / WebDAV Username / WebDAV Password / WebDAV upload_dir`
* [x] 写入后会保存到 `config_store`，并尽量立即作用于运行态
* [x] 写入 Unix 时间戳后会调用 RTC 服务更新 PCF8563
* [x] 写入 WiFi 配置后会触发 `wifi_manager_reload_from_store()`，写入 WebDAV 配置后会触发 `webdav_client_notify_config_changed()`
* [x] 调试页与设置页已显示 BLE `ready / advertising / connected / device name / last error`

当前 BLE 可配置项及含义：

* [x] `device name`：BLE 标识名固定为 `EchoSync`；用于 BLE 广播名、调试页展示和设备身份识别，只读不可修改。
* [x] `audio gain`：录音软件增益（Q8 定点值）；写入后立即作用于后续录音采样增益。
* [x] `slice seconds`：录音分片时长（秒）；决定单个录音文件滚动切片周期。
* [x] `LED enable`：全局指示灯开关；关闭后 LED 在任何状态下都保持熄灭。
* [x] `unix time`：Unix 时间戳；用于在无 WiFi 场景下经 BLE 手动校准 RTC。
* [x] `WiFi SSID`：STA 联网目标名称；保存后触发 WiFi 重载与重连逻辑。
* [x] `WiFi Password`：STA 联网密码；允许读取当前保存值，保存后触发 WiFi 重载与重连逻辑。
* [x] `WebDAV URL`：WebDAV 服务根地址；保存后参与测试上传与 READY 自动上传目标地址拼装。
* [x] `WebDAV Username`：WebDAV 认证用户名；保存后立即纳入后续 HTTP Basic Auth 上传请求。
* [x] `WebDAV Password`：WebDAV 认证密码；允许读取当前保存值，保存后立即纳入后续上传认证。
* [x] `WebDAV upload_dir`：服务端目录路径；默认 `/`，决定测试上传与 READY 自动上传的服务器落点目录。
* [x] `status`：只读状态特征；用于查看 `ready / advertising / connected / device name / last error`，不参与配置写入。
* [x] `device ip`：只读 IP 特征；STA 已联网时返回 STA IP，未联网但 SoftAP 开启时返回 `192.168.4.1`。

BLE UUID 对照（用于 nRF Connect 识别 `Unknown Service / Unknown Characteristic`）：

* [x] `Service`：UUID `10ae557f-f442-8891-604a-318a0000cd10`；自定义 EchoSync BLE 配置服务。
* [x] `device name`：UUID `10ae557f-f442-8891-604a-318a0100cd10`；`Read`；固定返回 `EchoSync`。
* [x] `audio gain`：UUID `10ae557f-f442-8891-604a-318a0200cd10`；`Read / Write`；录音软件增益。
* [x] `slice seconds`：UUID `10ae557f-f442-8891-604a-318a0300cd10`；`Read / Write`；录音分片时长。
* [x] `LED enable`：UUID `10ae557f-f442-8891-604a-318a0400cd10`；`Read / Write`；全局 LED 开关。
* [x] `unix time`：UUID `10ae557f-f442-8891-604a-318a0500cd10`；`Read / Write`；RTC 校时 Unix 时间戳。
* [x] `status`：UUID `10ae557f-f442-8891-604a-318a0600cd10`；`Read`；BLE 状态摘要。
* [x] `WiFi SSID`：UUID `10ae557f-f442-8891-604a-318a0700cd10`；`Read / Write`；STA 目标 SSID。
* [x] `WiFi Password`：UUID `10ae557f-f442-8891-604a-318a0800cd10`；`Read / Write`；STA 密码。
* [x] `WebDAV URL`：UUID `10ae557f-f442-8891-604a-318a0900cd10`；`Read / Write`；WebDAV 服务根地址。
* [x] `WebDAV Username`：UUID `10ae557f-f442-8891-604a-318a0a00cd10`；`Read / Write`；WebDAV 用户名。
* [x] `WebDAV Password`：UUID `10ae557f-f442-8891-604a-318a0b00cd10`；`Read / Write`；WebDAV 密码。
* [x] `WebDAV upload_dir`：UUID `10ae557f-f442-8891-604a-318a0c00cd10`；`Read / Write`；WebDAV 服务器目录路径，空值会归一化为 `/`。
* [x] `device ip`：UUID `10ae557f-f442-8891-604a-318a0f00cd10`；`Read`；当前设备 IP。

当前与任务书的差异：

* [x] 任务书要求的 BLE 侧 `WiFi / WebDAV / Unix time / LED / 分片时长` 等核心配置项已全部覆盖；当前网页 `/settings` 仍保留为并行维护入口，便于调试和批量改参
* [x] nRF Connect 中看到 `Unknown Characteristic` 属于预期行为，因为这些是自定义 128-bit UUID；实际识别请以上述 UUID 对照表为准

剩余事项：

* [ ] 上板验证手机端 BLE 客户端对长 URL、可读密码和配置后即时生效链路的实际体验

## 10. WiFi 连接逻辑

产品逻辑继续由 VBUS 驱动；当前网络能力已完成主要闭环。

当前实现状态：

* [x] `wifi_manager` 已实现 `VBUS gating + SoftAP 保留 + STA 尝试连接 + 定时重试`
* [x] 插电后保留调试 SoftAP，并在存在 STA 凭据时尝试连接外部 WiFi
* [x] BLE 与网页写入 WiFi 凭据后都会触发 `wifi_manager_reload_from_store()`
* [x] STA 获取 IP 后会启动 SNTP 校时流程，成功后写回 RTC
* [x] SNTP 初始化失败、超时或写 RTC 失败时会按固定间隔自动重试
* [x] 调试页和设置页已显示 `STA / SoftAP / IP / SNTP / last error`

剩余事项：

* [ ] 继续验证 BLE 写入凭据后的即时重连、长时间断线重试与异常场景观感
* [x] 任务书中的”VBUS=0 降频到最低可用频率、VBUS=1 恢复高频”已实现：插电时 CPU 160MHz，离电时降频至 80MHz，网页 `/` 调试页 System 面板显示当前 `CPU X MHz`

## 11. WebDAV 自动上传

该部分已完成从“测试 PUT”到“READY 自动上传闭环”的演进。

当前实现状态：

* [x] 新增 `webdav_client` 组件，支持 WebDAV PUT 测试与 READY 文件上传
* [x] `/settings` 支持保存 `WebDAV URL / Username / Password / upload_dir`
* [x] `POST /api/upload/test` 可手动触发一次 `success_connection.txt` 测试上传
* [x] `webdav_auto_upload_task()` 已实现后台自动上传 worker
* [x] worker 条件：`USB 已插入 + WiFi STA 已连接 + SD 已挂载 + READY 文件数 > 0 + WebDAV 配置有效`
* [x] 每次检测到 WebDAV 配置发生变化后，worker 会在 `WiFi + SD + USB` 条件满足时自动排队一次 `success_connection.txt` 测试上传
* [x] READY 文件上传为串行处理，同一时刻只上传一个文件
* [x] 上传成功后删除本地文件，失败 release claim 并保留重试
* [x] backlog 场景已做轮询优化：`idle 15s / backlog 1s / busy 1s / error 5s`
* [x] `/api/status` 与 `/settings` 已显示 `running / last http code / last target / last result / last error / auto upload state`

当前与任务书的主要差异：

* [ ] 任务书措辞更接近“首次完成配置后自动触发一次”；当前实现收口为“每次 WebDAV 配置变更后自动触发一次”，反馈链路已满足，但触发语义更积极

## 12. 上传后删除策略

当前实现状态：

* [x] 只有 HTTP 返回 `200 / 201 / 204` 才认为上传成功
* [x] 仅删除已关闭的 READY 文件
* [x] 当前录音文件与 `.part` 文件绝不上传、绝不删除
* [x] 删除失败会写入状态页并保留文件重试
* [x] 上传失败时保留文件，下次继续上传

剩余事项：

* [ ] 继续验证网络异常、服务端失败、删除失败等路径下不会误删文件

## 13. 上传性能与体积优化

这一轮性能收口已从“怀疑 SD 或 WiFi”收敛到“当前体感可接受，后续优先产品策略”。

已完成：

* [x] 上传缓冲已逐步扩大到 32 KB
* [x] 已尝试 WiFi power save off 与 HTTP buffer 优化
* [x] 已做 STA-only 对照实验，未观察到决定性改善
* [x] 已补 `connect / send / response / sd_wait / writes / avg_write / max_write / slow_writes` 观测
* [x] 录音默认基线已从 16 kHz 降到 8 kHz PCM WAV

当前基线：

* [x] 单文件大小约 0.96 MB
* [x] 正常上传总时长约 19.7 s 到 21.5 s
* [x] 上传速率约 44.5 KB/s 到 48.7 KB/s
* [x] 当前判断：功能层面已可接受，后续若再优化，优先考虑产品策略而不是继续大规模折腾链路

后续策略：

* [ ] 如果后续仍希望更快看到云端文件，可再评估缩短切片时长
* [ ] 如果后续仍希望更低流量，可再评估更激进的音频压缩方案

## 14. SD 卡满处理

甲方任务书要求：SD 卡写满时应采用“循环覆盖最旧文件”策略。

当前状态：

* [x] 录音写入遇到 `ENOSPC` 时，当前实现会尝试删除最旧 READY `.wav` 文件后重试一次写入
* [x] 删除目标限定为“最旧 READY 文件”；当前录音 `.part` 文件和正在上传 claim 的文件不会被删除
* [x] 若删除成功且重试写入成功，录音可继续；若没有可删 READY 文件或重试仍失败，仍按原有路径安全停录并报错

当前实现规则：

* [x] 严格按任务书执行“覆盖最旧文件”，允许删除尚未上传但已封包完成的最旧 READY 文件
* [x] 当前实现只允许删除最旧 READY 文件，绝不触碰当前录音文件和 `.part`
* [x] 删除动作会输出日志，记录被删除的 READY 文件路径以及后续写入是否恢复

剩余事项：

* [ ] 上板制造接近满卡场景，验证“删最旧 READY -> 当前录音继续”闭环
* [ ] 验证没有 READY 文件可删时，录音是否仍按预期安全停录并保留可诊断日志
* [ ] 视需要再评估是否把“SD 满删除事件”同步暴露到网页状态页，而不只写日志

## 15. 低电量保护

甲方任务书要求：当电压 `< 3.2V` 时，安全关闭当前音频文件流、进入 Deep Sleep，并在插上充电器后自动复位唤醒。

当前状态：

* [x] 已定时读取 ADC，并按低压阈值与确认样本数判定低电量状态
* [x] 低电量触发后会请求录音任务安全收口，再进入 Deep Sleep
* [x] 已配置 USB 插入唤醒，插上充电器后可触发系统唤醒

后续任务：

* [ ] 上板验证“低压触发 -> 停录收口 -> Deep Sleep -> USB 唤醒”完整链路的稳定性
* [ ] 继续校准 ADC 阈值、确认样本数与误触发风险，避免边界电压频繁抖动
* [ ] 验证休眠前的文件收口窗口是否足够稳健，避免极端场景下出现损坏片段

## 16. LED 逻辑

当前状态：

* [x] 已支持 LED enable 开关，关闭后全程灭灯
* [x] 离电录音时已按慢闪节奏工作
* [x] 插电且处于 WiFi 连接、SNTP 或 WebDAV 传输时已按快闪节奏工作
* [x] 当前低电状态会常亮 LED

甲方任务书目标：

* [x] 慢闪（1 秒 1 次）：离电状态，正常录音
* [x] 快闪（1 秒 3 次）：插电状态，WiFi 连接或 WebDAV 上传中
* [x] 常亮：低电量状态，电量小于 20%（以 3.3V 低压阈值近似等效，ADC 分压测量无独立电量计）

说明：

* [x] 低压阈值 3.3V 为用户有意调整（考虑 LDO 压差后为 ESP32-S3 留余量），无需再补独立电量百分比
* [x] LED 逻辑已收口：慢闪=离电录音/快闪=插电忙碌/常亮=低电量/关闭=LED enable off

## 17. 长时间稳定性验证

后续真正高优先级的验证项：

* [ ] 长时间连续录音与分片切换稳定性
* [ ] 断电 / 重启 / 异常掉电后的 `.part` 恢复与 READY 目录一致性
* [ ] 长时间插电联网时的自动上传、重连与 backlog 清空稳定性
* [ ] 插电录音时的抗干扰与电流麦声验证
* [ ] 网页在移动端与长时间自动刷新场景下的实际可用性

## 18. 待确认问题

这些不是当前阻塞开发的实现细节，但在收尾阶段需要定下来：

* [x] SD 满策略严格按任务书执行”循环覆盖最旧 READY 文件”（已确认接受：未上传文件被覆盖属无奈之举，优先保证新录音）
* [x] WebDAV 测试上传保持当前”每次配置变更后自动触发”，反馈链路更积极
* [x] VBUS 驱动的 CPU 动态降频/升频策略已实现（插电 160MHz，离电 80MHz）
* [x] 已移除上述早期 SoftAP 调试入口；当前仅 BLE 配网，局域网调试使用 STA IP。
* [x] 音频压缩已选用 ADPCM（IMA/DVI ADPCM, 8kHz, 505 samples/block），体积约为 PCM 的 1/4
