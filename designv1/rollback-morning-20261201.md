# 2026-12-01 回退早晨推送版本并复测

按用户要求，两个仓库撤销早晨推送之后的代码修改。保留源码、测试和报告备份于 `artifacts/rollback-today-20261201/backup-{s3,gateway}/`；清单 `source-backup.json` 含原 HEAD、文件列表与 SHA256。未改远程或提交历史。

- S3：`ed433b748a9d8f48b2f73b83ef38e49b2a8ef585`，2026-12-01 07:10:44 +08。
- classic ESP32：`bb92ae60e3d5f7096eca3dd4f5c501560694aecc`，2026-12-01 07:10:52 +08。
- S3 恢复 15 个修改文件并备份移出 3 个新诊断代码文件；classic 恢复 8 个修改文件并备份移出 5 个新诊断源码/配置文件。文档、历史测试记录及原有生成的 sdkconfig.espnow 保留，未手工编辑生成构建配置。
- `git diff HEAD -- main scripts tools`（S3）及 `git diff HEAD -- main tools config`（classic）均无内容差异。`restored-source-check.json` 逐项验证昨天 v7 provenance 记录的 21 个关键源码文件，允许 CRLF/LF 规范化后全部匹配。

设备应用区刷回 `espnow-control-20261130` 保存的两个 window16 原始镜像；来源关键源码与早晨提交对应，不是退到 Nov29 git 父版本。两板写入日志均 hash verified，原绑定、NVS、云配置保留。镜像与 SDK 身份沿用 `provenance-v7.json`，本轮部署独立记录在 `deployed-images.json`。

手机 60 秒相同负载测试 `phone-60s/`：两个已知语音提示，3 个输入/回复完成，数字会话 PASS；媒体通话约 71.811 秒，活动快照跨度 67.231 秒。板间音频和控制持续 ESP-NOW，实际 16 kHz，classic 通话中 AP ready=0、association_paused=1。

checked SCO 独立门槛 **FAIL**：raw_bad/raw_frames = **641/9106 = 7.039315%**。raw_drop/layout_rejected/codec_errors/tx_errors 增量均零。没有达到严格低于 1% 的目标。冻结日志 SHA256 与前后同一通话端点见 `phone-60s/espnow-sco-gate.json`。

本次回退没有恢复昨天的低坏帧结果，仍不能据此认定手机硬件损坏。声学双讲与真实运营商通话未验收。无重新编译，烧录的是昨天保留原始镜像，构建和硬件测试不混称。

测试正常挂断、AI ready、SCO0、AP 恢复，监视器关闭并释放串口。**最终保留昨天 window16 固件及早晨提交源码，不再恢复今天候选。** 这更新了先前 `firmware-aba-and-android-20261201.md` 中“恢复当前候选”的历史状态。
