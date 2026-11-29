#include "touch_input.h"
#include "touch_coordinates.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include "esp_heap_caps.h"
#include "esp_lcd_axs15231b.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "esp_timer.h"
#if CONFIG_ALIYUN_REALTIME
#include "realtime/config.h"
#endif

namespace {
constexpr const char* kTag = "board_touch";
constexpr uint32_t kDebugDuration = 120000;
bool Pending(uint32_t deadline, uint32_t now) { return deadline && int32_t(deadline - now) > 0; }
void MemoryFailure(const char* object, size_t bytes) {
    constexpr uint32_t in = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    constexpr uint32_t ex = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    ESP_LOGE(kTag,
             "init_failed object=%s requested_bytes=%u caps=component_default "
             "internal_free=%u minimum=%u largest=%u psram_free=%u psram_largest=%u",
             object, unsigned(bytes), unsigned(heap_caps_get_free_size(in)),
             unsigned(heap_caps_get_minimum_free_size(in)),
             unsigned(heap_caps_get_largest_free_block(in)), unsigned(heap_caps_get_free_size(ex)),
             unsigned(heap_caps_get_largest_free_block(ex)));
}
}  // namespace

bool BoardTouchInput::Initialize(i2c_master_bus_handle_t bus, lv_display_t* display) {
#if CONFIG_ALIYUN_REALTIME
    // Initialization runs on the internal main stack. Never open NVS from the
    // PSRAM console stack: NVS flash reads can disable the cache too.
    // Configuration changes already require reboot; retain this boot's flag.
    debug_enabled_ = LoadAliyunRealtimeConfig().debug_enabled;
#endif
    // Keep the component's swap/mirror flags disabled. Its mirrors run before
    // swap and use configured maxima; applying landscape maxima to portrait
    // data previously produced out-of-range/wrapped coordinates.
    esp_lcd_touch_config_t config{};
    config.x_max = waveshare_touch::kHeight;
    config.y_max = waveshare_touch::kWidth;
    config.rst_gpio_num = GPIO_NUM_NC;
    config.int_gpio_num = GPIO_NUM_NC;
    esp_lcd_panel_io_i2c_config_t io_config = ESP_LCD_TOUCH_IO_I2C_AXS15231B_CONFIG();
    io_config.scl_speed_hz = 400000;
    esp_lcd_panel_io_handle_t io = nullptr;
    esp_err_t result = esp_lcd_new_panel_io_i2c(bus, &io_config, &io);
    if (result == ESP_OK)
        result = esp_lcd_touch_new_i2c_axs15231b(io, &config, &touch_);
    if (result != ESP_OK) {
        ESP_LOGE(kTag, "controller_init_failed error=%s", esp_err_to_name(result));
        MemoryFailure("touch_controller", sizeof(esp_lcd_touch_t));
        if (io)
            esp_lcd_panel_io_del(io);
        return false;
    }
    lvgl_port_lock(0);
    input_ = lv_indev_create();
    if (input_) {
        lv_indev_set_type(input_, LV_INDEV_TYPE_POINTER);
        lv_indev_set_disp(input_, display);
        lv_indev_set_driver_data(input_, this);
        lv_indev_set_read_cb(input_, Read);
        lv_timer_set_period(lv_indev_get_read_timer(input_), 20);
    }
    lvgl_port_unlock();
    if (!input_) {
        MemoryFailure("lv_indev", 0);  // LVGL owns the allocation size.
        esp_lcd_touch_del(touch_);
        touch_ = nullptr;
        esp_lcd_panel_io_del(io);
        return false;
    }
    ESP_LOGI(kTag,
             "initialized controller=AXS15231B native=320x480 ui=480x320 poll_ms=20 "
             "map=x:raw_y,y:319-raw_x");
    return true;
}

void BoardTouchInput::Read(lv_indev_t* input, lv_indev_data_t* data) {
    static_cast<BoardTouchInput*>(lv_indev_get_driver_data(input))->ReadSample(data);
}

