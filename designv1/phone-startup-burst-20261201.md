# 2026-12-01 起播、突发音频与欠载排查

状态：进行中，整体未通过。板间音频与通话控制继续使用 ESP-NOW；首次绑定仍允许 BLE 加实体按键。没有增加芯片或使用有线媒体。当前候选的 SCO 坏帧率仍超过严格小于 1% 的门槛，不能发布为通过版本。

## 本轮目标与实现

1. 区分回复中途供给不足、缺失序号和正常回复结束。接收端暂记播放缺口，后续新音频或仍有未收到数据的 DONE 才确认欠载；已收到全部末尾音频的 DONE 将其归类为正常尾部等待。空闲和未 COMMIT 的暂存阶段不算欠载。
2. 记录源音频进入 S3 队列的时间、S3 队列长度、待收确认数、待播放时长，以及经典端缺口的序号和持续时间。诊断只在显式抓包期间开启。
3. 将启动容量与等待门槛分开。经典端仍有 256 个 20 ms 槽（5.12 秒），S3 仍有 30 秒 PSRAM 源队列；发送窗口最多 16 帧等待接收确认，另按已消费序号限制接收容量，保留重传和取消隔离。
4. 当前启动策略观察前 16 帧、前 32 帧完成以及第 33 帧到达：分别在首次接收后 100、400、560 ms 内完成，才使用 640 ms 音频门槛；否则保留 1000 ms。已完成的短回复仍允许提前起播。真实欠载恢复门槛为 1200 ms。

这些阈值来自已保留的到达轨迹，不保证未知的后续云端停顿一定被覆盖。不能把 640 ms 音频容量直接当成墙钟起播等待。

源队列超过容量时已有显式 `downlink_overflow` 失败处理；不会无限分配、覆盖未播放数据或静默丢掉中间音频。突发缓存能力不表示起播必须等满队列。

## 实测与原因边界

产物根目录：`artifacts/espnow-startup-20261201/`，包含原始日志、手机录音、校验分页、回放结果和固件镜像。所有本轮实机媒体测试均为短测，单次小于 5 分钟。

### 缓冲策略

| 记录 | 手机有效音频等待（ms） | S3 云相关等待均值（ms） | 经典端起播等待（ms） | 中途欠载 | SCO 坏帧 |
| --- | --- | --- | --- | --- | --- |
| `baseline-2turns`，固定 1000 ms | 2808.831 / 2588.037 | 1097.501 | 1127 / 860 | 0 / 0 | 6.83366%，FAIL |
| `adaptive-4turns`，已否决的 480 ms 策略 | 1897.635 / 1854.317 / 2394.721 / 2034.825 | 约 1031 | 247 / 223 / 735 / 424 | 第一轮 1 次，间断 811 ms | 5.562835%，FAIL |
| `window640-2turns`，当前策略 | 1990.983 / 2150.777 | 1021.329 | 399 / 459 | 0 / 0 | 268/4549，5.891405%，FAIL |
| `radio6-controller-2turns`，同一策略后续轮 | 2628.827 / 2025.717 | 1048.626 | 940 / 372 | 0 / 0 | 274/5026，5.451651%，FAIL |

手机指标使用同一手机单调时钟：最后一个 RMS≥100 的有效 AudioTrack 写入完成，到第一个有效 AudioRecord 读取完成。静音不推进起点。这不是校准后的声学口到耳延迟，也不是手机直接接收云端 WebSocket 首包的时间。S3 指标为同轮设备内的上行有效帧到云音频到达间隔；跨设备不直接相减绝对时钟。

首个固定缓冲基线的 S3 源队列有 793/726 ms 的供给间隔；对应经典端约 795/737 ms。失败的 480 ms 轮在序号 128 前，S3 已有约 795 ms 的源队列供给间隔。这证明存在真实的回复中途断粮，不是单纯模型空闲或正常收尾。证据仅定位到 S3 源队列上游，尚不能区分服务端生成、网络到达、WebSocket 回调和解码调度的各自贡献。

固定低门槛在历史 v4 和当天原始基线回放中仍会欠载，因此未采用固定 480/640 ms。当前策略在 v4、v7 和当天完整基线，以及 `window640-2turns` 的全部 7.5 ms 消费相位回放中没有欠载。回放假设 COMMIT 在首包、DONE 在最后首收包之后 50 ms；它不等于完整真实控制时序或 RF 验收。

