// HTTP-сервер прошивки: снимок экрана и liveness. Без аутентификации, только для LAN.
#pragma once
#include "esp_err.h"
#include "esp_lcd_types.h"

// Поднимает сервер на порту 80. Панель нужна для доступа к кадровому буферу.
// Вызывать после того, как поднята сеть.
//   GET /screenshot.bmp -> снимок экрана, BMP 480x480 RGB565
//   GET /health         -> {"status":"ok","uptimeSeconds":N}
esp_err_t web_start(esp_lcd_panel_handle_t panel);
