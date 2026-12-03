#include "content_page.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "axp2101.h"
#include "cjk_font.h"
#include "esp_err.h"
#include "esp_log.h"
#include "lunar.h"
#include "netcfg.h"
#include "nvs.h"
#include "power_mgr.h"
#include "screen_driver.h"
#include "screen_rotation.h"
#include "wifi_mgr.h"

static const char *TAG = "content";

#define CONTENT_NVS_NS     "content"
#define CONTENT_KEY_NOTE0  "note0"
#define CONTENT_KEY_NOTE1  "note1"
#define CONTENT_KEY_DATE   "cd_date"
#define CONTENT_KEY_LABEL  "cd_label"
#define CONTENT_KEY_FP     "fp"
#define CONTENT_KEY_AT     "at"

/* One bitmap glyph cell is 16 px tall; every size on the page is a whole
 * multiple of it, so a pixel is always one panel pixel wide (no shimmer). */
#define FONT_H        16
#define SCALE_DATE     4   /* 64 px: 11/29 */
#define SCALE_HERO     3   /* 48 px: weather main line */
#define SCALE_LUNAR    2   /* 32 px: lunar date, countdown */
#define SCALE_BODY     1   /* 16 px: details, notes, status */

/* Longest line is the status strip, about 40 cells. */
#define RUN_CELLS     48

typedef struct {
    uint32_t cp[RUN_CELLS];
    const uint8_t *glyph[RUN_CELLS];
    uint8_t w[RUN_CELLS];
    uint8_t n;
    int width;            /* pixels at scale 1 */
} text_run_t;

/* Weather block; weather_publish_page() fills it from the cache before a draw.
 * Empty detail and forecast select the single-line placeholder. */
static char s_weather_main[CONTENT_WEATHER_MAIN_MAX + 1] = "天气 --";
static char s_weather_detail[CONTENT_WEATHER_DETAIL_MAX + 1];
static content_forecast_day_t s_forecast[CONTENT_FORECAST_DAYS];
static int s_forecast_count;
static content_weather_icon_t s_weather_icon;
static volatile bool s_refreshed;

/* Strings shown by the current draw, independent of layout. */
typedef struct {
    char iso[11];
    char date[8];                                   /* "11/29" */
    char weekday[12];                               /* "周六" */
    char year[16];                                  /* "2026 年" */
    char lunar[32];                                 /* "农历十月十一" */
    char term[24];                                  /* "小雪 11/22起" */
    char weather[CONTENT_WEATHER_MAIN_MAX + 1];
    char weather_detail[CONTENT_WEATHER_DETAIL_MAX + 1];
    content_weather_icon_t weather_icon;
    content_forecast_day_t forecast[CONTENT_FORECAST_DAYS];
    int forecast_count;
    char clock[20];                                 /* "14:20 更新" */
    char ap[48];                                    /* provisioning line, AP mode */
    char countdown[48];
    char note[CONTENT_NOTE_LINES][CONTENT_NOTE_MAX + 1];
    bool has_note[CONTENT_NOTE_LINES];
    bool has_countdown;
    bool with_status;
    bool lunar_valid;
    bool low;          /* soc < 15 %: highlight the status strip */
    bool charge_me;    /* soc < 8 %: extra red line */
    int days;
    int soc;           /* -1 when the gauge cannot be read */
} content_snapshot_t;

static content_snapshot_t s_snap;

/* Layout in the rotated logical space; the stream maps panel pixels into it. */
typedef struct {
    int ui_w, ui_h, margin;
    bool compact;    /* flat landscape rotation: text-only forecast line */
    int date_x, date_y;
    int weekday_x, weekday_y;
    int year_x, year_y;
    int lunar_x, lunar_y;
    int sep_x, term_x;
    int div_y, rule_y;
    int box_x0, box_y0, box_x1, box_y1;
    int weather_x, weather_y;
    int weather_scale;   /* 48 px normally, 32/16 px for long Amap conditions */
    content_weather_icon_t icon;
    int icon_x, icon_y, icon_size;   /* 0 = no glyph this draw */
    int detail_x, detail_y;
    int forecast_x, forecast_y;        /* compact: one text line */
    /* Portrait: three columns (day label, glyph, high above low). */
    text_run_t fc_label[CONTENT_FORECAST_DAYS];
    text_run_t fc_high[CONTENT_FORECAST_DAYS];
    text_run_t fc_low[CONTENT_FORECAST_DAYS];
    int fc_label_x[CONTENT_FORECAST_DAYS];
    int fc_high_x[CONTENT_FORECAST_DAYS];
    int fc_low_x[CONTENT_FORECAST_DAYS];
    int fc_icon_x[CONTENT_FORECAST_DAYS];
    content_weather_icon_t fc_icon[CONTENT_FORECAST_DAYS];
    int fc_label_y, fc_icon_y, fc_high_y, fc_low_y;
    int fc_icon_size;
    int footer_x, footer_y;            /* detail · clock, one small line */
    int updated_x, updated_y;          /* compact: clock on its own line */
    int count_x, count_y;
    int note_x[CONTENT_NOTE_LINES], note_y[CONTENT_NOTE_LINES];
    int status_x, status_y;
    int ap_x, ap_y;
    int charge_x, charge_y;
    text_run_t date, weekday, year, lunar, sep, term;
    text_run_t weather, detail, forecast, footer, updated;
    text_run_t count, note[CONTENT_NOTE_LINES], status, ap, charge;
} page_layout_t;

static page_layout_t s_layout;

/* 360-byte byte-column cache for one panel gate; no frame buffer. */
typedef struct {
    unsigned rotation;
    int gate;
    uint8_t col[SCREEN_HEIGHT / 2];
    size_t sent;
} page_stream_t;

static page_stream_t s_stream;

/* ---- UTF-8 text runs ------------------------------------------------------ */

/* Decodes one codepoint. Invalid sequences become U+FFFD and advance one byte,
 * so a malformed note can never stall the loop. */
static int utf8_next(const char **cursor, uint32_t *cp)
{
    const unsigned char *s = (const unsigned char *)*cursor;
    if (s[0] == 0) return 0;

    uint32_t value;
    unsigned extra;
    if (s[0] < 0x80) {
        *cp = s[0];
        *cursor += 1;
        return 1;
    } else if ((s[0] & 0xE0) == 0xC0) {
        extra = 1;
        value = s[0] & 0x1F;
    } else if ((s[0] & 0xF0) == 0xE0) {
        extra = 2;
        value = s[0] & 0x0F;
    } else if ((s[0] & 0xF8) == 0xF0) {
        extra = 3;
        value = s[0] & 0x07;
    } else {
        *cp = 0xFFFD;
        *cursor += 1;
        return 1;
    }
    for (unsigned i = 1; i <= extra; ++i) {
        if ((s[i] & 0xC0) != 0x80) {
            *cp = 0xFFFD;
            *cursor += 1;
            return 1;
        }
        value = (value << 6) | (s[i] & 0x3F);
    }
    if (value < 0x80 || value > 0x10FFFF || (value >= 0xD800 && value <= 0xDFFF)) {
        *cp = 0xFFFD;
        *cursor += 1;
        return 1;
    }
    *cp = value;
    *cursor += extra + 1;
    return (int)(extra + 1);
}