### 无线对照

全部对照使用实际 mSBC/16 kHz，经典端通话期未关联 AP、暂停关联，S3 保持云端 Wi-Fi；蓝牙 inquiry/page scan 在 SCO 期间关闭。不同轮次不平均为通过结果。

| 变量 | 证据目录 | 坏帧结果 | 结论 |
| --- | --- | --- | --- |
| 手机 Wi-Fi 开启 | `phone-wifi-off-2turns` | 263/4590，5.729847% | 目录名反映原测试意图；关闭命令没有生效，实际仍开启，不能作为关闭对照 |
| 手机 Wi-Fi 经设置界面确认关闭 | `phone-wifi-disabled-2turns` | 289/4605，6.275787% | 关闭没有解决，本轮结束已恢复开启 |
| 经典端显式 BT 优先 | `window640-coex-bt-2turns` | 269/4557，5.903006% | 没有改善，已恢复 BALANCE |
| 两端 ESP-NOW 临时 24 Mbps | `rate24-2turns` | 243/4585，5.299891% | 仍 FAIL，已恢复 6 Mbps |

最后一轮 6 Mbps 控制器统计从 `rx=294, missing=15` 增长至 `rx=4929, missing=268`：增量 missing=253/4635（5.4585%），error/lost/discarded 均为零。与应用 raw_bad 口径分别保留，不能混算。它支持继续检查无线接收/调度，不能归因于音频解码错误。实际弱信号与共存调度仍待分辨。

增加只读 RSSI 查询后的 `rssi-2turns` 坏帧 279/4654（5.994843%），ACL 黄金接收功率区间偏差为 -1/0，不能将其当成 SCO 的绝对 RSSI 或证明完全没有干扰。随后 `bluetooth-only-30s` 明确停止经典 Wi-Fi（`esp_wifi_stop=ESP_OK`），运行无云会话的独立 30 秒双向测试音。活动快照增量仍为 251/4129（6.078954%），控制器 missing 也增长，RSSI delta=0。此轮没有 ESP-NOW 媒体，完全不属于联合门槛验收；它说明只停止经典 Wi-Fi 仍未消除当前缺包，不能再认定全部由经典端 ESP-NOW 抢占造成。手机、外部 RF 与控制器调度仍需继续隔离。

独立诊断后的 `wifi on` 虽恢复 AP，管理认证未自动恢复，故保留失败并通过经典端重启恢复。`monitor-restored` 已观察双方重新认证、6 Mbps、S3 ready/fresh，无需 BLE 重授权。该诊断后的热重启恢复问题另保留为待排查，不能把手动恢复说成自动通过。

`adaptive-4turns` 两端诊断记录溢出；`rate24-2turns` 经典端页 1728 三次校验均失败。这两轮没有完整逐包分母，不用于完整传输验收，原始失败保留。后续导出默认每页 16 条，继续要求逐页校验、有限重试和完整解析，不放宽验收。

## SD 与工具验证

- `window640-2turns/sd`：两路 16 kHz WAV 长度 34.443 秒，`dropped_frames=0`、两方向 `gap_samples=0`，实时转录完整并完成摘要。
- 与该轮手机真正的接收录音 `phone/uplink.wav` 对齐，两个回复相关性约 0.854/0.741，可信窗口偏移范围 8.5/4 ms，无额外近零音频和持续时间跳变。只属于数字路径检查，不能声称声学双讲通过。最初错误地用手机发送侧 `downlink.pcm` 比较的零相关文件保留为工具调用错误，不计入设备音质结论；正确结果为 `waveform-received.json`。
- `call_records_inspect.py` 依据固件的 `transcription_state=live_final` 选择 `live-transcript.jsonl`，不再误要求此模式未生成的 `transcript.jsonl`。初次 404 报告保留，`rate24-2turns/sd/inspection.json` 已使用修正工具完整读取，无错误、无录音丢帧。
- S3 相关 21 项主机测试通过。当前接收器额外覆盖 8/16 kHz、正常收尾、真实源缺口、缺序号、满容量拒绝覆盖、快慢启动分支及五分钟模拟的样本守恒和会话隔离。
- 两端 ESP-IDF 构建与 app-only 烧录哈希校验已通过。完整 S3 主机测试原始记录中的 Windows 编译器路径错误、依赖跳过及其修正后定向结果保留，不能改写原始记录为全绿。

