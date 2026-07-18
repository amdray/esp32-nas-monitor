// Проверенная настройка дисплея Guition ESP32-4848S040 (ST7701, 480x480, RGB565).
// Значения подтверждены на железе + сверены с конфигом ESPHome для этой платы.
#include "display.h"
#include "esp_check.h"
#include "esp_log.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_rgb.h"
#include "esp_lcd_panel_io_additions.h"
#include "esp_lcd_st7701.h"
#include "st7701_init.h"

static const char *TAG = "display";

// --- Пины (по таблице распиновки Guition ESP32-4848S040) ---
#define PIN_CS    39
#define PIN_SCK   48
#define PIN_SDA   47
#define PIN_DE    18
#define PIN_VSYNC 17
#define PIN_HSYNC 16
#define PIN_PCLK  21
#define PIN_BL    38   // подсветка (LED-драйвер), активна по высокому
// R0..R4, G0..G5, B0..B4
#define PIN_R0 11
#define PIN_R1 12
#define PIN_R2 13
#define PIN_R3 14
#define PIN_R4 0
#define PIN_G0 8
#define PIN_G1 20
#define PIN_G2 3
#define PIN_G3 46
#define PIN_G4 9
#define PIN_G5 10
#define PIN_B0 4
#define PIN_B1 5
#define PIN_B2 6
#define PIN_B3 7
#define PIN_B4 15

#define BL_LEDC_CH    LEDC_CHANNEL_0
#define BL_LEDC_TIMER LEDC_TIMER_0
#define LCD_FRAME_BUFFER_COUNT 1
#define LCD_BOUNCE_LINES       10

esp_err_t display_set_backlight(uint8_t level)
{
    ESP_RETURN_ON_ERROR(ledc_set_duty(LEDC_LOW_SPEED_MODE, BL_LEDC_CH, level), TAG, "set backlight duty");
    ESP_RETURN_ON_ERROR(ledc_update_duty(LEDC_LOW_SPEED_MODE, BL_LEDC_CH), TAG, "update backlight duty");
    return ESP_OK;
}

static esp_err_t backlight_init(void)
{
    // BL_C has a hardware pull-down. Drive it low before attaching LEDC so
    // the boost LED driver stays disabled until the first complete UI frame.
    ESP_RETURN_ON_ERROR(gpio_set_direction(PIN_BL, GPIO_MODE_OUTPUT), TAG, "backlight gpio direction");
    ESP_RETURN_ON_ERROR(gpio_set_level(PIN_BL, 0), TAG, "backlight off");

    ledc_timer_config_t t = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_8_BIT,
        .timer_num = BL_LEDC_TIMER,
        // 600 Гц — значение из архива производителя.
        .freq_hz = 600,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ESP_RETURN_ON_ERROR(ledc_timer_config(&t), TAG, "ledc timer");
    ledc_channel_config_t c = {
        .gpio_num = PIN_BL,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = BL_LEDC_CH,
        .timer_sel = BL_LEDC_TIMER,
        .duty = 0,
        .hpoint = 0,
    };
    ESP_RETURN_ON_ERROR(ledc_channel_config(&c), TAG, "ledc channel");
    return ESP_OK;
}

