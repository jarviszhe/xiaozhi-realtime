# 2026-12-01 固件旧→新→旧与 Android 安装核对

用户要求核查今天代码改动是否导致昨天低于 1% 的 SCO 坏帧退化。未修改生产源码，使用保存的二进制进行连续对照。所有媒体及控制继续 ESP-NOW，无新增芯片，无媒体有线替代；仅 USB 烧录/采集。

## 身份与保护

产物：`artifacts/firmware-aba-20261201/`。COM3 ESP32-S3 Touch LCD3.5B，COM5 classic ESP32-D0WD-V3；手机 Huawei ATU-AL10，ADB TPE9X18C17W07990。先读取两板当前应用区，逐字节与已保存当前镜像一致，备份 `pretest-COM{3,5}.bin`。只写应用分区，不擦 NVS、配对或配置。每次烧录日志均有 Hash of data verified。

| 镜像 | SHA256 |
| --- | --- |
| 昨天 S3 window16 | 014f41d82a3ee54f0bf53da51dfca6481ab3ae8997bf6e47085834f246b0d3d1 |
| 昨天 gateway window16 | 9d38504bdbc762f36dc28741a2060f4cc62185776cee647721387ed1779a4a1b |
| 当前 S3 supply-timing | 75ad1443aa22fe102157b6b80d0ae05511b1cde962bf596dfe25ee624acf1074 |
| 当前 gateway normal-final | c8bea0d0e2504676bc03f9286f36dce6b24e3bb38d2561353cbffe52e4e452ce |

昨天镜像与 `artifacts/espnow-control-20261130/provenance-v7.json` 一致。S3 SDK fff9895c82d744c7237be8847347bdd1b07c6643；classic SDK 1c8a2feb8132737d08425a00a05b729c861c32e6，均 ESP-IDF 6.1。今天固件对照不使用 Nov29 git 父提交来替代昨天实际通过镜像。

## 三轮实测

每轮使用同一 `tools/phone_ai_bench.py`、两个非循环已知问题、60 秒负载与相同状态查询节奏。每轮实际通话约 72 秒，小于 5 分钟。手机和板子摆放未要求改变，未切手机 Wi-Fi（核查为开启）；外部射频条件未测量，不能声称完全恒定。三轮均重刷两块板并重新建立 HFP，因此对照包含相同的板端重启步骤。

| 顺序 | 双板镜像 | raw_bad/raw_frames | 坏帧率 | 活动快照跨度 | 门槛 |
| --- | --- | --- | --- | --- | --- |
| old-1 | 昨天 window16 | 648/9111 | 7.112282% | 61.845 秒 | FAIL |
| current-2 | 当前 | 651/9080 | 7.169604% | 61.919 秒 | FAIL |
| old-3 | 昨天 window16 | 688/9120 | 7.543860% | 61.924 秒 | FAIL |

各轮均为实际 16 kHz mSBC，通话期 classic AP ready=0、association_paused=1，ESP-NOW 媒体与管理控制同时运行，remote_fresh 持续，BLE=false。各轮完整 monitor 的 WIFI/ESPNOW_RADIO 日志均记录信道 8。raw_drop/layout_rejected/codec_errors/tx_errors 增量均零。三轮数字会话流程 PASS，不能提升为声学、完整双讲或真实运营商通话 PASS；所有候选 SCO 门槛仍 FAIL。

原始 `espnow-sco-gate.json` 由运行中的 helper 使用 minimum_seconds=50 生成，保留不覆盖；另基于同一通话冻结日志以 minimum_seconds=60 严格重算为各轮 `espnow-sco-gate-60s.json`，结果和计数完全相同。汇总 `comparison.json` 记录日志 SHA256、活动状态、问答数和持续时间。两个提示相同，但云端可能拆分输入及回复，current-2 为 3 次输入完成/2 次回复完成，两个旧版轮均为 3/3，不声称模型输出完全相同。

这次没有观察到版本切换导致约 7% 与低于 1% 的切换。不能将今天新增源码视为全部退化的充分解释；这也不排除旧代码已有的状态问题、持久状态、手机蓝牙状态或射频/硬件因素。昨天 0.352035% 和 0.700827% 的原始 PASS 保留，不因本轮失败改写。未定位根因，未解决低于 1% 的目标，延迟优化继续暂停。

## Android 程序核对

手机系统日期/时区实读为 2026-12-01、Asia/Shanghai。包管理器记录：

- `dev.gateway.hfptest` 最后更新 2026-11-30 10:25:05；当前源码最后写入 2026-11-30 10:23:47，工作树没有 Android 源码改动。
- `dev.gateway.calltest` 最后更新 2026-11-28 18:50:57，versionCode=3、versionName=buffered-handset-1。
- 读取已安装 hfptest 的 base.apk 保存为 `installed-hfptest.apk`，SHA256 `fd6571b93c8816c8e5905b676c1bf74869a8e643621cde906caa64bf53530227`，与 `D:/work/Bluetooth-gateway/artifacts/android-tools/apk-frame-timing-20261130/gateway-hfp-test.apk` 完全一致。
- 今日 07:10 的 gateway 提交 bb92ae6 包含 Android 源码 45 行左右修改：增加 AudioTrack.write/AudioRecord.read API 时间与能量的可选缓冲文件记录、frame_timing 开关和 build 标识 20261130-7；这是提交记录，不能据此认定今天才安装。
- 昨天实际通过的 v7-load-300s 和 v7-trace-2turns 的手机 events.jsonl 都记录 build=20261130-7。前者 frame_timing=false，后者 true；本次三轮 false，与昨天 300 秒通过轮相同。

因此没有证据表明今天更换 Android APK 引发退化。该结论仅针对已核对的两个测试包，不代表排除 Android 系统或蓝牙运行状态问题。今天测试工具曾用于固定音、关闭/开启 Wi-Fi、蓝牙重连和手机重启，属于测试操作变化，不等于安装新 APK；本次三轮使用相同手机参数。

## 恢复

`restore-current-flash-COM5.log`、`restore-current-flash-COM3.log` 均校验成功，恢复测试前当前镜像。`restored-state.json` 确认 S3 ready/fresh=true、HFP3、SCO0、AI ready，电话空闲、classic AP 恢复信道8。最终监视器正常关闭，COM3/COM5 释放。未提交源码或推送。