## 版本与未完成项

S3 SDK `C:/esp/v6.1/esp-idf`；经典 SDK `C:/esp/v6.1/esp-idf-latency-1c8a2feb`，官方提交 `1c8a2feb81`。板型、NVS、绑定与云配置保留。S3 本轮重新捕获启动，当前地址为 `192.168.5.7`，配置确认直接访问阿里云（`websocket_url` 为空、key 已设置）。此镜像 `/api/test/stats` 返回 404，监听模式用通话运行日志限定为自动轮次测试，未声称 Realtime 双讲验收。

`radio-image-hashes.json` 记录 S3 `s3-radio.bin` SHA256 `27D876D8489DE27F38BBE55876F118D084E53D0B58DD8B62FEC72477009186BE`、经典 `gateway-radio.bin` SHA256 `DC48A8CD207BF428C5C511F560FCD5E8DE2062EEB8E312213DC2CB627C1A2DF4`。后续经典端增加只读 `rssi` 诊断，最终在机身份以对应烧录日志和 `gateway-rssi-hash.json` 为准，不继承前镜像 PASS。

当前经典镜像 `gateway-rssi.bin` SHA256 `70BB10D2D1E221346F209D35F32CC2C541EB89A1C17B251886D141F2FF9571A5`，app-only 写入哈希校验完成；S3 仍为上述 `s3-radio.bin`。经典主机测试修正为真实的 `tools/` 目录后 71 项通过，错误的 `tools/tests` 调用日志单独保留。

未完成：坏帧严格小于 1%；该最终候选的完整短时并发负载、重开/重连与中断回归；必要的 SD 回放回归。完整双讲声学及运营商电话生命周期继续独立标为未验收。不得将上述局部改善写成整体完成，也不执行历史 30 分钟媒体计划。


## 后续：无线恢复修复与双板停发隔离

本节是上述快照之后的进展。板间通信继续限定 ESP-NOW，不引入 UDP 或额外芯片。

### Wi-Fi 诊断重启的生命周期

`wifi-restart-idle/serial-COM*.jsonl` 保留旧镜像的复现：经典 Wi-Fi 关闭再打开后已关联 channel 8，但经典端管理发送数停在 966，双方反复握手，媒体 `ready=true` 不能代表认证恢复。现场没有发送回调超时或占用中的发送。原探针尝试用 Windows 保留设备名 `COM3.jsonl` 保存而失败；从原始监视日志恢复数据，未因此重做一次无线切换。

实现 `espnow_media_stop()`：控制任务先禁止新包、等待唯一发送任务在真实回调完成后确认静止，再调用 `esp_now_deinit()`。若一秒内未静止，拒绝停 Wi-Fi，继续等待原回调，不伪造完成、不清除发送占用。关闭清理旧队列与控制状态，重开复用五块 PSRAM 队列和唯一内部栈任务，重新设置 PMK/加密 peer、速率及回调。生命周期调用串行化，生产者与发送任务状态切换受同一锁保护。NVS 绑定不删除。

`lifecycle-final-recovery-3cycles/result.json`：三次空闲停止/重开均自动认证恢复，约 5437/5437/5469 ms；检查经典媒体重新 ready、至少三次新增管理发送、S3 新鲜心跳。最初 `lifecycle-recovery-3cycles/result.json` 的 PASS 校验不充分：S3 的旧心跳仍可在两秒内显示 fresh，且本地媒体尚未 ready。已用旁边的 `validation.txt` 标注 INVALID，原始文件保留；不计入验收。

主机确定性调度测试覆盖停止时真实回调迟到、停止超时保持发送所有权、清空旧队列、重复停止、驱动重开失败后重试及多次复用。没有增加每帧分配。

### 生命周期最终镜像的联合语音短测

证据 `lifecycle-final-2turns/`：两路逐包导出完整、无溢出，默认每页 16 条，保持逐页校验。手机 RMS100 有效音频等待 2142.903/2003.282 ms；云相关等待 1039.818/1039.479 ms。经典起播墙钟等待 514/354 ms，两段中途欠载均为零。取消的序号 320:347 单独排除，实际播放范围 0:320 与 347:475；生产接收器 30 个消费相位回放均无欠载或容量拒绝。

