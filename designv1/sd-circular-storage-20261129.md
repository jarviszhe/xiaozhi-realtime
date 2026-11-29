# SD 卡循环存储与通话摘要（2026-11-29）

## 行为

默认开启循环存储，无需用户逐条删除。空闲空间低于 **4 MiB** 时，从最早的已结束通话开始回收，尽量恢复至 **8 MiB**；保留 **2 MiB** 写入安全余量。阈值按 FAT 实际空闲空间判断，每删除一条重新查询，不按录音时长估算释放量。

一条记录按整个目录回收，包括双轨 WAV、实时/事后转写、ASR 中间文件、摘要元数据及备份，同时从索引移除。目录顺序使用持久化记录序号，不依赖系统时间已经校准。不会清理 `/calls` 外的文件或其中的非记录文件。

正在录音的当前 ID、正在播放/暂停的 ID、正在云处理的 ID 不能回收。排队但尚未开始云处理的旧记录可以回收，防止待办永久占满卡。诊断导出的单个读取块与删除通过独立文件锁互斥，音频采集不获取此锁。多块导出不是整条记录的长期保留承诺。

检查时机为新通话开始、录音每两秒同步、结束时补齐 WAV 前和空闲维护。正在播放时不进行周期维护，保护播放时限。结束补齐会先核对额外空间；无可回收记录、卡损坏或无法写入时明确记录失败，不把失败录音显示为成功。

## 并发与恢复

所有回收在已有存储工作任务执行，音频生产者仍只写固定容量的 PSRAM 队列。每轮最多回收 8 条，轮间有两秒间隔；250 ms 是开始下一条删除前的软预算，单个 FatFS 操作仍可能超过它，不能宣称文件系统有硬实时保证。每条清理后排空已缓存的音频；实际最长回收耗时见状态字段。

先生成并同步排除目标的 `index.new`，再把目标目录重命名为 `deleted-ID`，最后提交新索引，删除墓碑目录中的普通文件。提交失败尝试恢复目录；恢复失败禁止继续录音并报告需要恢复。回收过程中不调用挂载恢复函数，避免把仍在录音的文件当成中断记录修复。

重挂载先清理 `deleted-ID`，然后按有效记录目录重建索引。即使删除途中掉电，半删文件也不会重新成为可播放通话。清理不递归进入子目录，遇到异常条目保留并报告。此事务防止应用层误恢复，不代替 SD 卡及 FAT 对突然断电的数据完整性保障。

索引新增、回收、恢复会更新 `index_generation`，界面丢弃旧分页缓存。摘要完成通过 `updated_record` 更新已缓存的对应记录，避免一直显示“概要生成中”。设置页显示循环存储策略或空间/清理异常。

## 每次挂断后的摘要

每次通话结束先提交录音元数据，再在空闲时进行两轨事后 ASR，合并转写，最后调用 **`qwen3.8-flash`** 生成简短中文摘要。使用设备已有 Realtime 的区域、工作空间和 API Key，不新增另一套密钥；关闭思考模式。长转写分批归纳，限定工作内存和摘要长度。通话文本是模型输入数据，不执行其中的指令。

有新来电时取消后台处理，让通话优先；记录保持待处理，空闲时重新处理。模型失败、空结果、输出被 token 上限截断均不冒充已完成摘要，也不会截取转写开头充当摘要。旧文件不强行补造模型来源，新结果记录 `summary_model`。摘要失败不应影响已有录音可播放，界面分别展示录音与摘要状态。

模型选择参考阿里云官方模型列表（查询日期 2026-11-29）：`qwen-plus` 仍存在并指向 Qwen3.7 Plus，列表也有 Qwen3.8 系列。本次按要求选用较新的 `qwen3.8-flash`，已用设备保存的 Key 完成真实请求；接口名及模型可用性以后仍需按对应区域/工作空间核对。

官方参考：<https://help.aliyun.com/zh/model-studio/models>、<https://help.aliyun.com/zh/model-studio/text-generation-model>。

日志只记录模型名、字节数、状态码及耗时，不输出 Key 或请求正文。新增 `summary_request` / `summary_response`，便于区分录音、ASR、摘要阶段的失败。

## 验证与证据

