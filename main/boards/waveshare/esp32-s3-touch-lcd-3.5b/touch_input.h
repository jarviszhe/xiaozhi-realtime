#pragma once

#include <driver/i2c_master.h>
#include <esp_lcd_touch.h>
#include <lvgl.h>

// Board-owned input. Read, Command and all LVGL operations hold the LVGL lock.
// Diagnostics are bounded and synthetic samples never count as physical input.
class BoardTouchInput {
public:
    bool Initialize(i2c_master_bus_handle_t bus, lv_display_t* display);
    bool Command(const char* command);
    lv_obj_t* DebugOverlay() const { return grid_; }
    // Called under the LVGL lock between bounded LCD DMA chunks as well as by
    // ReadSample, so a full refresh cannot hide a short physical press/release.
    void PollController();

private:
    esp_lcd_touch_handle_t touch_ = nullptr;
    lv_indev_t* input_ = nullptr;
    lv_obj_t *grid_ = nullptr, *caption_ = nullptr, *marker_ = nullptr;
    lv_obj_t* targets_[9]{};
    uint32_t polls_ = 0, errors_ = 0, rejected_ = 0, physical_presses_ = 0, physical_releases_ = 0;
    uint32_t injected_presses_ = 0, injected_releases_ = 0, clicks_ = 0, last_poll_ = 0;
    uint32_t max_poll_gap_ = 0, max_read_us_ = 0, last_log_ = 0, trace_until_ = 0;
    uint32_t injection_until_ = 0, grid_until_ = 0, injection_id_ = 0;
    uint16_t physical_mask_ = 0, injected_mask_ = 0;
    int raw_x_ = 0, raw_y_ = 0, x_ = 0, y_ = 0, inject_x_ = 0, inject_y_ = 0;
    int inject_end_x_ = 0, inject_end_y_ = 0;
    uint32_t injection_started_ = 0, injection_duration_ = 120;
    uint8_t injection_ = 0;
    bool down_ = false, physical_down_ = false, synthetic_ = false, debug_enabled_ = false;
    struct Sample {
        int x, y;
        bool down, cancel;
    };
    Sample samples_[16]{};
    uint8_t sample_head_ = 0, sample_count_ = 0;
    int sampled_x_ = 0, sampled_y_ = 0;
    uint32_t reads_ = 0, last_read_ = 0, max_read_gap_ = 0, overflows_ = 0;

    static void Read(lv_indev_t* input, lv_indev_data_t* data);
    void ReadSample(lv_indev_data_t* data);
    void Publish(lv_indev_data_t* data, bool pressed, bool synthetic, int raw_x, int raw_y);
    void Grid(bool enabled);
    static void GridClick(lv_event_t* event);
};
