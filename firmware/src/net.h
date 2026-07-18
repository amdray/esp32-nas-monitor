// Сетевой слой: WiFi STA + опрос /api/v1/status + разбор в снапшот.
#pragma once
#include <stddef.h>

// Инициализирует NVS+WiFi и запускает fetch-таск. Вызывать один раз.
void net_start(void);

// Свой IP ESP (из got_ip); пустая строка, пока не подключён.
void net_ip(char *dst, size_t n);
// SSID сети (константа из credentials).
const char *net_ssid(void);
// IP наблюдаемого NAS (константа NAS_HOST из credentials).
const char *net_host(void);