- 最终主机全套 **191 项通过，无跳过**：`artifacts/sd-circular-host-final-03.log`，耗时 360.432 秒。覆盖真实生产存储代码在临时文件系统的回收顺序、整目录删除、录音/播放/云处理保护、查询失败、空间不足、异常子目录、索引提交失败回滚和中断删除恢复；也编译关闭录音功能的路径。新增回放测试直接编译生产解码/输出线程，避免仅以假队列接受成功作为播放通过；覆盖 16/24 kHz PCM、Opus、非法 PCM、分配失败及短尾帧。
- 真机原卡 125829120 字节、原空闲 2002944 字节；自动回收最早的 3 条记录后空闲 25536512 字节，记录数 15 → 12。`artifacts/sd-circular-backup-02` 保留原 15 条元数据；`artifacts/sd-circular-deleted-verification-01.json` 记录这 3 条可导出文件均返回 404。没有格式化、填充卡或擦除绑定。
- Android 本地测试通话 `00000015-c4e78b2d` 结束后，两轨 WAV 各 1638444 字节，均通过文件长度/头校验；真实模型请求耗时 1978 ms，`summary_model=qwen3.8-flash`、`summary_state=complete`，结果存在元数据。文件和转写保留于 `artifacts/sd-circular-short-01/record`，原始日志位于 `artifacts/sd-circular-live-01`。
- 此短通话录音队列 `dropped_frames=0`、`text_drops=0`，但原始媒体有缺口，因此保留 `save=incomplete` 和 `audio_gaps`。本任务的存储/摘要通过不表示无线听感或双向通话音质通过。

- 五分钟持续媒体录音 `00000018-cfbaaa0e`：时长 303830 ms，期间实际回收 4 条旧记录，最终空闲 22349824 字节；PCM/text 队列丢弃均为 0，队列峰值 106/1024。两轨 WAV 各 9722604 字节，通过头、声明长度及末尾读取校验；未完整下载这两份长 WAV。最长回收 1534 ms、同步 2174 ms、存储排空间隔 2366 ms，不能称文件系统无阻塞。证据为 `artifacts/sd-circular-long-03-storage-check/result.json` 和 `artifacts/sd-circular-live-03`。该轮跑在候选 03 上，不继承为候选 04 的五分钟验收。
- 该五分钟工具使用 `call_media=true`，Android 程序在此模式明确发送静音而不读 `stimulus.wav`；两轨 ASR 完成但未产生有效文本，所以没有发起摘要请求，原综合工具 `sd-circular-long-03/result.json` 如实为 FAIL。独立存储检查 PASS 不提升为语音、摘要或声学通过。此前将该模式当作长参考语音输入的测试假设已纠正。
- 最终候选 04 重启后的短语音通话 `0000001a-eeaeaeb6`，两轨 WAV 各 1641004 字节，完整下载、头和实际长度校验通过；事后双轨 ASR、`qwen3.8-flash` 摘要成功，摘要请求 1728 ms，元数据持久化 `summary_state=complete`、`summary_model=qwen3.8-flash`。证据为 `artifacts/sd-circular-short-05`。这次从挂断至完整 ASR/摘要提交约一分钟；1.7 秒仅是最后的摘要模型请求时间。
- 摘要在记录列表已经打开且未重新进入页面时更新成功，真实屏幕截图见 `artifacts/sd-circular-ui-final-05-resume/{records-summary,detail-summary,settings}.png`。基线位于 `sd-circular-ui-final-05/result.json`：首个观察器误把存储服务预取页中的旧失败记录当成当前记录，提前退出；续接观察仍保持原页面，按固定 ID 的 UI 缓存确认更新。该工具误判不属于固件摘要失败。候选 03 的观察器则因静音录音确实没有摘要而超时，不算刷新通过。

回归中保留的失败：`sd-circular-long-01` 约 60 秒被原分步 Android 工具上限终止，不能算五分钟通过；改用 `--continuous-media` 验证持续存储。`sd-circular-long-02` 在约 17 MB 空闲时捕获 SDMMC 临时 DMA 分配失败，录音如实标记 failed，未掩盖为成功。SDK 支持的预留 512 字节 DMA 中转修复在候选 03 的五分钟持续存储中未再出现写错误，候选 04 也保留此修复。大块音频与文稿缓存继续使用 PSRAM。

