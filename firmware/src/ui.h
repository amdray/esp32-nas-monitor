// UI: вёрстка дашборда NAS на LVGL. Вызовы — под lvgl_port_lock (кроме ui_build,
// который сам берётся один раз при старте под локом в main).
#pragma once
#include "esp_err.h"

// Строит статическую вёрстку (шапка, карточки пулов, CPU/LAN, статус-бар).
void ui_build(void);

// Applies the brightness selected by the UI. Call only after the first frame
// has been rendered so the panel is never illuminated with undefined pixels.
esp_err_t ui_backlight_apply(void);
