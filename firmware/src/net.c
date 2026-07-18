#include "net.h"
#include "snapshot.h"
#include "credentials.h"

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "esp_http_client.h"
#include "cJSON.h"

static const char *TAG = "net";

#define WIFI_CONNECTED_BIT BIT0
// Ответ сервера растёт с числом пулов и дисков: при двух пулах по два диска это ~7 КиБ.
#define HTTP_BUF_SIZE      16384
// Версия схемы ответа сервера, см. docs/PROTOCOL.md.
#define NAS_SCHEMA_VERSION 1

// Интервал опроса задаёт сервер (pollIntervalSeconds в ответе) — единый источник
// темпа. Дефолт — на первый запрос до получения значения; клэмп — от битого значения.
#define FETCH_INTERVAL_DEFAULT_MS 5000
#define FETCH_INTERVAL_MIN_MS     1000
#define FETCH_INTERVAL_MAX_MS     60000

static EventGroupHandle_t s_wifi_events;
static uint32_t s_fetch_interval_ms = FETCH_INTERVAL_DEFAULT_MS;
// Свой IP ESP (got_ip), 0 пока не подключён. Пишет event-таск, читает UI-таск.
static _Atomic uint32_t s_ip4;

// ---- WiFi (эталон station-примера IDF 6.0, retry бесконечный) ----
static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        // Обработчик крутится в event-таске — НИКАКИХ vTaskDelay/блокировок здесь.
        // Реконнект неблокирующий; драйвер сам разносит попытки.
        s_ip4 = 0;
        xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT);
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = (ip_event_got_ip_t *)data;
        s_ip4 = e->ip_info.ip.addr;
        ESP_LOGI(TAG, "got ip: " IPSTR, IP2STR(&e->ip_info.ip));
        xEventGroupSetBits(s_wifi_events, WIFI_CONNECTED_BIT);
    }
}

static void wifi_init(void)
{
    s_wifi_events = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                    &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                    &wifi_event_handler, NULL, NULL));

    wifi_config_t wc = { 0 };
    strlcpy((char *)wc.sta.ssid, WIFI_SSID, sizeof(wc.sta.ssid));
    strlcpy((char *)wc.sta.password, WIFI_PASSWORD, sizeof(wc.sta.password));
    wc.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wc));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_LOGI(TAG, "wifi started, ssid=%s", WIFI_SSID);
}

// ---- HTTP GET всего тела в буфер ----
static bool http_get(char *buf, size_t bufsz)
{
    esp_http_client_config_t cfg = {
        .url = NAS_STATUS_URL,
        .method = HTTP_METHOD_GET,
        .timeout_ms = 5000,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) return false;

    bool ok = false;
    if (esp_http_client_open(c, 0) == ESP_OK) {
        int64_t clen = esp_http_client_fetch_headers(c);
        int status = esp_http_client_get_status_code(c);
        int total = 0, r;
        while ((r = esp_http_client_read(c, buf + total, (int)bufsz - 1 - total)) > 0) {
            total += r;
            if (total >= (int)bufsz - 1) break;
        }
        buf[total] = 0;
        // Цикл чтения выходит одинаково по концу данных и по обрыву связи.
        ok = (status == 200 && clen > 0 && total == (int)clen);
        if (!ok) ESP_LOGW(TAG, "http status=%d len=%d of %lld", status, total, (long long)clen);
        esp_http_client_close(c);
    } else {
        ESP_LOGW(TAG, "http open failed");
    }
    esp_http_client_cleanup(c);
    return ok;
}

// ---- cJSON-хелперы ----
static bool js_num_opt(const cJSON *o, const char *k, float *out)
{
    const cJSON *v = cJSON_GetObjectItem(o, k);
    if (cJSON_IsNumber(v)) { *out = (float)v->valuedouble; return true; }
    return false;
}
static void js_str(const cJSON *o, const char *k, char *dst, size_t n)
{
    const cJSON *v = cJSON_GetObjectItem(o, k);
    strlcpy(dst, cJSON_IsString(v) ? v->valuestring : "", n);
}