另一轮候选 04 测试 `sd-circular-short-04` 在记录回放之后发起电话，遇到控制签名失败、控制中断和 TLS 建连失败，随后事后 ASR 也建连失败。该次录音仍有文件、队列丢弃为 0，但 `call_state_lost`、`summary_state=failed` 如实保留。日志 `sd-circular-live-04` 的内部 free 最低 1872 字节，TLS 失败时 DMA 最大块 660 字节；HMAC 未记录 PSA 返回码，因此不能把签名失败直接定性为内存不足。重启后同一固件的短语音通话成功，不能据此宣称此偶发资源/连接问题已修复；需要后续针对“回放后再来电”的重复回归。

## 录音回放无声与“不完整”

无声有明确的程序原因：存储回放发送 16 kHz PCM，`AudioService::OpusCodecTask()` 原来只接受 24 kHz PCM，入队成功后直接丢弃，屏幕按读文件进度更新仍然会前进。修复为接受经边界校验的 16/24 kHz PCM，并通过正常重采样与音频输出线程送往声卡；重采样器申请/转换失败时不按错误采样率输出。帧长变化时重建转换器，覆盖 WAV 最后不足 20 ms 的尾帧。Opus 保持原解码路径并复用相同的输出转换检查。

候选 04 实机通过真实 LVGL 输入启动旧记录 `00000015-c4e78b2d`，采集到声卡提交前 **144000 字节、24 kHz、3 秒** PCM，长度、偏移和 CRC 完整，RMS 2717.7、峰值 15181，与 SD 两轨混合录音的归一化相关系数 **0.98246**。暂停、续播、拖动到末尾后停止均通过，无断言或重采样错误。证据 `artifacts/sd-circular-playback-device-01`；这是文件→转换→声卡提交通过。

同轮用明确的 Realtek 实体麦克风（WASAPI 设备 9，48 kHz）独立采集，相关系数仅 0.03212，未可靠检出 S3 扬声器信号；因此 **扬声器实际声学听感仍为 NOT_VERIFIED**。没有用数字 PCM、屏幕进度或 ASR 替代扬声器验收，未为此修改用户音量配置。

“录音不完整”与解码无声是两件事。录音有可用文件时仍允许播放；`audio_gaps` 不等于文件不可读或卡满。五分钟记录来话轨按认证媒体序号确认 13 个缺口、累计 6720 个 16 kHz 样本（420 ms）、最大单次 100 ms，助手轨缺口 0；存储队列丢弃为 0。因累计缺口超过原有 3200 样本（200 ms）判定门槛，仍保留 incomplete。短通话的助手轨缺口依发送时钟估算，不能把它等同于精确 HFP 无线丢帧；没有删除指标或提高门槛来隐藏缺口。详情顶部已有“录音有缺口，请核对文字和声音”的说明，摘要状态独立显示。

## 最终固件与持久化

候选 04：`artifacts/sd-circular-firmware-04/xiaozhi.bin`，SHA256 `7acb30f50e397f06d40a9c77b20d9eee3aee0204ff85ed8963989a9ef5fb6bec`，ESP-IDF 6.1 / Waveshare ESP32-S3 Touch LCD 3.5B，`CONFIG_PHONE_RECORDS=y`、PSRAM 保持启用。应用大小 `0x3790b0`，应用分区 `0x3f0000`，剩余约 12%；`sd-circular-build-10.log`、`sd-circular-flash-04.log` 有构建和写入哈希校验。只烧录应用分区，保留 NVS 与 SD。

成功摘要之后的 `records remount` 已验证相同记录元数据逐字节不变，SHA256 `f349439b83dadfec848f7f5efeac63467a00b2369cf1ca0d648b5f51dc0aaf9b`，证据 `artifacts/sd-circular-persistence-01`。最后软件重启检查 PASS：14 条记录、成功摘要元数据逐字节一致、原 API Key 仍配置、网关自动恢复 ready、电话已挂断、旧失败且无音频的记录不再永久 pending。回收计数重启归零属于设计，不能据此判断旧记录重新出现。

## 调试入口

`records status` / `records list` 增加：`circular_enabled`、`index_generation`、`recycled_records`、`last_recycled_id`、`recycle_error`、`recycle_max_ms`、低水位/目标空间。回收数量及最大耗时是本次启动内统计，重启归零。原有受调试开关限制的手工删除入口仍保留。