同轮 `packet-path.json` 根据有界校时连接同一有效包：S3 输出到发送队列约 2.803/3.235 ms；发送队列等待 0.124/0.043 ms；向经典的单向到达区间分别 2.599–13.178/0–7.154 ms（显式 100 ppm 漂移假设，不能当成精确 RF 延迟）；经典收到有效包到首次消费 PCM 572.554/435.410 ms。这包含有效帧相对首帧的位置，不等于起播门槛或手机可听见的时刻。

联合 SCO 检查 **FAIL**：272/4619 = 5.8887205%，观察活动跨度 30.95 秒，raw_drop/layout/codec/tx 错误为零。经典通话期未关联 AP，音频与控制仍走 ESP-NOW。不可由低延迟或录音结果替代严格小于 1% 的门槛。

同轮 SD `00000115-988cc3e7` 两路 16 kHz WAV 均 35.010 秒，inspection 无错误，dropped_frames=0、gap_samples=0。和手机真正接收侧 `uplink.wav` 的两段相关性约 0.867/0.739，可信偏移范围 8/3.5 ms，没有额外近零区段或持续时间跳变；仍仅为数字路径对照。

此轮镜像：S3 `s3-lifecycle-final.bin` SHA256 `45DA449B10B4302C7643DD39049AFCCF43DDCF3B52ABFE4A5630D7D3B3BF16EE`；经典 `gateway-lifecycle-final.bin` SHA256 `C9A4DD74A86C345FC3DFF1098ED3A58EB76E53EE11F27F3B0D80466BB0EE0A16`。两端构建成功，app-only 写入均 hash verified；SDK 延续上文的两个版本。

### 两板均无 Wi-Fi 应用发射的蓝牙对照

`bt-only-s3-rom-30s/`：经典 ESP-NOW 正常静止/deinit 后 Wi-Fi 停止，S3 用 esptool 暂停在引导程序/内存 flasher stub，不运行 Wi-Fi 应用。没有修改 Flash/NVS；仅 30 秒手机 750 Hz 上行与经典 1 kHz 下行测试音，无云会话。检查过校验的活动快照，坏帧增量 193/3431 = **5.625182%**，raw_drop/codec/tx 错误为零。不能作为 ESP-NOW 联合验收；此结果进一步排除“当前全部缺包都来自双板的 Wi-Fi 发射”这一单一解释。手机及外部射频、蓝牙连接参数仍待区分，未宣称已经定位唯一根因。

测试结束恢复经典 `mode network`、Wi-Fi 及 S3 应用启动，`result.json` 记录新的自动认证 ready/fresh、HFP3、SCO0。媒体仍为 ESP-NOW，未回退到 UDP。后续监视路径在 `bt-only-s3-rom-30s/monitor-restored/`（之后烧录镜像时会另起监视）。


### 本轮主机验证与依赖限制

`host-full-lifecycle-utf8.log`：237 项，236 通过、1 跳过（MCP 的 C++23/cJSON/mbedTLS 主机依赖），没有失败。首次 `host-full-lifecycle-final.log` 的六个错误来自 Windows 默认 GBK 解码；保留原始失败，补 `PYTHONUTF8=1` 与本机编译器路径后重跑。此前未将编译器目录加入 PATH 的经典测试跳过 12 项，不当作完整通过；`host-gateway-lifecycle-path.log` 已运行全部 71 项通过。双端实际 ESP-NOW C 源的确定性发送测试和镜像头文件一致性均已核对，触及的 C/C++ 文件格式检查通过。

### 受控避频实验

新增非持久诊断 `afh wifi`/`afh clear`，调用 SDK 公开 `esp_bt_gap_set_afh_channels()`：将当前 Wi-Fi 中心频率前后各 15 MHz 标记 bad，其余 unknown，保留至少 20 个 unknown，bit79 清零。不改变 Wi-Fi/ESP-NOW 信道，也不自动启用。`phone_paired_latency_bench.py --gateway-afh wifi` 在本轮 SCO 建立后申请，清理时恢复全 unknown。命令及异步完成日志只证明本地控制器接受分类，不证明手机实际采用哪张跳频表。最终是否采用仍取决于同负载 SCO 门槛。


