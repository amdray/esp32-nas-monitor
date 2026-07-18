// Тач GT911 (I2C) для Guition ESP32-4848S040. Поднимает I2C-шину + GT911 и
// регистрирует как input-устройство LVGL для указанного дисплея.
#pragma once
#include "esp_err.h"
#include "lvgl.h"

esp_err_t touch_init(lv_display_t *disp);