`tools/sd_circular_bench.py` 通过当前串口监视器、Android 本地电话账户及只读文件导出验证真实录音和摘要。`--expect-recycle` 要求这次通话中计数实际增长；不通过造满卡或降低阈值冒充验证。测试结果仅认证存储和摘要；真实电话、声学验收独立进行。

## 后续修复：回放卡顿和滑块操作

用户再次报告“不完整”、回放卡顿、进度条无效后，进一步核对了完整回放路径。候选 04 的三秒 PCM 波形匹配只证明解码和供数内容，未验证连续供数节奏；不能以此前 PASS 排除回放卡顿。

本次找到并修复的回放缺陷：

- 存储线程每次只发送一帧 20 ms PCM，再做后台扫描、概要处理并延时；读卡或任务调度迟到后无法充分补充缓存。现在按输出线程进度维持最多 1 秒预读，在有界循环中补齐；两轨分别复用 Impl 内的 8 KiB PSRAM stdio 缓冲。回放期间延后后台元数据扫描/提交和新云任务，已经运行的云工作请求取消。
- 原进度按文件读取位置更新，无法区分已排队和已经提交给声卡的音频。现在使用本地专用 playback ID 和现有输出回调更新进度；高位保留给 SD 回放，通知播放器的 ID 限定到低 31 位。此回调发生在声卡提交阶段，仍不代表实际扬声器声学位置。
- 旧跳转异步 ResetDecoder 后立即继续供数，可能清掉新位置音频。现在换代、等待主任务清空确认及旧输出退出，再送新位置；过期输出回调不更新当前位置。暂停丢弃预读，续播从输出位置恢复。
- 停止状态下拖动只设置瞬时 seek，OpenPlayback 又清零，导致重新从头播放。现在保存所选时间，播放时使用它；自然播完后再次点击从头播放。
- 可见轨道原为 5 px，扩大为上下各 12 px 的点击扩展区，允许点击轨道任意位置和拖动。按压/拖动期间不被定时刷新覆盖，实时预览目标时间，松手后提交跳转。详情时间使用实际 WAV 时长。

`records status` 新增 `playback_max_gap_ms`（相邻 20 ms 输出任务回调间隔）、`playback_stalls`（间隔超过 60 ms 的次数）、`playback_read_max_ms`。显式暂停、跳转分段重置间隔基线，避免将用户操作时间误计为卡顿。指标度量数字输出节奏，不包含硬件声学测量。

“不完整”没有被强行改成“已保存”：记录 `0000001a-eeaeaeb6` 两轨写入丢弃 0，来话轨按媒体序号记录 1280 样本（80 ms），助手轨按发送时钟估算 14080 样本（880 ms），累计 960 ms、最大单次 160 ms。超过原有累计 200 ms 判定门槛，所以仍是 incomplete。发送时钟间隔不能等同于精确 HFP 丢帧或 ASR 丢字率；旧 WAV 中的缺口也不能通过修复播放器恢复。详情顶部现在直接显示累计/最长缺口，旧元数据没有分轨明细时不显示虚假的“最长 0 ms”。本轮未修改采集计时或无线媒体传输。

实机与主机证据：

- `artifacts/record-playback-device-02/result.json`：通过真实 LVGL 指针输入在轨道上方 7 px 选中位置，停止选位→播放、暂停保持、暂停拖动→续播、播放中跳转均通过。跳转后采集到 24 kHz / 96000 字节 / 2 秒完整 PCM，CRC/偏移校验通过，与两轨混合 WAV 相关系数 0.94386，匹配到 14.659 秒附近，与选中位置相符。
- 同轮整条 51.28 秒 WAV 连续回放按时结束，1 秒抽样观察到停止时的墙钟为 52.187 秒；相邻帧最大间隔 21 ms，超过 60 ms 的停顿 0，SD 单次读取最大 42 ms。它证明本轮没有检出回放新增的明显供数停顿，不表示源录音无缺口或扬声器听感通过。
- `artifacts/record-playback-device-01` 如实保留失败：测试跳到了源录音 35 秒后的静音段，PCM 完整但没有可供波形匹配的信号。随后测试改为先从原 WAV 选择有语音能量的片段，不把静音相关计算的 NaN 当作通过。
- `artifacts/record-playback-host-full-01.log`：191 项主机测试通过，无跳过。新增存储原生回归覆盖延迟清空确认、过期回调、停止选位、预读窗口、调度延迟补给、暂停/跳转/恢复；实际输出线程仍跑 16/24 kHz PCM、Opus 和错误输入回归。格式检查通过。