`afh-wifi-2turns/espnow-sco-gate.json`：本地分类请求 channel8、排除31个、unknown48个，异步 status=0；同负载 319/4675 = **6.823529%**，仍 FAIL，不采用该分类为默认策略。清理日志 `BT_AFH_REQUEST wifi_channel=0 excluded=0 unknown=79` 与完成 status=0 确认恢复全 unknown；手机有效音频等待均值约 2095.902 ms。此诊断经典镜像 `gateway-afh.bin` SHA256 `4EA6F052AB81AE5189D50E6587B4EE32404163EB5DB0EAA4F4C27EB4C79B9756`，app-only hash verified。S3 沿用生命周期最终镜像；此候选同样不通过坏帧门槛。


### 原镜像和手机蓝牙状态对照

已核验 `provenance-v7.json` 中两个 `window16` 镜像的 SHA256，临时 app-only 烧录昨天原镜像、保持原绑定及 ESP-NOW，`old-v7-recheck-2turns/` 在当前环境重测两问：302/4665 = **6.473741%**，其余 raw_drop/layout/codec/tx 增量零、经典未关联 AP、16 kHz、管理持续。昨天原始 `v7-trace-2turns` 的 16/4545=0.352035% 不改写，但不能继承给今天的镜像/环境。该对照说明恢复原二进制也不能消除当前退化，不能仅归因于这轮缓冲和诊断源码改动。

随后两端 app-only 恢复本轮镜像（`restore-after-v7-{gateway,s3}.log` 均 hash verified）。手机通过设置页实际关闭/开启蓝牙，保留配对；`phone-bt-reset/off.xml` 与 settings=0 确认关闭，之后 settings=1 确认恢复。`svc bluetooth` 在此 Huawei Android8 不支持，未将其当作已操作成功。`phone-bt-reset-2turns/` 同负载仍 **262/4629=5.659970%**，没有解决，不能以重开手机蓝牙声称修复。

当前镜像回到 S3 `45DA449B...BF16EE`、经典含非默认 AFH 诊断的 `4EA6F052...79B9756`；AFH 未启用，全 unknown。蓝牙和手机 Wi-Fi 均保持启用，原绑定自动以 ESP-NOW 恢复。继续需要区分手机/射频环境/蓝牙连接参数，整体目标仍未通过严格小于 1% 门槛。


### SD 实际回放与最终恢复状态

`lifecycle-final-sd-replay/result.json` 独立通过：真实 LVGL 点击、停止/暂停/播放中的定位及继续播放均正确；2 秒实际 codec PCM 与下载源合成轨相关性 0.9555，35.010 秒记录实际约 35.75 秒结束，最大输出回调间隔 29 ms，满足本轮 30 ms 门槛（最大读耗时 32 ms 单独记录）。没有并发下载负载，不能覆盖历史并发下载回放 59 ms 失败或声学听感。

`final-restored-state.json`：S3 ready=true、remote_fresh=true、HFP3、SCO0，手机 phase4 已结束；Aliyun 配置 mode=auto、selected=true、websocket_url为空、key已设置。经典显式 `afh clear` 请求恢复全 unknown；板间继续 ESP-NOW。全部本轮物理媒体测试均不足 5 分钟。固件与诊断代码尚未提交为通过版本，整体目标保持进行中，坏帧门槛不放宽。

### 实际 eSCO 参数诊断

经典新增默认关闭的 `GATEWAY_HFP_LINK_TRACE`；`tools/build-phone-16k.ps1 -LinkTrace` 使用独立构建目录。拦截 SDK 正常 HCI 数据记录入口，只保留同步连接完成/改变事件中的固定标量，忽略音频、ACL、命令和配对密钥，不修改 SDK。事件长度与参数长度均验证，失败事件不覆盖上次成功参数。独立 ADV 日志入口仍为 SDK 实现；此诊断不能描述成覆盖所有 SDK 日志入口。`sco link` 输出参数供短测核对。