void BoardTouchInput::ReadSample(lv_indev_data_t* data) {
    const uint32_t now = lv_tick_get();
    if (last_poll_ && now - last_poll_ > max_poll_gap_)
        max_poll_gap_ = now - last_poll_;
    last_poll_ = now;
    ++polls_;
    if (grid_ && !Pending(grid_until_, now))
        Grid(false);
    PollController();
    if (injection_) {
        // A full press then a full release pass through LVGL's input reader,
        // object hit testing and events. Never call lv_obj_send_event here.
        if (injection_ == 1) {
            injection_ = 2;
            injection_started_ = now;
            injection_until_ = now + injection_duration_;
        }
        const bool moving = inject_x_ != inject_end_x_ || inject_y_ != inject_end_y_;
        const bool expired = !Pending(injection_until_, now);
        // Always deliver the drag endpoint while pressed before release, even
        // when a display refresh delayed the reader past the requested duration.
        const bool endpoint = expired && moving && injection_ == 2;
        const bool press = !expired || endpoint;
        const uint32_t elapsed = std::min(now - injection_started_, injection_duration_);
        const int x =
            inject_x_ + (inject_end_x_ - inject_x_) * int(elapsed) / int(injection_duration_);
        const int y =
            inject_y_ + (inject_end_y_ - inject_y_) * int(elapsed) / int(injection_duration_);
        Publish(data, press, true, x, y);
        if (endpoint) {
            injection_ = 3;
            data->continue_reading = true;
        }
        if (!press) {
            injection_ = 0;
            ESP_LOGI(kTag, "injection_done id=%lu", (unsigned long)injection_id_);
        }
        return;
    }
    if (sample_count_) {
        const auto sample = samples_[sample_head_];
        sample_head_ = (sample_head_ + 1) % 16;
        --sample_count_;
        if (sample.cancel)
            lv_indev_wait_release(input_);
        Publish(data, sample.down, false, sample.x, sample.y);
        data->continue_reading = sample_count_ != 0;
    } else {
        Publish(data, physical_down_, false, sampled_x_, sampled_y_);
    }
}

void BoardTouchInput::PollController() {
    if (!touch_)
        return;
    const uint32_t now = lv_tick_get();
    if (last_read_ && now - last_read_ < 20)
        return;
    if (last_read_ && now - last_read_ > max_read_gap_)
        max_read_gap_ = now - last_read_;
    last_read_ = now;
    ++reads_;
    esp_lcd_touch_point_data_t point{};
    uint8_t count = 0;
    const int64_t start = esp_timer_get_time();
    esp_err_t result = esp_lcd_touch_read_data(touch_);
    if (result == ESP_OK)
        result = esp_lcd_touch_get_data(touch_, &point, &count, 1);
    const uint32_t elapsed = uint32_t(esp_timer_get_time() - start);
    if (elapsed > max_read_us_)
        max_read_us_ = elapsed;
    if (result != ESP_OK) {
        ++errors_;
        if (errors_ == 1 || now - last_log_ >= 5000) {
            ESP_LOGW(kTag, "read_failed error=%s count=%lu read_us=%lu", esp_err_to_name(result),
                     (unsigned long)errors_, (unsigned long)elapsed);
            last_log_ = now;
        }
        // A transient bus error must neither reboot the board nor leave a
        // pressed pointer stuck. Retry on the next bounded polling interval.
        count = 0;
    }
    const bool pressed = count > 0;
    const int x = pressed ? point.x : sampled_x_, y = pressed ? point.y : sampled_y_;
    if (pressed != physical_down_ || (pressed && (x != sampled_x_ || y != sampled_y_)) ||
        result != ESP_OK) {
        Sample sample{x, y, pressed, result != ESP_OK};
        if (sample_count_ == 16) {
            // Cancel the whole gesture on overload rather than replay an
            // incomplete gesture as a valid click. Keep storage bounded.
            ++overflows_;
            sample_head_ = sample_count_ = 0;
            sample = {x, y, false, true};
            ESP_LOGW(kTag, "sample_overflow count=%lu", (unsigned long)overflows_);
        }
        samples_[(sample_head_ + sample_count_) % 16] = sample;
        ++sample_count_;
    }
    physical_down_ = pressed;
    sampled_x_ = x;
    sampled_y_ = y;
}

void BoardTouchInput::Publish(lv_indev_data_t* data, bool pressed, bool synthetic, int raw_x,
                              int raw_y) {
    int x = x_, y = y_;
    if (pressed && !waveshare_touch::Map(raw_x, raw_y, x, y)) {
        ++rejected_;
        const uint32_t now = lv_tick_get();
        if (Pending(trace_until_, now) && (rejected_ == 1 || now - last_log_ >= 250)) {
            ESP_LOGW(kTag, "range_reject raw=%d,%d count=%lu", raw_x, raw_y,
                     (unsigned long)rejected_);
            last_log_ = now;
        }
        lv_indev_wait_release(input_);
        pressed = false;
    }
    const bool changed = down_ != pressed;
    const uint32_t now = lv_tick_get();
    if (changed) {
        if (synthetic) {
            if (pressed)
                ++injected_presses_;
            else
                ++injected_releases_;
        } else {
            if (pressed)
                ++physical_presses_;
            else
                ++physical_releases_;
        }
    }
    const bool trace = Pending(trace_until_, now);
    if ((changed && (trace || synthetic)) || (pressed && trace && now - last_log_ >= 250)) {
        ESP_LOGI(kTag, "sample source=%s state=%s raw=%d,%d screen=%d,%d rejected=%lu",
                 synthetic ? "injected" : "physical", pressed ? "down" : "up", raw_x, raw_y, x, y,
                 (unsigned long)rejected_);
        last_log_ = now;
    }
    down_ = pressed;
    synthetic_ = synthetic;
    raw_x_ = raw_x;
    raw_y_ = raw_y;
    x_ = x;
    y_ = y;
    data->state = pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
    data->point.x = x;
    data->point.y = y;
    data->continue_reading = false;
    if (grid_ && pressed) {
        lv_obj_set_pos(marker_, x - 3, y - 3);
        lv_label_set_text_fmt(caption_, "%s raw %d,%d -> %d,%d", synthetic ? "SIM" : "FINGER",
                              raw_x, raw_y, x, y);
    }
}