static bool parse_status(const char *json, nas_snapshot_t *s)
{
    cJSON *root = cJSON_Parse(json);
    if (!root) { ESP_LOGW(TAG, "json parse failed"); return false; }

    if (!cJSON_IsObject(root)) {
        ESP_LOGW(TAG, "root is not an object");
        cJSON_Delete(root);
        return false;
    }
    const cJSON *ver   = cJSON_GetObjectItem(root, "schemaVersion");
    const cJSON *host  = cJSON_GetObjectItem(root, "host");
    const cJSON *pools_req = cJSON_GetObjectItem(root, "pools");
    if (!cJSON_IsNumber(ver) || ver->valueint != NAS_SCHEMA_VERSION ||
        !cJSON_IsString(host) || !cJSON_IsArray(pools_req)) {
        ESP_LOGW(TAG, "unexpected payload: schemaVersion=%s host=%s pools=%s",
                 cJSON_IsNumber(ver) ? "num" : "bad",
                 cJSON_IsString(host) ? "str" : "bad",
                 cJSON_IsArray(pools_req) ? "arr" : "bad");
        cJSON_Delete(root);
        return false;
    }

    memset(s, 0, sizeof(*s));
    js_str(root, "host", s->host, sizeof(s->host));

    const cJSON *cpu = cJSON_GetObjectItem(root, "cpu");
    if (cpu) {
        js_str(cpu, "model", s->cpu_model, sizeof(s->cpu_model));
        s->cpu_load_valid = js_num_opt(cpu, "loadPct", &s->cpu_load_pct);
        s->cpu_temp_valid = js_num_opt(cpu, "tempC", &s->cpu_temp_c);
    }
    const cJSON *mem = cJSON_GetObjectItem(root, "memory");
    if (mem) s->mem_valid = js_num_opt(mem, "usedPct", &s->mem_used_pct);

    // Основной интерфейс помечен isPrimary — это интерфейс дефолтного маршрута.
    const cJSON *nics = cJSON_GetObjectItem(root, "nics");
    const cJSON *nic;
    cJSON_ArrayForEach(nic, nics) {
        if (cJSON_IsTrue(cJSON_GetObjectItem(nic, "isPrimary"))) {
            js_str(nic, "id", s->nic_id, sizeof(s->nic_id));
            js_str(nic, "description", s->nic_model, sizeof(s->nic_model));
            s->nic_temp_valid = js_num_opt(nic, "tempC", &s->nic_temp_c);
            s->nic_load_valid = js_num_opt(nic, "loadPct", &s->nic_load_pct);
            break;
        }
    }

    const cJSON *pools = cJSON_GetObjectItem(root, "pools");
    const cJSON *p;
    cJSON_ArrayForEach(p, pools) {
        if (s->pool_count >= SNAP_MAX_POOLS) break;
        snap_pool_t *sp = &s->pools[s->pool_count];
        js_str(p, "name", sp->name, sizeof(sp->name));
        js_str(p, "health", sp->health, sizeof(sp->health));
        sp->used_valid = js_num_opt(p, "usedPct", &sp->used_pct);
        const cJSON *fb = cJSON_GetObjectItem(p, "freeBytes");
        if (cJSON_IsNumber(fb)) { sp->free_bytes = (int64_t)fb->valuedouble; sp->free_valid = true; }

        const cJSON *disks = cJSON_GetObjectItem(p, "disks");
        const cJSON *d;
        cJSON_ArrayForEach(d, disks) {
            if (sp->disk_count >= SNAP_MAX_DISKS) break;
            snap_disk_t *sd = &sp->disks[sp->disk_count];
            js_str(d, "serial", sd->serial, sizeof(sd->serial));
            js_str(d, "model", sd->model, sizeof(sd->model));
            js_str(d, "powerState", sd->power_state, sizeof(sd->power_state));
            sd->temp_valid = js_num_opt(d, "tempC", &sd->temp_c);
            sd->load_valid = js_num_opt(d, "loadPct", &sd->load_pct);
            sp->disk_count++;
        }
        s->pool_count++;
    }

    // Темп опроса — с сервера (клэмп от битого значения; поля нет → дефолт остаётся)
    float pis;
    if (js_num_opt(root, "pollIntervalSeconds", &pis)) {
        uint32_t ms = (uint32_t)(pis * 1000.0f + 0.5f);
        if (ms < FETCH_INTERVAL_MIN_MS) ms = FETCH_INTERVAL_MIN_MS;
        if (ms > FETCH_INTERVAL_MAX_MS) ms = FETCH_INTERVAL_MAX_MS;
        s_fetch_interval_ms = ms;
    }

    // updatedUtc — когда сервер обновил снапшот; ISO 8601 в UTC, формат из PROTOCOL.md.
    const cJSON *upd = cJSON_GetObjectItem(root, "updatedUtc");
    if (cJSON_IsString(upd)) {
        struct tm tm = { 0 };
        int n = sscanf(upd->valuestring, "%d-%d-%dT%d:%d:%dZ",
                       &tm.tm_year, &tm.tm_mon, &tm.tm_mday,
                       &tm.tm_hour, &tm.tm_min, &tm.tm_sec);
        if (n == 6) {
            tm.tm_year -= 1900;
            tm.tm_mon  -= 1;
            s->updated_utc = (int64_t)timegm(&tm);
        }
    }

    cJSON_Delete(root);
    s->valid = true;
    return true;
}

