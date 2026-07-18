// NAS Monitor FW. Модули: display.c (дисплей), touch.c (тач), net.c (сеть), ui.c (LVGL UI).

#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "lvgl.h"
#include "display.h"
#include "touch.h"
#include "snapshot.h"
#include "net.h"
#include "ui.h"
#include "web.h"

static const char *TAG = "app";

void app_main(void)
{
    ESP_LOGI(TAG, "=== NAS Monitor FW ===");

    esp_lcd_panel_handle_t panel;
    ESP_ERROR_CHECK(display_init(&panel));

    lvgl_port_cfg_t port_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    ESP_ERROR_CHECK(lvgl_port_init(&port_cfg));

    lvgl_port_display_cfg_t disp_cfg = {
        .panel_handle = panel,
        .io_handle = NULL,
        .buffer_size = DISPLAY_W * DISPLAY_H,
        .double_buffer = false,
        .hres = DISPLAY_W,
        .vres = DISPLAY_H,
        .color_format = LV_COLOR_FORMAT_RGB565,
        // Separate LVGL canvas in PSRAM, copied into the single RGB frame
        // buffer. This is the partial-render path used with bounce-buffer mode.
        .flags = { .buff_spiram = 1 },
    };
    lvgl_port_display_rgb_cfg_t rgb_cfg = {
        .flags = {
            .avoid_tearing = 0,
            .bb_mode = 1,
        },
    };
    lv_display_t *disp = lvgl_port_add_disp_rgb(&disp_cfg, &rgb_cfg);
    ESP_ERROR_CHECK(disp ? ESP_OK : ESP_FAIL);

    ESP_ERROR_CHECK(touch_init(disp));

    ESP_ERROR_CHECK(snapshot_init());

    lvgl_port_lock(0);
    ui_build();
    // Finish the first UI refresh while the hardware backlight is still off.
    lv_refr_now(disp);
    lvgl_port_unlock();

    ESP_ERROR_CHECK(ui_backlight_apply());

    net_start();
    ESP_ERROR_CHECK(web_start(panel));
    ESP_LOGI(TAG, "setup done");
}
