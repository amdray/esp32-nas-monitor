#include "web.h"
#include "display.h"

#include <string.h>
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_lcd_panel_rgb.h"
#include "esp_lvgl_port.h"

static const char *TAG = "web";

static esp_lcd_panel_handle_t s_panel;

// --- BMP: BITMAPV4HEADER (108 байт) под RGB565 ---
// Строка 480*2 = 960 байт кратна четырём: выравнивающих байтов в конце строки нет.
#define BMP_HEADER_SIZE   (14 + 108)
#define BMP_IMAGE_SIZE    (DISPLAY_W * DISPLAY_H * 2)

typedef struct __attribute__((packed)) {
    uint16_t type;
    uint32_t size;
    uint16_t reserved1;
    uint16_t reserved2;
    uint32_t offbits;

    uint32_t hdr_size;
    int32_t  width;
    int32_t  height;          // отрицательная = строки сверху вниз, как в кадровом буфере
    uint16_t planes;
    uint16_t bit_count;
    uint32_t compression;     // BI_BITFIELDS
    uint32_t image_size;
    int32_t  x_ppm;
    int32_t  y_ppm;
    uint32_t clr_used;
    uint32_t clr_important;
    uint32_t red_mask;
    uint32_t green_mask;
    uint32_t blue_mask;
    uint32_t alpha_mask;
    uint32_t cs_type;
    uint8_t  endpoints[36];
    uint32_t gamma_red;
    uint32_t gamma_green;
    uint32_t gamma_blue;
} bmp_header_t;

_Static_assert(sizeof(bmp_header_t) == BMP_HEADER_SIZE, "BMP header must be packed to 122 bytes");

static void bmp_header_init(bmp_header_t *h)
{
    memset(h, 0, sizeof(*h));
    h->type       = 0x4D42;   // "BM"
    h->size       = BMP_HEADER_SIZE + BMP_IMAGE_SIZE;
    h->offbits    = BMP_HEADER_SIZE;
    h->hdr_size   = 108;
    h->width      = DISPLAY_W;
    h->height     = -DISPLAY_H;
    h->planes     = 1;
    h->bit_count  = 16;
    h->compression = 3;       // BI_BITFIELDS
    h->image_size = BMP_IMAGE_SIZE;
    // LVGL хранит RGB565 как {blue:5, green:6, red:5} в uint16_t.
    h->red_mask   = 0xF800;
    h->green_mask = 0x07E0;
    h->blue_mask  = 0x001F;
    h->cs_type    = 0x73524742;   // "sRGB"
}

static esp_err_t screenshot_handler(httpd_req_t *req)
{
    void *fb = NULL;
    esp_err_t err = esp_lcd_rgb_panel_get_frame_buffer(s_panel, 1, &fb);
    if (err != ESP_OK || !fb) {
        ESP_LOGE(TAG, "no frame buffer: %s", esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no frame buffer");
        return ESP_FAIL;
    }

    uint8_t *out = heap_caps_malloc(BMP_HEADER_SIZE + BMP_IMAGE_SIZE, MALLOC_CAP_SPIRAM);
    if (!out) {
        ESP_LOGE(TAG, "no memory for screenshot");
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
        return ESP_FAIL;
    }

    bmp_header_init((bmp_header_t *)out);
    lvgl_port_lock(0);
    memcpy(out + BMP_HEADER_SIZE, fb, BMP_IMAGE_SIZE);
    lvgl_port_unlock();

    httpd_resp_set_type(req, "image/bmp");
    httpd_resp_set_hdr(req, "Content-Disposition", "inline; filename=\"screenshot.bmp\"");
    esp_err_t sent = httpd_resp_send(req, (const char *)out, BMP_HEADER_SIZE + BMP_IMAGE_SIZE);
    free(out);

    ESP_LOGI(TAG, "screenshot sent (%d bytes)", BMP_HEADER_SIZE + BMP_IMAGE_SIZE);
    return sent;
}

static esp_err_t health_handler(httpd_req_t *req)
{
    char body[64];
    int n = snprintf(body, sizeof(body), "{\"status\":\"ok\",\"uptimeSeconds\":%lld}",
                     esp_timer_get_time() / 1000000);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, body, n);
}

esp_err_t web_start(esp_lcd_panel_handle_t panel)
{
    ESP_RETURN_ON_FALSE(panel, ESP_ERR_INVALID_ARG, TAG, "panel is NULL");
    s_panel = panel;

    httpd_handle_t server = NULL;
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_uri_handlers = 4;
    cfg.lru_purge_enable = true;
    ESP_RETURN_ON_ERROR(httpd_start(&server, &cfg), TAG, "httpd start");

    httpd_uri_t screenshot = {
        .uri = "/screenshot.bmp", .method = HTTP_GET, .handler = screenshot_handler,
    };
    httpd_uri_t health = {
        .uri = "/health", .method = HTTP_GET, .handler = health_handler,
    };
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &screenshot), TAG, "register screenshot");
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &health), TAG, "register health");

    ESP_LOGI(TAG, "http server up: /screenshot.bmp /health");
    return ESP_OK;
}
