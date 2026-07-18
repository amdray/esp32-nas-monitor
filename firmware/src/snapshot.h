// Потокобезопасный снапшот данных NAS. net-таск пишет, UI (lv_timer) читает.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#define SNAP_MAX_POOLS 4
#define SNAP_MAX_DISKS 4

typedef struct {
    char  serial[24];
    char  model[28];         // напр. "WDC WUS721010ALE6L4"
    float temp_c;   bool temp_valid;
    float load_pct; bool load_valid;   // % busy за цикл сервера (perf-счётчики)
    char  power_state[12];   // active/idle/standby/unknown
} snap_disk_t;

typedef struct {
    char    name[28];
    char    health[10];       // ok/warning/error/unknown
    float   used_pct;   bool used_valid;
    int64_t free_bytes; bool free_valid;
    snap_disk_t disks[SNAP_MAX_DISKS];
    int     disk_count;
} snap_pool_t;

typedef struct {
    char  host[24];
    char  cpu_model[48];    // напр. "Intel(R) Core(TM) i3-4130T CPU @ 2.90GHz"
    float cpu_load_pct; bool cpu_load_valid;
    float cpu_temp_c;   bool cpu_temp_valid;
    float mem_used_pct; bool mem_valid;
    char  nic_id[20];
    char  nic_model[48];    // description, напр. "Mellanox ConnectX-4 Lx Ethernet Adapter"
    float nic_temp_c;   bool nic_temp_valid;
    float nic_load_pct; bool nic_load_valid;
    snap_pool_t pools[SNAP_MAX_POOLS];
    int   pool_count;
    int64_t updated_utc;   // updatedUtc сервера как time_t; 0 — поля не было
    bool  valid;           // был хотя бы один успешный разбор
} nas_snapshot_t;

// Состояние связи с сервером. Пишет сетевой таск, читает UI.
typedef enum {
    NAS_LINK_OK,
    NAS_LINK_NO_SERVER,   // подряд NAS_LINK_FAIL_LIMIT запросов без ответа
    NAS_LINK_BAD_JSON,    // сервер ответил, разобрать ответ не удалось
    NAS_LINK_STALE_DATA,  // сервер отвечает, но его снапшот старше NAS_STALE_LIMIT_S
} nas_link_state_t;

#define NAS_LINK_FAIL_LIMIT 5
// Порог устаревания серверного снапшота; рекомендация PROTOCOL.md — 30 с.
#define NAS_STALE_LIMIT_S   30

typedef struct {
    nas_link_state_t link;
    int64_t age_ms;     // с последнего успешного разбора; -1 пока данных не было
} snapshot_status_t;

esp_err_t snapshot_init(void);
void snapshot_set(const nas_snapshot_t *src);   // копия под мьютексом, связь = OK
void snapshot_note_failure(bool parse_error);   // неудачный опрос
// Копия снапшота и состояние связи под одним взятием мьютекса. Возвращает .valid.
bool snapshot_get(nas_snapshot_t *dst, snapshot_status_t *st);