static void run_build(text_run_t *run, const char *text)
{
    run->n = 0;
    run->width = 0;
    if (!text) return;

    const char *cursor = text;
    while (*cursor && run->n < RUN_CELLS) {
        uint32_t cp = 0;
        if (utf8_next(&cursor, &cp) <= 0) break;
        if (cp < 0x20 || cp == 0x7F) cp = ' ';
        const int width = cjk_font_width(cp);
        run->cp[run->n] = cp;
        run->w[run->n] = (uint8_t)width;
        run->glyph[run->n] = cjk_font_glyph(cp, NULL);
        run->width += width;
        ++run->n;
    }
    while (run->n > 0 && run->cp[run->n - 1] == ' ') {
        run->width -= run->w[--run->n];
    }
}

/* Drops whole words (then single cells) until the line fits. The weather
 * forecast loses whole days instead of being cut mid-number. */
static void run_fit(text_run_t *run, int max_px)
{
    while (run->n > 0 && run->width > max_px) {
        int cut = run->n - 1;
        while (cut > 0 && run->cp[cut - 1] != ' ') --cut;
        run->n = (uint8_t)cut;
        while (run->n > 0 && run->cp[run->n - 1] == ' ') --run->n;
        run->width = 0;
        for (int i = 0; i < run->n; ++i) run->width += run->w[i];
    }
}

static bool glyph_at(const text_run_t *run, int x0, int y0, int scale,
                     int x, int y)
{
    if (run->n == 0 || run->width <= 0) return false;
    if (x < x0 || x >= x0 + run->width * scale) return false;
    if (y < y0 || y >= y0 + FONT_H * scale) return false;

    const int lx = (x - x0) / scale;
    const int gy = (y - y0) / scale;
    int start = 0;
    for (int i = 0; i < run->n; ++i) {
        const int cell = run->w[i];
        if (lx < start + cell) {
            const int ox = lx - start;
            const uint8_t *glyph = run->glyph[i];
            if (!glyph) {
                /* Missing glyph: a hollow box keeps the line's rhythm. */
                return ox == 0 || ox == cell - 1 || gy == 0 || gy == FONT_H - 1;
            }
            if (cell == 8) {
                return ((glyph[gy] >> (7 - ox)) & 1) != 0;
            }
            const uint16_t row = (uint16_t)(glyph[gy * 2] |
                                            (glyph[gy * 2 + 1] << 8));
            return ((row >> (15 - ox)) & 1) != 0;
        }
        start += cell;
    }
    return false;
}

static int center_x(const text_run_t *run, int scale, int ui_w)
{
    const int x = (ui_w - run->width * scale) / 2;
    return x < 0 ? 0 : x;
}

static void copy_text(char *dst, size_t size, const char *src)
{
    size_t length = strlen(src);
    if (length >= size) length = size - 1;
    memcpy(dst, src, length);
    dst[length] = '\0';
}

/* Keeps multi-byte sequences intact; only ASCII control bytes are replaced. */
static void copy_utf8(char *dst, size_t size, const char *src)
{
    if (!src) {
        if (size) dst[0] = '\0';
        return;
    }
    size_t out = 0;
    for (const char *p = src; *p && out + 1 < size; ++p) {
        const unsigned char c = (unsigned char)*p;
        dst[out++] = (c < 0x20 || c == 0x7F) ? ' ' : (char)c;
    }
    dst[out] = '\0';
    while (out > 0 && dst[out - 1] == ' ') dst[--out] = '\0';
}

/* ---- Configuration ------------------------------------------------------- */

static void nvs_read_str(nvs_handle_t nvs, const char *key, char *dst, size_t size)
{
    size_t length = size;
    if (nvs_get_str(nvs, key, dst, &length) != ESP_OK) {
        dst[0] = '\0';
    }
}

static bool text_ok(const char *text, size_t max)
{
    if (!text) return false;
    if (strlen(text) > max) return false;

    const char *cursor = text;
    while (*cursor) {
        uint32_t cp = 0;
        const int used = utf8_next(&cursor, &cp);
        if (used <= 0) break;
        if (cp == 0xFFFD) return false;              /* malformed sequence */
        if (cp < 0x20 || cp == 0x7F) return false;   /* control characters */
        if (cp == '"' || cp == '\\') return false;   /* echoed by the JSON API */
    }
    return true;
}

bool content_config_note_ok(const char *text, size_t max)
{
    return text_ok(text, max);
}

esp_err_t content_config_get(content_config_t *out)
{
    if (!out) return ESP_ERR_INVALID_ARG;
    memset(out, 0, sizeof(*out));

    nvs_handle_t nvs;
    const esp_err_t err = nvs_open(CONTENT_NVS_NS, NVS_READONLY, &nvs);
    if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    if (err != ESP_OK) return err;

    nvs_read_str(nvs, CONTENT_KEY_NOTE0, out->note[0], sizeof(out->note[0]));
    nvs_read_str(nvs, CONTENT_KEY_NOTE1, out->note[1], sizeof(out->note[1]));
    nvs_read_str(nvs, CONTENT_KEY_DATE, out->countdown_date,
                 sizeof(out->countdown_date));
    nvs_read_str(nvs, CONTENT_KEY_LABEL, out->countdown_label,
                 sizeof(out->countdown_label));
    nvs_close(nvs);
    return ESP_OK;
}

