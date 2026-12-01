# 手机蓝牙排除测试（2026-12-01）

在用户要求排查手机后，以当前两板已部署固件、原摆放进行对照；未修改或烧录固件，未删除配对/NVS，媒体和管理保持 ESP-NOW。所有原始记录保留在忽略目录 `artifacts/phone-isolation-20261201/`。每轮物理媒体测试 30 或 60 秒，均不超过 5 分钟。

## 本轮结果

| 条件 | 请求时长 | 完整 SCO 区间 raw_bad/raw_frames | 坏帧率 | 门禁 |
| --- | --- | --- | --- | --- |
| 手机 Wi-Fi 开启 | 60 秒 | 617/8704 | 7.088695% | FAIL |
| 手机 Wi-Fi 真正关闭，后台扫描设置 0 | 60 秒 | 588/8131 | 7.231583% | FAIL |
| 恢复 Wi-Fi，HFP 完整断开重连 | 30 秒 | 301/4235 | 7.107438% | FAIL |

计数使用带校验的 SCO_GATE，采集开始前及关闭后空闲端点，活动代次分别 13、15、19。各轮 raw_drop/layout_rejected/codec_errors/tx_errors 增量均为零；classic 活动期间 wifi_ready=0、wifi_association_paused=1、network_mode=1。双方 ESP-NOW 管理心跳连续、S3 接收媒体并向云端上传测试音。三个 result.json 保留源文件哈希和独立门禁结果，不合并分母。

Android 调试应用请求本地 SCO 并播放固定 750 Hz，系统会创建 virtual voice call，导致 S3 自动启动 AI 路由；日志已证实 session.created/session.updated 和 PHONE_AI cloud=ready。没有实际运营商拨号或合成 Telecom incoming。固定音未引出云语音回复，网关来自 S3 的实际音频包本轮几乎为空，因此这里只能认证无线排除结果，不能替代双向真人语音、完整通话控制/实际云回复负载的最终验收。第一轮脚本 result.json 的旧 scope 误写为“no cloud dialogue/local media”，以此处经原始日志核对后的范围为准；原结果与哈希保留，不改写旧证据。

## 已核对与排除范围

- 手机为 Huawei ATU-AL10，Android 8.0.0，安全补丁日期 2020-02-01；系统版本较旧是记录事实，不能据此认定故障原因。
- Android HFP mActiveScoDevice 为目标网关，mAudioState=12、AudioOn；音频系统路由 bt_sco_hs，classic 实际 AUDIO state=3/rate=16000。手机并非本轮退回 8k，也没有把测试音发到其他音频设备的证据。应用 getRoutedDevice 历史限制仍存在，系统路由与实际串口计数是独立证据。
- dumpsys bluetooth_manager 显示 Bluetooth crashed 0 times、No BLE Apps registered，GATT 扫描/客户端/服务端条目为空；A2DP 未连接。快照期间未发现另一蓝牙音频设备或扫描应用占用，不能外推为任何时刻都没有扫描。
- 测试期间 mLowPowerModeEnabled/mLightDeviceIdleMode/mDeviceIdleMode 均为 false。手机 USB 供电、电量 100%、电池温度 25°C。没有省电/设备休眠触发的证据。
- 之前 `svc wifi disable` 实际被 Huawei 系统拒绝：shell UID 2000 缺少 CHANGE_WIFI_STATE。手机 Wi-Fi 始终开启，不能把此前目录 `phone-wifi-off-60s` 当作关闭 Wi-Fi 的实测。
- 本次使用 adb 打开 Android Wi-Fi 设置，读取 uiautomator 中真实 Switch 的 checked 状态和坐标后操作；关闭后 settings wifi_on=0，dumpsys 明确 Wi-Fi is disabled。媒体期间再次记录 dumpsys，状态仍 disabled，后台 wifi_scan_always_enabled=0。结果没有改善，因此本次不支持手机自身 Wi-Fi/后台 Wi-Fi 扫描是主要因素。不能由此排除外部 2.4 GHz 干扰。

## RSSI 和控制器证据

classic 的 `rssi` 调用公开 `esp_bt_gap_read_rssi_delta`，是 ACL 接收功率相对于 Golden Receive Power Range 的差值，不是绝对 dBm，也不是 SCO 每个时隙的质量。当前 SDK 头文件说明差值为 0 表示位于参考范围。仅依据单点差值不能判断手机硬件/天线损坏。