esp_err_t display_init(esp_lcd_panel_handle_t *out_panel)
{
    ESP_RETURN_ON_FALSE(out_panel, ESP_ERR_INVALID_ARG, TAG, "out_panel is NULL");
    *out_panel = NULL;

    esp_err_t ret = ESP_OK;
    esp_lcd_panel_io_handle_t io = NULL;
    esp_lcd_panel_handle_t panel = NULL;

    ESP_RETURN_ON_ERROR(backlight_init(), TAG, "backlight");

    // Управляющий интерфейс ST7701 — 3-wire SPI (CS/SCK/SDA)
    spi_line_config_t line = {
        .cs_io_type = IO_TYPE_GPIO,  .cs_gpio_num = PIN_CS,
        .scl_io_type = IO_TYPE_GPIO, .scl_gpio_num = PIN_SCK,
        .sda_io_type = IO_TYPE_GPIO, .sda_gpio_num = PIN_SDA,
        .io_expander = NULL,
    };
    esp_lcd_panel_io_3wire_spi_config_t io_cfg = ST7701_PANEL_IO_3WIRE_SPI_CONFIG(line, 0);
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_3wire_spi(&io_cfg, &io), TAG, "3-wire SPI io");

    esp_lcd_rgb_panel_config_t rgb_cfg = {
        .clk_src = LCD_CLK_SRC_DEFAULT,
        .dma_burst_size = 64,
        .data_width = 16,
        .in_color_format = LCD_COLOR_FMT_RGB565,
        .out_color_format = LCD_COLOR_FMT_RGB565,
        // Documented ESP-IDF mode: one full frame buffer in PSRAM plus two
        // internal-SRAM bounce buffers. Do not combine this with double-FB.
        .num_fbs = LCD_FRAME_BUFFER_COUNT,
        // Bounce-буферы во внутренней SRAM: DMA питает панель отсюда, а не тянет
        // каждый пиксель из PSRAM. Устойчивее к всплескам занятости шины PSRAM
        // (CPU/WiFi), при которых развёртка уезжает. 10 строк — значение из
        // примера ESP-IDF для этого режима.
        .bounce_buffer_size_px = DISPLAY_W * LCD_BOUNCE_LINES,
        .de_gpio_num = PIN_DE,
        .pclk_gpio_num = PIN_PCLK,
        .vsync_gpio_num = PIN_VSYNC,
        .hsync_gpio_num = PIN_HSYNC,
        .disp_gpio_num = -1,
        // Стандартный порядок RGB565 (bit i -> line i); esp_lcd НЕ свопит байты.
        .data_gpio_nums = {
            PIN_B0, PIN_B1, PIN_B2, PIN_B3, PIN_B4,
            PIN_G0, PIN_G1, PIN_G2, PIN_G3, PIN_G4, PIN_G5,
            PIN_R0, PIN_R1, PIN_R2, PIN_R3, PIN_R4,
        },
        // Тайминги — эталон ESPHome для этой платы
        .timings = {
            .pclk_hz = 12 * 1000 * 1000,
            .h_res = DISPLAY_W,
            .v_res = DISPLAY_H,
            .hsync_back_porch = 20, .hsync_front_porch = 10, .hsync_pulse_width = 8,
            .vsync_back_porch = 10, .vsync_front_porch = 10, .vsync_pulse_width = 8,
            .flags = { .pclk_active_neg = false },
        },
        .flags = { .fb_in_psram = true },
    };

    st7701_vendor_config_t vendor_cfg = {
        .rgb_config = &rgb_cfg,
        .init_cmds = st7701_vendor_init_cmds,
        .init_cmds_size = sizeof(st7701_vendor_init_cmds) / sizeof(st7701_lcd_init_cmd_t),
        // Keep the command IO because TF is not initialized by this firmware.
        // This preserves the normal reset -> init ordering of the ST7701 driver.
        .flags = { .auto_del_panel_io = 0, .mirror_by_cmd = 0 },
    };
    esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = -1,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        // Host-side frame buffer and ESP32 RGB bus are RGB565. The exact
        // module still requires panel-side COLMOD=0x60; see st7701_init.h.
        .bits_per_pixel = 16,
        .vendor_config = &vendor_cfg,
    };
    ESP_GOTO_ON_ERROR(esp_lcd_new_panel_st7701(io, &panel_cfg, &panel), err, TAG, "st7701 panel");
    ESP_GOTO_ON_ERROR(esp_lcd_panel_reset(panel), err, TAG, "panel reset");
    ESP_GOTO_ON_ERROR(esp_lcd_panel_init(panel), err, TAG, "panel init");

    ESP_LOGI(TAG, "ST7701 RGB panel init OK (%dx%d)", DISPLAY_W, DISPLAY_H);
    *out_panel = panel;
    return ESP_OK;

err:
    if (panel) {
        esp_lcd_panel_del(panel);
    }
    if (io) {
        esp_lcd_panel_io_del(io);
    }
    return ret;
}