esp_err_t content_config_set(const content_config_t *cfg)
{
    if (!cfg) return ESP_ERR_INVALID_ARG;
    for (int i = 0; i < CONTENT_NOTE_LINES; ++i) {
        if (!text_ok(cfg->note[i], CONTENT_NOTE_MAX)) return ESP_ERR_INVALID_ARG;
    }
    if (!text_ok(cfg->countdown_label, CONTENT_LABEL_MAX)) return ESP_ERR_INVALID_ARG;
    if (cfg->countdown_date[0] && !lunar_parse_date(cfg->countdown_date, NULL, NULL, NULL)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (strlen(cfg->countdown_date) > CONTENT_DATE_MAX) return ESP_ERR_INVALID_ARG;

    nvs_handle_t nvs;
    esp_err_t err = nvs_open(CONTENT_NVS_NS, NVS_READWRITE, &nvs);
    if (err != ESP_OK) return err;
    err = nvs_set_str(nvs, CONTENT_KEY_NOTE0, cfg->note[0]);
    if (err == ESP_OK) err = nvs_set_str(nvs, CONTENT_KEY_NOTE1, cfg->note[1]);
    if (err == ESP_OK) err = nvs_set_str(nvs, CONTENT_KEY_DATE, cfg->countdown_date);
    if (err == ESP_OK) err = nvs_set_str(nvs, CONTENT_KEY_LABEL, cfg->countdown_label);
    if (err == ESP_OK) err = nvs_commit(nvs);
    nvs_close(nvs);
    return err;
}

/* Keeps a forecast temperature inside the range the card can draw. */
static int8_t weather_temp_clamp(int value)
{
    if (value < -60) value = -60;
    if (value > 60) value = 60;
    return (int8_t)value;
}

void content_page_set_weather_lines(const char *main_line, const char *detail_line,
                                    const content_forecast_day_t *forecast,
                                    int forecast_count,
                                    content_weather_icon_t icon)
{
    char main_text[CONTENT_WEATHER_MAIN_MAX + 1];
    char detail_text[CONTENT_WEATHER_DETAIL_MAX + 1];
    copy_utf8(main_text, sizeof(main_text), main_line);
    copy_utf8(detail_text, sizeof(detail_text), detail_line);

    if (forecast_count < 0) forecast_count = 0;
    if (forecast_count > CONTENT_FORECAST_DAYS) forecast_count = CONTENT_FORECAST_DAYS;

    if (main_text[0] == '\0') {
        copy_text(s_weather_main, sizeof(s_weather_main), "天气 --");
        s_weather_detail[0] = '\0';
        s_forecast_count = 0;
        s_weather_icon = CONTENT_WEATHER_ICON_NONE;
        return;
    }
    copy_text(s_weather_main, sizeof(s_weather_main), main_text);
    copy_text(s_weather_detail, sizeof(s_weather_detail), detail_text);
    s_forecast_count = 0;
    for (int i = 0; i < forecast_count; ++i) {
        content_forecast_day_t *dst = &s_forecast[i];
        memset(dst, 0, sizeof(*dst));
        if (!forecast || !forecast[i].valid) continue;   /* keeps the column empty */
        copy_utf8(dst->label, sizeof(dst->label), forecast[i].label);
        dst->high_c = weather_temp_clamp(forecast[i].high_c);
        dst->low_c = weather_temp_clamp(forecast[i].low_c);
        dst->icon = forecast[i].icon < CONTENT_WEATHER_ICON_SUN ||
                            forecast[i].icon > CONTENT_WEATHER_ICON_HAZE
                        ? CONTENT_WEATHER_ICON_NONE
                        : forecast[i].icon;
        dst->valid = dst->label[0] != '\0';
    }
    s_forecast_count = forecast_count;
    s_weather_icon = icon;
}

void content_page_set_weather(const char *text)
{
    content_page_set_weather_lines(text, NULL, NULL, 0, CONTENT_WEATHER_ICON_NONE);
}

/* ---- Snapshot and fingerprint -------------------------------------------- */

static const char *const k_weekday[7] = {
    "周日", "周一", "周二", "周三", "周四", "周五", "周六",
};

static void snapshot_build(const content_config_t *cfg, bool with_status,
                           content_snapshot_t *snap)
{
    memset(snap, 0, sizeof(*snap));
    snap->with_status = with_status;
    /* Battery is part of the fingerprint only as a coarse bucket, so a 10 %
     * step (and the two warning thresholds) triggers one redraw on the next
     * maintenance wake instead of a refresh every minute. */
    const int soc = axp2101_battery_percent();
    snap->soc = soc >= 0 ? soc : -1;
    snap->low = snap->soc >= 0 && snap->soc < 15;
    snap->charge_me = snap->soc >= 0 && snap->soc < 8;
    for (int i = 0; i < CONTENT_NOTE_LINES; ++i) {
        copy_text(snap->note[i], sizeof(snap->note[i]), cfg->note[i]);
        snap->has_note[i] = snap->note[i][0] != '\0';
    }
    copy_text(snap->weather, sizeof(snap->weather), s_weather_main);
    copy_text(snap->weather_detail, sizeof(snap->weather_detail), s_weather_detail);
    snap->weather_icon = s_weather_icon;
    snap->forecast_count = s_forecast_count;
    for (int i = 0; i < CONTENT_FORECAST_DAYS; ++i) {
        snap->forecast[i] = s_forecast[i];
    }

    time_t now = time(NULL);
    struct tm local;
    if (now <= 0 || localtime_r(&now, &local) == NULL) {
        memset(&local, 0, sizeof(local));
        local.tm_year = 70;
        local.tm_mday = 1;
        local.tm_wday = 4;
    }
    const int year = local.tm_year + 1900;
    const int month = local.tm_mon + 1;
    const int day = local.tm_mday;

    char work[64];
    (void)snprintf(work, sizeof(work), "%04d-%02d-%02d", year, month, day);
    copy_text(snap->iso, sizeof(snap->iso), work);
    (void)snprintf(work, sizeof(work), "%02d/%02d", month, day);
    copy_text(snap->date, sizeof(snap->date), work);

    const int weekday = ((local.tm_wday % 7) + 7) % 7;
    copy_text(snap->weekday, sizeof(snap->weekday), k_weekday[weekday]);
    (void)snprintf(work, sizeof(work), "%04d 年", year);
    copy_text(snap->year, sizeof(snap->year), work);
    (void)snprintf(work, sizeof(work), "%02d:%02d 更新", local.tm_hour, local.tm_min);
    copy_text(snap->clock, sizeof(snap->clock), work);

    /* AP-only (no router link): keep the credentials on the page so a phone
     * can join without the old setup screen. Empty once STA is up. */
    if (wifi_mgr_is_ap_up() && !wifi_mgr_is_sta_up()) {
        char pass[40];
        if (netcfg_get_ap_password(pass, sizeof(pass)) == ESP_OK && pass[0]) {
            (void)snprintf(work, sizeof(work), "配网 %s / %s", WIFI_AP_SSID, pass);
            copy_text(snap->ap, sizeof(snap->ap), work);
        }
    }

    lunar_date_t lunar;
    char lunar_md[16];
    if (lunar_from_gregorian(year, month, day, &lunar) &&
        lunar_month_day_text(lunar.month, lunar.day, lunar.leap,
                             lunar_md, sizeof(lunar_md))) {
        snap->lunar_valid = true;
        (void)snprintf(work, sizeof(work), "农历%s", lunar_md);
        copy_text(snap->lunar, sizeof(snap->lunar), work);
    } else {
        copy_text(snap->lunar, sizeof(snap->lunar), "农历 --");
    }

    char term[24];
    if (lunar_solar_term_name(year, month, day, term, sizeof(term))) {
        /* Solar terms are ~15-day periods; show when the current one started
         * so "小雪" on 11/29 is not read as "today is the minor-snow day". */
        int start_month = month;
        int start_day = day;
        struct tm probe = local;
        for (int back = 1; back <= 16; ++back) {
            probe.tm_mday -= 1;
            probe.tm_hour = 12;
            probe.tm_min = 0;
            probe.tm_sec = 0;
            const time_t stamp = mktime(&probe);
            if (stamp == (time_t)-1) break;
            struct tm prev;
            char prev_term[24];
            if (localtime_r(&stamp, &prev) == NULL) break;
            if (!lunar_solar_term_name(prev.tm_year + 1900, prev.tm_mon + 1,
                                       prev.tm_mday, prev_term, sizeof(prev_term)) ||
                strcmp(prev_term, term) != 0) {
                break;
            }
            start_month = prev.tm_mon + 1;
            start_day = prev.tm_mday;
        }
        (void)snprintf(work, sizeof(work), "%s %02d/%02d起", term, start_month, start_day);
        copy_text(snap->term, sizeof(snap->term), work);
    } else {
        copy_text(snap->term, sizeof(snap->term), "节气 --");
    }

    int cd_year = 0, cd_month = 0, cd_day = 0;
    if (cfg->countdown_date[0] &&
        lunar_parse_date(cfg->countdown_date, &cd_year, &cd_month, &cd_day)) {
        const int days = lunar_days_until(cd_year, cd_month, cd_day);
        const char *label = cfg->countdown_label;
        snap->has_countdown = true;
        snap->days = days;
        if (days > 0) {
            if (label[0]) {
                (void)snprintf(work, sizeof(work), "距%s还有 %d 天", label, days);
            } else {
                (void)snprintf(work, sizeof(work), "还有 %d 天", days);
            }
        } else if (days == 0) {
            if (label[0]) {
                (void)snprintf(work, sizeof(work), "今天是%s", label);
            } else {
                copy_text(work, sizeof(work), "就是今天");
            }
        } else if (label[0]) {
            (void)snprintf(work, sizeof(work), "%s已过 %d 天", label, -days);
        } else {
            (void)snprintf(work, sizeof(work), "已过 %d 天", -days);
        }
        copy_text(snap->countdown, sizeof(snap->countdown), work);
    }
}

static uint32_t hash_str(uint32_t hash, const char *text)
{
    for (const char *p = text; p && *p; ++p) {
        hash = (hash ^ (uint8_t)*p) * 16777619U;
    }
    return hash;
}

static uint32_t hash_int(uint32_t hash, int value)
{
    char text[24];
    (void)snprintf(text, sizeof(text), "%d", value);
    return hash_str(hash, text);
}

static uint32_t snapshot_hash(const content_snapshot_t *snap)
{
    uint32_t hash = 2166136261U;
    hash = hash_str(hash, "content-v8");
    hash = hash_int(hash, snap->with_status ? 1 : 0);
    /* Coarse battery state only: one redraw per 10 % step, plus the exact
     * crossings of the 15 % (LOW) and 8 % (CHARGE ME) thresholds. */
    hash = hash_int(hash, snap->soc >= 0 ? snap->soc / 10 : -1);
    hash = hash_int(hash, snap->low ? 1 : 0);
    hash = hash_int(hash, snap->charge_me ? 1 : 0);
    hash = hash_str(hash, snap->iso);
    hash = hash_int(hash, snap->lunar_valid ? 1 : 0);
    hash = hash_str(hash, snap->lunar);
    hash = hash_str(hash, snap->term);
    hash = hash_int(hash, snap->has_countdown ? 1 : 0);
    hash = hash_int(hash, snap->days);
    hash = hash_str(hash, snap->countdown);
    hash = hash_str(hash, snap->note[0]);
    hash = hash_str(hash, snap->note[1]);
    hash = hash_str(hash, snap->weather);
    hash = hash_str(hash, snap->weather_detail);
    hash = hash_int(hash, (int)snap->weather_icon);
    hash = hash_int(hash, snap->forecast_count);
    for (int i = 0; i < snap->forecast_count; ++i) {
        const content_forecast_day_t *day = &snap->forecast[i];
        hash = hash_str(hash, day->label);
        hash = hash_int(hash, day->high_c);
        hash = hash_int(hash, day->low_c);
        hash = hash_int(hash, (int)day->icon);
    }
    /* AP credentials appear and disappear with the radio; not a daily change,
     * but the page must not keep stale credentials after STA comes up. */
    hash = hash_str(hash, snap->ap);
    return hash;
}

uint32_t content_page_fingerprint(bool with_status)
{
    content_config_t cfg;
    (void)content_config_get(&cfg);
    content_snapshot_t snap;
    snapshot_build(&cfg, with_status, &snap);
    return snapshot_hash(&snap);
}

/* ---- Weather icon -------------------------------------------------------- */

/* Every glyph is drawn procedurally inside a 64 x 64 design box and sampled
 * with nearest neighbour, so one set of shapes serves 64 px (portrait) and
 * 48 px (landscape) without a bitmap blob. The panel inks do the rest: the sun
 * is yellow, rain and snow blue, lightning red, cloud and fog black. */
#define ICON_BOX  64
#define ICON_UNIT 1000   /* ray directions/radii are fixed point x1000 */

static bool icon_disc(int x, int y, int cx, int cy, int r)
{
    const int dx = x - cx, dy = y - cy;
    return dx * dx + dy * dy <= r * r;
}

static bool icon_round_rect(int x, int y, int x0, int y0, int x1, int y1, int r)
{
    const int cx = x < x0 + r ? x0 + r : (x > x1 - r ? x1 - r : x);
    const int cy = y < y0 + r ? y0 + r : (y > y1 - r ? y1 - r : y);
    const int dx = x - cx, dy = y - cy;
    return dx * dx + dy * dy <= r * r;
}

/* Sun ray: `along` runs from inner to outer, `half` is half the thickness. */
static bool icon_ray(int x, int y, int cx, int cy, int ux, int uy,
                     int inner, int outer, int half)
{
    const int dx = x - cx, dy = y - cy;
    int perp = dx * uy - dy * ux;
    if (perp < 0) perp = -perp;
    const int along = dx * ux + dy * uy;
    return along >= inner * ICON_UNIT && along <= outer * ICON_UNIT &&
           perp <= half * ICON_UNIT;
}

/* Distance to a thick segment; float keeps the drop and bolt maths readable. */
static bool icon_segment(int x, int y, float x0, float y0, float x1, float y1,
                         float half)
{
    const float dx = x1 - x0, dy = y1 - y0;
    const float length = dx * dx + dy * dy;
    float t = length > 0.0f ? ((float)(x - x0) * dx + (float)(y - y0) * dy) / length
                            : 0.0f;
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;
    const float px = x0 + t * dx - (float)x;
    const float py = y0 + t * dy - (float)y;
    return px * px + py * py <= half * half;
}

static bool icon_cloud(int x, int y, int ox, int oy)
{
    x -= ox;
    y -= oy;
    return icon_round_rect(x, y, 10, 38, 55, 52, 6) ||
           icon_disc(x, y, 29, 30, 13) || icon_disc(x, y, 46, 36, 9);
}

/* Lightning: a thick zigzag, drawn before the cloud so the cloud hides its
 * root. */
static bool icon_bolt(int x, int y)
{
    return icon_segment(x, y, 42, 42, 31, 53, 2.2f) ||
           icon_segment(x, y, 31, 53, 39, 53, 2.2f) ||
           icon_segment(x, y, 39, 53, 30, 63, 2.2f);
}

static bool icon_snowflake(int x, int y, int cx, int cy)
{
    /* Three strokes through the centre: 0°, 60° and 120° (cos 60 = 0.5,
     * sin 60 = 0.866), half length 6.5. */
    static const float k_dx[3] = {6.5f, 3.25f, -3.25f};
    static const float k_dy[3] = {0.0f, 5.63f, 5.63f};
    for (int i = 0; i < 3; ++i) {
        if (icon_segment(x, y, (float)cx - k_dx[i], (float)cy - k_dy[i],
                         (float)cx + k_dx[i], (float)cy + k_dy[i], 1.3f)) {
            return true;
        }
    }
    return false;
}

/* Colour for one design-box point, or ICON_NONE_COLOR when it stays blank. */
#define ICON_NONE_COLOR 0xFF

static uint8_t icon_pixel(content_weather_icon_t kind, int x, int y)
{
    static const int ray_dir[8][2] = {
        {1000, 0}, {707, 707}, {0, 1000}, {-707, 707},
        {-1000, 0}, {-707, -707}, {0, -1000}, {707, -707},
    };

    switch (kind) {
    case CONTENT_WEATHER_ICON_SUN:
        if (icon_disc(x, y, 32, 32, 13)) return SCREEN_COLOR_YELLOW;
        for (int i = 0; i < 8; ++i) {
            if (icon_ray(x, y, 32, 32, ray_dir[i][0], ray_dir[i][1], 19, 28, 2)) {
                return SCREEN_COLOR_BLACK;
            }
        }
        break;
    case CONTENT_WEATHER_ICON_PARTLY:
        if (icon_disc(x, y, 22, 20, 10)) return SCREEN_COLOR_YELLOW;
        if (icon_cloud(x, y, 0, 0)) return SCREEN_COLOR_BLACK;
        break;
    case CONTENT_WEATHER_ICON_CLOUD:
        if (icon_cloud(x, y, 0, 0)) return SCREEN_COLOR_BLACK;
        break;
    case CONTENT_WEATHER_ICON_RAIN:
        if (icon_cloud(x, y, 0, -8)) return SCREEN_COLOR_BLACK;
        for (int i = 0; i < 3; ++i) {
            const float sx = 18.0f + 14.0f * (float)i;
            if (icon_segment(x, y, sx, 47, sx - 4, 61, 1.8f)) {
                return SCREEN_COLOR_BLUE;
            }
        }
        break;
    case CONTENT_WEATHER_ICON_THUNDER:
        if (icon_bolt(x, y)) return SCREEN_COLOR_RED;
        if (icon_cloud(x, y, 0, -8)) return SCREEN_COLOR_BLACK;
        break;
    case CONTENT_WEATHER_ICON_SNOW:
        if (icon_cloud(x, y, 0, -8)) return SCREEN_COLOR_BLACK;
        for (int i = 0; i < 3; ++i) {
            if (icon_snowflake(x, y, 18 + 14 * i, 54)) return SCREEN_COLOR_BLUE;
        }
        break;
    case CONTENT_WEATHER_ICON_HAZE:
        if (icon_cloud(x, y, 0, -8)) return SCREEN_COLOR_BLACK;
        if (x >= 14 && x <= 44 && y >= 46 && y <= 50) return SCREEN_COLOR_BLACK;
        if (x >= 24 && x <= 54 && y >= 55 && y <= 59) return SCREEN_COLOR_BLACK;
        break;
    default:
        break;
    }
    return ICON_NONE_COLOR;
}

/* Samples the design box into one on-page square: nearest neighbour, so a
 * 32 px forecast glyph is the same artwork at half size. */
static uint8_t icon_pixel_at(content_weather_icon_t kind, int size, int x, int y)
{
    if (kind == CONTENT_WEATHER_ICON_NONE || size <= 0 || x < 0 || x >= size ||
        y < 0 || y >= size) {
        return ICON_NONE_COLOR;
    }
    const int dx = ((2 * x + 1) * ICON_BOX) / (2 * size);
    const int dy = ((2 * y + 1) * ICON_BOX) / (2 * size);
    return icon_pixel(kind, dx, dy);
}

/* Absolute page coordinates in, icon-box coordinates out: the origin is
 * subtracted exactly once, here. Callers must not subtract it again. */
static uint8_t page_icon_pixel(int x, int y)
{
    const page_layout_t *l = &s_layout;
    return icon_pixel_at(l->icon, l->icon_size, x - l->icon_x, y - l->icon_y);
}

/* ---- Layout and pixel fill ----------------------------------------------- */

static void layout(const content_snapshot_t *snap, int ui_w, int ui_h)
{
    s_snap = *snap;
    memset(&s_layout, 0, sizeof(s_layout));

    page_layout_t *l = &s_layout;
    l->ui_w = ui_w;
    l->ui_h = ui_h;
    const bool compact = ui_h < ui_w;
    l->compact = compact;
    l->margin = compact ? 72 : ui_w * 15 / 100;

    run_build(&l->date, s_snap.date);
    run_build(&l->weekday, s_snap.weekday);
    run_build(&l->year, s_snap.year);
    run_build(&l->lunar, s_snap.lunar);
    run_build(&l->sep, " · ");
    run_build(&l->term, s_snap.term);
    run_build(&l->weather, s_snap.weather);
    run_build(&l->detail, s_snap.weather_detail);
    run_build(&l->updated, s_snap.clock);
    run_build(&l->count, s_snap.countdown);
    for (int i = 0; i < CONTENT_NOTE_LINES; ++i) {
        run_build(&l->note[i], s_snap.note[i]);
    }
    run_build(&l->charge, "请充电");

    /* Header: big numeric date on the left, weekday and year on the right. */
    l->date_y = compact ? 24 : 50;
    l->date_x = l->margin;
    l->weekday_y = compact ? 30 : 60;
    l->weekday_x = ui_w - l->margin - l->weekday.width * SCALE_LUNAR;
    l->year_y = compact ? 70 : 112;
    l->year_x = ui_w - l->margin - l->year.width * SCALE_BODY;

    /* Lunar date and solar term share one centred line. run_build() trims the
     * separator's trailing space, so one cell of right-hand gap is added by
     * hand. */
    l->lunar_y = compact ? 96 : 150;
    const int lunar_w = l->lunar.width + l->sep.width + 8 + l->term.width;
    l->lunar_x = (ui_w - lunar_w * SCALE_LUNAR) / 2;
    if (l->lunar_x < 0) l->lunar_x = 0;
    l->sep_x = l->lunar_x + l->lunar.width * SCALE_LUNAR;
    l->term_x = l->sep_x + (l->sep.width + 8) * SCALE_LUNAR;

    l->div_y = compact ? 140 : 208;
    l->rule_y = compact ? 424 : 610;

    /* Weather card. */
    l->box_x0 = ui_w / 2 - 208;
    l->box_x1 = ui_w / 2 + 208;
    l->box_y0 = compact ? 152 : 228;
    l->box_y1 = l->box_y0 + (compact ? 160 : 220);
    const int inner = (l->box_x1 - l->box_x0) - 24;

    run_fit(&l->detail, inner);
    run_fit(&l->forecast, inner);
    /* The hero line keeps the full 48 px size when it fits the card. Amap's
     * longest conditions (7 Chinese characters, e.g. 大暴雨到特大暴雨) are
     * 432 px wide and would cross the 416 px border, so step the line down a
     * size instead of truncating the text. 16 px is the floor: the formatted
     * line can never be wider than that inside the card. */
    l->icon = s_snap.weather_icon;
    l->icon_size = l->icon == CONTENT_WEATHER_ICON_NONE
                       ? 0
                       : (compact ? 48 : ICON_BOX);
    const int gap = l->icon_size ? (compact ? 10 : 18) : 0;
    l->weather_scale = SCALE_HERO;
    while (l->weather_scale > 1 &&
           l->weather.width * l->weather_scale + l->icon_size + gap > inner) {
        --l->weather_scale;
    }
    /* Icon and condition share one centred group, so the glyph always sits on
     * the line's optical centre instead of pushing the text off square. */
    const int group_w = l->icon_size + gap + l->weather.width * l->weather_scale;
    int group_x = (ui_w - group_w) / 2;
    if (group_x < 0) group_x = 0;
    l->icon_x = group_x;
    l->weather_x = group_x + l->icon_size + gap;
    l->weather_y = l->box_y0 + (compact ? 6 : 18) +
                   (SCALE_HERO - l->weather_scale) * FONT_H / 2;
    l->icon_y = l->weather_y + (FONT_H * l->weather_scale) / 2 - l->icon_size / 2;
    l->detail_x = center_x(&l->detail, SCALE_BODY, ui_w);
    l->detail_y = l->box_y0 + 62;
    if (compact) {
        /* Flat card (160 px): the forecast shrinks to one text line. */
        char line[96];
        line[0] = '\0';
        char work[24];
        for (int i = 0; i < s_snap.forecast_count; ++i) {
            const content_forecast_day_t *day = &s_snap.forecast[i];
            if (!day->valid) continue;
            if (line[0] != '\0') strlcat(line, "  ", sizeof(line));
            strlcat(line, day->label, sizeof(line));
            (void)snprintf(work, sizeof(work), " %d/%d", (int)day->high_c,
                           (int)day->low_c);
            strlcat(line, work, sizeof(line));
        }
        run_build(&l->forecast, line);
        run_fit(&l->forecast, inner);
        l->forecast_x = center_x(&l->forecast, SCALE_BODY, ui_w);
        l->forecast_y = l->box_y0 + 88;
        l->updated_x = center_x(&l->updated, SCALE_BODY, ui_w);
        l->updated_y = l->box_y0 + 130;
        l->footer_y = l->box_y0 + 176;
    } else {
        /* Portrait card (220 px): 今天 / 明天 / 后天 as three columns, each
         * label + glyph + high above low. The detail line and the clock share
         * one footer line, which is what keeps the block inside 220 px. */
        const int cols = s_snap.forecast_count;
        const int col_w = cols > 0 ? inner / cols : inner;
        l->fc_icon_size = cols > 0 ? 32 : 0;
        l->fc_label_y = l->box_y0 + 82;
        l->fc_icon_y = l->box_y0 + 104;
        l->fc_high_y = l->box_y0 + 140;
        l->fc_low_y = l->box_y0 + 158;
        char work[24];
        for (int i = 0; i < cols; ++i) {
            const content_forecast_day_t *day = &s_snap.forecast[i];
            if (!day->valid) continue;
            run_build(&l->fc_label[i], day->label);
            (void)snprintf(work, sizeof(work), "%d°", (int)day->high_c);
            run_build(&l->fc_high[i], work);
            (void)snprintf(work, sizeof(work), "%d°", (int)day->low_c);
            run_build(&l->fc_low[i], work);
            l->fc_icon[i] = day->icon;
            /* Symmetric centres: 110 / 240 / 370 px on the 480 px card. */
            const int cx = ui_w / 2 - (cols - 1) * col_w / 2 + i * col_w;
            l->fc_label_x[i] = cx - l->fc_label[i].width / 2;
            l->fc_high_x[i] = cx - l->fc_high[i].width / 2;
            l->fc_low_x[i] = cx - l->fc_low[i].width / 2;
            l->fc_icon_x[i] = cx - l->fc_icon_size / 2;
        }
        char footer[96];
        if (s_snap.weather_detail[0] != '\0') {
            (void)snprintf(footer, sizeof(footer), "%s · %s", s_snap.weather_detail,
                           s_snap.clock);
        } else {
            copy_text(footer, sizeof(footer), s_snap.clock);
        }
        run_build(&l->footer, footer);
        run_fit(&l->footer, inner);
        l->footer_x = center_x(&l->footer, SCALE_BODY, ui_w);
        l->footer_y = l->box_y0 + 192;
    }

    /* Countdown, notes, status. */
    run_fit(&l->count, ui_w - 2 * l->margin);
    l->count_y = compact ? 320 : 486;
    l->count_x = center_x(&l->count, SCALE_LUNAR, ui_w);

    /* Both note lines are centred on their own width, so a short line sits
     * under the middle of a long one instead of hanging off the left margin. */
    l->note_y[0] = compact ? 360 : 538;
    l->note_y[1] = compact ? 384 : 566;
    for (int i = 0; i < CONTENT_NOTE_LINES; ++i) {
        run_fit(&l->note[i], ui_w - 2 * l->margin);
        l->note_x[i] = center_x(&l->note[i], SCALE_BODY, ui_w);
    }

    char status[96];
    char work[32];
    const int soc = s_snap.soc;
    if (soc >= 0) {
        (void)snprintf(work, sizeof(work), "电量 %d%%", soc);
    } else {
        copy_text(work, sizeof(work), "电量 --");
    }
    copy_text(status, sizeof(status), work);
    if (axp2101_is_usb_connected()) {
        strlcat(status, " · USB", sizeof(status));
    }
    if (s_snap.with_status) {
        char ip[16];
        wifi_mgr_get_ip(ip, sizeof(ip));
        if (ip[0]) {
            strlcat(status, " · ", sizeof(status));
            strlcat(status, ip, sizeof(status));
        }
    }
    const power_mgr_config_t policy = power_mgr_config();
    if (policy.interval_min > 0) {
        (void)snprintf(work, sizeof(work), " · %u 分钟后唤醒", (unsigned)policy.interval_min);
        strlcat(status, work, sizeof(status));
    }
    run_build(&l->status, status);
    run_fit(&l->status, ui_w - 2 * l->margin);
    l->status_y = compact ? 412 : 636;
    l->status_x = center_x(&l->status, SCALE_BODY, ui_w);

    /* AP credentials: one small line under the status strip, empty when STA
     * is connected (or the radio is off). */
    run_build(&l->ap, s_snap.ap);
    run_fit(&l->ap, ui_w - 2 * l->margin);
    l->ap_y = compact ? 432 : 660;
    l->ap_x = center_x(&l->ap, SCALE_BODY, ui_w);

    l->charge_y = compact ? 452 : 684;
    l->charge_x = center_x(&l->charge, SCALE_BODY, ui_w);
}

static uint8_t page_pixel(int x, int y)
{
    const page_layout_t *l = &s_layout;
    const int right = l->ui_w - l->margin;

    if (y == l->div_y && x >= l->margin && x < right) {
        return SCREEN_COLOR_RED;
    }
    if (y == l->rule_y && x >= l->margin && x < right) {
        return SCREEN_COLOR_BLACK;
    }
    if (x >= l->box_x0 && x < l->box_x1 && y >= l->box_y0 && y < l->box_y1 &&
        (x < l->box_x0 + 3 || x >= l->box_x1 - 3 ||
         y < l->box_y0 + 3 || y >= l->box_y1 - 3)) {
        return SCREEN_COLOR_RED;
    }

    const uint8_t icon = page_icon_pixel(x, y);
    if (icon != ICON_NONE_COLOR) return icon;

    if (glyph_at(&l->date, l->date_x, l->date_y, SCALE_DATE, x, y)) {
        return SCREEN_COLOR_BLACK;
    }
    if (glyph_at(&l->weekday, l->weekday_x, l->weekday_y, SCALE_LUNAR, x, y)) {
        return SCREEN_COLOR_BLACK;
    }
    if (glyph_at(&l->year, l->year_x, l->year_y, SCALE_BODY, x, y)) {
        return SCREEN_COLOR_BLACK;
    }
    if (glyph_at(&l->lunar, l->lunar_x, l->lunar_y, SCALE_LUNAR, x, y)) {
        return SCREEN_COLOR_BLACK;
    }
    if (glyph_at(&l->sep, l->sep_x, l->lunar_y, SCALE_LUNAR, x, y)) {
        return SCREEN_COLOR_BLACK;
    }
    if (glyph_at(&l->term, l->term_x, l->lunar_y, SCALE_LUNAR, x, y)) {
        return SCREEN_COLOR_RED;
    }
    if (glyph_at(&l->weather, l->weather_x, l->weather_y, l->weather_scale, x, y)) {
        return SCREEN_COLOR_BLACK;
    }
    if (l->compact &&
        glyph_at(&l->detail, l->detail_x, l->detail_y, SCALE_BODY, x, y)) {
        return SCREEN_COLOR_BLACK;
    }
    if (l->compact) {
        /* Flat card: forecast and clock keep their own small lines. */
        if (glyph_at(&l->forecast, l->forecast_x, l->forecast_y, SCALE_BODY, x, y)) {
            return SCREEN_COLOR_BLACK;
        }
        if (glyph_at(&l->updated, l->updated_x, l->updated_y, SCALE_BODY, x, y)) {
            return SCREEN_COLOR_BLACK;
        }
    } else {
        /* Tall card: three forecast columns and the detail · clock footer. */
        for (int i = 0; i < CONTENT_FORECAST_DAYS; ++i) {
            if (!s_snap.forecast[i].valid) continue;
            const uint8_t day_icon = icon_pixel_at(l->fc_icon[i], l->fc_icon_size,
                                                   x - l->fc_icon_x[i],
                                                   y - l->fc_icon_y);
            if (day_icon != ICON_NONE_COLOR) return day_icon;
            if (glyph_at(&l->fc_label[i], l->fc_label_x[i], l->fc_label_y,
                         SCALE_BODY, x, y)) {
                return SCREEN_COLOR_BLACK;
            }
            if (glyph_at(&l->fc_high[i], l->fc_high_x[i], l->fc_high_y,
                         SCALE_BODY, x, y)) {
                return SCREEN_COLOR_BLACK;
            }
            if (glyph_at(&l->fc_low[i], l->fc_low_x[i], l->fc_low_y,
                         SCALE_BODY, x, y)) {
                return SCREEN_COLOR_BLACK;
            }
        }
        if (glyph_at(&l->footer, l->footer_x, l->footer_y, SCALE_BODY, x, y)) {
            return SCREEN_COLOR_BLACK;
        }
    }
    if (glyph_at(&l->count, l->count_x, l->count_y, SCALE_LUNAR, x, y)) {
        return SCREEN_COLOR_BLACK;
    }
    for (int i = 0; i < CONTENT_NOTE_LINES; ++i) {
        if (!s_snap.has_note[i]) continue;
        if (glyph_at(&l->note[i], l->note_x[i], l->note_y[i], SCALE_BODY, x, y)) {
            return SCREEN_COLOR_BLACK;
        }
    }
    if (glyph_at(&l->status, l->status_x, l->status_y, SCALE_BODY, x, y)) {
        /* A low pack paints the whole status strip red. */
        return s_snap.low ? SCREEN_COLOR_RED : SCREEN_COLOR_BLACK;
    }
    if (glyph_at(&l->ap, l->ap_x, l->ap_y, SCALE_BODY, x, y)) {
        return SCREEN_COLOR_BLACK;
    }
    if (s_snap.charge_me &&
        glyph_at(&l->charge, l->charge_x, l->charge_y, SCALE_BODY, x, y)) {
        return SCREEN_COLOR_RED;
    }
    return SCREEN_COLOR_WHITE;
}

/* Frame order: gate-major, byte row r holds panel y = 2r (high nibble) and
 * 2r+1 (low nibble). One 360-byte gate column is reused for the whole frame. */
static esp_err_t page_read(void *context, uint8_t *buffer, size_t capacity,
                           size_t *received)
{
    page_stream_t *stream = context;
    if (!buffer || !capacity || !received) return ESP_ERR_INVALID_ARG;
    size_t count = SCREEN_FRAME_BYTES - stream->sent;
    if (count > capacity) count = capacity;
    const int rows = SCREEN_HEIGHT / 2;
    for (size_t i = 0; i < count; ++i) {
        const size_t position = stream->sent + i;
        const int gate = (int)(position / (size_t)rows);
        const int row = (int)(position % (size_t)rows);
        if (gate != stream->gate) {
            stream->gate = gate;
            const int px = SCREEN_WIDTH - 1 - gate;
            for (int r = 0; r < rows; ++r) {
                int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
                screen_rotation_source_xy(stream->rotation, px, r * 2, &x0, &y0);
                screen_rotation_source_xy(stream->rotation, px, r * 2 + 1, &x1, &y1);
                const uint8_t high = page_pixel(x0, y0);
                const uint8_t low = page_pixel(x1, y1);
                stream->col[r] = (uint8_t)((high << 4) | low);
            }
        }
        buffer[i] = stream->col[row];
    }
    stream->sent += count;
    *received = count;
    return ESP_OK;
}

static bool content_redraw_cb(bool with_status);

static bool draw_snapshot(const content_snapshot_t *snap)
{
    const unsigned rotation = screen_rotation_get();
    int ui_w = 0, ui_h = 0;
    screen_rotation_size(rotation, &ui_w, &ui_h);
    layout(snap, ui_w, ui_h);

    s_stream.rotation = rotation;
    s_stream.gate = -1;
    s_stream.sent = 0;

    screen_rotation_set_content_redraw(content_redraw_cb);
    screen_rotation_note_external();
    const esp_err_t err = screen_driver_show_stream(page_read, &s_stream);
    if (err == ESP_OK) {
        screen_rotation_note_content();
    } else {
        ESP_LOGE(TAG, "refresh failed: %s", esp_err_to_name(err));
    }
    return err == ESP_OK;
}

/* ---- Persisted fingerprint ----------------------------------------------- */

static bool state_load(uint32_t *fingerprint, uint32_t *drawn_at)
{
    nvs_handle_t nvs;
    if (nvs_open(CONTENT_NVS_NS, NVS_READONLY, &nvs) != ESP_OK) return false;
    uint32_t fp = 0, at = 0;
    const esp_err_t fp_err = nvs_get_u32(nvs, CONTENT_KEY_FP, &fp);
    const esp_err_t at_err = nvs_get_u32(nvs, CONTENT_KEY_AT, &at);
    nvs_close(nvs);
    if (fp_err != ESP_OK) return false;
    if (fingerprint) *fingerprint = fp;
    if (drawn_at && at_err == ESP_OK) *drawn_at = at;
    return true;
}

static void state_save(uint32_t fingerprint)
{
    nvs_handle_t nvs;
    if (nvs_open(CONTENT_NVS_NS, NVS_READWRITE, &nvs) != ESP_OK) return;
    const uint32_t at = (uint32_t)time(NULL);
    esp_err_t err = nvs_set_u32(nvs, CONTENT_KEY_FP, fingerprint);
    if (err == ESP_OK) err = nvs_set_u32(nvs, CONTENT_KEY_AT, at);
    if (err == ESP_OK) err = nvs_commit(nvs);
    nvs_close(nvs);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "fingerprint save: %s", esp_err_to_name(err));
    }
}