`gateway-link-trace.bin` SHA256 `8817224EA6C6D650FD07101F87D52AA372F210C720319734D2BBCA568AB6785B`，app-only 写入 hash verified。`link-trace-2turns/` 两端实际 ESP-NOW、经典通话期未关联 AP、16 kHz mSBC：连接完成成功一次，无改变/格式错误，handle384、type2、interval12 slots（7.5 ms）、retrans2 slots（1.25 ms）、双向60 bytes、air_mode3。原始事件不携带实际空中包型，不由这些参数断言已证明某个包型。坏帧 **301/4619=6.516562%**，raw_drop/layout/codec/tx 增量零；门槛 FAIL。手机等待2636.145/2035.905 ms、云相关1013.403/1043.835 ms，保留变化而不将单轮数值当作固定性能。

默认关闭的 `GATEWAY_COLD_BLUETOOTH_DIAGNOSTIC`（依赖参数诊断开关），用 `tools/build-phone-16k.ps1 -ColdBluetooth` 独立构建：启动时跳过 Wi-Fi 初始化与双板管理，Wi-Fi 启动入口始终拒绝初始化。仅用于区分先前热停止之后的共存状态，不是无线桥候选，不改变绑定/NVS，不回退 UDP。

`gateway-cold-bt.bin` SHA256 `F26155ABE76F1F7ADB6CB72380122DBC8F916920727DE0C79F88A93DE157E6E5`，app-only hash verified。S3 通过 esptool 暂停在 ROM/stub；`monitor-cold-bt/serial-COM5.jsonl` 从复位捕获，包含两个明确跳过初始化/管理的启动日志，全程 Wi-Fi started/enabled/ready=false，驱动查询 INVALID_STATE，无 ESP-NOW/UDP 媒体或控制替代。首次采集探针遇到旧长 STATUS 缺字导致 JSON 解析失败，尚未启动媒体，失败保留 `cold-bt-never-wifi-30s/result.json`；修正探针为跳过损坏的辅助 STATUS，以独立校验的 SCO_GATE 为计数依据，未放松门槛。

`cold-bt-never-wifi-30s-retry/checked-isolation.json`：30 秒本地 SCO 测试，9 个活动校验快照跨度26.680秒，前后空闲校验快照增量 **212/4207=5.039220%**；raw_drop/layout/codec/tx 均零。eSCO 参数仍为12/2 slots、双向60bytes、air_mode3。手机记录480320样本、播放483520样本，session_end 标记 route_failed=true；保留该限制，不能作为手机音频路由或双向音质通过。仅 SCO 控制器/原始帧隔离证据有效，不是 ESP-NOW 联合验收。冷启动隔离仍缺包，故不能把当前全部缺包归因于本轮双板 Wi-Fi 发射或热停止后的共存状态；手机、距离、外部射频及硬件问题尚未区分。

### 恢复普通构建后的联合语音

普通构建 `build-gateway-normal-final.log` 成功，`GATEWAY_HFP_LINK_TRACE`、`BT_HCI_LOG_DEBUG_EN` 均关闭，冷启动开关因依赖关闭未启用。`gateway-normal-final.bin` SHA256 `C8BEA0D0E2504676BC03F9286F36DCE6B24E3BB38D2561353CBFFE52E4E452CE`，恢复 app-only hash verified；S3 直接 run 原镜像，未改 Flash/NVS。经典72项主机测试通过（`host-gateway-cold-bt.log`），触及 C 文件格式检查通过。

`normal-after-cold-bt-2turns/`：普通镜像重新进行实际双板 ESP-NOW 联合语音，经典通话期未关联 AP、16 kHz mSBC、管理持续。坏帧 **357/4626=7.717250%**，其他四项错误增量零，门槛仍 FAIL。两轮中途欠载零，起播533/1011 ms；手机等待2306.682/2706.606 ms、云相关1160.529/1027.019 ms。第二轮未触发快速起播，不能把此前2秒左右结果描述成稳定上限。

`restored-after-cold-bt.json`：ready/fresh=true、HFP3/SCO0、手机phase4通话结束，Aliyun direct/auto与原密钥保持。当前监视路径 `monitor-after-cold-bt/`，正常媒体/控制继续 ESP-NOW。已请求手机距经典天线20～30cm且远离金属/USB3集线器/路由器的同固件距离对照，等待实际摆放；在此之前不把环境原因当成已经定位，更不标记整体完成。

### 云音频供给间隔的阶段汇总

