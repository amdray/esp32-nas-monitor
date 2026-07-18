// Модуль дисплея: аппаратная настройка RGB-панели ST7701 для Guition ESP32-4848S040.
// Все детали (пины, тайминги, порядок линий данных, подсветка) инкапсулированы здесь;
// менять — только с повторной проверкой на плате.
#pragma once
#include "esp_err.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_types.h"
#include <stdint.h>

#define DISPLAY_W 480
#define DISPLAY_H 480

// Поднимает подсветку (LEDC) + RGB-панель ST7701. Возвращает handle панели.
esp_err_t display_init(esp_lcd_panel_handle_t *out_panel);

// Яркость подсветки 0..255. ВНИМАНИЕ: ниже ~35 LED-драйвер не заводится (нижний порог).
esp_err_t display_set_backlight(uint8_t level);