static void dump_snapshot(const nas_snapshot_t *s)
{
    ESP_LOGI(TAG, "host=%s cpu=%.0f%%/%.1fC mem=%.0f%% nic=%s %.0fC",
             s->host, s->cpu_load_pct, s->cpu_temp_c, s->mem_used_pct,
             s->nic_id, s->nic_temp_c);
    for (int i = 0; i < s->pool_count; i++) {
        const snap_pool_t *p = &s->pools[i];
        ESP_LOGI(TAG, "  pool %s [%s] used=%.1f%% free=%lldGB", p->name, p->health,
                 p->used_pct, (long long)(p->free_bytes / 1000000000));
        for (int j = 0; j < p->disk_count; j++) {
            const snap_disk_t *d = &p->disks[j];
            ESP_LOGI(TAG, "    %s [%s] %s %.0fC%s", d->serial, d->model, d->power_state,
                     d->temp_c, d->temp_valid ? "" : " (n/a)");
        }
    }
}

static void fetch_task(void *arg)
{
    char *buf = malloc(HTTP_BUF_SIZE);
    if (!buf) { ESP_LOGE(TAG, "no mem for http buf"); vTaskDelete(NULL); return; }

    for (;;) {
        xEventGroupWaitBits(s_wifi_events, WIFI_CONNECTED_BIT, pdFALSE, pdTRUE, portMAX_DELAY);
        if (http_get(buf, HTTP_BUF_SIZE)) {
            nas_snapshot_t snap;
            if (parse_status(buf, &snap)) {
                snapshot_set(&snap);
                dump_snapshot(&snap);
            } else {
                snapshot_note_failure(true);
            }
        } else {
            snapshot_note_failure(false);
        }
        vTaskDelay(pdMS_TO_TICKS(s_fetch_interval_ms));
    }
}

void net_ip(char *dst, size_t n)
{
    esp_ip4_addr_t ip = { .addr = atomic_load(&s_ip4) };
    if (ip.addr) {
        snprintf(dst, n, IPSTR, IP2STR(&ip));
    } else {
        strlcpy(dst, "", n);
    }
}
const char *net_ssid(void)         { return WIFI_SSID; }
const char *net_host(void)         { return NAS_HOST; }

void net_start(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    wifi_init();

    // Часы: локальная TZ + SNTP (синхронизируется, как появится сеть)
    setenv("TZ", NTP_TZ, 1);
    tzset();
    esp_sntp_config_t sntp = ESP_NETIF_SNTP_DEFAULT_CONFIG_MULTIPLE(2,
            ESP_SNTP_SERVER_LIST(NTP_SERVER1, NTP_SERVER2));
    ESP_ERROR_CHECK(esp_netif_sntp_init(&sntp));

    // Отказ здесь не даёт ни паники, ни строчки в логе: экран навсегда остался бы
    // в прочерках, поэтому проверяется явно.
    ESP_ERROR_CHECK(xTaskCreate(fetch_task, "nas_fetch", 6144, NULL, 5, NULL) == pdPASS
                    ? ESP_OK : ESP_ERR_NO_MEM);
}