手机前一条空闲连接 5 次均为 delta=-21；切换电脑后 5 次为 -1。重新接回手机、不改变摆放，手机又得到 3 次 delta=0。因此最初“手机持续接收功率偏弱”的简单判断不成立。第三轮专门在活动媒体中每 4 秒采样，delta 为 -1/-1/-1/0/0/-1/-1/-1，而坏帧仍 301/4235（7.107438%）。这不能支持仅凭信号功率不足解释全部丢失，也不能排除瞬时干扰、SCO 时隙冲突或连接协商差异。

控制器本代完整统计与原始坏帧量级一致：Wi-Fi 开启轮 `rx=8680 correct=8064 error=0 missing=616 lost=0`；关闭轮 `rx=8104 correct=7517 error=0 missing=587 lost=0`；重连轮 `rx=4215 correct=3915 error=0 missing=300 lost=0`。两种统计口径首尾有少量差异，不能强行等同；主要异常为控制器报告 missing，而应用层 raw_drop、layout_rejected 和 codec_errors 本轮没有新增。当前问题位于蓝牙接收链路这一观察点，尚不能确定是手机发射、空口还是 classic 控制器调度。

## 结论与剩余工作

本轮有效排除了几项简单设置/状态解释：手机自身 Wi-Fi 开关和后台扫描、退回 8k、明显路由错误，以及快照期间的蓝牙服务崩溃和省电。完整重连和 ACL 接收功率回到参考范围也没有恢复 <1%。不能据此宣称手机硬件坏了，或 classic 固件完全没有问题。

结合电脑同镜像两轮本地 ESP-NOW 双向音频/控制心跳坏帧约 0.313%/0.455%，后续重点是比较此手机与 classic 之间的 eSCO 建链参数、重传窗口和控制器调度行为。电脑业务/摆放与手机不同，不能视作完全等价对照。旧 metadata-only trace 手机记录 interval_slots=12/retrans_slots=2；本轮未切换诊断固件，没有本轮电脑对应参数，不能声称已经完成该项比较。手机 HCI snoop 路径 shell 无读取权限，本轮未 root、未清除系统数据或进行系统升级。

已停止测试音和 SCO，保留手机 HFP 连接。手机 Wi-Fi 已恢复 enabled 并重新关联原 AP，后台扫描恢复 1；classic mode network、AP 自动恢复，最终 call_active=0/audio=0，串口均释放。手机实际媒体/通话控制并发严格 <1% 的要求仍未达到，延迟优化继续暂停。

## 用户再次重启手机后的真实云问答复测

用户随后明确要求重启手机，已通过 ADB reboot 完整重启，核对 sys.boot_completed=1、uptime 重新计时、蓝牙/Wi-Fi 开启，ADB 恢复。用户要求此时再测后，使用 `tools/phone_ai_bench.py --seconds 60 --gateway-short-status` 连续执行两轮独立通话。保留相同两板固件、摆放和无线策略，不再重启手机或两板。证据目录 `artifacts/phone-reboot-retest-20261201/`，每轮独立冻结双板 JSONL、手机音频、系统路由和 SCO_GATE 哈希。

| 重启后通话 | SCO 坏帧/总帧 | 坏帧率 | 严格 <1% |
| --- | --- | --- | --- |
| 第一通，60 秒问答负载 | 642/9056 | 7.089223% | FAIL |
| 第二通，60 秒问答负载 | 661/9084 | 7.276530% | FAIL |

每轮发送两段已知语音问题，均取得实际云回复，完成挂断并回到 AI ready；数字会话工具均为 DIGITAL_PATH_PASS，但独立 ESP-NOW/SCO 门禁均因坏帧率失败，不能用数字会话 PASS 掩盖。计数使用同一通话开始前到关闭后端点，活动跨度约 62.02/67.25 秒；实际媒体从建立到挂断均不到 2 分钟。实际 mSBC/16 kHz 连续，经典 AP 暂停关联，音频和控制走 ESP-NOW。两轮 raw_drop/layout_rejected/codec_errors/tx_errors 增量均为 0；未进行真人双讲声学、运营商来电或延迟验收。

本次手机重启未重现较早第一通 0.533362% 的改善，进一步说明重启不是可靠修复。结束已关闭测试通话与 SCO、恢复 AI ready，经典 AP 自动恢复，监视器关闭释放 COM3/COM5；手机 Wi-Fi/后台扫描保持 1，配对和数据保留。