/* ---- Public entry points ------------------------------------------------- */

bool content_page_show(bool with_status)
{
    content_config_t cfg;
    (void)content_config_get(&cfg);
    content_snapshot_t snap;
    snapshot_build(&cfg, with_status, &snap);
    const uint32_t fingerprint = snapshot_hash(&snap);

    uint32_t stored = 0;
    if (state_load(&stored, NULL) && stored == fingerprint) {
        __atomic_store_n(&s_refreshed, false, __ATOMIC_RELAXED);
        ESP_LOGI(TAG, "content unchanged fp=%08x", (unsigned)fingerprint);
        return false;
    }
    if (!draw_snapshot(&snap)) {
        __atomic_store_n(&s_refreshed, false, __ATOMIC_RELAXED);
        return false;
    }
    state_save(fingerprint);
    __atomic_store_n(&s_refreshed, true, __ATOMIC_RELAXED);
    ESP_LOGI(TAG, "content refreshed fp=%08x status=%d", (unsigned)fingerprint,
             (int)with_status);
    return true;
}

bool content_page_redraw(bool with_status)
{
    content_config_t cfg;
    (void)content_config_get(&cfg);
    content_snapshot_t snap;
    snapshot_build(&cfg, with_status, &snap);
    const uint32_t fingerprint = snapshot_hash(&snap);
    if (!draw_snapshot(&snap)) {
        __atomic_store_n(&s_refreshed, false, __ATOMIC_RELAXED);
        return false;
    }
    state_save(fingerprint);
    __atomic_store_n(&s_refreshed, true, __ATOMIC_RELAXED);
    ESP_LOGI(TAG, "content drawn fp=%08x status=%d", (unsigned)fingerprint,
             (int)with_status);
    return true;
}

bool content_page_needs_redraw(bool with_status)
{
    content_config_t cfg;
    (void)content_config_get(&cfg);
    content_snapshot_t snap;
    snapshot_build(&cfg, with_status, &snap);
    uint32_t stored = 0;
    if (!state_load(&stored, NULL)) return true;
    return stored != snapshot_hash(&snap);
}

static bool content_redraw_cb(bool with_status)
{
    return content_page_redraw(with_status);
}

void content_status_get(content_status_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    (void)state_load(&out->fingerprint, &out->drawn_at);
    out->refreshed = __atomic_load_n(&s_refreshed, __ATOMIC_RELAXED);
}
