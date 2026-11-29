# 通话概要：直接使用 Realtime 最终文字

2026-11-29。本文替代旧设计中“挂断后两路 WAV 分别 ASR → 合并转写 → 分层摘要”的生产流程。历史测试记录保留，其 ASR 测量仍可用于音质诊断，不再代表产品生成概要的方式。

## 行为

1. 通话中保存 `conversation.item.input_audio_transcription.completed` 的用户最终文字，以及 `response.audio_transcript.done` 的 AI 最终文字。
2. 按接收顺序写入当前通话的 `live-transcript.jsonl`，保存时间、角色、final 与文字。临时增量不作为摘要输入。重复说同一句仍是不同发言，不按文字内容去重。
3. 挂断立即停止媒体、关闭 WAV；文字另保留约 1 秒接收窗口，随后封存。新通话开始则提前封存旧文字。云会话携带原通话 ID，旧会话文字不能写入新记录；文字保存先于界面调度，界面回调失效不丢弃已收到的最终文字。
4. 空闲后以低优先级后台任务读取最终文字，转换成“用户／AI”发言，直接调用一次 `qwen3.8-flash`。只根据现有内容总结，不补猜丢失语句，不进行录音补识别，也不进行音频与文字对齐。
5. 成功后保存概要和模型名，刷新记录列表与详情；没有可用最终文字显示“无可用对话内容”，不请求模型；请求失败显示“概要生成失败”，不以对话前缀冒充摘要。
6. 来电会取消后台摘要，保持 pending，通话结束后重新使用同一份文字生成。正在播放录音时暂缓启动摘要及提交其结果。UI、通话和音频任务不执行云请求。

## 范围和限制

- 用户明确接受转写失败、遗漏和人工接管期间缺失文字；不新增覆盖率检测、二次 ASR、文本重建或复杂兜底。
- AI 被打断时，最终文字可能包含尚未播放完的内容；如果未收到最终文字，该段可以缺失。
- 录音独立保留 `caller.wav`、`assistant.wav`、真实音轨缺口及播放功能。录音保存失败不再作为摘要的前置失败条件；SD 上仍需能保存通话文字与元数据。
- 单次发言队列仍有既有长度/数量限制，丢弃计入 `text_drops`，不因此将正常 WAV 标记为录音不完整。
- 摘要输入上限 64 KiB，按完整发言保留前段；超过时日志标记 truncated，不进行多级摘要。输入和 JSON 行缓冲显式使用 PSRAM，分配失败明确失败，无内部 SRAM 大块回退。
- `transcription_state=live_final` 表示现有 Realtime 文字已封存，不保证整通电话转写完整。旧的完整 ASR 转写记录仍可浏览，旧文件不删除；新的摘要只读取 live 文件。
- 摘要状态为 pending / complete / empty / failed。新来电取消保持 pending；失败不无限重试。实际耗时取决于空闲调度、录音播放及网络/模型响应。

## 删除的逻辑

`main/call_record_cloud.cc` 已删除 ASR WebSocket 会话、WAV 上传、两路 Recognize、按时间合并、ASR 北京地域限制和分层摘要。对外入口改为 `SummarizeCallTranscript()`。保留 Realtime 本身的输入转写配置，否则无法获得用户最终文字；保留独立音质验收工具中的 ASR。

## 验证

针对性原生测试使用生产 C++ 和真实文件/cJSON：最终角色顺序、排除增量和非法角色、单方文字、无文字/文件缺失、HTTP 和读取失败、非完整模型回复、取消、PSRAM 失败、64 KiB 边界、一次请求；存储测试覆盖挂断收尾、旧通话隔离、立即下一通封存、录音失败独立摘要、空状态、取消重试和元数据提交失败。云测试的网络桩完全没有 WebSocket 接口，且不提供任何 WAV，防止偷偷依赖 ASR。

完整主机测试、ESP-IDF 构建、烧录和 Android 本地 Telecom 实机结果见下方完成记录。Android 测试无需运营商拨号，不产生电话费；它验证真实 HFP/UDP/云文字/摘要路径，不替代人工通话听感验收。


## 实机完成记录

首轮镜像 21（SHA256 `579441108bb38625183c4b14eba202f8bfe35a4d9b372c9be81aba6d181d9408`）通过 ESP-IDF 6.1 构建与应用分区写入校验。正常 HFP 通话 `0000006a-caf17b3c` 保存用户“请用一句话介绍你自己。”与 AI 的最终介绍，两条 final、text_drops=0；摘要直接总结这两条文字，输入 136 字节，一次请求。挂断记录关闭至概要元数据提交 **2899 ms**，模型请求 **1567 ms**。本轮源音频欠载为 0；接收录音有真实无线缺口，录音仍如实标记 incomplete，不妨碍文字摘要成功。