新增 `tools/record_playback_bench.py`，可复用当前串口监视器、指定 SD 记录与已导出的源 WAV 完成上述验证。实机截图 `artifacts/record-playback-device-02/paused-seek.png` 已查看，滑块、目标时间与缺口提示可见。实体手指操作、扬声器实际声学听感仍待独立验收，不把注入触摸或 codec PCM 当作它们通过。

### 回放后再次来电暴露的完整性漏洞

`artifacts/record-playback-postcall-01` 的存储/转写/概要检查返回 PASS，但**不属于 AI 双向通话通过**：实时云会话 TLS 握手返回 `-0x7F80`，SDK 6.1 当前 `mbedtls/ssl.h` 将它定义为 `MBEDTLS_ERR_SSL_HW_ACCEL_FAILED`，不能沿用旧 SDK 错误表直接认定为 SSL malloc 失败。保留 `record-playback-live-01` 日志，未确定底层硬件加密失败原因，未通过重启将问题当作已解决。

记录 `0000001b-9244a538` 时长 51103 ms，来话采集 803520 样本，助手方向只有 3520 样本（220 ms）。旧 Finish 为两轨补齐静音并只检查“是否至少有一帧”，导致文件等长、缺口 0 时仍误报 saved。事后 ASR/概要成功同样不能证明缺失的助手轨已恢复。这次实机结果暴露了此独立漏洞，原始元数据和报告保留，不改写为修复后的验收证据。

后续代码新增分轨 `last_media_end_ms` 和 `missing_tail_ms`，使用真实捕获时间计算缺尾，允许最多 1 秒的结束收尾间隔；超过时保持 audio_available 以便回听，但标记 incomplete / `media_ended_early`，界面显示“音轨提前停止，录音缺少后段”。不根据补零后的 WAV 长度宣称完整。新增原生回归用真实临时 WAV 验证一轨在中途停止后长尾补零仍必须 incomplete，并校验元数据读回；普通 480 ms 收尾不误判。旧记录缺少这些字段时保留原状态，不虚构历史捕获时间。该检测修复不等于解决实时云连接失败或恢复丢失的音频。

### 本轮最终固件

`artifacts/record-playback-firmware-03/xiaozhi.bin`，SHA256 `4b7b32049e557fc2187a371bc65d40a81ffafecf1263cf09c45a16b630711606`，应用大小 `0x379ef0`，分区剩余约 12%。ESP-IDF 6.1、Waveshare ESP32-S3 Touch LCD 3.5B、正常 PSRAM/音频/蓝牙配置；构建日志 `artifacts/record-playback-build-03.log`、烧录日志 `artifacts/record-playback-flash-03.log`（Hash of data verified）。仅写入应用分区，保留 NVS 与 SD。最终缺尾补丁的 8 项针对性测试通过，日志 `artifacts/record-playback-final-tests-02.log`；截图与实机操作另见 `artifacts/record-playback-device-03`。

最终镜像的补充结果：

