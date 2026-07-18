#include "snapshot.h"
#include <string.h>
#include <time.h>
#include "esp_check.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "snapshot";

static SemaphoreHandle_t s_mtx;
static nas_snapshot_t    s_snap;
static nas_link_state_t  s_link = NAS_LINK_OK;
static int               s_fails;
static int64_t           s_received_ms = -1;   // монотонное время последнего успеха

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

esp_err_t snapshot_init(void)
{
    s_mtx = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_mtx, ESP_ERR_NO_MEM, TAG, "mutex");
    memset(&s_snap, 0, sizeof(s_snap));
    return ESP_OK;
}

void snapshot_set(const nas_snapshot_t *src)
{
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    s_snap = *src;
    s_fails = 0;
    s_link = NAS_LINK_OK;
    s_received_ms = now_ms();
    xSemaphoreGive(s_mtx);
}

void snapshot_note_failure(bool parse_error)
{
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    if (parse_error) {
        // Ответ пришёл — транспорт жив, счётчик молчания не растёт.
        s_link = NAS_LINK_BAD_JSON;
        s_fails = 0;
    } else if (++s_fails >= NAS_LINK_FAIL_LIMIT) {
        s_link = NAS_LINK_NO_SERVER;
    }
    xSemaphoreGive(s_mtx);
}

bool snapshot_get(nas_snapshot_t *dst, snapshot_status_t *st)
{
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    *dst = s_snap;
    nas_link_state_t link = s_link;
    int64_t received = s_received_ms;
    xSemaphoreGive(s_mtx);

    st->age_ms = (received >= 0) ? (now_ms() - received) : -1;

    // До синхронизации SNTP часы ESP стоят в 1970, сверка с updatedUtc возможна после неё.
    if (link == NAS_LINK_OK && dst->updated_utc > 0) {
        time_t wall = time(NULL);
        struct tm tm;
        localtime_r(&wall, &tm);
        if (tm.tm_year > (2020 - 1900) && (wall - dst->updated_utc) > NAS_STALE_LIMIT_S) {
            link = NAS_LINK_STALE_DATA;
        }
    }
    st->link = link;
    return dst->valid;
}