证据：`artifacts/summary-text-phone-normal-21c/result.json`、同目录 `meta.json`、`live-transcript.jsonl` 和设备日志；实际详情界面截图 `artifacts/summary-text-ui-21/summary-complete.png` 已检查。日志没有 postcall_asr，新逻辑未创建 ASR 结果文件。

初次测试器在 SD begin 事件落地前就查记录 ID，随后一轮 Android 录播应用冷启动的 HFP profile 代理尚未就绪，导致未发送参考语音；两轮 FAIL 保留在 `summary-text-phone-normal-21*`。测试器已改为等待实际 begin、预热并确认 Android media_started，不能把这两轮当作语音或摘要通过。后一轮空转通话被正确标记 empty。它们不被当作固件识别或语音失败的证明。

首轮完整主机测试因未设置 PYTHONUTF8 而在现有无显式编码的测试中遇到 GBK UnicodeDecodeError，原日志 `artifacts/summary-text-host-full-21.log` 保留；已用 UTF-8 重跑。后续最终镜像、无文字通话和来电取消结果另列。

### 最终交付镜像与回归

最终镜像 22：应用 SHA256 `022c12cbcd58c3e7f0fbf64c1b0764124f3a2acab813e121e67bb237f6f6d89d`，板型 Waveshare ESP32-S3 Touch LCD 3.5B，ESP-IDF 6.1。应用 3654288 字节，应用分区余量约 11%；COM3 烧录完成并通过写入哈希校验。经典 ESP32 保持原镜像 19，源码未修改。

| 验证 | 结果与证据 |
| --- | --- |
| 全量主机套件 | 212 项通过，无跳过，379.043 秒；`artifacts/summary-text-host-full-21-utf8.log`。最终 UI 文案调整后针对性 11 项通过，35.889 秒，见 `artifacts/summary-text-host-final-targeted-22.log`。 |
| 最终固件构建与烧录 | `artifacts/summary-text-build-ui-final-22.log`、`artifacts/summary-text-flash-22.log`、`artifacts/summary-text-firmware-22/provenance.json`。 |
| 功能开关编译 | 使用真实编译参数，分别关闭网关/录音、关闭全部电话功能，application 语法编译均通过；`artifacts/summary-text-feature-checks/result.json`。该项不是其他板型的完整构建或硬件验收。 |
| 来电取消与恢复（最终镜像） | `artifacts/summary-text-phone-preempt-final-22/result.json`：记录 `0000006e-900336f6` 摘要被下一通来电取消为 pending；下一通 AI 进入 listening，挂断后旧摘要重新请求并成功保存。总耗时 11675 ms 包含下一通电话，不能作为普通摘要耗时。 |
| 通话隔离（最终镜像） | 上述下一通记录 `0000006f-875c0968` 文字为空、摘要 empty，没有混入上一通用户或 AI 文字。 |
| 无文字（最终镜像） | `artifacts/summary-text-phone-empty-final-22/result.json`：记录 `00000070-be97eea3`，1385 ms 封存为 empty，没有模型请求。 |
| 正常摘要 | 镜像 21 的正常实机结果如上；镜像 22 的来电取消测试也真实保存双方 final 文字并成功生成摘要。最终镜像另两轮普通通话补测受无线控制链路故障阻断，不能计为普通通话通过。 |

最终镜像来电取消测试的回复缓冲 underruns=0，接收/播放均为 159360 samples；这些计数仅说明该轮 AI 回复缓冲情况，不能宣称整体双向听感、无线长稳或录音完整性通过。该轮录音仍有真实缺口并标为 incomplete，文字摘要独立成功。

### 未通过项与环境状态

普通通话补测 `artifacts/summary-text-phone-normal-final-22/result.json` 在自动接听前出现经典端 `assistant_link_unavailable` 保护；随后 `artifacts/summary-text-phone-normal-final-22b/result.json` 在通话中控制连接断开，S3 反复报告 `control connect failed address_source=authenticated_cache result=-1`。保留 FAIL 和双方串口记录，尚不能确定根因或断言与本次改动无关；本次没有修改双板控制传输实现。

空闲时切换经典端 Wi-Fi，以及重启经典端原固件，均未恢复本次控制连接。证据为 `artifacts/summary-text-network-recovery-22/result.json`、`artifacts/summary-text-gateway-restart-22/serial-COM5.jsonl` 和 S3 持续日志 `artifacts/summary-text-live-22/serial-COM3.jsonl`。最近状态是两端 Wi-Fi 已连接、网关绑定仍保留，但 ready=false、remote_fresh=false；经典端重启后 Android HFP 也未重连，因此当前环境不能直接宣告手机测试就绪。

后续尝试关闭 S3 串口监控并重新连接 Android 的恢复命令被自动审批以 `blocked by policy` 拒绝，未执行该命令，也未继续重置 S3。摘要功能实现与已通过项目如实交付；无线控制恢复和完整通话稳定性保持未通过。未清除 Wi-Fi、绑定、密钥或原有录音；代码尚未提交或推送。