- `artifacts/record-playback-device-03/result.json`：停止/暂停/播放中的实际 LVGL 指针跳转及连续回放全部通过；2 秒 PCM 波形相关系数 0.94372。整条 WAV 820480 样本（51.28 秒），循环按约一秒查询观察到结束墙钟 51.640 秒；测试启动前使用历史元数据的 51.1 秒作宽限比较，WAV 实际时长以 51.28 秒为准。最大输出回调间隔 52 ms，超过 60 ms 的次数 0，单次读卡最大 45 ms。日志另有一次声卡写入之间约 32.6 ms 的调度间隔；本板 I2S DMA 理论缓存 60 ms，不能仅据回调间隔推断实际声学欠载，也不能声称输出间隔始终只有 21 ms。
- `artifacts/record-playback-host-full-02.log`：最终代码完整 191 项主机测试通过，无跳过；用时 261.917 秒。C/C++ 格式检查和新测试工具语法检查通过。
- 最终固件再次回放后发起 20 秒 Android 本地通话，实时 TLS 仍报 `-0x7F80`，事后 ASR 也失败；完整测试 `artifacts/record-playback-postcall-03/result.json` 保留 **FAIL**。记录 `0000001c-bc8d4b4b` 实际 21533 ms，来话采集 327040 样本、助手采集 5440 样本，末帧结束分别为 21399 / 1319 ms，缺尾分别为 134 / 20214 ms，队列丢弃和中间缺口均为 0。现在正确标记 incomplete / `media_ended_early`，而非因 WAV 补零而判 saved；概要为 failed，未掩盖为成功。
- 独立的 `artifacts/record-playback-tail-check-03.json` 只验收**缺尾故障检测和文件头可读**，结果 PASS：两 WAV 都是 689100 字节，头部长度正确，长缺尾被真实检测。这个局部 PASS 不覆盖云会话、事后 ASR、双向语音或声学。
- 结束时已挂断本地通话、停止回放、返回主页；网关 ready、HFP 已连接而 SCO 关闭，API Key 保留。串口监视器继续运行于 `artifacts/record-playback-live-03`，指针 `artifacts/touch-current-monitor.json` 已更新。网关固件未改动；未提交或推送代码。

### 用户继续反馈卡顿后的追查与修正

用户反馈“还是有点一卡一卡”。前述大于 60 ms 的计数不能作为听感验收，不能用理论 DMA 缓存时间排除短停顿。

先保留用户正在操作的日志，确认播放的是 `0000001a-eeaeaeb6`。从实际 SD WAV 检出 AI 轨在 10.000、11.300、13.400、14.380、16.480、18.360 秒各有 120 ms 整段零值，在 15.540 秒有 160 ms 整段零值，七段合计 880 ms，与该轨历史 gap 统计相符。其他零值段可能包含源语音停顿或上游补零，不能全部解释为丢包。对这条录音再采集连续 10 秒 codec 前 PCM：CRC、长度及偏移完整，与源混音相关系数 0.97029，逐秒匹配偏移漂移最多 0.125 ms。这确认明显空白已经存在于文件中；不等于测量了扬声器或 I2S DMA。

发送轨过去没有传媒体序号给录音器，走 `FramePosition()` 的运行时间补零。两个连续媒体包之间任务晚运行 140 ms，就能在临时 WAV 中复现 120 ms 的额外静音。现在 UDP 发送成功后将同一个 HFAP `tx_seq` / `generation` 传给 `Capture()`，与接收轨一样按媒体时间线落盘。真实失败发送、队列跳帧导致的序号缺失仍保留精确缺口；媒体换代重新锚定。这里记录的是发送前源 PCM，不能用连续的录音时间线替代发送调度、网关接收或 HFP 真实播放验收。旧文件保持原样，不删空白或改写历史 metadata。

新增原生回归使用生产录音器写真实 WAV：连续发送序号在任务延迟后仍连续，缺一个序号仍留下 320 个零样本。另给 `media_gap` 日志增加录音 ID、轨道、缺口位置/时长、sequence/arrival 时钟来源和捕获时间。播放线程复用其有界 20 ms 输出缓冲，避免逐帧反复申请释放。没有调整音量、改硬件引脚或修改经典网关固件。

新增本地声学诊断：`phone capture mic <ms>` 能独立唤醒输入任务，让 S3 自身麦克风采集本地回放，无需启用电话/云上行或搬动设备。仍复用原有有界 PSRAM 捕获缓冲；完成、到期、换代或显式停止清除诊断事件，正常通话采集事件保持独立。`scripts/tests/test_record_acoustic_capture.py` 编译真实输入与捕获工作函数，覆盖无上行副作用、双通道取麦克风、正常通话并存、长度上限、到期与换代。`tools/record_acoustic_bench.py` 保存实机拾音与波形对齐证据，低相关结果保留 PICKUP_UNRELIABLE，不当作通过。

实机证据与限制：