代码核对：手机模式的 Aliyun PCM 由 `Application::OnIncomingAudio` 直接同步调用 `PhoneBridge::QueueAiDownlink`，不经过本地扬声器的解码队列。加入 `RealtimeAudioSupplyTiming` 固定标量统计；仅在新回复建立且手机 ESP-NOW 显式 trace 已开启时采集。每个有效 delta 记录完整消息进入回调、JSON、WS trace、互斥锁、Base64、PCM trace、同步路由完成的时间点；保存最长供给间隔的同一对事件及各阶段最大值，不分配音频副本、不改变发送/播放策略。回复完成后只输出两条汇总，避免每包串口打印。互斥锁仍由原响应锁负责，跨回复 Reset，截断/倒序/重叠时间不参与有效统计并增加 invalid。

回调入口不是 TCP 到达或云服务生成时间。最长供给间隔分解为“前一包路由完成到下一包回调入口”加“当前包处理时间”；前一项仍可能包含服务端、网络、TLS/WebSocket 分发和期间非音频事件处理，不能称为阿里云独占耗时。各阶段最大值来自不同包，不能直接相加当作某一包耗时。汇总仅覆盖成功完成的回复，取消片段另行保留，不强行配对。

S3 `s3-supply-timing.bin` SHA256 `75AD1443AA22FE102157B6B80D0AE05511B1CDE962BF596DFE25EE624ACF1074`，ESP32-S3 Touch LCD3.5B、官方SDK提交 `fff9895c82d744c7237be8847347bdd1b07c6643`，构建成功且 app-only 写入 hash verified。经典仍为普通 `C8BEA0D0...E452CE`，未重刷或调整无线参数。主机完整240项，239通过、1项MCP依赖跳过（`host-full-supply-timing.log`）；最终计时器/解析器3项定向通过（`host-supply-timing-final.log`），覆盖同一缺口分解、最大回调间隔属于另一对事件、无效时间、复位、截断/重复/缺失及单位。新增的协议统计不改变共享 Protocol 契约或 MQTT 行为；只对实际受影响的 Aliyun/WebSocket手机路径进行了硬件验证。

`supply-timing-2turns/supply-timing-units.json`：两轮有效统计均invalid=0。第一轮20个delta、153600样本，最长供给间隔 **392.685=375.242+17.443 ms**；最大单包处理67.580ms，Base64阶段最大11.144ms、同步路由最大4.051ms、锁最大0.031ms。第二轮9个delta、63360样本，最长供给间隔 **375.870=357.834+18.036 ms**；最大单包处理25.402ms，Base64最大4.525ms、同步路由最大6.005ms、锁最大0.033ms。`supply-counter-crosscheck.json` 与独立 CLOUD_SUPPLY 日志的delta数、样本总量、最后received计数完全一致，两轮源队列最大320ms。首版派生 `supply-timing.json` 的stage键仍含_us但父对象单位为ms；保留原文件，修正工具键名后另存 `supply-timing-units.json`，数值无变化。

这轮并未复现历史约800ms供给停顿，只证明本轮最大供给间隔主要发生在完整音频消息进入回调之前，不由同步入队或接收互斥锁造成。不能把新一轮较短间隔当成历史问题已修复，或据此继续压低启动门槛。

同轮手机等待 **2484.812/2364.792ms**，云相关1090.180/1031.990ms，经典起播760/709ms，中途欠载均零。实际 ESP-NOW 音频与控制同时运行、经典未关联AP、16kHz mSBC；SCO **299/4673=6.398459%**，其他raw_drop/layout/codec/tx错误零，严格门槛仍FAIL。手机厂商API26路由查询返回null，route_failed=true保留，不能称手机路由/声学完整通过；AudioTrack underruns为启动后的1且未继续增长，也不能拿此计数替代SCO坏帧。

`restored-after-supply-timing.json` 核对ready/fresh=true、HFP3/SCO0、phase4、direct/auto/key已设置，并保留实际 `MEDIA_TRACE_FREED` 回执。当前在机S3为上述计时镜像，经典普通镜像保持；监视 `monitor-supply-timing/`。整体目标继续未完成，下一项仍是等待实际近距离摆放后的固定镜像同负载对照，不重复盲测或把未确认的摆放当作已完成。
