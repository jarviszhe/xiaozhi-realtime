#include "phone_settings_view.h"
#include "call_record_format.h"
#include "call_record_memory.h"

#include <cstdio>
#include <cstring>
#include <ctime>
#include "application.h"
#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "esp_sntp.h"

#if CONFIG_GATEWAY_MANAGER
extern const lv_font_t phone_settings_font;
extern const lv_font_t phone_ui_small, phone_ui_title, phone_ui_clock, phone_ui_timer,
    phone_ui_content;

namespace {
// Nearest RGB565 background/card colors to the final SVG's #07111f/#0d1e30.
// Using those exact RGB888 values would truncate red/blue and look green.
constexpr uint32_t kBg = 0x081321, kCard = 0x101E30, kEdge = 0x193C50, kCyan = 0x56DFF0,
                   kWhite = 0xE5F6FF, kMuted = 0x80A5B9, kGreen = 0x50DFBF, kRed = 0xF19AB4;
void Visible(lv_obj_t* object, bool visible) {
    if (visible)
        lv_obj_remove_flag(object, LV_OBJ_FLAG_HIDDEN);
    else
        lv_obj_add_flag(object, LV_OBJ_FLAG_HIDDEN);
}
void Text(lv_obj_t* label, const char* text) {
    if (strcmp(lv_label_get_text(label), text))
        lv_label_set_text(label, text);
}
lv_obj_t* Box(lv_obj_t* parent, int x, int y, int w, int h, uint32_t color) {
    auto o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(o, 7, 0);
    lv_obj_set_style_border_color(o, lv_color_hex(kEdge), 0);
    lv_obj_set_style_border_width(o, 1, 0);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    return o;
}
lv_obj_t* Label(lv_obj_t* parent, const char* text, int x, int y, int w, uint32_t color = kWhite) {
    auto o = lv_label_create(parent);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_width(o, w);
    lv_obj_set_style_text_color(o, lv_color_hex(color), 0);
    lv_label_set_text(o, text);
    return o;
}
void Font(lv_obj_t* object, const lv_font_t* font) { lv_obj_set_style_text_font(object, font, 0); }
void Rule(lv_obj_t* parent, int x, int y, int w, int h = 1) {
    auto* line = Box(parent, x, y, w, h, kEdge);
    lv_obj_set_style_border_width(line, 0, 0);
    lv_obj_set_style_radius(line, 0, 0);
    lv_obj_remove_flag(line, LV_OBJ_FLAG_CLICKABLE);
}
enum class Glyph { Phone, History, Gear, Wave, Back, Close, Key };
lv_obj_t* Icon(lv_obj_t* parent, Glyph kind, int x, int y, int size, uint32_t color = kCyan) {
    auto* icon = lv_obj_create(parent);
    lv_obj_remove_style_all(icon);
    lv_obj_set_pos(icon, x, y);
    lv_obj_set_size(icon, size, size);
    lv_obj_remove_flag(icon, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(icon, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_text_color(icon, lv_color_hex(color), 0);
    lv_obj_add_event_cb(
        icon,
        [](lv_event_t* e) {
            auto* object = static_cast<lv_obj_t*>(lv_event_get_target(e));
            lv_area_t area{};
            lv_obj_get_coords(object, &area);
            auto* layer = lv_event_get_layer(e);
            int size = lv_area_get_width(&area);
            auto color = lv_obj_get_style_text_color(object, LV_PART_MAIN);
            auto line = [&](int x1, int y1, int x2, int y2) {
                lv_draw_line_dsc_t d;
                lv_draw_line_dsc_init(&d);
                d.color = color;
                d.width = size >= 48 ? 2 : 1;
                d.p1 = {area.x1 + x1 * size / 24, area.y1 + y1 * size / 24};
                d.p2 = {area.x1 + x2 * size / 24, area.y1 + y2 * size / 24};
                lv_draw_line(layer, &d);
            };
            auto arc = [&](int radius, int start, int end) {
                lv_draw_arc_dsc_t d;
                lv_draw_arc_dsc_init(&d);
                d.color = color;
                d.width = size >= 48 ? 2 : 1;
                d.center = {area.x1 + size / 2, area.y1 + size / 2};
                d.radius = radius * size / 24;
                d.start_angle = start;
                d.end_angle = end;
                lv_draw_arc(layer, &d);
            };
            switch (static_cast<Glyph>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(e)))) {
                case Glyph::Phone: {
                    const int points[][2] = {{5, 2},   {9, 6},   {6, 10},  {10, 15}, {14, 18},
                                             {18, 15}, {22, 19}, {19, 23}, {14, 22}, {7, 17},
                                             {3, 11},  {2, 6},   {5, 2}};
                    for (unsigned i = 1; i < sizeof(points) / sizeof(points[0]); ++i)
                        line(points[i - 1][0], points[i - 1][1], points[i][0], points[i][1]);
                    break;
                }
                case Glyph::History:
                    arc(10, 0, 360);
                    line(12, 5, 12, 12);
                    line(12, 12, 17, 15);
                    break;
                case Glyph::Gear:
                    arc(7, 0, 360);
                    arc(3, 0, 360);
                    line(12, 0, 12, 4);
                    line(12, 20, 12, 24);
                    line(0, 12, 4, 12);
                    line(20, 12, 24, 12);
                    line(3, 3, 6, 6);
                    line(18, 18, 21, 21);
                    line(3, 21, 6, 18);
                    line(18, 6, 21, 3);
                    break;
                case Glyph::Wave:
                    line(4, 9, 4, 15);
                    line(8, 4, 8, 20);
                    line(12, 1, 12, 23);
                    line(16, 6, 16, 18);
                    line(20, 10, 20, 14);
                    break;
                case Glyph::Back:
                    line(16, 3, 6, 12);
                    line(6, 12, 16, 21);
                    break;
                case Glyph::Close:
                    line(4, 4, 20, 20);
                    line(20, 4, 4, 20);
                    break;
                case Glyph::Key:
                    arc(11, 0, 360);
                    arc(8, 0, 360);
                    break;
            }
        },
        LV_EVENT_DRAW_MAIN, reinterpret_cast<void*>(static_cast<uintptr_t>(kind)));
    return icon;
}
void Heading(lv_obj_t* parent, const char* title) {
    Font(Label(parent, title, 30, 9, 160), &phone_settings_font);
    Rule(parent, 0, 36, 480);
    Rule(parent, 17, 8, 10);
    Rule(parent, 17, 8, 1, 10);
    Rule(parent, 453, 8, 10);
    Rule(parent, 462, 8, 1, 10);
}
void Tone(lv_obj_t* button, bool selected, bool danger = false) {
    lv_obj_set_style_bg_color(button,
                              lv_color_hex(danger     ? 0x502436
                                           : selected ? 0x123643
                                                      : kBg),
                              0);
    lv_obj_set_style_bg_opa(button, selected || danger ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_color(button, lv_color_hex(danger ? 0xA64368 : 0x246174), 0);
    lv_obj_set_style_border_width(button, selected || danger ? 1 : 0, 0);
    lv_obj_set_style_text_color(lv_obj_get_child(button, 0),
                                lv_color_hex(danger     ? kRed
                                             : selected ? kCyan
                                                        : kMuted),
                                0);
}
void Bubble(lv_obj_t* label, bool caller) {
    lv_obj_set_style_bg_color(label, lv_color_hex(caller ? kCard : 0x102F38), 0);
    lv_obj_set_style_bg_opa(label, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(label, 6, 0);
    lv_obj_set_style_border_width(label, 1, 0);
    lv_obj_set_style_border_color(label, lv_color_hex(kEdge), 0);
    lv_obj_set_style_pad_all(label, 10, 0);
    lv_obj_set_style_text_line_space(label, 4, 0);
}
void Enable(lv_obj_t* object, bool enabled) {
    if (enabled)
        lv_obj_remove_state(object, LV_STATE_DISABLED);
    else
        lv_obj_add_state(object, LV_STATE_DISABLED);
}
const char* Error(const char* error) {
    if (!strcmp(error, "busy_call"))
        return "通话或音频正在使用，请挂断后重试。";
    if (!strcmp(error, "s3_wifi_offline"))
        return "S3 尚未联网，请先连接路由器。";
    if (!strcmp(error, "provision_timeout"))
        return "配网超时，请确认网关已上电后重试。";
    if (!strcmp(error, "button_confirmation_timeout"))
        return "按键确认超时，请重新连接后及时短按 BOOT。";
    if (!strcmp(error, "ble_disconnected"))
        return "配置连接已断开，请靠近网关后重试。";
    if (!strcmp(error, "remote_provision_failed"))
        return "网关联网失败，请检查 Wi-Fi 后重新配网。";
    if (!strcmp(error, "recovery_gateway_not_found"))
        return "未找到已绑定网关，请检查电源和配网窗口。";
    if (!strcmp(error, "ble_closing_retry"))
        return "上一连接正在关闭，请稍后重试。";
    return "操作未完成，请检查网关状态后重试。";
}
const char* RecordError(const char* error) {
    if (!strcmp(error, "summary_failed"))
        return "概要生成失败，录音仍可播放";
    if (!strcmp(error, "no_transcript"))
        return "无可用对话内容";
    if (!strcmp(error, "transcript_missing"))
        return "暂无已保存的通话文字";
    if (!strcmp(error, "metadata_commit_failed"))
        return "记录信息保存失败，请检查 SD 卡";
    if (!strcmp(error, "call_state_lost"))
        return "通话连接曾中断，录音不完整";
    if (!strcmp(error, "media_ended_early"))
        return "音轨提前停止，录音缺少后段";
    if (!strcmp(error, "audio_gaps") || !strcmp(error, "missing_media"))
        return "录音有缺口，请核对文字和声音";
    if (!strcmp(error, "interrupted_save"))
        return "上次保存被中断";
    if (!strcmp(error, "storage_full"))
        return "SD 卡空间不足";
    if (!strcmp(error, "storage_unavailable"))
        return "SD 卡不可用，请检查插卡";
    if (!strcmp(error, "transcript_drops") || !strcmp(error, "transcript_read_failed"))
        return "部分文字缺失，请核对录音";
    if (!strcmp(error, "audio_missing_or_read_failed") || !strcmp(error, "audio_read_failed") ||
        !strcmp(error, "audio_seek_failed"))
        return "录音读取失败，请检查 SD 卡";
    return "记录处理未完成，请检查 SD 卡";
}
}  // namespace

lv_obj_t* PhoneSettingsView::Button(lv_obj_t* parent, const char* text, int x, int y, int w,
                                    Action action, unsigned index) {
    auto button = lv_button_create(parent);
    Font(button, &phone_settings_font);
    lv_obj_remove_style_all(button);
    lv_obj_set_pos(button, x, y);
    lv_obj_set_size(button, w, 44);
    lv_obj_set_style_radius(button, 6, 0);
    lv_obj_set_style_bg_color(button, lv_color_hex(0x163D50), 0);
    lv_obj_set_style_bg_opa(button, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(button, lv_color_hex(0x246678), LV_STATE_PRESSED);
    lv_obj_set_style_border_color(button, lv_color_hex(kCyan), 0);
    lv_obj_set_style_border_width(button, 1, 0);
    lv_obj_set_style_bg_opa(button, LV_OPA_40, LV_STATE_DISABLED);
    lv_obj_set_style_text_opa(button, LV_OPA_40, LV_STATE_DISABLED);
    auto label = Label(button, text, 0, 0, w, kCyan);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(label);
    auto& target = targets_.at(target_count_++);
    target = {this, action, index, button};
    lv_obj_add_event_cb(button, Event, LV_EVENT_CLICKED, &target);
    return button;
}

lv_obj_t* PhoneSettingsView::Navigation(lv_obj_t* parent, unsigned active) {
    auto* nav = Box(parent, 0, 273, 480, 47, kBg);
    lv_obj_set_style_radius(nav, 0, 0);
    lv_obj_set_style_border_width(nav, 0, 0);
    Rule(nav, 0, 0, 480);
    const char* names[] = {"待机", "记录", "设置"};
    const Action actions[] = {Action::Home, Action::Records, Action::Open};
    const Glyph glyphs[] = {Glyph::Phone, Glyph::History, Glyph::Gear};
    for (unsigned i = 0; i < 3; ++i) {
        auto* button = Button(nav, names[i], 18 + i * 152, 6, 140, actions[i]);
        lv_obj_set_height(button, 35);
        Font(button, &phone_ui_small);
        Tone(button, active == i);
        auto* label = lv_obj_get_child(button, 0);
        lv_obj_set_align(label, LV_ALIGN_TOP_LEFT);
        lv_obj_set_width(label, 44);
        lv_obj_set_pos(label, 57, 7);
        Icon(button, glyphs[i], 37, 10, 16, active == i ? kCyan : kMuted);
    }
    return nav;
}

PhoneSettingsView::PhoneSettingsView(lv_obj_t* screen, const lv_font_t* content_font)
    : content_font_(content_font) {
    summary_font_ = phone_ui_content;
    summary_font_.fallback = content_font;
    entry_ = Button(screen, "设置", 386, 34, 82, Action::Open);
    Font(entry_, &phone_settings_font);
    root_ = Box(screen, 0, 0, 480, 320, kBg);
    lv_obj_set_style_border_width(root_, 0, 0);
    Font(root_, &phone_ui_small);
    lv_obj_set_style_radius(root_, 0, 0);
    Font(Label(root_, "设置", 20, 8, 100, kCyan), &phone_settings_font);
    char version[64];
    snprintf(version, sizeof(version), "软件 v%s", esp_app_get_description()->version);
    Label(root_, version, 270, 14, 138, kMuted);
    clock_ = Label(root_, "--:--", 408, 14, 56);
    Rule(root_, 16, 37, 448);
    auto gateway_card = Box(root_, 16, 49, 252, 211, kCard);
    Label(gateway_card, "蓝牙电话网关", 12, 10, 220, kMuted);
    gateway_ = Label(gateway_card, "尚未绑定", 12, 34, 228);
    Font(gateway_, &phone_settings_font);
    link_ = Label(gateway_card, "本机 ↔ 电话网关    未连接", 12, 91, 228, kMuted);
    phone_ = Label(gateway_card, "手机电话蓝牙    待网关就绪", 12, 116, 228, kMuted);
    ai_ = Label(gateway_card, "", 12, 61, 228, kGreen);
    Rule(gateway_card, 12, 81, 228);
    auto* search = Button(gateway_card, "搜索蓝牙设备", 12, 153, 228, Action::Search);
    Tone(search, true);
    auto storage = Box(root_, 280, 49, 184, 104, kCard);
    Label(storage, "SD 卡", 12, 10, 160, kMuted);
    storage_text_ = Label(storage, "正在检查 SD 卡", 12, 31, 160);
    storage_progress_ = lv_bar_create(storage);
    lv_obj_remove_style_all(storage_progress_);
    lv_obj_set_pos(storage_progress_, 12, 57);
    lv_obj_set_size(storage_progress_, 160, 4);
    lv_obj_set_style_bg_color(storage_progress_, lv_color_hex(kEdge), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(storage_progress_, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(storage_progress_, lv_color_hex(kCyan), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(storage_progress_, LV_OPA_COVER, LV_PART_INDICATOR);
    storage_notice_ = Label(storage, "循环存储，清理旧记录", 12, 74, 160, kGreen);
    auto rules = Box(root_, 280, 163, 184, 97, kCard);
    Label(rules, "接听提示词", 12, 8, 160, kMuted);
    Label(rules, "语音编辑暂未开放", 12, 25, 160);
    auto* rule = Button(rules, "语音设置规则", 12, 44, 160, Action::Rules);
    lv_obj_set_height(rule, 44);
    Tone(rule, true);
    Navigation(root_, 2);

    shade_ = Box(screen, 0, 0, 480, 320, 0x000000);
    Font(shade_, &phone_ui_small);
    lv_obj_set_style_bg_opa(shade_, LV_OPA_70, 0);
    lv_obj_set_style_radius(shade_, 0, 0);
    dialog_ = Box(shade_, 24, 16, 432, 288, kCard);
    lv_obj_set_style_border_color(dialog_, lv_color_hex(0x378599), 0);
    title_ = Label(dialog_, "蓝牙搜索与连接", 16, 12, 352, kCyan);
    Font(title_, &phone_settings_font);
    close_ = Button(dialog_, "", 376, 0, 44, Action::Close);
    Tone(close_, false);
    Icon(close_, Glyph::Close, 12, 12, 20, kMuted);
    summary_ = Label(dialog_, "", 16, 42, 400, kMuted);
    list_ = Box(dialog_, 16, 64, 400, 140, kCard);
    lv_obj_set_style_border_width(list_, 0, 0);
    lv_obj_add_flag(list_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(list_, LV_DIR_VER);
    for (unsigned i = 0; i < rows_.size(); ++i) {
        rows_[i] = Box(list_, 0, i * 74, 396, 66, kCard);
        row_ids_[i] = Label(rows_[i], "", 12, 10, 286);
        Font(row_ids_[i], &phone_settings_font);
        row_rssi_[i] = Label(rows_[i], "", 12, 38, 286, kMuted);
        row_buttons_[i] = Button(rows_[i], "连接", 310, 10, 78, Action::Select, i);
    }
    target_ = Label(dialog_, "", 16, 68, 400, kCyan);
    key_ = Box(dialog_, 38, 102, 68, 68, 0x103642);
    lv_obj_set_style_radius(key_, 34, 0);
    lv_obj_set_style_border_color(key_, lv_color_hex(kCyan), 0);
    Icon(key_, Glyph::Key, 4, 4, 60);
    Label(key_, "Key1", 18, 26, 48, kCyan);
    message_ = Label(dialog_, "", 122, 100, 278);
    countdown_ = Label(dialog_, "", 16, 178, 400, kCyan);
    lv_obj_set_style_bg_color(countdown_, lv_color_hex(0x12333E), 0);
    lv_obj_set_style_bg_opa(countdown_, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(countdown_, 6, 0);
    lv_obj_set_style_pad_all(countdown_, 10, 0);
    cancel_ = Button(dialog_, "取消", 16, 232, 104, Action::Cancel);
    retry_ = Button(dialog_, "重新搜索", 132, 232, 284, Action::Rescan);
    accept_ = Button(dialog_, "确认替换", 132, 232, 284, Action::Replace);
    reprovision_ = Button(dialog_, "重新配网", 280, 202, 136, Action::Reprovision);
    lv_obj_set_height(reprovision_, 26);
    Tone(cancel_, false);
    lv_obj_set_style_border_width(cancel_, 1, 0);
    Show(Page::Closed);

    phone_root_ = Box(screen, 0, 0, 480, 320, kBg);
    Font(phone_root_, &phone_ui_small);
    lv_obj_set_style_border_width(phone_root_, 0, 0);
    lv_obj_set_style_radius(phone_root_, 0, 0);
    idle_root_ = Box(phone_root_, 0, 0, 480, 273, kBg);
    lv_obj_set_style_border_width(idle_root_, 0, 0);
    lv_obj_set_style_radius(idle_root_, 0, 0);
    Heading(idle_root_, "小智电话助手");
    idle_indicators_[0] = Label(idle_root_, "手机未连接", 204, 15, 94, kMuted);
    idle_indicators_[1] = Label(idle_root_, "网关未连接", 300, 15, 92, kMuted);
    idle_indicators_[2] = Label(idle_root_, "AI 未配置", 394, 15, 82, kMuted);
    idle_time_ = Label(idle_root_, "--:--", 20, 42, 225);
    Font(idle_time_, &phone_ui_clock);
    idle_date_ = Label(idle_root_, "时间未同步", 22, 112, 220, kMuted);
    Rule(idle_root_, 248, 55, 1, 70);
    Label(idle_root_, "AI STANDBY", 268, 55, 135, kCyan);
    idle_ready_ = Label(idle_root_, "等待连接", 268, 73, 142);
    Font(idle_ready_, &phone_ui_title);
    idle_hint_ = Label(idle_root_, "请先连接电话网关", 268, 109, 140, kMuted);
    auto* emblem = Box(idle_root_, 412, 55, 52, 52, kCard);
    lv_obj_set_style_radius(emblem, 26, 0);
    lv_obj_set_style_border_color(emblem, lv_color_hex(kCyan), 0);
    Icon(emblem, Glyph::Wave, 10, 10, 32);
    Rule(idle_root_, 20, 138, 440);
    idle_status_ = Label(idle_root_, "最近已接听", 20, 147, 295);
    Label(idle_root_, "点击查看详情", 356, 148, 110, kMuted);
    phone_nav_ = Navigation(phone_root_, 0);
    phone_title_ = Label(phone_root_, "AI 通话中", 30, 12, 132);
    Font(phone_title_, &phone_settings_font);
    phone_number_ = Label(phone_root_, "", 14, 46, 140);
    phone_state_ = Label(phone_root_, "", 14, 178, 136, kCyan);
    phone_time_ = Label(phone_root_, "00:00", 14, 90, 140);
    phone_links_ = Label(phone_root_, "", 14, 76, 140, kMuted);
    phone_notice_ = Label(phone_root_, "", 14, 140, 136, kRed);
    call_divider_ = Box(phone_root_, 164, 0, 1, 320, kEdge);
    call_text_title_ = Label(phone_root_, "实时转写", 178, 12, 200);
    phone_transcripts_ = Box(phone_root_, 174, 42, 294, 222, kBg);
    lv_obj_set_style_border_width(phone_transcripts_, 0, 0);
    lv_obj_add_flag(phone_transcripts_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(phone_transcripts_, LV_DIR_VER);
    lv_obj_set_flex_flow(phone_transcripts_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(phone_transcripts_, 2, 0);
    lv_obj_set_style_pad_row(phone_transcripts_, 8, 0);
    lv_obj_add_event_cb(
        phone_transcripts_,
        [](lv_event_t* e) {
            auto* view = static_cast<PhoneSettingsView*>(lv_event_get_user_data(e));
            if (!view->scrolling_) {
                view->following_ = false;
                Text(lv_obj_get_child(view->phone_pause_, 0), "继续跟随");
            }
        },
        LV_EVENT_SCROLL_BEGIN, this);
    transcript_empty_ =
        Label(phone_root_, "等待来电人说话…\n确定后的通话文字将在这里显示", 186, 64, 270, kMuted);
    takeover_unavailable_ = Box(phone_root_, 14, 211, 136, 44, kCard);
    Label(takeover_unavailable_, "人工接管暂未开放", 8, 14, 120, kMuted);
    Rule(phone_root_, 0, 36, 480);
    incoming_art_ = Box(phone_root_, 190, 52, 100, 100, kCard);
    lv_obj_set_style_radius(incoming_art_, 50, 0);
    lv_obj_set_style_border_color(incoming_art_, lv_color_hex(kCyan), 0);
    auto* inner = Box(incoming_art_, 12, 12, 76, 76, 0x102F38);
    lv_obj_set_style_radius(inner, 38, 0);
    lv_obj_set_style_border_color(inner, lv_color_hex(0x276575), 0);
    Icon(inner, Glyph::Phone, 15, 13, 44);
    incoming_hint_ = Label(phone_root_, "接通后开始双向录音和实时转写", 120, 246, 240, kMuted);
    lv_obj_set_style_text_align(incoming_hint_, LV_TEXT_ALIGN_CENTER, 0);
    phone_answer_ = Button(phone_root_, "AI 立即接听", 16, 267, 280, Action::Answer);
    phone_reject_ = Button(phone_root_, "拒接", 310, 267, 154, Action::Reject);
    Tone(phone_reject_, true, true);
    phone_latest_ = Button(phone_root_, "回到最新", 324, 273, 142, Action::Latest);
    phone_pause_ = Button(phone_root_, "暂停跟随", 174, 273, 142, Action::Pause);
    lv_obj_set_height(phone_latest_, 38);
    lv_obj_set_height(phone_pause_, 38);
    CreateRecords(screen);
    timer_ = lv_timer_create(Tick, 250, this);
    Refresh();
}

void PhoneSettingsView::CreateRecords(lv_obj_t* screen) {
    records_ = static_cast<CallRecordView*>(
        heap_caps_calloc(1, sizeof(CallRecordView), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (records_)
        new (records_) CallRecordView;
    else
        call_record::AllocationFailure("record_view", sizeof(CallRecordView),
                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    record_cache_ = static_cast<CallRecordInfo*>(heap_caps_calloc(
        kRecordCapacity, sizeof(CallRecordInfo), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (record_cache_) {
        for (unsigned i = 0; i < kRecordCapacity; ++i)
            new (record_cache_ + i) CallRecordInfo;
    } else
        call_record::AllocationFailure("record_scroll_cache",
                                       kRecordCapacity * sizeof(CallRecordInfo),
                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    record_root_ = Box(screen, 0, 0, 480, 320, kBg);
    Font(record_root_, &phone_ui_small);
    lv_obj_set_style_radius(record_root_, 0, 0);
    Heading(record_root_, "通话记录");
    record_status_ = Label(record_root_, "正在读取 SD 卡", 170, 14, 214, kMuted);
    record_list_ = Box(record_root_, 16, 44, 448, 224, kBg);
    lv_obj_set_style_border_width(record_list_, 0, 0);
    lv_obj_add_flag(record_list_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(record_list_, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(record_list_, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_add_event_cb(
        record_list_,
        [](lv_event_t* e) {
            static_cast<PhoneSettingsView*>(lv_event_get_user_data(e))->LoadRecordEdge();
        },
        LV_EVENT_SCROLL_END, this);
    for (unsigned i = 0; i < kRecordCapacity; ++i) {
        record_rows_[i] = Button(record_list_, "", 0, i * 72, 448, Action::RecordSelect, i);
        lv_obj_remove_flag(record_rows_[i], LV_OBJ_FLAG_SCROLL_ON_FOCUS);
        lv_obj_add_event_cb(record_rows_[i], RecordGesture, LV_EVENT_ALL, this);
        lv_obj_set_height(record_rows_[i], 65);
        Font(record_rows_[i], &phone_ui_small);
        lv_obj_set_style_bg_color(record_rows_[i], lv_color_hex(kCard), 0);
        lv_obj_set_style_border_color(record_rows_[i], lv_color_hex(kEdge), 0);
        auto* label = lv_obj_get_child(record_rows_[i], 0);
        lv_obj_set_align(label, LV_ALIGN_TOP_LEFT);
        lv_obj_set_pos(label, 12, 5);
        lv_obj_set_size(label, 420, 20);
        lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_LEFT, 0);
        auto* state = Label(record_rows_[i], "", 12, 46, 420, kMuted);
        lv_obj_set_height(state, 16);
        lv_label_set_long_mode(state, LV_LABEL_LONG_DOT);
        auto* summary = Label(record_rows_[i], "", 12, 26, 420, kMuted);
        lv_obj_set_height(summary, 20);
        lv_label_set_long_mode(summary, LV_LABEL_LONG_DOT);
        Font(summary, &summary_font_);
        auto* meta = Label(record_rows_[i], "", 212, 7, 218, kMuted);
        lv_obj_set_style_text_align(meta, LV_TEXT_ALIGN_RIGHT, 0);
        Font(label, &phone_settings_font);
        lv_obj_set_style_text_color(label, lv_color_hex(kWhite), 0);
        lv_obj_set_width(label, 195);
        Rule(record_rows_[i], 0, 12, 1, 40);
    }
    record_more_ = Label(record_list_, "正在读取…", 0, 0, 448, kMuted);
    lv_obj_set_height(record_more_, 32);
    lv_obj_set_style_text_align(record_more_, LV_TEXT_ALIGN_CENTER, 0);
    // Pagination remains supported without replacing the fixed main navigation.
    auto* prev = Button(record_root_, "<", 386, 0, 40, Action::RecordsPrevious);
    auto* next = Button(record_root_, ">", 430, 0, 40, Action::RecordsNext);
    lv_obj_set_height(prev, 36);
    lv_obj_set_height(next, 36);
    Tone(prev, false);
    Tone(next, false);
    Navigation(record_root_, 1);
    detail_root_ = Box(screen, 0, 0, 480, 320, kBg);
    Font(detail_root_, &phone_ui_small);
    lv_obj_set_style_radius(detail_root_, 0, 0);
    Rule(detail_root_, 164, 0, 1, 320);
    Rule(detail_root_, 0, 36, 480);
    auto* back = Button(detail_root_, "返回列表", 8, 0, 144, Action::DetailBack);
    lv_obj_set_height(back, 36);
    Tone(back, false);
    Icon(back, Glyph::Back, 8, 10, 16);
    lv_obj_set_style_text_color(lv_obj_get_child(back, 0), lv_color_hex(kCyan), 0);
    detail_notice_ = Label(detail_root_, "完整通话文字", 178, 12, 290);
    detail_caller_ = Label(detail_root_, "", 14, 42, 138);
    Font(detail_caller_, &phone_ui_title);
    lv_obj_set_height(detail_caller_, 30);
    lv_label_set_long_mode(detail_caller_, LV_LABEL_LONG_DOT);
    detail_info_ = Label(detail_root_, "", 14, 76, 138);
    lv_obj_set_height(detail_info_, 60);
    lv_label_set_long_mode(detail_info_, LV_LABEL_LONG_DOT);
    Rule(detail_root_, 14, 141, 136);
    Label(detail_root_, "通话概要", 14, 149, 136);
    auto* summary = Box(detail_root_, 8, 167, 152, 67, kBg);
    lv_obj_set_style_border_width(summary, 0, 0);
    lv_obj_add_flag(summary, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(summary, LV_DIR_VER);
    detail_summary_ = Label(summary, "", 6, 0, 136, kMuted);
    Font(detail_summary_, &summary_font_);
    playback_button_ = Button(detail_root_, "播放录音", 14, 268, 136, Action::PlaybackToggle);
    playback_progress_ = lv_slider_create(detail_root_);
    lv_obj_set_pos(playback_progress_, 18, 245);
    lv_obj_set_size(playback_progress_, 128, 5);
    lv_obj_set_style_bg_color(playback_progress_, lv_color_hex(kEdge), LV_PART_MAIN);
    lv_obj_set_style_bg_color(playback_progress_, lv_color_hex(kCyan), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(playback_progress_, lv_color_hex(kCyan), LV_PART_KNOB);
    lv_obj_set_style_pad_all(playback_progress_, 6, LV_PART_KNOB);
    lv_obj_set_ext_click_area(playback_progress_, 12);
    lv_obj_remove_flag(playback_progress_, LV_OBJ_FLAG_ADV_HITTEST);
    lv_slider_set_range(playback_progress_, 0, 1000);
    lv_obj_add_event_cb(
        playback_progress_,
        [](lv_event_t* e) {
            auto* view = static_cast<PhoneSettingsView*>(lv_event_get_user_data(e));
            const auto code = lv_event_get_code(e);
            if (code == LV_EVENT_PRESSED)
                view->playback_interacting_ = true;
            if (!view->records_)
                return;
            const uint32_t duration = view->records_->playback_duration_ms;
            const uint32_t ms =
                uint64_t(lv_slider_get_value(view->playback_progress_)) * duration / 1000;
            if (code == LV_EVENT_VALUE_CHANGED || code == LV_EVENT_RELEASED) {
                char text[40];
                snprintf(text, sizeof(text), "%02lu:%02lu / %02lu:%02lu",
                         (unsigned long)(ms / 60000), (unsigned long)(ms / 1000 % 60),
                         (unsigned long)(duration / 60000), (unsigned long)(duration / 1000 % 60));
                Text(view->playback_time_, text);
            }
            if (code == LV_EVENT_RELEASED) {
                view->playback_interacting_ = false;
                view->playback_preview_until_ = lv_tick_get() + 500;
                ESP_LOGI("phone_ui", "recording_seek position_ms=%lu", (unsigned long)ms);
                CallRecords::Instance().Seek(ms);
            } else if (code == LV_EVENT_PRESS_LOST) {
                view->playback_interacting_ = false;
            }
        },
        LV_EVENT_ALL, this);
    playback_time_ = Label(detail_root_, "00:00 / 00:00", 14, 253, 136, kMuted);
    auto* text = Box(detail_root_, 174, 44, 294, 223, kBg);
    lv_obj_set_style_border_width(text, 0, 0);
    lv_obj_add_flag(text, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(text, LV_DIR_VER);
    detail_text_ = Label(text, "", 4, 2, 280);
    if (content_font_)
        Font(detail_text_, content_font_);
    detail_bubbles_ = Box(text, 0, 0, 286, LV_SIZE_CONTENT, kBg);
    lv_obj_set_style_border_width(detail_bubbles_, 0, 0);
    lv_obj_set_flex_flow(detail_bubbles_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(detail_bubbles_, 8, 0);
    Visible(detail_bubbles_, false);
    auto* before = Button(detail_root_, "前段文字", 176, 276, 140, Action::TranscriptPrevious);
    auto* after = Button(detail_root_, "后段文字", 326, 276, 140, Action::TranscriptNext);
    lv_obj_set_height(before, 36);
    lv_obj_set_height(after, 36);
    Tone(before, false);
    Tone(after, false);
    for (unsigned i = 0; i < 2; ++i) {
        recent_rows_[i] = Button(idle_root_, "", 20, 169 + i * 50, 440, Action::RecentSelect, i);
        lv_obj_set_height(recent_rows_[i], 44);
        Font(recent_rows_[i], &phone_ui_small);
        lv_obj_set_style_bg_color(recent_rows_[i], lv_color_hex(kCard), 0);
        lv_obj_set_style_border_color(recent_rows_[i], lv_color_hex(kEdge), 0);
        auto* label = lv_obj_get_child(recent_rows_[i], 0);
        lv_obj_set_align(label, LV_ALIGN_TOP_LEFT);
        lv_obj_set_pos(label, 12, 3);
        lv_obj_set_size(label, 414, 18);
        lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_LEFT, 0);
        lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
        auto* state = Label(recent_rows_[i], "", 238, 25, 188, kMuted);
        lv_obj_set_height(state, 15);
        lv_label_set_long_mode(state, LV_LABEL_LONG_DOT);
        auto* summary = Label(recent_rows_[i], "", 12, 23, 222, kMuted);
        lv_obj_set_height(summary, 18);
        lv_label_set_long_mode(summary, LV_LABEL_LONG_DOT);
        Font(summary, &summary_font_);
        auto* meta = Label(recent_rows_[i], "", 220, 5, 204, kMuted);
        lv_obj_set_style_text_align(meta, LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_set_width(label, 200);
        Font(label, &phone_settings_font);
        lv_obj_set_style_text_color(label, lv_color_hex(kWhite), 0);
        Rule(recent_rows_[i], 0, 10, 1, 24);
    }
    Visible(record_root_, false);
    Visible(detail_root_, false);
}

void PhoneSettingsView::SetContentFont(const lv_font_t* font) {
    content_font_ = font ? font : &phone_settings_font;
    summary_font_.fallback = content_font_;
    for (auto* row : record_rows_)
        lv_obj_set_style_text_font(lv_obj_get_child(row, 2), &summary_font_, 0);
    for (auto* row : recent_rows_)
        lv_obj_set_style_text_font(lv_obj_get_child(row, 2), &summary_font_, 0);
    lv_obj_set_style_text_font(detail_summary_, &summary_font_, 0);
    lv_obj_set_style_text_font(detail_text_, content_font_, 0);
    for (unsigned i = 0; i < lv_obj_get_child_count(detail_bubbles_); ++i)
        Font(lv_obj_get_child(lv_obj_get_child(detail_bubbles_, i), 1), content_font_);
    for (unsigned i = 0; i < lv_obj_get_child_count(phone_transcripts_); ++i)
        lv_obj_set_style_text_font(lv_obj_get_child(phone_transcripts_, i), content_font_, 0);
}

void PhoneSettingsView::DetailTranscript(const char* text) {
    lv_obj_clean(detail_bubbles_);
    Visible(detail_text_, !text || !*text);
    Visible(detail_bubbles_, text && *text);
    if (!text || !*text)
        return;
    const char* start = text;
    for (unsigned i = 0; i < 8 && *start; ++i) {
        const char* end = strstr(start, "\n\n");
        const size_t length = end ? size_t(end - start) : strlen(start);
        std::string sentence(start, length);
        const auto split = sentence.find('\n');
        const bool caller = sentence.find("来电人") < split;
        auto* bubble = Box(detail_bubbles_, 0, 0, 284, LV_SIZE_CONTENT, caller ? kCard : 0x102F38);
        lv_obj_set_style_pad_all(bubble, 10, 0);
        auto* heading = Label(
            bubble, split == std::string::npos ? "通话文字" : sentence.substr(0, split).c_str(), 0,
            0, 262, caller ? kMuted : kCyan);
        Font(heading, &phone_ui_small);
        auto* body = Label(
            bubble, split == std::string::npos ? sentence.c_str() : sentence.c_str() + split + 1, 0,
            23, 262);
        Font(body, content_font_ ? content_font_ : &phone_settings_font);
        lv_obj_set_style_text_line_space(body, 4, 0);
        if (!end)
            break;
        start = end + 2;
    }
    lv_obj_scroll_to_y(lv_obj_get_parent(detail_text_), 0, LV_ANIM_OFF);
}

void PhoneSettingsView::RefreshRecords() {
    if (!records_)
        return;
    CallRecords::Instance().Snapshot(*records_);
    if (record_index_generation_ != records_->index_generation) {
        record_index_generation_ = records_->index_generation;
        record_load_ = RecordLoad::None;
        record_count_ = record_base_ = 0;
        if (page_ == Page::Records)
            RequestRecords(0, RecordLoad::Replace);
    }
    UpdateRecordCache();
    Visible(record_root_, page_ == Page::Records);
    Visible(detail_root_, page_ == Page::Detail);
    const bool idle = page_ == Page::Closed && cached_phone_.phase != PHONE_ACTIVE &&
                      cached_phone_.phase != PHONE_INCOMING &&
                      cached_phone_.phase != PHONE_OUTGOING;
    auto save_text = [](CallSaveState s) {
        switch (s) {
            case CallSaveState::Recording:
                return "双向录音写入中";
            case CallSaveState::Saving:
                return "录音保存中";
            case CallSaveState::Saved:
                return "已保存到 SD 卡";
            case CallSaveState::Incomplete:
                return "录音不完整";
            case CallSaveState::Failed:
                return "录音保存失败";
            case CallSaveState::Ready:
                return "SD 卡可用";
            default:
                return "SD 卡不可用，未录音";
        }
    };
    char status[256];
    if (records_->mounted) {
        const double unit =
            records_->total_bytes >= 1024ULL * 1024 * 1024 ? 1024.0 * 1024 * 1024 : 1024.0 * 1024;
        snprintf(status, sizeof(status), "剩余 %.1f / %.1f %s", records_->free_bytes / unit,
                 records_->total_bytes / unit, unit > 1024.0 * 1024 ? "GB" : "MB");
    } else
        snprintf(status, sizeof(status), "SD 卡不可用，请检查插卡");
    Text(storage_text_, status);
    const bool full = records_->mounted && records_->free_bytes < 2ULL * 1024 * 1024;
    Text(storage_notice_, !records_->mounted           ? "无法录音，请检查插卡"
                          : full                       ? "空间不足，无法开始录音"
                          : records_->recycle_error[0] ? "清理受限，请检查空间"
                                                       : "循环存储，清理旧记录");
    lv_obj_set_style_text_color(storage_notice_,
                                lv_color_hex(!records_->mounted || full ? kRed : kGreen), 0);
    lv_bar_set_value(
        storage_progress_,
        records_->total_bytes ? 100 - 100 * records_->free_bytes / records_->total_bytes : 0,
        LV_ANIM_OFF);
    if (cached_phone_.phase == PHONE_ACTIVE) {
        Text(phone_notice_, save_text(records_->save));
        lv_obj_set_style_text_color(phone_notice_,
                                    lv_color_hex(records_->save == CallSaveState::Failed ||
                                                         records_->save == CallSaveState::Incomplete
                                                     ? kRed
                                                     : kGreen),
                                    0);
    } else if (idle && records_->save == CallSaveState::Saving)
        Text(idle_status_, "录音保存中，请勿断电");
    else if (idle && !records_->mounted)
        Text(idle_status_, "SD 卡不可用，无法读取记录");
    else if (idle && !records_->total)
        Text(idle_status_, "暂无已接听电话");
    else if (idle)
        Text(idle_status_, "最近已接听");
    auto describe = [&](lv_obj_t* row, const CallRecordInfo& r) {
        char when[32] = "时间未同步";
        if (r.started_at) {
            time_t local = r.started_at + 8 * 3600;
            tm date{};
            gmtime_r(&local, &date);
            strftime(when, sizeof(when), "%m/%d %H:%M", &date);
        }
        const char* summary = r.summary[0]                         ? r.summary
                              : !strcmp(r.summary_state, "empty")  ? "无可用对话内容"
                              : !strcmp(r.summary_state, "failed") ? "概要生成失败"
                                                                   : "概要生成中";
        char out[192];
        Text(lv_obj_get_child(row, 0), strcmp(r.caller, "unknown") ? r.caller : "未知来电");
        snprintf(out, sizeof(out), "%s  %02lu:%02lu", when, (unsigned long)(r.duration_ms / 60000),
                 (unsigned long)(r.duration_ms / 1000 % 60));
        Text(lv_obj_get_child(row, 3), out);
        snprintf(out, sizeof(out), "%s · %s", r.taken_over ? "人工接管" : "AI 接听",
                 r.save == CallSaveState::Saved ? "录音已保存" : save_text(r.save));
        Text(lv_obj_get_child(row, 1), out);
        Text(lv_obj_get_child(row, 2), summary);
    };
    for (unsigned i = 0; i < 2; ++i) {
        Visible(recent_rows_[i], idle && records_->recent[i].id[0]);
        describe(recent_rows_[i], records_->recent[i]);
    }
    if (page_ == Page::Records) {
        if (!records_->mounted || records_->storage_error[0])
            snprintf(status, sizeof(status), "SD 读取失败，请检查插卡");
        else if (!record_cache_)
            snprintf(status, sizeof(status), "记录缓存不足");
        else if (record_load_ != RecordLoad::None)
            snprintf(status, sizeof(status), "正在读取…");
        else if (!records_->total)
            snprintf(status, sizeof(status), "暂无已接听电话");
        else
            snprintf(status, sizeof(status), "共 %lu 通 · 剩余 %llu MB",
                     (unsigned long)records_->total, records_->free_bytes / (1024 * 1024));
        Text(record_status_, status);
        for (unsigned n = 0; n < target_count_; ++n) {
            auto& t = targets_[n];
            if (t.action == Action::RecordsPrevious)
                Enable(t.object, record_load_ == RecordLoad::None && record_base_ > 0);
            if (t.action == Action::RecordsNext)
                Enable(t.object,
                       record_load_ == RecordLoad::None && record_base_ + 3 < record_total_);
        }
        record_layout_ = true;
        for (unsigned i = 0; i < kRecordCapacity; ++i) {
            Visible(record_rows_[i], records_->mounted && i < record_count_);
            Enable(record_rows_[i], record_load_ == RecordLoad::None);
            if (record_cache_ && i < record_count_)
                describe(record_rows_[i], record_cache_[i]);
        }
        lv_obj_set_y(record_more_, record_count_ * 72);
        Text(record_more_, record_load_ != RecordLoad::None               ? "正在读取…"
                           : record_base_ + record_count_ < record_total_ ? "向上滑动加载更多"
                           : record_total_                                ? "已显示全部记录"
                                                                          : "暂无通话记录");
        record_layout_ = false;
    }
    if (page_ == Page::Detail) {
        const auto& r = records_->detail;
        if (record_revision_ != records_->revision) {
            char when[32] = "时间未同步";
            if (r.started_at) {
                time_t local = r.started_at + 8 * 3600;
                tm date{};
                gmtime_r(&local, &date);
                strftime(when, sizeof(when), "%m/%d %H:%M", &date);
            }
            Text(detail_caller_, strcmp(r.caller, "unknown") ? r.caller : "未知来电");
            snprintf(status, sizeof(status), "%s\n%02lu:%02lu · %s\n%s", when,
                     (unsigned long)(r.duration_ms / 60000),
                     (unsigned long)(r.duration_ms / 1000 % 60),
                     r.taken_over ? "人工接管" : "AI 接听", save_text(r.save));
            Text(detail_info_, status);
            Text(detail_summary_, r.summary[0]                         ? r.summary
                                  : !strcmp(r.summary_state, "empty")  ? "无可用对话内容"
                                  : !strcmp(r.summary_state, "failed") ? "概要生成失败"
                                                                       : "概要生成中");
            const bool changed = strcmp(lv_label_get_text(detail_text_), records_->transcript) != 0;
            Text(detail_text_, records_->transcript[0] ? records_->transcript
                               : r.error[0]            ? "暂无可读取文字，请查看状态"
                                                       : "暂无已确定文字");
            if (changed)
                DetailTranscript(records_->transcript);
            Text(detail_notice_, records_->loading ? "正在读取…"
                                 : r.error[0]      ? RecordError(r.error)
                                 : !strcmp(r.transcription_state, "complete")
                                     ? "完整通话转写"
                                     : "已保存的通话文字 · 可能有遗漏");
            if (!records_->loading && !strcmp(r.error, "audio_gaps")) {
                if (r.gap_details_available)
                    snprintf(status, sizeof(status), "录音缺口 %lu ms · 最长 %lu ms",
                             (unsigned long)(r.gap_samples / 16),
                             (unsigned long)(std::max(r.track_max_gap_samples[0],
                                                      r.track_max_gap_samples[1]) /
                                             16));
                else
                    snprintf(status, sizeof(status), "录音缺口 %lu ms",
                             (unsigned long)(r.gap_samples / 16));
                Text(detail_notice_, status);
            }
            record_revision_ = records_->revision;
        }
        for (unsigned n = 0; n < target_count_; ++n) {
            auto& t = targets_[n];
            if (t.action == Action::TranscriptPrevious)
                Enable(t.object, !records_->loading && records_->transcript_offset > 0);
            if (t.action == Action::TranscriptNext)
                Enable(t.object, !records_->loading && records_->transcript_more);
        }
        Enable(playback_button_, r.audio_available && !records_->loading);
        Enable(playback_progress_,
               r.audio_available && records_->playback_duration_ms && !records_->loading);
        Text(lv_obj_get_child(playback_button_, 0),
             records_->playback == CallPlaybackState::Playing  ? "暂停播放"
             : records_->playback == CallPlaybackState::Paused ? "继续播放"
                                                               : "播放录音");
        if (records_->playback == CallPlaybackState::Failed)
            Text(detail_notice_, "录音读取失败，请检查 SD 卡");
        if (!playback_interacting_ && int32_t(lv_tick_get() - playback_preview_until_) >= 0) {
            lv_slider_set_value(
                playback_progress_,
                records_->playback_duration_ms
                    ? uint64_t(records_->playback_ms) * 1000 / records_->playback_duration_ms
                    : 0,
                LV_ANIM_OFF);
            snprintf(status, sizeof(status), "%02lu:%02lu / %02lu:%02lu",
                     (unsigned long)(records_->playback_ms / 60000),
                     (unsigned long)(records_->playback_ms / 1000 % 60),
                     (unsigned long)(records_->playback_duration_ms / 60000),
                     (unsigned long)(records_->playback_duration_ms / 1000 % 60));
            Text(playback_time_, status);
        }
    }
}

void PhoneSettingsView::RequestRecords(uint32_t offset, RecordLoad mode) {
    if (!records_ || !record_cache_ || record_load_ != RecordLoad::None)
        return;
    record_requested_ = offset;
    record_requested_revision_ = records_->revision;
    record_load_ = mode;
    CallRecords::Instance().RequestPage(offset);
}

void PhoneSettingsView::UpdateRecordCache() {
    // Cloud completion changes row contents without changing index membership.
    // Refresh the matching cached row even when no page request is pending.
    for (unsigned i = 0; record_cache_ && i < record_count_; ++i)
        if (records_->updated_record.id[0] &&
            !strcmp(record_cache_[i].id, records_->updated_record.id))
            record_cache_[i] = records_->updated_record;
    if (record_load_ == RecordLoad::None || records_->loading ||
        records_->revision == record_requested_revision_ || records_->offset != record_requested_)
        return;
    record_layout_ = true;
    int32_t scroll = lv_obj_get_scroll_y(record_list_);
    const auto mode = record_load_;
    const unsigned incoming = std::min<uint32_t>(records_->count, 3);
    if (mode == RecordLoad::Replace) {
        record_base_ = record_requested_;
        record_count_ = 0;
        scroll = 0;
    } else if (mode == RecordLoad::Append && record_count_ + incoming > kRecordCapacity) {
        // Keep the visible anchor while evicting the oldest page from a bounded PSRAM cache.
        memmove(record_cache_, record_cache_ + 3, (record_count_ - 3) * sizeof(CallRecordInfo));
        record_base_ += 3;
        record_count_ -= 3;
        scroll -= 3 * 72;
    } else if (mode == RecordLoad::Prepend) {
        record_count_ = std::min<uint32_t>(record_count_, kRecordCapacity - incoming);
        memmove(record_cache_ + incoming, record_cache_, record_count_ * sizeof(CallRecordInfo));
        record_base_ = record_requested_;
        scroll += incoming * 72;
    }
    const unsigned destination = mode == RecordLoad::Prepend ? 0 : record_count_;
    for (unsigned i = 0; i < incoming; ++i)
        record_cache_[destination + i] = records_->rows[i];
    record_count_ += incoming;
    record_total_ = records_->total;
    record_load_ = RecordLoad::None;
    for (unsigned i = 0; i < kRecordCapacity; ++i)
        Visible(record_rows_[i], i < record_count_);
    lv_obj_set_y(record_more_, record_count_ * 72);
    lv_obj_update_layout(record_list_);
    lv_obj_scroll_to_y(record_list_, std::max(scroll, int32_t(0)), LV_ANIM_OFF);
    record_layout_ = false;
    // Three rows fit the viewport: prefetch the second page so the first swipe scrolls.
    if (mode == RecordLoad::Replace && record_count_ && record_count_ < 6 &&
        record_base_ + record_count_ < record_total_)
        RequestRecords(record_base_ + record_count_, RecordLoad::Append);
}

void PhoneSettingsView::LoadRecordEdge() {
    if (page_ != Page::Records || record_layout_ || record_load_ != RecordLoad::None ||
        !record_count_)
        return;
    if (lv_obj_get_scroll_bottom(record_list_) < 64 && record_base_ + record_count_ < record_total_)
        RequestRecords(record_base_ + record_count_, RecordLoad::Append);
    else if (lv_obj_get_scroll_y(record_list_) < 24 && record_base_)
        RequestRecords(record_base_ >= 3 ? record_base_ - 3 : 0, RecordLoad::Prepend);
}

void PhoneSettingsView::RecordGesture(lv_event_t* event) {
    auto* view = static_cast<PhoneSettingsView*>(lv_event_get_user_data(event));
    auto* input = lv_event_get_indev(event);
    if (!input)
        return;
    lv_point_t point{};
    lv_indev_get_point(input, &point);
    if (lv_event_get_code(event) == LV_EVENT_PRESSED) {
        view->record_press_ = point;
        view->record_dragged_ = false;
    } else if (lv_event_get_code(event) == LV_EVENT_PRESSING ||
               lv_event_get_code(event) == LV_EVENT_PRESS_LOST) {
        if (abs(point.x - view->record_press_.x) >= 10 ||
            abs(point.y - view->record_press_.y) >= 10)
            view->record_dragged_ = true;
    }
}

PhoneSettingsView::~PhoneSettingsView() {
    if (timer_)
        lv_timer_delete(timer_);
    lv_obj_delete(shade_);
    lv_obj_delete(root_);
    lv_obj_delete(entry_);
    lv_obj_delete(phone_root_);
    lv_obj_delete(record_root_);
    lv_obj_delete(detail_root_);
    heap_caps_free(records_);
    heap_caps_free(record_cache_);
}
void PhoneSettingsView::Event(lv_event_t* event) {
    auto* t = static_cast<Target*>(lv_event_get_user_data(event));
    if (auto* input = lv_event_get_indev(event)) {
        lv_point_t point{};
        lv_indev_get_point(input, &point);
        if (t->action == Action::RecordSelect &&
            (t->view->record_dragged_ || abs(point.x - t->view->record_press_.x) >= 10 ||
             abs(point.y - t->view->record_press_.y) >= 10)) {
            ESP_LOGI("phone_ui", "record_drag_suppressed index=%u", t->index);
            return;
        }
        ++t->view->pointer_clicks_;
        ESP_LOGI("phone_ui", "pointer_click action=%u index=%u x=%ld y=%ld count=%lu",
                 unsigned(t->action), t->index, (long)point.x, (long)point.y,
                 (unsigned long)t->view->pointer_clicks_);
    }
    t->view->Act(t->action, t->index);
}
void PhoneSettingsView::Tick(lv_timer_t* timer) {
    auto* view = static_cast<PhoneSettingsView*>(lv_timer_get_user_data(timer));
    view->Refresh();
    view->lvgl_stack_free_ = uxTaskGetStackHighWaterMark(nullptr);
}
void PhoneSettingsView::Show(Page page) {
    if (page_ == Page::Detail && page != Page::Detail)
        CallRecords::Instance().StopPlayback();
    page_ = page;
    Visible(entry_, page == Page::Closed);
    Visible(root_, page != Page::Closed && page != Page::Records && page != Page::Detail);
    const bool modal = page != Page::Closed && page != Page::Settings && page != Page::Records &&
                       page != Page::Detail;
    Visible(shade_, modal);
    Visible(list_, page == Page::Search);
    Visible(target_, page == Page::Replace || page == Page::Provision);
    Visible(key_, page == Page::Provision);
    Visible(countdown_, page == Page::Provision);
    Visible(retry_, page == Page::Search || page == Page::Result);
    Visible(accept_, page == Page::Replace);
    Visible(reprovision_, page == Page::Search && status_.bound);
    lv_obj_set_pos(reprovision_, 280, 232);
    lv_obj_set_height(reprovision_, 44);
    lv_obj_set_width(retry_, page == Page::Search && status_.bound ? 136 : 284);
    lv_obj_set_pos(message_, page == Page::Provision ? 122 : 16,
                   page == Page::Search      ? 210
                   : page == Page::Provision ? 100
                                             : 112);
    lv_obj_set_height(message_, page == Page::Search ? 20 : page == Page::Provision ? 78 : 104);
    lv_obj_set_width(message_, page == Page::Provision ? 278 : 400);
    lv_label_set_long_mode(message_, LV_LABEL_LONG_WRAP);
    if (page == Page::Search) {
        Text(title_, "蓝牙搜索与连接");
        Text(message_, "首次连接需短按 Key1 / BOOT 确认");
    }
    if (page == Page::Replace) {
        Text(title_, "替换当前电话网关？");
        Text(summary_, "当前绑定会在新网关配网成功后替换");
        Text(target_, selected_);
        Text(message_,
             "请确认目标设备。取消不会发送新的 Wi-Fi 配置；失败后请以设置页实际连接状态为准。");
    }
    if (page == Page::Provision) {
        Text(title_, recovery_ ? "已绑定网关重新配网" : "等待网关按键确认");
        Text(summary_, "连接中，请保持两台设备上电");
        Text(target_, selected_);
    }
    Enable(cancel_, true);
    Enable(close_, true);
    Text(lv_obj_get_child(cancel_, 0),
         page == Page::Info || page == Page::Result ? "返回" : "取消");
}
void PhoneSettingsView::Result(const char* title, const char* message) {
    Show(Page::Result);
    Text(title_, title);
    Text(summary_,
         status_.ready && status_.remote_fresh ? "双板认证连接仍在线" : "双板连接当前未就绪");
    Text(message_, message);
}
void PhoneSettingsView::StartScan() {
    gateway_manager_get_ui_status(&status_);
    scan_before_ = status_.scan_serial;
    awaiting_scan_ = true;
    started_ = lv_tick_get();
    operation_ = false;
    Show(Page::Search);
    Text(summary_, "正在请求搜索…");
    for (auto row : rows_)
        Visible(row, false);
    if (!gateway_manager_command("gateway scan")) {
        awaiting_scan_ = false;
        Result("搜索请求失败", "网关服务尚未就绪，请稍后重试。");
    }
}
void PhoneSettingsView::StartProvision(bool recovery) {
    recovery_ = recovery;
    operation_ = true;
    accepted_ = false;
    started_ = lv_tick_get();
    scan_before_ = status_.scan_serial;
    handshake_since_ = 0;
    Show(Page::Provision);
    char command[64];
    if (recovery)
        snprintf(command, sizeof(command), "gateway reprovision");
    else
        snprintf(command, sizeof(command), "gateway provision %s", selected_);
    if (!gateway_manager_command(command)) {
        operation_ = false;
        Result("无法开始配网", "网关服务队列繁忙，请稍后重试。");
    }
}
void PhoneSettingsView::Act(Action action, unsigned index) {
    ESP_LOGI("phone_ui", "action=%u index=%u page=%u", unsigned(action), index, unsigned(page_));
    gateway_manager_get_ui_status(&status_);
    switch (action) {
        case Action::Open:
            Show(Page::Settings);
            break;
        case Action::Home:
            Show(Page::Closed);
            break;
        case Action::Search:
        case Action::Rescan:
            StartScan();
            break;
        case Action::Records:
            Show(Page::Records);
            RequestRecords(0, RecordLoad::Replace);
            break;
        case Action::Rules:
            Show(Page::Info);
            Text(title_, action == Action::Records ? "通话记录" : "语音设置规则");
            Text(summary_, "功能尚未接入");
            Text(message_, action == Action::Records
                               ? "录音与记录将在阶段五接入；当前没有可查询的通话记录。"
                               : "语音设置规则暂未开放。现有接听配置继续生效。");
            break;
        case Action::RecordSelect:
        case Action::RecentSelect:
            if (records_ && index < (action == Action::RecentSelect ? 2U : record_count_)) {
                const auto& record =
                    action == Action::RecentSelect ? records_->recent[index] : record_cache_[index];
                if (record.id[0]) {
                    Show(Page::Detail);
                    // Each entry starts at the first text. Playback/pause
                    // revisions keep the reading position within this visit.
                    lv_obj_scroll_to_y(lv_obj_get_parent(detail_text_), 0, LV_ANIM_OFF);
                    lv_obj_scroll_to_y(lv_obj_get_parent(detail_summary_), 0, LV_ANIM_OFF);
                    CallRecords::Instance().RequestDetail(record.id);
                }
            }
            break;
        case Action::RecordsPrevious:
            RequestRecords(record_base_ >= 3 ? record_base_ - 3 : 0, RecordLoad::Replace);
            break;
        case Action::RecordsNext:
            if (record_base_ + 3 < record_total_)
                RequestRecords(record_base_ + 3, RecordLoad::Replace);
            break;
        case Action::DetailBack:
            Show(Page::Records);
            if (!record_count_)
                RequestRecords(0, RecordLoad::Replace);
            break;
        case Action::TranscriptPrevious:
        case Action::TranscriptNext:
            if (records_) {
                const auto offset = records_->transcript_offset;
                CallRecords::Instance().RequestDetail(
                    records_->detail.id,
                    action == Action::TranscriptNext
                        ? (records_->transcript_more ? records_->transcript_next : offset)
                        : records_->transcript_previous);
            }
            break;
        case Action::PlaybackToggle:
            if (records_ && records_->playback != CallPlaybackState::Playing &&
                records_->playback != CallPlaybackState::Paused)
                CallRecords::Instance().Play(records_->detail.id);
            else
                CallRecords::Instance().Pause();
            break;
        case Action::Select:
            if (index >= status_.count || status_.scanning || awaiting_scan_)
                break;
            snprintf(selected_, sizeof(selected_), "%s", status_.peers[index].id);
            if (status_.bound && strcmp(selected_, status_.peer_id))
                Show(Page::Replace);
            else
                StartProvision(false);
            break;
        case Action::Replace:
            StartProvision(false);
            break;
        case Action::Reprovision:
            snprintf(selected_, sizeof(selected_), "%s", status_.peer_id);
            StartProvision(true);
            break;
        case Action::Cancel:
        case Action::Close:
            if (operation_ && status_.config_sent)
                break;
            if (operation_ || status_.scanning || awaiting_scan_) {
                if (!gateway_manager_command("gateway cancel"))
                    break;
            }
            awaiting_scan_ = operation_ = false;
            Show(Page::Settings);
            break;
        case Action::Done:
            Show(Page::Settings);
            break;
        case Action::Answer:
            if (Application::GetInstance().GetPhoneAiState() == PhoneAiState::Failed) {
                Application::GetInstance().RetryPhoneAi();
                break;
            }
            if (!gateway_manager_phone_command(GATEWAY_PHONE_CMD_ANSWER))
                Text(phone_state_, "接听请求未发送");
            else
                Text(phone_state_, "正在接听…");
            break;
        case Action::Reject:
            if (!gateway_manager_phone_command(GATEWAY_PHONE_CMD_REJECT))
                Text(phone_state_, "请求未发送，请重试");
            else
                Text(phone_state_, "等待电话确认…");
            break;
        case Action::Latest:
            following_ = true;
            scrolling_ = true;
            lv_obj_scroll_to_y(phone_transcripts_, LV_COORD_MAX, LV_ANIM_OFF);
            scrolling_ = false;
            Text(lv_obj_get_child(phone_pause_, 0), "暂停跟随");
            break;
        case Action::Pause:
            following_ = !following_;
            Text(lv_obj_get_child(phone_pause_, 0), following_ ? "暂停跟随" : "继续跟随");
            if (following_)
                Act(Action::Latest);
            break;
    }
    Refresh();
}
void PhoneSettingsView::AddTranscript(bool user, const char* text, const lv_font_t* font) {
    if (!text || !*text)
        return;
    // Keep at most 16 final turns, with a bounded UTF-8 message per turn.
    while (lv_obj_get_child_count(phone_transcripts_) >= 16)
        lv_obj_delete(lv_obj_get_child(phone_transcripts_, 0));
    size_t length = strnlen(text, 1024);
    while (length && (static_cast<unsigned char>(text[length]) & 0xC0) == 0x80)
        --length;
    char heading[80];
    snprintf(heading, sizeof(heading), "%s  %02lu:%02lu\n", user ? "来电人" : "小智 AI",
             (unsigned long)(cached_duration_ / 60000),
             (unsigned long)(cached_duration_ / 1000 % 60));
    std::string message = heading;
    message.append(text, length);
    auto label = Label(phone_transcripts_, message.c_str(), 0, 0, 274, user ? kWhite : kCyan);
    if (font)
        lv_obj_set_style_text_font(label, font, 0);
    lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
    Bubble(label, user);
    lv_obj_update_layout(phone_transcripts_);
    if (following_) {
        scrolling_ = true;
        lv_obj_scroll_to_y(phone_transcripts_, LV_COORD_MAX, LV_ANIM_OFF);
        scrolling_ = false;
    }
}

void PhoneSettingsView::RefreshPhone() {
    phone_status_t phone{};
    int64_t age = 0;
    uint32_t duration = 0;
    const bool fresh = gateway_manager_get_phone_status(&phone, &age, &duration);
    const auto ai = Application::GetInstance().GetPhoneAiState();
    if (fresh) {
        cached_phone_ = phone;
        cached_phone_at_ = lv_tick_get();
        cached_duration_ = duration;
    }
    const bool retained = !fresh && status_.ready && cached_phone_.phase == PHONE_ACTIVE &&
                          ai >= PhoneAiState::Connecting && ai <= PhoneAiState::Speaking &&
                          lv_tick_elaps(cached_phone_at_) < 5000;
    if (retained) {
        phone = cached_phone_;
        duration = cached_duration_ + lv_tick_elaps(cached_phone_at_);
    }
    const bool known = fresh || retained;
    const bool incoming = known && phone.phase == PHONE_INCOMING;
    const bool active = known && phone.phase == PHONE_ACTIVE;
    const bool call = incoming || active || (known && phone.phase == PHONE_OUTGOING);
    if (call && phone.call_id != phone_call_id_) {
        phone_call_id_ = phone.call_id;
        lv_obj_clean(phone_transcripts_);
        following_ = true;
    }
    if (call) {
        if (page_ == Page::Detail)
            CallRecords::Instance().StopPlayback();
        page_ = Page::Closed;
        Visible(root_, false);
        Visible(shade_, false);
    }
    Visible(entry_, false);
    Visible(phone_root_, page_ == Page::Closed || call);
    Visible(idle_root_, !call);
    Visible(phone_nav_, !call);
    Visible(phone_title_, call);
    Visible(phone_number_, call);
    Visible(phone_state_, active);
    Visible(phone_time_, call);
    Visible(phone_links_, call);
    Visible(phone_notice_, active);
    Visible(call_divider_, active);
    Visible(call_text_title_, active);
    Visible(incoming_art_, call && !active);
    Visible(incoming_hint_, call && !active);
    Visible(phone_transcripts_, active);
    Visible(transcript_empty_, active && lv_obj_get_child_count(phone_transcripts_) == 0);
    Visible(takeover_unavailable_, active && ai != PhoneAiState::Failed);
    Visible(phone_pause_, active);
    Visible(phone_latest_, active);
    Visible(phone_answer_, incoming || (active && ai == PhoneAiState::Failed));
    Text(lv_obj_get_child(phone_answer_, 0), active ? "重试 AI" : "AI 立即接听");
    Visible(phone_reject_, call);
    Text(lv_obj_get_child(phone_reject_, 0), incoming ? "拒接" : "挂断");
    Text(phone_title_, incoming ? "来电待接听" : active ? "AI 通话中" : "正在呼叫");
    Text(phone_number_, call ? (phone.caller_length ? phone.caller : "未知来电") : "");
    Font(phone_number_, &phone_ui_title);
    lv_obj_set_pos(phone_number_, active ? 14 : 90, active ? 46 : 160);
    lv_obj_set_width(phone_number_, active ? 138 : 300);
    lv_obj_set_style_text_align(phone_number_, active ? LV_TEXT_ALIGN_LEFT : LV_TEXT_ALIGN_CENTER,
                                0);
    lv_label_set_long_mode(phone_number_, LV_LABEL_LONG_DOT);
    lv_obj_set_height(phone_number_, 30);
    lv_obj_set_pos(phone_time_, active ? 14 : 130, active ? 90 : 217);
    lv_obj_set_width(phone_time_, active ? 138 : 220);
    Font(phone_time_, active ? &phone_ui_timer : &phone_ui_small);
    lv_obj_set_style_text_align(phone_time_, active ? LV_TEXT_ALIGN_LEFT : LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_bg_opa(phone_time_, active ? LV_OPA_TRANSP : LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(phone_time_, lv_color_hex(0x123643), 0);
    lv_obj_set_style_radius(phone_time_, 5, 0);
    lv_obj_set_style_pad_all(phone_time_, active ? 0 : 6, 0);
    lv_obj_set_pos(phone_answer_, active ? 14 : 16, active ? 211 : 267);
    lv_obj_set_width(phone_answer_, active ? 136 : 280);
    lv_obj_set_pos(phone_reject_, active ? 14 : 310, 267);
    lv_obj_set_width(phone_reject_, active ? 136 : 154);
    lv_obj_set_pos(phone_links_, active ? 14 : 405, active ? 76 : 14);
    lv_obj_set_width(phone_links_, active ? 138 : 60);
    const char* ai_text = "AI 尚未配置";
    switch (ai) {
        case PhoneAiState::Ready:
            ai_text = "AI 已配置";
            break;
        case PhoneAiState::Connecting:
            ai_text = "AI 连接中";
            break;
        case PhoneAiState::Listening:
            ai_text = "AI 正在聆听";
            break;
        case PhoneAiState::Thinking:
            ai_text = "AI 正在思考";
            break;
        case PhoneAiState::Speaking:
            ai_text = "AI 正在回复";
            break;
        case PhoneAiState::Failed:
            switch (Application::GetInstance().GetPhoneAiFailure()) {
                case PhoneAiFailure::CloudConnect:
                    ai_text = "云端连接失败";
                    break;
                case PhoneAiFailure::CloudDisconnected:
                    ai_text = "云端连接中断";
                    break;
                case PhoneAiFailure::GatewayControl:
                    ai_text = "网关连接中断";
                    break;
                case PhoneAiFailure::GatewayMediaTimeout:
                    ai_text = "网关音频超时";
                    break;
                case PhoneAiFailure::GatewayMediaChanged:
                    ai_text = "网关音频已切换";
                    break;
                case PhoneAiFailure::AudioQueueOverflow:
                    ai_text = "音频缓存已满";
                    break;
                case PhoneAiFailure::AudioMemory:
                    ai_text = "音频内存不足";
                    break;
                case PhoneAiFailure::WorkerResources:
                    ai_text = "AI 任务资源不足";
                    break;
                default:
                    ai_text = "AI 故障，请重试";
                    break;
            }
            break;
        default:
            break;
    }
    Text(phone_state_, ai_text);
    lv_obj_set_style_bg_color(phone_state_, lv_color_hex(0x123643), 0);
    lv_obj_set_style_bg_opa(phone_state_, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(phone_state_, 4, 0);
    lv_obj_set_style_pad_all(phone_state_, 5, 0);
    Enable(phone_answer_,
           ai != PhoneAiState::Unavailable && (active || ai != PhoneAiState::Failed));
    char info[120];
    if (active) {
        snprintf(info, sizeof(info), "%02lu:%02lu", (unsigned long)(duration / 60000),
                 (unsigned long)(duration / 1000 % 60));
    } else if (incoming && (phone.flags & PHONE_AUTO_PENDING)) {
        snprintf(info, sizeof(info), "%u 秒后自动接听", (phone.remaining_ms + 999) / 1000);
    } else if (incoming) {
        snprintf(info, sizeof(info), "自动接听已暂停");
    } else {
        time_t now = time(nullptr) + 8 * 3600;
        tm date{};
        gmtime_r(&now, &date);
        if (date.tm_year >= 124)
            strftime(info, sizeof(info), "%m/%d %H:%M", &date);
        else
            snprintf(info, sizeof(info), "时间未同步");
    }
    Text(phone_time_, info);
    const bool linked = status_.ready && status_.remote_fresh;
    const bool hfp = status_.remote_fresh && status_.hfp == 3;
    Text(phone_links_, active ? "电话已接通" : "");
    time_t now = time(nullptr) + 8 * 3600;
    tm date{};
    gmtime_r(&now, &date);
    if (date.tm_year >= 124) {
        strftime(info, sizeof(info), "%H:%M", &date);
        Text(idle_time_, info);
        if (!active)
            Text(phone_links_, info);
        char day[32];
        strftime(day, sizeof(day), "%Y.%m.%d", &date);
        const char* weekdays[] = {"星期日", "星期一", "星期二", "星期三",
                                  "星期四", "星期五", "星期六"};
        snprintf(info, sizeof(info), "%s   %s", day, weekdays[date.tm_wday]);
        Text(idle_date_, info);
    } else {
        Text(idle_time_, "--:--");
        Text(idle_date_, "时间未同步");
    }
    Text(idle_indicators_[0], hfp ? "手机已连接" : "手机未连接");
    Text(idle_indicators_[1], linked ? "网关就绪" : "网关未连接");
    Text(idle_indicators_[2], ai == PhoneAiState::Unavailable ? "AI 未配置"
                              : ai == PhoneAiState::Failed    ? "AI 故障"
                                                              : "AI 已配置");
    for (unsigned i = 0; i < 3; ++i)
        lv_obj_set_style_text_color(
            idle_indicators_[i],
            lv_color_hex((i == 0   ? hfp
                          : i == 1 ? linked
                                   : ai != PhoneAiState::Unavailable && ai != PhoneAiState::Failed)
                             ? kGreen
                             : kMuted),
            0);
    Text(idle_ready_, !linked                           ? "等待网关"
                      : !hfp                            ? "等待手机"
                      : ai == PhoneAiState::Unavailable ? "请配置 AI"
                      : ai == PhoneAiState::Failed      ? "AI 需恢复"
                                                        : "已准备接听");
    Text(idle_hint_, !linked                              ? "请先连接电话网关"
                     : !hfp                               ? "请连接电话蓝牙"
                     : !known                             ? "等待来电"
                     : (phone.flags & PHONE_AUTO_ENABLED) ? "自动接听 · 等待来电"
                                                          : "手动接听 · 等待来电");
    Text(phone_notice_, active ? "双向录音状态检查中" : "");
    if (retained)
        Text(phone_notice_, "电话状态暂未更新 · 请检查连接");
}

void PhoneSettingsView::Refresh() {
    gateway_manager_get_ui_status(&status_);
    RefreshPhone();
    RefreshRecords();
    Text(gateway_, status_.bound ? status_.peer_id : "尚未绑定");
    Text(link_, !status_.available                      ? "本机 ↔ 电话网关    未启动"
                : !status_.wifi                         ? "本机 ↔ 电话网关    未联网"
                : status_.ready && status_.remote_fresh ? "本机 ↔ 电话网关    正常"
                : status_.bound                         ? "本机 ↔ 电话网关    等待恢复"
                                                        : "本机 ↔ 电话网关    未配置");
    Text(phone_, !status_.remote_fresh ? "手机电话蓝牙    状态未知"
                 : status_.hfp == 3    ? "手机电话蓝牙    正常"
                                       : "手机电话蓝牙    未连接");
    const auto ai_state = Application::GetInstance().GetPhoneAiState();
    Text(ai_, ai_state == PhoneAiState::Unavailable ? "AI 尚未配置"
              : ai_state == PhoneAiState::Ready     ? "AI 已配置"
              : ai_state == PhoneAiState::Failed    ? "AI 服务异常"
                                                    : "AI 会话中");
    time_t now = time(nullptr);
    // The design's clock is China standard time. Do not change global TZ.
    now += 8 * 60 * 60;
    struct tm timeinfo;
    gmtime_r(&now, &timeinfo);
    char clock[40];
    if (timeinfo.tm_year >= 124)
        strftime(clock, sizeof(clock), "%H:%M", &timeinfo);
    else
        snprintf(clock, sizeof(clock), "--:--");
    Text(clock_, clock);
    static bool sntp_started = false;
    if (status_.wifi && !sntp_started) {
        sntp_started = true;
        Application::GetInstance().Schedule([] {
            if (esp_sntp_enabled())
                return;
            esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG("ntp.aliyun.com");
            esp_err_t err = esp_netif_sntp_init(&config);
            ESP_LOGI("phone_ui", "SNTP start=%s", esp_err_to_name(err));
        });
    }
    if (page_ == Page::Search) {
        bool queued = awaiting_scan_ && status_.scan_serial == scan_before_;
        if (!queued)
            awaiting_scan_ = false;
        bool scanning = queued || status_.scanning;
        bool show_current = status_.bound && status_.ready && status_.remote_fresh;
        for (unsigned i = 0; i < status_.count; ++i)
            if (!strcmp(status_.peer_id, status_.peers[i].id))
                show_current = false;
        if (status_.count == rows_.size())
            show_current = false;
        const unsigned displayed = status_.count + (show_current ? 1 : 0);
        char summary[120];
        if (scanning)
            snprintf(summary, sizeof(summary), "正在搜索附近设备…");
        else if (status_.error[0])
            snprintf(summary, sizeof(summary), "搜索失败：%s", status_.error);
        else if (status_.count)
            snprintf(summary, sizeof(summary), "发现 %u 个网关（完整设备 ID）", status_.count);
        else if (show_current)
            snprintf(summary, sizeof(summary), "当前网关已连接 · 未发现其他附近设备");
        else
            snprintf(summary, sizeof(summary), "未发现网关，请检查电源并重新搜索");
        Text(summary_, summary);
        for (unsigned i = 0; i < rows_.size(); ++i) {
            Visible(rows_[i], !queued && i < displayed);
            if (i >= displayed)
                continue;
            const bool scanned = i < status_.count;
            const char* id = scanned ? status_.peers[i].id : status_.peer_id;
            char name[64];
            snprintf(name, sizeof(name), "电话网关-%s", id + 11);
            Text(row_ids_[i], name);
            char rssi[80];
            if (scanned)
                snprintf(rssi, sizeof(rssi), "%s · %d dBm", id, status_.peers[i].rssi);
            else
                snprintf(rssi, sizeof(rssi), "%s · 已认证连接", id);
            Text(row_rssi_[i], rssi);
            const bool current =
                status_.ready && status_.remote_fresh && !strcmp(status_.peer_id, id);
            Text(lv_obj_get_child(row_buttons_[i], 0), current ? "已连接" : "连接");
            Tone(row_buttons_[i], !current);
            Enable(row_buttons_[i], !scanning && !current);
            lv_obj_set_style_text_opa(row_buttons_[i], current ? LV_OPA_COVER : LV_OPA_40,
                                      LV_STATE_DISABLED);
            lv_obj_set_style_bg_opa(row_buttons_[i], current ? LV_OPA_COVER : LV_OPA_40,
                                    LV_STATE_DISABLED);
            lv_obj_set_style_border_width(row_buttons_[i], 1, 0);
        }
        Enable(retry_, !scanning);
        Enable(reprovision_, !scanning && status_.bound);
        if (queued && lv_tick_elaps(started_) > 3000) {
            awaiting_scan_ = false;
            Result("搜索未开始", Error(status_.error));
        }
    }
    if (page_ != Page::Provision || !operation_)
        return;
    if (status_.provisioning || status_.scanning ||
        (recovery_ && status_.scan_serial != scan_before_))
        accepted_ = true;
    const bool waiting = !strcmp(status_.stage, "waiting_button") && status_.provisioning;
    Visible(key_, waiting);
    Text(summary_, waiting               ? "等待实体按键确认"
                   : status_.config_sent ? "已发送配置，正在核验联网结果"
                                         : "连接与认证中，请稍候");
    Text(message_,
         waiting ? "请在经典 ESP32 网关上\n短按一次 Key1（BOOT）键\n\n不要长按，也不要按 RESET"
         : recovery_
             ? "正在为已绑定网关恢复配网，无需再次按键。\n通过局域网认证握手后才算连接成功。"
             : "正在建立安全连接并配置 Wi-Fi。\n通过局域网认证握手后才算连接成功。");
    char countdown[80];
    if (waiting)
        snprintf(countdown, sizeof(countdown), "确认窗口约剩余 %lu 秒",
                 (unsigned long)((status_.remaining_ms + 999) / 1000));
    else
        snprintf(countdown, sizeof(countdown), "已等待 %lu 秒",
                 (unsigned long)(lv_tick_elaps(started_) / 1000));
    Text(countdown_, countdown);
    Enable(cancel_, !status_.config_sent);
    Enable(close_, !status_.config_sent);
    if (!accepted_ && lv_tick_elaps(started_) < 3000)
        return;
    if (accepted_ && !status_.provisioning && !status_.scanning && !status_.error[0]) {
        if (status_.ready && status_.remote_fresh && !strcmp(selected_, status_.peer_id)) {
            operation_ = false;
            Result("网关已连接",
                   "Wi-Fi 已配置，局域网认证握手通过。\n手机 HFP 状态可在设置页单独查看。");
        } else {
            if (!handshake_since_)
                handshake_since_ = lv_tick_get();
            Text(summary_, "Wi-Fi 配置结束，等待局域网认证");
            if (lv_tick_elaps(handshake_since_) > 30000) {
                operation_ = false;
                Result("等待认证超时",
                       "尚未收到新鲜认证状态，请检查两板是否在同一局域网。绑定状态以设置页为准。");
            }
        }
    } else if (!status_.provisioning && !status_.scanning && (!accepted_ || status_.error[0])) {
        operation_ = false;
        Result("配网未完成", Error(status_.error));
    }
}
bool PhoneSettingsView::Accessible(lv_obj_t* object) const {
    if (!lv_obj_is_visible(object))
        return false;
    const bool modal = page_ != Page::Closed && page_ != Page::Settings && page_ != Page::Records &&
                       page_ != Page::Detail;
    if (!modal)
        return true;
    // A modal also blocks the underlying settings controls for serial tests.
    for (auto parent = object; parent; parent = lv_obj_get_parent(parent))
        if (parent == dialog_)
            return true;
    return false;
}
bool PhoneSettingsView::Command(const char* command) {
    if (!strcmp(command, "ui records")) {
        Refresh();
        lv_obj_update_layout(record_list_);
        auto* data = cJSON_CreateObject();
        if (!data)
            return true;
        cJSON_AddNumberToObject(data, "base", record_base_);
        cJSON_AddNumberToObject(data, "count", record_count_);
        cJSON_AddNumberToObject(data, "total", record_total_);
        cJSON_AddBoolToObject(data, "loading", record_load_ != RecordLoad::None);
        cJSON_AddNumberToObject(data, "scroll_y", lv_obj_get_scroll_y(record_list_));
        cJSON_AddStringToObject(data, "detail_id", records_ ? records_->detail.id : "");
        auto* rows = cJSON_AddArrayToObject(data, "rows");
        for (unsigned i = 0; record_cache_ && i < record_count_; ++i) {
            auto* row = cJSON_CreateObject();
            cJSON_AddNumberToObject(row, "index", i);
            cJSON_AddStringToObject(row, "id", record_cache_[i].id);
            cJSON_AddBoolToObject(row, "audio_available", record_cache_[i].audio_available);
            cJSON_AddBoolToObject(row, "summary", record_cache_[i].summary[0]);
            cJSON_AddItemToArray(rows, row);
        }
        if (auto* json = cJSON_PrintUnformatted(data)) {
            printf("UI_RECORDS %s\n", json);
            cJSON_free(json);
        }
        cJSON_Delete(data);
        return true;
    }
    if (!strcmp(command, "ui preview hardware") || !strcmp(command, "ui preview replace")) {
        if (operation_ || cached_phone_.phase == PHONE_ACTIVE ||
            cached_phone_.phase == PHONE_INCOMING || cached_phone_.phase == PHONE_OUTGOING) {
            puts("UI_PREVIEW_ERROR busy");
            return true;
        }
        snprintf(selected_, sizeof(selected_), "%s",
                 status_.bound ? status_.peer_id : "未选择网关");
        const bool hardware = strstr(command, "hardware") != nullptr;
        Show(hardware ? Page::Provision : Page::Replace);
        Text(title_, hardware ? "等待网关按键确认" : "替换当前电话网关？");
        Text(summary_, "布局预览 · 不发送配网或绑定请求");
        if (hardware) {
            Text(message_,
                 "请在经典 ESP32 网关上\n短按一次 Key1（BOOT）键\n\n不要长按，也不要按 RESET");
            Text(countdown_, "布局预览 · 此处显示剩余确认时间");
            Visible(key_, true);
        } else
            Enable(accept_, false);
        puts("UI_PREVIEW render_only=1 network_requests=0");
        return true;
    }
    if (!strcmp(command, "ui layout")) {
        auto visit = [&](auto&& self, lv_obj_t* object, unsigned depth) -> void {
            if (depth > 12 || !lv_obj_is_visible(object))
                return;
            if (lv_obj_check_type(object, &lv_label_class)) {
                lv_area_t area{};
                lv_obj_get_coords(object, &area);
                const auto* font = lv_obj_get_style_text_font(object, LV_PART_MAIN);
                auto* data = cJSON_CreateObject();
                if (!data)
                    return;
                cJSON_AddStringToObject(data, "text", lv_label_get_text(object));
                cJSON_AddNumberToObject(data, "x", area.x1);
                cJSON_AddNumberToObject(data, "y", area.y1);
                cJSON_AddNumberToObject(data, "w", lv_area_get_width(&area));
                cJSON_AddNumberToObject(data, "h", lv_area_get_height(&area));
                cJSON_AddNumberToObject(data, "font_height", font->line_height);
                cJSON_AddNumberToObject(data, "long_mode", lv_label_get_long_mode(object));
                char* json = cJSON_PrintUnformatted(data);
                if (json) {
                    printf("UI_LABEL %s\n", json);
                    cJSON_free(json);
                }
                cJSON_Delete(data);
            }
            for (unsigned i = 0; i < lv_obj_get_child_count(object); ++i)
                self(self, lv_obj_get_child(object, i), depth + 1);
        };
        lv_obj_update_layout(lv_screen_active());
        auto* selected = page_ == Page::Closed     ? phone_root_
                         : page_ == Page::Settings ? root_
                         : page_ == Page::Records  ? record_root_
                         : page_ == Page::Detail   ? detail_root_
                                                   : shade_;
        visit(visit, selected, 0);
        printf("UI_LAYOUT_END\n");
        return true;
    }
    if (!strcmp(command, "ui transcripts")) {
        // Explicit diagnostic request only; no continuous transcript logging.
        const auto count = lv_obj_get_child_count(phone_transcripts_);
        for (unsigned i = 0; i < count; ++i) {
            auto row = cJSON_CreateObject();
            if (!row)
                return true;
            cJSON_AddNumberToObject(row, "index", i);
            cJSON_AddStringToObject(row, "text",
                                    lv_label_get_text(lv_obj_get_child(phone_transcripts_, i)));
            auto json = cJSON_PrintUnformatted(row);
            if (json) {
                printf("UI_TRANSCRIPT %s\n", json);
                cJSON_free(json);
            }
            cJSON_Delete(row);
        }
        printf("UI_TRANSCRIPTS_END count=%u\n", unsigned(count));
        return true;
    }
    if (!strcmp(command, "ui settings")) {
        Act(Action::Open);
        return true;
    }
    if (!strcmp(command, "ui home")) {
        if (!operation_)
            Act(Action::Home);
        return true;
    }
    if (!strcmp(command, "ui status")) {
        Refresh();
        printf(
            "UI_STATUS page=%u wifi=%d bound=%d ready=%d fresh=%d hfp=%u scan=%d count=%u "
            "operation=%d stage=%s error=%s lvgl_stack_free=%lu ai=%u transcripts=%u "
            "following=%d ai_error=%s pointer_clicks=%lu\n",
            unsigned(page_), status_.wifi, status_.bound, status_.ready, status_.remote_fresh,
            status_.hfp, status_.scanning, status_.count, operation_, status_.stage, status_.error,
            (unsigned long)lvgl_stack_free_, unsigned(Application::GetInstance().GetPhoneAiState()),
            unsigned(lv_obj_get_child_count(phone_transcripts_)), following_,
            PhoneAiFailureName(Application::GetInstance().GetPhoneAiFailure()),
            (unsigned long)pointer_clicks_);
        return true;
    }
    if (!strcmp(command, "ui controls")) {
        lv_obj_update_layout(root_);
        lv_obj_update_layout(shade_);
        lv_obj_update_layout(phone_root_);
        lv_obj_update_layout(record_root_);
        lv_obj_update_layout(detail_root_);
        for (unsigned i = 0; i < target_count_; ++i) {
            const auto& t = targets_[i];
            if (!Accessible(t.object))
                continue;
            lv_area_t area;
            lv_obj_get_coords(t.object, &area);
            if (t.action == Action::RecordSelect) {
                lv_area_t viewport;
                lv_obj_get_coords(record_list_, &viewport);
                area.x1 = std::max(area.x1, viewport.x1);
                area.x2 = std::min(area.x2, viewport.x2);
                area.y1 = std::max(area.y1, viewport.y1);
                area.y2 = std::min(area.y2, viewport.y2);
                if (lv_area_get_height(&area) < 12)
                    continue;
            }
            printf("UI_CONTROL action=%u index=%u x=%ld y=%ld width=%ld height=%ld enabled=%d\n",
                   unsigned(t.action), t.index, (long)area.x1, (long)area.y1,
                   (long)lv_area_get_width(&area), (long)lv_area_get_height(&area),
                   !lv_obj_has_state(t.object, LV_STATE_DISABLED));
        }
        return true;
    }
    unsigned seek = 0;
    int consumed = 0;
    if (sscanf(command, "ui seek %u%n", &seek, &consumed) == 1 && command[consumed] == 0 &&
        seek <= 1000 && page_ == Page::Detail && records_ && records_->playback_duration_ms) {
        lv_slider_set_value(playback_progress_, seek, LV_ANIM_OFF);
        lv_obj_send_event(playback_progress_, LV_EVENT_RELEASED, nullptr);
        return true;
    }
    consumed = 0;
    unsigned scroll = 0;
    if (sscanf(command, "ui scroll text %u%n", &scroll, &consumed) == 1 && command[consumed] == 0 &&
        scroll <= 100000 && page_ == Page::Detail) {
        lv_obj_scroll_to_y(lv_obj_get_parent(detail_text_), scroll, LV_ANIM_OFF);
        return true;
    }
    const char* action_text = command + (strncmp(command, "ui click ", 9) ? 0 : 9);
    struct Name {
        const char* name;
        Action action;
    };
    const Name names[] = {{"search", Action::Search},
                          {"rescan", Action::Rescan},
                          {"cancel", Action::Cancel},
                          {"close", Action::Close},
                          {"replace", Action::Replace},
                          {"reprovision", Action::Reprovision},
                          {"records", Action::Records},
                          {"rules", Action::Rules},
                          {"home", Action::Home},
                          {"answer", Action::Answer},
                          {"reject", Action::Reject},
                          {"hangup", Action::Reject},
                          {"latest", Action::Latest},
                          {"pause", Action::Pause},
                          {"records-next", Action::RecordsNext},
                          {"records-prev", Action::RecordsPrevious},
                          {"back", Action::DetailBack},
                          {"text-next", Action::TranscriptNext},
                          {"text-prev", Action::TranscriptPrevious},
                          {"play", Action::PlaybackToggle}};
    Action wanted = Action::Done;
    unsigned index = 0;
    bool matched = false;
    if (action_text != command) {
        for (const auto& name : names)
            if (!strcmp(name.name, action_text)) {
                wanted = name.action;
                matched = true;
            }
        int consumed = 0;
        if (sscanf(action_text, "connect %u%n", &index, &consumed) == 1 &&
            action_text[consumed] == 0) {
            wanted = Action::Select;
            matched = true;
        }
        consumed = 0;
        if (sscanf(action_text, "record %u%n", &index, &consumed) == 1 &&
            action_text[consumed] == 0) {
            wanted = Action::RecordSelect;
            matched = true;
        }
        consumed = 0;
        if (sscanf(action_text, "recent %u%n", &index, &consumed) == 1 &&
            action_text[consumed] == 0) {
            wanted = Action::RecentSelect;
            matched = true;
        }
    }
    if (!matched)
        return false;
    for (unsigned i = 0; i < target_count_; ++i) {
        auto& t = targets_[i];
        if (t.action == wanted && t.index == index && Accessible(t.object) &&
            !lv_obj_has_state(t.object, LV_STATE_DISABLED)) {
            lv_obj_send_event(t.object, LV_EVENT_CLICKED, nullptr);
            puts("UI_CLICK dispatched");
            return true;
        }
    }
    puts("UI_CLICK rejected_hidden_or_disabled");
    return true;
}
#endif  // CONFIG_GATEWAY_MANAGER