- `artifacts/record-choppiness-source-01/analysis.json`、`source-speech-original.wav`：上述旧源文件零段和 10 秒数字输出对照。
- `artifacts/record-acoustic-device-01`：12 秒 / 384000 字节完整板载拾音，无削顶；波形相关约 -0.157，未达到可靠拾音判据。能量包络可见源空白，不据此宣称扬声器清晰度通过。
- 内置提示音对照 `artifacts/record-acoustic-control-02` 保存 5.98 / 6 秒，缺一帧，因此不标完整。首次另解码了 zh-CN 提示音作为候选参考，随后核对本次固件实际语言为 en-US，正确参考为 `builtin-reference-en-US.wav`；中英文参考不作同源 ASR 比较。拾音能识别英文提示，但没有完成清晰度标定。
- 最终固件 `artifacts/record-choppiness-firmware-02/xiaozhi.bin`，SHA256 `380b9a2bd1c4cbf069eb1ac266c8908e3b9ad8df3912d2c4aacb0a6e274daddc`，应用大小 `0x37a000`、分区剩余 12%。ESP-IDF 6.1 / ESP32-S3 / Waveshare 3.5B，保留正常 Wi-Fi、蓝牙、音频功能。构建 `artifacts/record-choppiness-build-02.log`，COM3 应用分区烧录 `artifacts/record-choppiness-flash-02.log`，Hash of data verified；NVS 和 SD 保留。
- `artifacts/record-choppiness-newcall-02/result.json`：完成一次 Android 本地 Telecom 测试（无 SIM 计费），实长 21071 ms。记录 `0000001d-30096384` 的发送轨 captured 317440 样本，录音器序号缺口 0、存储丢帧 0；接收轨真实缺 8 个包，共 2560 样本 / 160 ms，每次 20 ms，仍记录并输出日志。按现有累计大于 200 ms 的规则本条为 saved，不表示包损失为零。实际实时云会话、事后转写和 qwen3.8-flash 概要本轮成功；前面的 TLS 失败仍保留为历史未定位问题，不能声称已解决其根因。
- `artifacts/record-playback-newrecord-02/result.json`：最终固件对新录音完成停止/暂停/播放跳转、2 秒完整 codec PCM（相关系数 0.98597）和全长回放。整条 WAV 21.071 秒，约一秒轮询观察到结束墙钟 22.281 秒；最大回调间隔 21 ms、单次读卡最大 33 ms。原脚本这次仍输出旧 60 ms 检查名；随后 `artifacts/record-choppiness-cadence-budget-02.json` 按 30 ms 调度预算独立重判该轮原始记录，结果通过。后续工具默认检查 `--max-callback-gap-ms 30`，该预算也不是实际 DMA 欠载或声学判据。
- `artifacts/record-acoustic-newrecord-02`：新录音另做 12 秒 / 384000 字节完整声学采集，无削顶；该次回调最大 21 ms，读卡最大 31 ms，拾音相关性仍不足，保留 PICKUP_UNRELIABLE。
- 实际调用阿里 ASR 分别识别源 WAV 和板载拾音，证据 `artifacts/record-choppiness-asr-comparison.json`。旧语句和新语句的同模型字符差异分别约 62.1% / 30.8%，都不能作为声学通过。两轮内容不同、拾音未经可靠标定，不把这个变化当作受控音质提升量，也不将源 ASR 文本当作人工真值。新源文件仍可出现云语音/媒体源中的停顿，不能用本次录音落盘修正解释全部卡顿。
- `artifacts/record-choppiness-host-full-02.log`：最终生产代码完整 192 项主机测试通过、无跳过，255.121 秒；针对性 5 项回归见 `artifacts/record-choppiness-host-03.log`。首次新增日志导致主机 stub 缺 `ESP_LOGW` 的编译失败保留于 `record-choppiness-host-02.log`，补齐 stub 后重测通过。C/C++ 格式检查、工具语法检查和 git diff --check 通过。

当前结论：已修正发送轨按任务运行时间误补静音，并完成新录音及数字回放回归；**未完成扬声器主观流畅性与可靠声学清晰度验收**。没有要求用户重测就宣布全链路通过，也没有把本轮局部结果替代 section 16 的双向电话验收。后续应先区分云音频源停顿、发送调度与真实 DAC 输出；需要经过同源声学标定的近场录音或受控监听，不能继续用“counter/文件头 PASS”推断听感。
