#include "touch.h"
#include "esp_check.h"
#include "esp_log.h"
#include "driver/i2c_master.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_touch_gt911.h"
#include "esp_lvgl_port.h"
#include "esp_lvgl_port_touch.h"

static const char *TAG = "touch";

#define TOUCH_SCL 45
#define TOUCH_SDA 19
#define TOUCH_MAX_X 480
#define TOUCH_MAX_Y 480

esp_err_t touch_init(lv_display_t *disp)
{
    ESP_RETURN_ON_FALSE(disp, ESP_ERR_INVALID_ARG, TAG, "disp is NULL");

    esp_err_t ret = ESP_OK;
    i2c_master_bus_handle_t bus = NULL;
    esp_lcd_panel_io_handle_t tp_io = NULL;
    esp_lcd_touch_handle_t tp = NULL;

    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = -1,                 // авто-выбор порта
        .sda_io_num = TOUCH_SDA,
        .scl_io_num = TOUCH_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        // The board has external 4.7 kOhm pull-ups on TP_SCL and TP_SDA.
        .flags = { .enable_internal_pullup = 0 },
    };
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&bus_cfg, &bus), TAG, "i2c bus");

    esp_lcd_panel_io_i2c_config_t io_cfg = ESP_LCD_TOUCH_IO_I2C_GT911_CONFIG();  // addr 0x5D
    ESP_GOTO_ON_ERROR(esp_lcd_new_panel_io_i2c(bus, &io_cfg, &tp_io), err, TAG, "gt911 io");

    esp_lcd_touch_config_t tp_cfg = {
        .x_max = TOUCH_MAX_X,
        .y_max = TOUCH_MAX_Y,
        .rst_gpio_num = -1,
        .int_gpio_num = -1,
        .flags = { .swap_xy = 0, .mirror_x = 0, .mirror_y = 0 },
    };
    ESP_GOTO_ON_ERROR(esp_lcd_touch_new_i2c_gt911(tp_io, &tp_cfg, &tp), err, TAG, "gt911");

    lvgl_port_touch_cfg_t touch_cfg = { .disp = disp, .handle = tp };
    ESP_GOTO_ON_FALSE(lvgl_port_add_touch(&touch_cfg), ESP_FAIL, err, TAG, "lvgl_port_add_touch");

    ESP_LOGI(TAG, "GT911 touch OK (SCL=%d SDA=%d)", TOUCH_SCL, TOUCH_SDA);
    return ESP_OK;

err:
    if (tp) {
        esp_lcd_touch_del(tp);
    }
    if (tp_io) {
        esp_lcd_panel_io_del(tp_io);
    }
    i2c_del_master_bus(bus);
    return ret;
}
