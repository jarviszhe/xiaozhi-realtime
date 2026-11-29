# S3 最终设计对齐的实机截图

采集日期：2026-11-28。固件 SHA256：`b29c0f2b4d4124246ed38b8eea60c57239aab521c753d52b2911bab63586619a`。

- [设计与设备对照](design-vs-device.png)：左侧为 `design/最终版`，右侧为实际屏幕快照。
- [全部 21 张屏幕总览](overview.png)：包含待机、来电、通话、记录、详情、设置及相关状态。
- `*-layout.json`：采集时实际 LVGL 标签和坐标，动态通话文字/计时可能晚于快照少量更新。
- [逐页实机与 Android 本地电话结果](acceptance-result.json)：279 项检查通过。
- [记录与滑块结果](records-interaction-result.json)：193 项检查通过。
- [五分钟稳定性结果](stability-result.json)：300 秒、100 次点击及回调、无输入错误或溢出。
- [返回位置诊断](record-position-result.json)：惯性停止后，详情前后位置一致。

图片来自设备 RGB565 快照，已校验长度和 FNV，没有用设计图替换设备画面。测试输入为串口注入原始触点，经实机 LVGL 读取、命中、滚动及原生滑块处理。未声称已完成物理手指传感器验收。

`08-hardware-layout-preview.png` 是明确标记的布局预览，未发送配网/绑定请求；`09-rules-unavailable.png` 如实表达尚未接入的语音规则。真实重新配网请求本轮得到失败结果，故仅验收其发起、取消和失败反馈。SD 空间不足导致的新录音失败保持真实提示，未删除旧数据。

详细范围、失败留痕、固件和最后五分钟结果见 [实施记录](../../phone-ui-design-alignment-20261128.md)。
