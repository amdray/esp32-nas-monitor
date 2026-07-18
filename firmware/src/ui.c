#include "ui.h"
#include "lvgl.h"
#include "snapshot.h"
#include "net.h"
#include "display.h"
#include <stdio.h>
#include <string.h>
#include <time.h>

LV_IMAGE_DECLARE(vault_icon_64);
LV_IMAGE_DECLARE(hard_drive_disk_64);

// --- Палитра ---
#define C_BG        0xE9EEF5
#define C_CARD      0xFFFFFF
#define C_TEXT      0x050A12
#define C_MUTED     0x445063
#define C_LINE      0xAEB8C6
#define C_OK        0x198F12
#define C_PURPLE    0x5D21C9
#define C_BLUE      0x075FBD
#define C_GREEN     0x15890D
#define C_TEAL      0x0E7490
#define C_WARN      0xD36B00
#define C_DOT_OFF   0xA8B2C0

#define BL_LEVELS 10

// Вёрстка карточек. Рамки остаются абсолютными — панель ровно 480x480 и другой не
// будет; расстояния внутри карточек задаются этими зазорами, а не координатами.
#define CARD_CONTENT_X    12   // правее боковой полосы-гейджа с акцент-бордюром
#define CARD_GAP           9   // между иконкой, текстом и краем полосы
#define DISK_CAPTION_PAD  30   // отступ подписи DISK N от края ячейки
// Зона под иконку, общая для шапки и карточек: иконка центрируется в ней, текст
// начинается за её правым краем. Сами иконки уже: диск 58 пикселей, VAULT 52.
#define ICON_COL_W        66
#define HEADER_PAD_X      (14 + CARD_CONTENT_X + CARD_GAP)
// Полоса заголовка в карточке CPU/LAN. Названия моделей переносятся до трёх строк.
#define METRIC_TITLE_H    64
#define METRIC_TITLE_FONT lv_font_montserrat_16
// Плашка свободного места: ширина равна тексту плюс эти поля по бокам. Нижняя
// граница держит форму пилюли, пока данных нет и в плашке стоит прочерк.
#define BADGE_PAD_X       10
#define BADGE_MIN_W       60
#define BADGE_H           34

// Виджеты, обновляемые данными
typedef struct {
    lv_obj_t *name, *model, *disk1, *disk2, *badge, *freespace;
    lv_obj_t *load_fill[2];   // левый split-гейдж: загрузка каждого диска
    lv_obj_t *cap_fill;       // ёмкость: заливка на горизонтальном разделителе
    uint32_t  accent;
} pool_widgets_t;

static pool_widgets_t s_pool[2];
static lv_obj_t *s_host, *s_clock;
static lv_obj_t *s_cpu_title, *s_cpu_load, *s_cpu_temp, *s_cpu_fill;
static lv_obj_t *s_nic_title, *s_nic_load, *s_nic_temp, *s_nic_fill;
static lv_obj_t *s_wifi;
static lv_obj_t *s_bl_dot[BL_LEVELS];
// Экран ошибки поверх дашборда. Скрыт, пока связь в порядке.
static lv_obj_t *s_fault, *s_fault_title, *s_fault_detail;

// --- Подсветка: 10 дискретных уровней duty (нижняя граница 45 — ниже ~35 драйвер не светит) ---
static const uint8_t BL_DUTY[BL_LEVELS] = { 45, 65, 85, 105, 125, 150, 175, 200, 225, 255 };
static int s_bl_level = 5;   // стартовый уровень (→ duty 150)

esp_err_t ui_backlight_apply(void)
{
    return display_set_backlight(BL_DUTY[s_bl_level]);
}

// Точки-бар: горят индексы 0..s_bl_level включительно.
static void bl_dots_refresh(void)
{
    for (int i = 0; i < BL_LEVELS; i++)
        lv_obj_set_style_bg_color(s_bl_dot[i],
            lv_color_hex(i <= s_bl_level ? C_TEXT : C_DOT_OFF), 0);
}