void BoardTouchInput::Grid(bool enabled) {
    if (!enabled) {
        if (grid_)
            lv_obj_delete(grid_);
        grid_ = caption_ = marker_ = nullptr;
        grid_until_ = 0;
        return;
    }
    if (grid_)
        Grid(false);
    physical_mask_ = injected_mask_ = 0;
    grid_until_ = lv_tick_get() + kDebugDuration;
    trace_until_ = grid_until_;
    grid_ = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(grid_);
    lv_obj_set_size(grid_, 480, 320);
    lv_obj_remove_flag(grid_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(grid_, lv_color_hex(0x0A1620), 0);
    lv_obj_set_style_bg_opa(grid_, LV_OPA_COVER, 0);
    caption_ = lv_label_create(grid_);
    lv_obj_set_style_text_color(caption_, lv_color_hex(0xFFFFFF), 0);
    lv_label_set_text(caption_, "Touch 1-9; then Close (120s)");
    lv_obj_set_pos(caption_, 8, 8);
    auto close = lv_button_create(grid_);
    lv_obj_set_pos(close, 400, 0);
    lv_obj_set_size(close, 80, 40);
    auto label = lv_label_create(close);
    lv_label_set_text(label, "Close");
    lv_obj_center(label);
    lv_obj_add_event_cb(
        close,
        [](lv_event_t* event) {
            static_cast<BoardTouchInput*>(lv_event_get_user_data(event))->Grid(false);
        },
        LV_EVENT_CLICKED, this);
    for (unsigned i = 0; i < 9; ++i) {
        auto button = targets_[i] = lv_button_create(grid_);
        lv_obj_set_pos(button, 8 + (i % 3) * 208, 48 + (i / 3) * 104);
        lv_obj_set_size(button, 48, 48);
        label = lv_label_create(button);
        lv_label_set_text_fmt(label, "%u", i + 1);
        lv_obj_center(label);
        lv_obj_add_event_cb(button, GridClick, LV_EVENT_CLICKED, this);
    }
    marker_ = lv_obj_create(grid_);
    lv_obj_remove_style_all(marker_);
    lv_obj_remove_flag(marker_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(marker_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(marker_, 7, 7);
    lv_obj_set_style_bg_color(marker_, lv_color_hex(0xFF5555), 0);
    lv_obj_set_style_bg_opa(marker_, LV_OPA_COVER, 0);
    // Commands can queue a press before the next display refresh. Resolve the
    // new children's rectangles now so LVGL can hit-test the very first tap.
    lv_obj_update_layout(grid_);
}

void BoardTouchInput::GridClick(lv_event_t* event) {
    auto* self = static_cast<BoardTouchInput*>(lv_event_get_user_data(event));
    for (unsigned i = 0; i < 9; ++i) {
        if (lv_event_get_target(event) != self->targets_[i])
            continue;
        ++self->clicks_;
        auto& mask = self->synthetic_ ? self->injected_mask_ : self->physical_mask_;
        mask |= uint16_t(1 << i);
        lv_obj_set_style_bg_color(self->targets_[i], lv_color_hex(0x146B48), 0);
        ESP_LOGI(kTag, "grid_hit point=%u source=%s physical_mask=%u injected_mask=%u", i + 1,
                 self->synthetic_ ? "injected" : "physical", self->physical_mask_,
                 self->injected_mask_);
    }
}

bool BoardTouchInput::Command(const char* command) {
    if (strncmp(command, "ui touch ", 9))
        return false;
    if (!strcmp(command, "ui touch status")) {
        printf(
            "TOUCH_STATUS initialized=%d polls=%lu errors=%lu rejected=%lu physical_down=%lu "
            "physical_up=%lu injected_down=%lu injected_up=%lu raw_x=%d raw_y=%d x=%d y=%d "
            "down=%d max_poll_gap_ms=%lu max_read_us=%lu grid=%d physical_mask=%u "
            "injected_mask=%u pending=%u reads=%lu max_read_gap_ms=%lu overflows=%lu queued=%u\n",
            input_ != nullptr, (unsigned long)polls_, (unsigned long)errors_,
            (unsigned long)rejected_, (unsigned long)physical_presses_,
            (unsigned long)physical_releases_, (unsigned long)injected_presses_,
            (unsigned long)injected_releases_, raw_x_, raw_y_, x_, y_, down_,
            (unsigned long)max_poll_gap_, (unsigned long)max_read_us_, grid_ != nullptr,
            physical_mask_, injected_mask_, injection_, (unsigned long)reads_,
            (unsigned long)max_read_gap_, (unsigned long)overflows_, sample_count_);
        return true;
    }
#if CONFIG_ALIYUN_REALTIME
    if (!input_) {
        puts("TOUCH_ERROR uninitialized");
        return true;
    }
    if (!debug_enabled_) {
        puts("TOUCH_ERROR debug_disabled");
        return true;
    }
    if (!strcmp(command, "ui touch reset")) {
        if (down_ || injection_ || physical_down_ || sample_count_) {
            puts("TOUCH_ERROR busy_pressed");
            return true;
        }
        polls_ = errors_ = rejected_ = physical_presses_ = physical_releases_ = 0;
        injected_presses_ = injected_releases_ = clicks_ = 0;
        max_poll_gap_ = max_read_us_ = last_poll_ = 0;
        reads_ = max_read_gap_ = overflows_ = last_read_ = 0;
        physical_mask_ = injected_mask_ = 0;
        puts("TOUCH_RESET done");
        return true;
    }
    if (!strcmp(command, "ui touch trace on") || !strcmp(command, "ui touch trace off")) {
        trace_until_ = strstr(command, " on") ? lv_tick_get() + kDebugDuration : 0;
        puts("TOUCH_TRACE updated timeout_ms=120000");
        return true;
    }
    if (!strcmp(command, "ui touch grid on") || !strcmp(command, "ui touch grid off")) {
        Grid(strstr(command, " on") != nullptr);
        puts("TOUCH_GRID updated");
        return true;
    }
    int a = -1, b = -1, c = -1, d = -1, duration = 0, consumed = 0;
    if (sscanf(command, "ui touch drag %5d %5d %5d %5d %5d%n", &a, &b, &c, &d, &duration,
               &consumed) == 5 &&
        command[consumed] == 0) {
        int x, y;
        if (injection_ || down_ || physical_down_ || sample_count_ || duration < 200 ||
            duration > 2000 || !waveshare_touch::Map(319 - b, a, x, y) ||
            !waveshare_touch::Map(319 - d, c, x, y)) {
            puts("TOUCH_ERROR invalid_drag_or_busy");
            return true;
        }
        inject_x_ = 319 - b;
        inject_y_ = a;
        inject_end_x_ = 319 - d;
        inject_end_y_ = c;
        injection_duration_ = duration;
        injection_ = 1;
        printf("TOUCH_QUEUED id=%lu source=injected gesture=drag duration_ms=%d\n",
               (unsigned long)++injection_id_, duration);
        return true;
    }
    consumed = 0;
    bool raw =
        sscanf(command, "ui touch raw %5d %5d%n", &a, &b, &consumed) == 2 && command[consumed] == 0;
    consumed = 0;
    bool screen = !raw && sscanf(command, "ui touch tap %5d %5d%n", &a, &b, &consumed) == 2 &&
                  command[consumed] == 0;
    if (raw || screen) {
        int x, y;
        if (screen) {
            const int raw_x = waveshare_touch::kHeight - 1 - b;
            b = a;
            a = raw_x;
        }
        if (!input_ || injection_ || down_ || physical_down_ || sample_count_ ||
            !waveshare_touch::Map(a, b, x, y)) {
            puts("TOUCH_ERROR uninitialized_busy_pressed_or_out_of_range");
            return true;
        }
        inject_x_ = a;
        inject_y_ = b;
        inject_end_x_ = a;
        inject_end_y_ = b;
        injection_duration_ = 120;
        injection_until_ = lv_tick_get() + 120;
        injection_ = 1;
        printf("TOUCH_QUEUED id=%lu source=injected raw=%d,%d screen=%d,%d\n",
               (unsigned long)++injection_id_, a, b, x, y);
        return true;
    }
#endif
    puts("TOUCH_ERROR expected_status_trace_grid_tap_or_raw");
    return true;
}