// Тап по левой половине статус-бара циклически перебирает яркость. Тач приходит как
// LVGL-клик (GT911 — indev): обработчик висит на невидимой зоне-кнопке, LV_EVENT_CLICKED
// сам даёт дебаунс (одно срабатывание на нажатие).
static void bl_tap_cb(lv_event_t *e)
{
    (void)e;
    s_bl_level = (s_bl_level + 1) % BL_LEVELS;
    (void)ui_backlight_apply();
    bl_dots_refresh();
}

// --- хелперы вёрстки ---
static lv_obj_t *mk_label(lv_obj_t *par, const char *txt, const lv_font_t *font,
                               uint32_t color)
{
    lv_obj_t *l = lv_label_create(par);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_label_set_text(l, txt);
    return l;
}

// Прозрачный контейнер с раскладкой: позиции детей задаёт flex, расстояния — gap.
// Дети выравниваются по центру поперечной оси.
static lv_obj_t *mk_flex(lv_obj_t *par, int x, int y, int w, int h,
                         lv_flex_flow_t flow, int gap)
{
    lv_obj_t *o = lv_obj_create(par);
    lv_obj_remove_style_all(o);
    lv_obj_set_size(o, w, h);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_flex_flow(o, flow);
    lv_obj_set_style_pad_gap(o, gap, 0);
    lv_obj_set_flex_align(o, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

static lv_obj_t *mk_flex_box(lv_obj_t *par, int w, int h, uint32_t color)
{
    lv_obj_t *o = lv_obj_create(par);
    lv_obj_remove_style_all(o);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

static lv_obj_t *mk_box(lv_obj_t *par, int x, int y, int w, int h, uint32_t color)
{
    lv_obj_t *o = mk_flex_box(par, w, h, color);
    lv_obj_set_pos(o, x, y);
    return o;
}

// Иконки в ассетах обрезаны по границам рисунка: прозрачных полей нет, размер
// объекта равен видимому размеру.
static lv_obj_t *mk_icon(lv_obj_t *par, const lv_image_dsc_t *src, uint32_t color)
{
    lv_obj_t *img = lv_image_create(par);
    lv_image_set_src(img, src);
    lv_obj_set_style_image_recolor(img, lv_color_hex(color), 0);
    lv_obj_set_style_image_recolor_opa(img, LV_OPA_COVER, 0);
    return img;
}

// Карточка с боковой полосой шириной 11: левые 10px — гейдж, правый 1px — статичный
// акцент-бордюр (виден всегда, даже при 0%). Гейдж делится на segs колонок (1 = цельный,
// 2 = по диску): каждая = приглушённый фон («пусто») + яркая заливка снизу = значение.
// Заливки возвращаются в out_fills[0..segs-1] для обновления высотой в set_bar.
static lv_obj_t *mk_card(int x, int y, int w, int h, uint32_t accent, int segs, lv_obj_t **out_fills)
{
    lv_obj_t *c = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(c);
    lv_obj_set_size(c, w, h);
    lv_obj_set_pos(c, x, y);
    lv_obj_set_style_bg_color(c, lv_color_hex(C_CARD), 0);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(c, 10, 0);
    lv_obj_set_style_border_width(c, 1, 0);
    lv_obj_set_style_border_color(c, lv_color_hex(0x8F9BAD), 0);
    lv_obj_set_style_pad_all(c, 0, 0);
    lv_obj_set_style_clip_corner(c, true, 0);   // дети обрезаются по скруглению
    lv_obj_clear_flag(c, LV_OBJ_FLAG_SCROLLABLE);

    int seg_w = 10 / segs;   // segs=1 → 10px цельный, segs=2 → две колонки по 5px
    for (int s = 0; s < segs; s++) {
        lv_obj_t *track = mk_box(c, s * seg_w, 0, seg_w, LV_PCT(100), accent);   // «пусто»
        lv_obj_set_style_bg_opa(track, LV_OPA_30, 0);
        lv_obj_t *fill = mk_box(track, 0, 0, LV_PCT(100), LV_PCT(0), accent);    // «значение» снизу
        lv_obj_align(fill, LV_ALIGN_BOTTOM_MID, 0, 0);
        out_fills[s] = fill;
    }
    mk_box(c, 10, 0, 1, LV_PCT(100), accent);    // статичный акцент-бордюр справа
    return c;
}

static void mk_pool_card(int idx, int y, uint32_t accent)
{
    pool_widgets_t *w = &s_pool[idx];
    w->accent = accent;
    lv_obj_t *c = mk_card(14, y, 452, 128, accent, 2, w->load_fill);

    // Верхняя полоса: иконка, блок имя+модель, плашка свободного места.
    lv_obj_t *top = mk_flex(c, 0, 0, LV_PCT(100), 80, LV_FLEX_FLOW_ROW, CARD_GAP);
    lv_obj_set_style_pad_left(top, CARD_CONTENT_X + CARD_GAP, 0);
    lv_obj_set_style_pad_right(top, CARD_GAP, 0);

    lv_obj_t *icon_col = mk_flex(top, 0, 0, ICON_COL_W, LV_SIZE_CONTENT, LV_FLEX_FLOW_ROW, 0);
    lv_obj_set_flex_align(icon_col, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    mk_icon(icon_col, &hard_drive_disk_64, accent);

    // Колонка забирает остаток ширины — от неё зависит, где обрежется длинное имя.
    lv_obj_t *text = mk_flex(top, 0, 0, 0, LV_SIZE_CONTENT, LV_FLEX_FLOW_COLUMN, 0);
    lv_obj_set_flex_grow(text, 1);
    lv_obj_set_flex_align(text, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    // LV_LABEL_LONG_DOT переносит текст и ставит многоточие только в последней строке,
    // поэтому высота ограничена одной.
    w->name = mk_label(text, "-", &lv_font_montserrat_28, accent);
    lv_obj_set_size(w->name, LV_PCT(100), lv_font_get_line_height(&lv_font_montserrat_28));
    lv_label_set_long_mode(w->name, LV_LABEL_LONG_DOT);
    w->model = mk_label(text, "-", &lv_font_montserrat_16, C_MUTED);
    lv_obj_set_size(w->model, LV_PCT(100), lv_font_get_line_height(&lv_font_montserrat_16));
    lv_label_set_long_mode(w->model, LV_LABEL_LONG_DOT);

    // Плашка статуса: цвет = health (без текста "OK"/точки), внутри — свободное место.
    w->badge = mk_flex_box(top, LV_SIZE_CONTENT, BADGE_H, 0xE4E9F0);
    lv_obj_set_style_radius(w->badge, BADGE_H / 2, 0);
    lv_obj_set_style_pad_hor(w->badge, BADGE_PAD_X, 0);
    lv_obj_set_style_min_width(w->badge, BADGE_MIN_W, 0);
    lv_obj_set_flex_flow(w->badge, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(w->badge, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    w->freespace = mk_label(w->badge, "-", &lv_font_montserrat_16, C_MUTED);

    // Горизонтальный разделитель = дорожка ёмкости: фон-линия + заливка слева (used%).
    lv_obj_t *cap_track = mk_box(c, 22, 79, 410, 2, C_LINE);
    w->cap_fill = mk_box(cap_track, 0, 0, LV_PCT(0), LV_PCT(100), accent);
    lv_obj_align(w->cap_fill, LV_ALIGN_LEFT_MID, 0, 0);

    lv_obj_t *bottom = mk_flex(c, 0, 80, LV_PCT(100), 46, LV_FLEX_FLOW_ROW, 0);
    lv_obj_set_style_pad_left(bottom, CARD_CONTENT_X, 0);
    lv_obj_t **slot[2] = { &w->disk1, &w->disk2 };
    for (int d = 0; d < 2; d++) {
        lv_obj_t *cell = mk_flex(bottom, 0, 0, 0, LV_PCT(100), LV_FLEX_FLOW_ROW, CARD_GAP);
        lv_obj_set_flex_grow(cell, 1);
        lv_obj_set_style_pad_left(cell, DISK_CAPTION_PAD, 0);
        mk_label(cell, d == 0 ? "DISK 1" : "DISK 2", &lv_font_montserrat_14, C_MUTED);

        *slot[d] = mk_label(cell, "--", &lv_font_montserrat_28, accent);
        lv_obj_set_flex_grow(*slot[d], 1);
        lv_obj_set_style_text_align(*slot[d], LV_TEXT_ALIGN_CENTER, 0);

        if (d == 0) {
            mk_flex_box(bottom, 1, 34, C_LINE);
        }
    }
}

// Нижняя карточка (CPU/NIC): заголовок-модель (перенос) + значения load/temp.
static void mk_metric_card(int x, uint32_t accent, lv_obj_t **title,
                           lv_obj_t **load, lv_obj_t **temp, lv_obj_t **fill)
{
    lv_obj_t *fills[1];
    lv_obj_t *c = mk_card(x, 348, 222, 108, accent, 1, fills);
    *fill = fills[0];

    // Заголовок центрируется по высоте полосы: число строк зависит от длины модели.
    lv_obj_t *title_band = mk_flex(c, 0, 0, LV_PCT(100), METRIC_TITLE_H,
                                   LV_FLEX_FLOW_ROW, 0);
    lv_obj_set_style_pad_left(title_band, CARD_CONTENT_X + CARD_GAP, 0);
    lv_obj_set_style_pad_right(title_band, CARD_GAP, 0);
    *title = mk_label(title_band, "-", &METRIC_TITLE_FONT, C_TEXT);
    lv_obj_set_flex_grow(*title, 1);
    lv_label_set_long_mode(*title, LV_LABEL_LONG_WRAP);

    mk_box(c, 20, METRIC_TITLE_H, 184, 1, C_LINE);   // граница: заголовок / значения

    lv_obj_t *values = mk_flex(c, 0, METRIC_TITLE_H, LV_PCT(100), 108 - METRIC_TITLE_H,
                               LV_FLEX_FLOW_ROW, 0);
    lv_obj_set_style_pad_left(values, CARD_CONTENT_X, 0);
    lv_obj_t **slot[2] = { load, temp };
    for (int i = 0; i < 2; i++) {
        lv_obj_t *cell = mk_flex(values, 0, 0, 0, LV_PCT(100), LV_FLEX_FLOW_ROW, 0);
        lv_obj_set_flex_grow(cell, 1);
        lv_obj_set_style_pad_left(cell, CARD_GAP, 0);
        *slot[i] = mk_label(cell, "--", &lv_font_montserrat_28, accent);
        if (i == 0) {
            mk_flex_box(values, 1, lv_font_get_line_height(&lv_font_montserrat_28) - 4, C_LINE);
        }
    }
}

// --- обновление данными ---
static void set_temp(lv_obj_t *lbl, bool valid, float v, uint32_t accent)
{
    if (valid) {
        char b[8]; snprintf(b, sizeof(b), "%.0f°", v);
        lv_label_set_text(lbl, b);
        lv_obj_set_style_text_color(lbl, lv_color_hex(accent), 0);
    } else {
        lv_label_set_text(lbl, "--");
        lv_obj_set_style_text_color(lbl, lv_color_hex(C_MUTED), 0);
    }
}

static void set_load(lv_obj_t *lbl, bool valid, float v, uint32_t accent)
{
    if (valid) {
        char b[8]; snprintf(b, sizeof(b), "%.0f%%", v);
        lv_label_set_text(lbl, b);
        lv_obj_set_style_text_color(lbl, lv_color_hex(accent), 0);
    } else {
        lv_label_set_text(lbl, "--");
        lv_obj_set_style_text_color(lbl, lv_color_hex(C_MUTED), 0);
    }
}

// Ячейка диска (шрифт единый — montserrat_28 при создании): спит → "SLEEP",
// иначе температура; нет диска/данных → "--".
static void set_disk(lv_obj_t *lbl, const snap_disk_t *d, uint32_t accent)
{
    if (d && strcmp(d->power_state, "standby") == 0) {
        lv_obj_set_style_text_color(lbl, lv_color_hex(C_MUTED), 0);
        lv_label_set_text(lbl, "SLEEP");
    } else if (d && d->temp_valid) {
        lv_obj_set_style_text_color(lbl, lv_color_hex(accent), 0);
        char b[8]; snprintf(b, sizeof(b), "%.0f°", d->temp_c);
        lv_label_set_text(lbl, b);
    } else {
        lv_obj_set_style_text_color(lbl, lv_color_hex(C_MUTED), 0);
        lv_label_set_text(lbl, "--");
    }
}

// Свободное место пула: байты → "X.X TB FREE"; нет данных → "-".
static void set_free(lv_obj_t *lbl, bool valid, int64_t bytes)
{
    if (valid) {
        char b[20]; snprintf(b, sizeof(b), "%.1f TB FREE", (double)bytes / 1e12);
        lv_label_set_text(lbl, b);
    } else {
        lv_label_set_text(lbl, "-");
    }
}

// Боковой гейдж: высота яркой заливки = pct% (снизу). Нет данных → пусто.
static void set_bar(lv_obj_t *fill, bool valid, float pct)
{
    int p = valid ? (int)(pct + 0.5f) : 0;
    if (p < 0) p = 0;
    if (p > 100) p = 100;
    lv_obj_set_height(fill, LV_PCT(p));
}

// Горизонтальная заливка: ширина = pct% (слева). Для ёмкости на разделителе.
static void set_hbar(lv_obj_t *fill, bool valid, float pct)
{
    int p = valid ? (int)(pct + 0.5f) : 0;
    if (p < 0) p = 0;
    if (p > 100) p = 100;
    lv_obj_set_width(fill, LV_PCT(p));
}

// Здоровье пула передаётся цветом плашки; внутри — текст свободного места (set_free).
static void set_badge(pool_widgets_t *w, const char *health)
{
    uint32_t bg, fg;
    if      (!strcmp(health, "ok"))      { bg = 0xDDF3D8; fg = C_OK;     }
    else if (!strcmp(health, "warning")) { bg = 0xFCEFD6; fg = C_WARN;   }
    else if (!strcmp(health, "error"))   { bg = 0xF7DAD9; fg = 0xC0392B; }
    else                                 { bg = 0xE4E9F0; fg = C_MUTED;  }
    lv_obj_set_style_bg_color(w->badge, lv_color_hex(bg), 0);
    lv_obj_set_style_text_color(w->freespace, lv_color_hex(fg), 0);
}

static void fmt_age(char *buf, size_t n, int64_t age_ms)
{
    if (age_ms < 0) {
        snprintf(buf, n, "no data since boot");
        return;
    }
    long s = (long)(age_ms / 1000);
    if (s < 60)        snprintf(buf, n, "last data %ld s ago", s);
    else if (s < 3600) snprintf(buf, n, "last data %ld min ago", s / 60);
    else               snprintf(buf, n, "last data %ld h ago", s / 3600);
}

// Экран ошибки: данные под ним сохраняются и обновятся, как только связь вернётся.
static void fault_show(const snapshot_status_t *st)
{
    char detail[96], age[40];
    fmt_age(age, sizeof(age), st->age_ms);

    switch (st->link) {
    case NAS_LINK_BAD_JSON:
        lv_label_set_text(s_fault_title, "JSON ERROR");
        snprintf(detail, sizeof(detail), "%s sent a reply that could not be parsed\n%s",
                 net_host(), age);
        break;
    case NAS_LINK_STALE_DATA:
        lv_label_set_text(s_fault_title, "STALE");
        snprintf(detail, sizeof(detail), "%s replies, but its snapshot is not updating\n%s",
                 net_host(), age);
        break;
    default:
        lv_label_set_text(s_fault_title, "OFFLINE");
        snprintf(detail, sizeof(detail), "no reply from %s\n%s", net_host(), age);
        break;
    }
    lv_label_set_text(s_fault_detail, detail);
    lv_obj_remove_flag(s_fault, LV_OBJ_FLAG_HIDDEN);
}

static void ui_refresh(lv_timer_t *t)
{
    (void)t;
    nas_snapshot_t s;
    snapshot_status_t st;
    bool ok = snapshot_get(&s, &st);

    if (st.link != NAS_LINK_OK) {
        fault_show(&st);
        return;
    }
    lv_obj_add_flag(s_fault, LV_OBJ_FLAG_HIDDEN);

    lv_label_set_text(s_host, (ok && s.host[0]) ? s.host : "-");

    for (int i = 0; i < 2; i++) {
        pool_widgets_t *w = &s_pool[i];
        if (ok && i < s.pool_count) {
            const snap_pool_t *p = &s.pools[i];
            lv_label_set_text(w->name, p->name[0] ? p->name : "-");
            lv_label_set_text(w->model,
                (p->disk_count > 0 && p->disks[0].model[0]) ? p->disks[0].model : "-");
            set_badge(w, p->health);
            set_free(w->freespace, p->free_valid, p->free_bytes);
            set_hbar(w->cap_fill, p->used_valid, p->used_pct);   // ёмкость → разделитель
            for (int d = 0; d < 2; d++) {                        // левый split → load дисков
                const snap_disk_t *sd = (d < p->disk_count) ? &p->disks[d] : NULL;
                set_bar(w->load_fill[d], sd && sd->load_valid, sd ? sd->load_pct : 0);
            }
            set_disk(w->disk1, p->disk_count > 0 ? &p->disks[0] : NULL, w->accent);
            set_disk(w->disk2, p->disk_count > 1 ? &p->disks[1] : NULL, w->accent);
        } else {
            lv_label_set_text(w->name, "-");
            lv_label_set_text(w->model, "-");
            set_badge(w, "");
            set_free(w->freespace, false, 0);
            set_hbar(w->cap_fill, false, 0);
            set_bar(w->load_fill[0], false, 0);
            set_bar(w->load_fill[1], false, 0);
            set_disk(w->disk1, NULL, w->accent);
            set_disk(w->disk2, NULL, w->accent);
        }
    }

    lv_label_set_text(s_cpu_title, (ok && s.cpu_model[0]) ? s.cpu_model : "-");
    set_load(s_cpu_load, ok && s.cpu_load_valid, s.cpu_load_pct, C_GREEN);
    set_temp(s_cpu_temp, ok && s.cpu_temp_valid, s.cpu_temp_c, C_GREEN);
    set_bar(s_cpu_fill, ok && s.cpu_load_valid, s.cpu_load_pct);

    lv_label_set_text(s_nic_title, (ok && s.nic_model[0]) ? s.nic_model : "-");
    set_load(s_nic_load, ok && s.nic_load_valid, s.nic_load_pct, C_TEAL);
    set_temp(s_nic_temp, ok && s.nic_temp_valid, s.nic_temp_c, C_TEAL);
    set_bar(s_nic_fill, ok && s.nic_load_valid, s.nic_load_pct);

    char ip[16]; net_ip(ip, sizeof(ip));
    char line[48];
    snprintf(line, sizeof(line), "%s  %s", net_ssid(), ip[0] ? ip : "...");
    lv_label_set_text(s_wifi, line);

    // Часы: локальное время из SNTP. До синхронизации год < 2020 → прочерк.
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    if (tm.tm_year > (2020 - 1900)) {
        char c[8]; snprintf(c, sizeof(c), "%02d:%02d", tm.tm_hour, tm.tm_min);
        lv_label_set_text(s_clock, c);
    } else {
        lv_label_set_text(s_clock, "--:--");
    }
}

void ui_build(void)
{
    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_hex(C_BG), 0);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    // Шапка: иконка + имя хоста (данные) + адрес NAS (конфиг) + часы (SNTP).
    // Высота полосы и отступ слева совпадают с верхней полосой карточки пула.
    lv_obj_t *head = mk_flex(scr, 0, 0, 480, 80, LV_FLEX_FLOW_ROW, CARD_GAP);
    lv_obj_set_style_pad_left(head, HEADER_PAD_X, 0);
    lv_obj_set_style_pad_right(head, 14, 0);

    lv_obj_t *icon_col = mk_flex(head, 0, 0, ICON_COL_W, LV_SIZE_CONTENT, LV_FLEX_FLOW_ROW, 0);
    lv_obj_set_flex_align(icon_col, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    mk_icon(icon_col, &vault_icon_64, C_MUTED);

    lv_obj_t *head_text = mk_flex(head, 0, 0, 0, LV_SIZE_CONTENT, LV_FLEX_FLOW_COLUMN, 0);
    lv_obj_set_flex_grow(head_text, 1);
    lv_obj_set_flex_align(head_text, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START);
    s_host = mk_label(head_text, "-", &lv_font_montserrat_28, C_TEXT);
    char nas[32]; snprintf(nas, sizeof(nas), "NAS: %s", net_host());
    mk_label(head_text, nas, &lv_font_montserrat_14, C_MUTED);

    s_clock = mk_label(head, "--:--", &lv_font_montserrat_40, C_TEXT);
    lv_obj_set_width(s_clock, 146);
    lv_obj_set_style_text_align(s_clock, LV_TEXT_ALIGN_RIGHT, 0);

    mk_pool_card(0, 76,  C_PURPLE);
    mk_pool_card(1, 212, C_BLUE);

    // Нижние карточки: заголовок = модель (CPU / сетевая), значения load/temp
    mk_metric_card(14,  C_GREEN, &s_cpu_title, &s_cpu_load, &s_cpu_temp, &s_cpu_fill);
    mk_metric_card(244, C_TEAL,  &s_nic_title, &s_nic_load, &s_nic_temp, &s_nic_fill);

    lv_obj_t *bar = mk_box(scr, 0, 458, 480, 22, C_BG);
    // Точки яркости центрированы под карточкой CPU (14..236 → центр 125):
    // 10 точек, шаг 14, ширина 132 → старт 59.
    for (int i = 0; i < BL_LEVELS; i++) {
        s_bl_dot[i] = mk_box(bar, 59 + i * 14, 8, 6, 6, C_DOT_OFF);
        lv_obj_set_style_radius(s_bl_dot[i], 3, 0);
    }
    // Невидимая зона-кнопка на левой половине статус-бара: поверх точек, прозрачная,
    // ловит тап -> перебор яркости.
    lv_obj_t *bl_hit = lv_obj_create(bar);
    lv_obj_remove_style_all(bl_hit);
    lv_obj_set_size(bl_hit, 240, 22);
    lv_obj_set_pos(bl_hit, 0, 0);
    lv_obj_add_flag(bl_hit, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(bl_hit, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(bl_hit, bl_tap_cb, LV_EVENT_CLICKED, NULL);
    // Keep BL_C low here. main enables the selected brightness only after the
    // first complete refresh has reached the RGB frame buffer.
    bl_dots_refresh();
    // Адрес центрирован под карточкой NIC (244..466 → центр 355), по высоте — по
    // центру полосы (22px) через реальную высоту строки, как точки яркости.
    int wy = (22 - lv_font_get_line_height(&lv_font_montserrat_12)) / 2;
    s_wifi = mk_label(bar, "-", &lv_font_montserrat_12, C_TEXT);
    lv_obj_set_pos(s_wifi, 244, wy);
    lv_obj_set_width(s_wifi, 222);
    lv_obj_set_style_text_align(s_wifi, LV_TEXT_ALIGN_CENTER, 0);

    // Создаётся последним, поэтому лежит поверх остальных объектов экрана.
    s_fault = mk_flex(scr, 0, 0, LV_PCT(100), LV_PCT(100), LV_FLEX_FLOW_COLUMN, 14);
    lv_obj_set_style_bg_color(s_fault, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_opa(s_fault, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_hor(s_fault, 40, 0);
    lv_obj_set_flex_align(s_fault, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    s_fault_title = mk_label(s_fault, "", &lv_font_montserrat_40, C_WARN);
    s_fault_detail = mk_label(s_fault, "", &lv_font_montserrat_16, C_MUTED);
    lv_obj_set_width(s_fault_detail, LV_PCT(100));
    lv_label_set_long_mode(s_fault_detail, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(s_fault_detail, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_add_flag(s_fault, LV_OBJ_FLAG_HIDDEN);

    lv_timer_create(ui_refresh, 1000, NULL);
}
