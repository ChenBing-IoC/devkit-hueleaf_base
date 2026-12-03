#include "weather.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/time.h>
#include <time.h>

#include "cJSON.h"
#include "content_page.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include "pcf8563.h"

static const char *TAG = "weather";

#define WEATHER_NVS_NS      "weather"
#define WEATHER_KEY_ENABLED "enabled"
#define WEATHER_KEY_ADCODE  "adcode"
#define WEATHER_KEY_LABEL   "label"
#define WEATHER_KEY_KEY     "key"
#define WEATHER_KEY_C_OK    "c_ok"
#define WEATHER_KEY_C_VER   "c_ver"
#define WEATHER_KEY_C_TEMP  "c_t"
#define WEATHER_KEY_C_TEXT  "c_txt"
#define WEATHER_KEY_C_TMAX  "c_max"
#define WEATHER_KEY_C_MIN   "c_min"
#define WEATHER_KEY_C_DAYS  "c_days"
#define WEATHER_KEY_C_ND    "c_nd"
#define WEATHER_KEY_C_OBS   "c_obs"
#define WEATHER_KEY_ERR     "err"
#define WEATHER_KEY_ERR_AT  "err_at"

#define WEATHER_CACHE_VERSION 2
#define WEATHER_BODY_BYTES    6144
#define WEATHER_FETCH_ATTEMPTS 2
#define WEATHER_TASK_STACK    8192
#define WEATHER_URL_BYTES     320
#define WEATHER_DEFAULT_ADCODE "110000" /* 110000 = Beijing */
#define WEATHER_HTTP_TIMEOUT_MIN_MS 2000
/* A timestamp below this cannot come from the RTC or SNTP; it is recorded as
 * "unknown" (0) instead of a meaningless 1970 value. */
#define WEATHER_TIME_VALID_MIN 1600000000U

#define WEATHER_API_HOST "restapi.amap.com"
/* The key and the adcode are validated ASCII digits/letters, so they need no
 * URL escaping. Only the extension word ("base" / "all") varies. */
#define WEATHER_URL_FMT \
    "https://" WEATHER_API_HOST \
    "/v3/weather/weatherInfo?key=%s&city=%s&extensions=%s"

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static weather_config_t s_cfg;
static weather_cache_t s_cache;
static bool s_loaded;

static const char *const k_weekday[7] = {
    "SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT",
};

/* ---- Config and cache storage -------------------------------------------- */

static uint32_t clock_now(void)
{
    const time_t now = time(NULL);
    if (now <= 0) return 0;
    return (uint32_t)now >= WEATHER_TIME_VALID_MIN ? (uint32_t)now : 0;
}

bool weather_label_ok(const char *text)
{
    if (text == NULL) return false;
    const size_t length = strlen(text);
    if (length > WEATHER_LABEL_MAX) return false;
    for (size_t i = 0; i < length; ++i) {
        const unsigned char c = (unsigned char)text[i];
        if (c < 0x20 || c > 0x7E || c == '"' || c == '\\') return false;
    }
    return true;
}

bool weather_adcode_ok(const char *text)
{
    if (text == NULL || strlen(text) != WEATHER_ADCODE_LEN) return false;
    if (text[0] == '0') return false;
    for (size_t i = 0; i < WEATHER_ADCODE_LEN; ++i) {
        if (text[i] < '0' || text[i] > '9') return false;
    }
    return true;
}

bool weather_key_ok(const char *text)
{
    if (text == NULL) return false;
    const size_t length = strlen(text);
    if (length < 8 || length > WEATHER_KEY_MAX) return false;
    for (size_t i = 0; i < length; ++i) {
        const char c = text[i];
        if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
            (c >= 'a' && c <= 'z') || c == '-' || c == '_') {
            continue;
        }
        return false;
    }
    return true;
}

static esp_err_t cache_load(weather_cache_t *cache)
{
    memset(cache, 0, sizeof(*cache));
    nvs_handle_t nvs;
    if (nvs_open(WEATHER_NVS_NS, NVS_READONLY, &nvs) != ESP_OK) return ESP_ERR_NOT_FOUND;

    uint8_t version = 0, ok = 0;
    if (nvs_get_u8(nvs, WEATHER_KEY_C_VER, &version) == ESP_OK &&
        version == WEATHER_CACHE_VERSION &&
        nvs_get_u8(nvs, WEATHER_KEY_C_OK, &ok) == ESP_OK && ok == 1) {
        int16_t i16 = 0;
        int8_t i8 = 0;
        if (nvs_get_i16(nvs, WEATHER_KEY_C_TEMP, &i16) == ESP_OK) cache->temp_x10 = i16;
        size_t text_size = sizeof(cache->text);
        if (nvs_get_str(nvs, WEATHER_KEY_C_TEXT, cache->text, &text_size) != ESP_OK) {
            cache->text[0] = '\0';
        }
        if (nvs_get_i8(nvs, WEATHER_KEY_C_TMAX, &i8) == ESP_OK) cache->today_max = i8;
        if (nvs_get_i8(nvs, WEATHER_KEY_C_MIN, &i8) == ESP_OK) cache->today_min = i8;
        size_t days = sizeof(cache->days);
        uint8_t count = 0;
        if (nvs_get_blob(nvs, WEATHER_KEY_C_DAYS, cache->days, &days) == ESP_OK &&
            days == sizeof(cache->days) &&
            nvs_get_u8(nvs, WEATHER_KEY_C_ND, &count) == ESP_OK) {
            cache->day_count = count <= WEATHER_DAY_COUNT ? count : WEATHER_DAY_COUNT;
            cache->has_data = true;
        }
        uint32_t at = 0;
        if (nvs_get_u32(nvs, WEATHER_KEY_C_OBS, &at) == ESP_OK) cache->observed_at = at;
    }

    size_t length = sizeof(cache->last_error);
    if (nvs_get_str(nvs, WEATHER_KEY_ERR, cache->last_error, &length) != ESP_OK) {
        cache->last_error[0] = '\0';
    } else {
        cache->last_error[WEATHER_ERROR_MAX] = '\0';
    }
    uint32_t err_at = 0;
    if (nvs_get_u32(nvs, WEATHER_KEY_ERR_AT, &err_at) == ESP_OK) cache->last_error_at = err_at;
    nvs_close(nvs);
    return ESP_OK;
}

esp_err_t weather_init(void)
{
    bool loaded = false;
    portENTER_CRITICAL(&s_lock);
    loaded = s_loaded;
    portEXIT_CRITICAL(&s_lock);
    if (loaded) return ESP_OK;

    weather_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.enabled = true;
    strlcpy(cfg.adcode, WEATHER_DEFAULT_ADCODE, sizeof(cfg.adcode));

    nvs_handle_t nvs;
    if (nvs_open(WEATHER_NVS_NS, NVS_READONLY, &nvs) == ESP_OK) {
        uint8_t enabled = 1;
        if (nvs_get_u8(nvs, WEATHER_KEY_ENABLED, &enabled) == ESP_OK) {
            cfg.enabled = enabled != 0;
        }
        size_t length = sizeof(cfg.adcode);
        if (nvs_get_str(nvs, WEATHER_KEY_ADCODE, cfg.adcode, &length) != ESP_OK ||
            !weather_adcode_ok(cfg.adcode)) {
            strlcpy(cfg.adcode, WEATHER_DEFAULT_ADCODE, sizeof(cfg.adcode));
        }
        length = sizeof(cfg.label);
        if (nvs_get_str(nvs, WEATHER_KEY_LABEL, cfg.label, &length) != ESP_OK) {
            cfg.label[0] = '\0';
        } else {
            cfg.label[WEATHER_LABEL_MAX] = '\0';
            if (!weather_label_ok(cfg.label)) cfg.label[0] = '\0';
        }
        length = sizeof(cfg.key);
        if (nvs_get_str(nvs, WEATHER_KEY_KEY, cfg.key, &length) != ESP_OK ||
            !weather_key_ok(cfg.key)) {
            cfg.key[0] = '\0';
        }
        nvs_close(nvs);
    }

    weather_cache_t cache;
    (void)cache_load(&cache);

    portENTER_CRITICAL(&s_lock);
    if (!s_loaded) {
        s_cfg = cfg;
        s_cache = cache;
        s_loaded = true;
    }
    portEXIT_CRITICAL(&s_lock);
    return ESP_OK;
}

esp_err_t weather_config_get(weather_config_t *out)
{
    if (out == NULL) return ESP_ERR_INVALID_ARG;
    (void)weather_init();
    portENTER_CRITICAL(&s_lock);
    *out = s_cfg;
    portEXIT_CRITICAL(&s_lock);
    return ESP_OK;
}

esp_err_t weather_config_set(const weather_config_t *cfg)
{
    if (cfg == NULL) return ESP_ERR_INVALID_ARG;
    if (!weather_adcode_ok(cfg->adcode)) return ESP_ERR_INVALID_ARG;
    if (cfg->key[0] != '\0' && !weather_key_ok(cfg->key)) return ESP_ERR_INVALID_ARG;
    if (!weather_label_ok(cfg->label)) return ESP_ERR_INVALID_ARG;
    (void)weather_init();

    nvs_handle_t nvs;
    esp_err_t err = nvs_open(WEATHER_NVS_NS, NVS_READWRITE, &nvs);
    if (err != ESP_OK) return err;
    err = nvs_set_u8(nvs, WEATHER_KEY_ENABLED, cfg->enabled ? 1 : 0);
    if (err == ESP_OK) err = nvs_set_str(nvs, WEATHER_KEY_ADCODE, cfg->adcode);
    if (err == ESP_OK) err = nvs_set_str(nvs, WEATHER_KEY_LABEL, cfg->label);
    if (err == ESP_OK) err = nvs_set_str(nvs, WEATHER_KEY_KEY, cfg->key);
    if (err == ESP_OK) err = nvs_commit(nvs);
    nvs_close(nvs);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "config save: %s", esp_err_to_name(err));
        return err;
    }

    portENTER_CRITICAL(&s_lock);
    s_cfg = *cfg;
    portEXIT_CRITICAL(&s_lock);
    ESP_LOGI(TAG, "config adcode=%s label=%s enabled=%d key=%s",
             cfg->adcode, cfg->label, (int)cfg->enabled,
             cfg->key[0] != '\0' ? "***" : "(none)");
    return ESP_OK;
}

void weather_cache_get(weather_cache_t *out)
{
    if (out == NULL) return;
    (void)weather_init();
    portENTER_CRITICAL(&s_lock);
    *out = s_cache;
    portEXIT_CRITICAL(&s_lock);
}

int weather_age_seconds(const weather_cache_t *cache)
{
    if (cache == NULL || !cache->has_data || cache->observed_at == 0) return -1;
    const uint32_t now = clock_now();
    if (now == 0) return -1;
    if (now < cache->observed_at) return 0;
    return (int)(now - cache->observed_at);
}

/* ---- Result persistence -------------------------------------------------- */

static void persist_error(const char *text, uint32_t at)
{
    nvs_handle_t nvs;
    if (nvs_open(WEATHER_NVS_NS, NVS_READWRITE, &nvs) == ESP_OK) {
        esp_err_t err = nvs_set_str(nvs, WEATHER_KEY_ERR, text);
        if (err == ESP_OK) err = nvs_set_u32(nvs, WEATHER_KEY_ERR_AT, at);
        if (err == ESP_OK) err = nvs_commit(nvs);
        nvs_close(nvs);
        if (err != ESP_OK) ESP_LOGW(TAG, "error save: %s", esp_err_to_name(err));
    }
}

/* Records a short failure label; the cache itself is left untouched. */
static esp_err_t set_error(const char *text)
{
    const uint32_t at = clock_now();
    (void)weather_init();
    portENTER_CRITICAL(&s_lock);
    strlcpy(s_cache.last_error, text, sizeof(s_cache.last_error));
    s_cache.last_error_at = at;
    portEXIT_CRITICAL(&s_lock);
    persist_error(text, at);
    ESP_LOGW(TAG, "fetch failed: %s", text);
    return ESP_FAIL;
}

static void persist_cache(const weather_cache_t *cache)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(WEATHER_NVS_NS, NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        err = nvs_set_u8(nvs, WEATHER_KEY_C_VER, WEATHER_CACHE_VERSION);
        if (err == ESP_OK) err = nvs_set_u8(nvs, WEATHER_KEY_C_OK, 1);
        if (err == ESP_OK) err = nvs_set_i16(nvs, WEATHER_KEY_C_TEMP, cache->temp_x10);
        if (err == ESP_OK) err = nvs_set_str(nvs, WEATHER_KEY_C_TEXT, cache->text);
        if (err == ESP_OK) err = nvs_set_i8(nvs, WEATHER_KEY_C_TMAX, cache->today_max);
        if (err == ESP_OK) err = nvs_set_i8(nvs, WEATHER_KEY_C_MIN, cache->today_min);
        if (err == ESP_OK) err = nvs_set_blob(nvs, WEATHER_KEY_C_DAYS, cache->days,
                                              sizeof(cache->days));
        if (err == ESP_OK) err = nvs_set_u8(nvs, WEATHER_KEY_C_ND, cache->day_count);
        if (err == ESP_OK) err = nvs_set_u32(nvs, WEATHER_KEY_C_OBS, cache->observed_at);
        if (err == ESP_OK) err = nvs_set_str(nvs, WEATHER_KEY_ERR, "");
        if (err == ESP_OK) err = nvs_set_u32(nvs, WEATHER_KEY_ERR_AT, 0);
        if (err == ESP_OK) err = nvs_commit(nvs);
        nvs_close(nvs);
    }
    if (err != ESP_OK) ESP_LOGW(TAG, "cache save: %s", esp_err_to_name(err));

    weather_cache_t result = *cache;
    result.has_data = true;
    result.last_error[0] = '\0';
    result.last_error_at = 0;
    portENTER_CRITICAL(&s_lock);
    s_cache = result;
    portEXIT_CRITICAL(&s_lock);
}

/* ---- Parsing ------------------------------------------------------------- */

/* Copies a short UTF-8 string without splitting a multi-byte character. */
static void copy_text(char *dst, size_t size, const char *src)
{
    size_t length = strlen(src);
    if (length >= size) length = size - 1;
    while (length > 0 && ((unsigned char)src[length] & 0xC0) == 0x80) --length;
    memcpy(dst, src, length);
    dst[length] = '\0';
}

static int8_t clamp_temp(long value)
{
    if (value < -60) value = -60;
    if (value > 60) value = 60;
    return (int8_t)value;
}

static void weekday_from_date(const char *date, char *dst, size_t size)
{
    int year = 0, month = 0, day = 0;
    if (date == NULL || sscanf(date, "%4d-%2d-%2d", &year, &month, &day) != 3) {
        strlcpy(dst, "---", size);
        return;
    }
    struct tm value;
    memset(&value, 0, sizeof(value));
    value.tm_year = year - 1900;
    value.tm_mon = month - 1;
    value.tm_mday = day;
    value.tm_hour = 12; /* noon avoids a DST edge shifting the weekday */
    if (mktime(&value) == (time_t)-1) {
        strlcpy(dst, "---", size);
        return;
    }
    strlcpy(dst, k_weekday[((value.tm_wday % 7) + 7) % 7], size);
}

/* Amap answers HTTP 200 with status "0" for key/quota/adcode errors. Turn the
 * infocode into a short label that fits WEATHER_ERROR_MAX. */
static bool amap_ok(const cJSON *root, char *error, size_t error_size)
{
    const cJSON *status = cJSON_GetObjectItemCaseSensitive(root, "status");
    if ((cJSON_IsString(status) && strcmp(status->valuestring, "1") == 0) ||
        (cJSON_IsNumber(status) && status->valueint == 1)) {
        return true;
    }

    const cJSON *infocode = cJSON_GetObjectItemCaseSensitive(root, "infocode");
    const long code = cJSON_IsString(infocode)
                          ? strtol(infocode->valuestring, NULL, 10)
                          : (cJSON_IsNumber(infocode) ? (long)infocode->valuedouble : 0);
    const char *label = NULL;
    switch (code) {
    case 10001: label = "key invalid"; break;
    case 10002: label = "service off"; break;
    case 10003: label = "quota"; break;
    case 10004: label = "too frequent"; break;
    case 10005: label = "ip blocked"; break;
    case 10006: label = "domain"; break;
    case 10007: label = "signature"; break;
    case 10009: label = "key type"; break;
    case 10010: label = "ip limited"; break;
    case 10011: label = "no permission"; break;
    case 10012: label = "key revoked"; break;
    case 20000: label = "bad params"; break;
    default: break;
    }
    if (label != NULL) {
        strlcpy(error, label, error_size);
    } else if (code > 0) {
        snprintf(error, error_size, "amap %ld", code);
    } else {
        strlcpy(error, "amap error", error_size);
    }
    return false;
}

/* Current conditions: lives[0].weather / .temperature. */
static bool parse_lives(const char *body, size_t length, weather_cache_t *out,
                        char *error, size_t error_size)
{
    cJSON *root = cJSON_ParseWithLength(body, length);
    if (root == NULL) {
        strlcpy(error, "parse", error_size);
        return false;
    }

    bool ok = false;
    if (amap_ok(root, error, error_size)) {
        const cJSON *lives = cJSON_GetObjectItemCaseSensitive(root, "lives");
        if (cJSON_IsArray(lives) && cJSON_GetArraySize(lives) > 0) {
            const cJSON *item = cJSON_GetArrayItem(lives, 0);
            const cJSON *weather = cJSON_GetObjectItemCaseSensitive(item, "weather");
            const cJSON *temperature = cJSON_GetObjectItemCaseSensitive(item, "temperature");
            if (cJSON_IsString(weather) &&
                (cJSON_IsString(temperature) || cJSON_IsNumber(temperature))) {
                copy_text(out->text, sizeof(out->text), weather->valuestring);
                const long value = cJSON_IsString(temperature)
                                       ? strtol(temperature->valuestring, NULL, 10)
                                       : (long)temperature->valuedouble;
                out->temp_x10 = (int16_t)(clamp_temp(value) * 10);
                ok = true;
            }
        }
        if (!ok) strlcpy(error, "parse", error_size);
    }
    cJSON_Delete(root);
    return ok;
}

/* 4-day forecast: forecasts[0].casts[]. daytemp is the daily high and
 * nighttemp the low; dayweather is the condition shown for that day. */
static bool parse_forecast(const char *body, size_t length, weather_cache_t *out,
                           char *error, size_t error_size)
{
    cJSON *root = cJSON_ParseWithLength(body, length);
    if (root == NULL) {
        strlcpy(error, "parse", error_size);
        return false;
    }

    bool ok = false;
    if (amap_ok(root, error, error_size)) {
        const cJSON *forecasts = cJSON_GetObjectItemCaseSensitive(root, "forecasts");
        if (cJSON_IsArray(forecasts) && cJSON_GetArraySize(forecasts) > 0) {
            const cJSON *casts = cJSON_GetObjectItemCaseSensitive(
                cJSON_GetArrayItem(forecasts, 0), "casts");
            if (cJSON_IsArray(casts)) {
                const int count = cJSON_GetArraySize(casts);
                int day = 0;
                for (int i = 0; i < count && day < WEATHER_DAY_COUNT; ++i) {
                    const cJSON *cast = cJSON_GetArrayItem(casts, i);
                    const cJSON *date = cJSON_GetObjectItemCaseSensitive(cast, "date");
                    const cJSON *weather = cJSON_GetObjectItemCaseSensitive(cast, "dayweather");
                    const cJSON *max = cJSON_GetObjectItemCaseSensitive(cast, "daytemp");
                    const cJSON *min = cJSON_GetObjectItemCaseSensitive(cast, "nighttemp");
                    const bool max_ok = cJSON_IsString(max) || cJSON_IsNumber(max);
                    const bool min_ok = cJSON_IsString(min) || cJSON_IsNumber(min);
                    if (!cJSON_IsString(date) || !cJSON_IsString(weather) ||
                        !max_ok || !min_ok) {
                        continue;
                    }
                    weather_day_t *entry = &out->days[day];
                    weekday_from_date(date->valuestring, entry->weekday,
                                      sizeof(entry->weekday));
                    copy_text(entry->text, sizeof(entry->text), weather->valuestring);
                    entry->max_c = clamp_temp(cJSON_IsString(max)
                                                  ? strtol(max->valuestring, NULL, 10)
                                                  : (long)max->valuedouble);
                    entry->min_c = clamp_temp(cJSON_IsString(min)
                                                  ? strtol(min->valuestring, NULL, 10)
                                                  : (long)min->valuedouble);
                    entry->valid = 1;
                    ++day;
                }
                out->day_count = (uint8_t)day;
                if (day > 0) {
                    out->today_max = out->days[0].max_c;
                    out->today_min = out->days[0].min_c;
                    ok = true;
                }
            }
        }
        if (!ok) strlcpy(error, "parse", error_size);
    }
    cJSON_Delete(root);
    return ok;
}

/* ---- HTTPS fetch --------------------------------------------------------- */

typedef struct {
    char *body;
    size_t used;
    size_t capacity;
    bool overflow;
    bool tcp_connected;   /* stage marker: connect succeeds, TLS may still fail */
} http_sink_t;

/* UTC days since 1970-01-01 (Howard Hinnant); the RTC code uses the same. */
static int64_t days_from_civil(int year, unsigned month, unsigned day)
{
    year -= month <= 2;
    const int era = (year >= 0 ? year : year - 399) / 400;
    const unsigned yoe = (unsigned)(year - era * 400);
    const unsigned doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (int64_t)era * 146097 + (int64_t)doe - 719468;
}

/* "Sat, 29 Nov 2026 09:50:00 GMT" -> epoch. The certificate is verified, so
 * the header is a trustworthy UTC source when UDP 123 is blocked. */
static bool parse_http_date(const char *text, time_t *out)
{
    static const char *const months = "JanFebMarAprMayJunJulAugSepOctNovDec";
    char mon[4] = {0};
    int day = 0, year = 0, hour = 0, min = 0, sec = 0;
    if (!text || sscanf(text, "%*3s, %d %3s %d %d:%d:%d",
                        &day, mon, &year, &hour, &min, &sec) != 6) {
        return false;
    }
    const char *found = strstr(months, mon);
    if (!found || year < 2024 || year > 2100 || day < 1 || day > 31 ||
        hour > 23 || min > 59 || sec > 60) {
        return false;
    }
    const int month = (int)((found - months) / 3 + 1);
    *out = (time_t)(days_from_civil(year, (unsigned)month, (unsigned)day) * 86400 +
                    hour * 3600 + min * 60 + sec);
    return true;
}

/* Keep the clock honest from any successful HTTPS response. Skipped when it
 * agrees with the current time, so a normal SNTP-synced boot writes nothing. */
static void apply_http_date(const char *text)
{
    time_t server = 0;
    if (!parse_http_date(text, &server) || server <= 0) return;
    const time_t now = time(NULL);
    const int64_t diff = (int64_t)server - (int64_t)now;
    if (now > 0 && diff <= 2 && diff >= -2) return;

    struct timeval tv = { .tv_sec = server, .tv_usec = 0 };
    if (settimeofday(&tv, NULL) != 0) {
        ESP_LOGW(TAG, "settimeofday failed");
        return;
    }
    const esp_err_t save = pcf8563_save_system_time();
    ESP_LOGI(TAG, "clock from HTTP Date %lld (was %lld), RTC write %s",
             (long long)server, (long long)now, esp_err_to_name(save));
}

static esp_err_t http_sink_event(esp_http_client_event_t *event)
{
    http_sink_t *sink = event->user_data;
    if (sink && event->event_id == HTTP_EVENT_ON_CONNECTED) {
        sink->tcp_connected = true;
        ESP_LOGI(TAG, "tcp connected");
        return ESP_OK;
    }
    if (event->event_id == HTTP_EVENT_ON_HEADER) {
        if (event->header_key && event->header_value &&
            strcasecmp(event->header_key, "Date") == 0) {
            apply_http_date(event->header_value);
        }
        return ESP_OK;
    }
    if (event->event_id != HTTP_EVENT_ON_DATA || sink == NULL ||
        event->data == NULL || event->data_len <= 0) {
        return ESP_OK;
    }
    if (sink->used + (size_t)event->data_len >= sink->capacity) {
        sink->overflow = true;
        return ESP_FAIL; /* aborts esp_http_client_perform() */
    }
    memcpy(sink->body + sink->used, event->data, (size_t)event->data_len);
    sink->used += (size_t)event->data_len;
    sink->body[sink->used] = '\0';
    return ESP_OK;
}

static void build_url(const weather_config_t *cfg, const char *extensions,
                      char *dst, size_t size)
{
    snprintf(dst, size, WEATHER_URL_FMT, cfg->key, cfg->adcode, extensions);
}

typedef struct {
    weather_config_t cfg;
    uint32_t timeout_ms;   /* per request (half of the caller's budget) */
    uint8_t attempts;
    SemaphoreHandle_t done;
    esp_err_t result;
} fetch_job_t;

/* One line per address: when the request times out this tells whether the
 * device resolved the same host as the phone (DNS) or got an unreachable
 * address (route / filtering). */
static void log_resolution(const char *host)
{
    struct addrinfo hints = {0};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo *res = NULL;
    const int err = getaddrinfo(host, "443", &hints, &res);
    if (err != 0 || res == NULL) {
        ESP_LOGW(TAG, "dns %s failed err=%d", host, err);
        if (res) freeaddrinfo(res);
        return;
    }
    for (const struct addrinfo *ai = res; ai != NULL; ai = ai->ai_next) {
        char text[48] = "?";
        if (ai->ai_family == AF_INET) {
            const struct sockaddr_in *v4 = (const struct sockaddr_in *)ai->ai_addr;
            (void)inet_ntop(AF_INET, &v4->sin_addr, text, sizeof(text));
        } else if (ai->ai_family == AF_INET6) {
            const struct sockaddr_in6 *v6 = (const struct sockaddr_in6 *)ai->ai_addr;
            (void)inet_ntop(AF_INET6, &v6->sin6_addr, text, sizeof(text));
        }
        ESP_LOGI(TAG, "dns %s -> %s (family %d)", host, text, ai->ai_family);
    }
    freeaddrinfo(res);
}

/* One esp_http_client request into `body`. On failure `error` carries the
 * short label stored in the cache. HTTP errors and an over-long body are not
 * retried; transport failures get a second chance when attempts > 1. */
static esp_err_t http_get(const char *url, uint32_t timeout_ms, uint8_t attempts,
                          char *body, size_t capacity, size_t *out_length,
                          char *error, size_t error_size)
{
    const http_sink_t blank_sink = {
        .body = body,
        .used = 0,
        .capacity = capacity,
        .overflow = false,
        .tcp_connected = false,
    };
    http_sink_t sink = blank_sink;
    esp_err_t perform_err = ESP_FAIL;
    int status = 0;

    const int tries = attempts > 0 ? attempts : 1;
    for (int attempt = 0; attempt < tries; ++attempt) {
        sink = blank_sink;
        body[0] = '\0';
        const esp_http_client_config_t config = {
            .url = url,
            .crt_bundle_attach = esp_crt_bundle_attach,
            .event_handler = http_sink_event,
            .user_data = &sink,
            .timeout_ms = (int)timeout_ms,
            .disable_auto_redirect = false,
            .max_redirection_count = 3,
            .keep_alive_enable = false,
        };
        esp_http_client_handle_t client = esp_http_client_init(&config);
        if (client == NULL) {
            strlcpy(error, "no memory", error_size);
            return ESP_ERR_NO_MEM;
        }
        perform_err = esp_http_client_perform(client);
        status = esp_http_client_get_status_code(client);
        esp_http_client_cleanup(client);
        if (perform_err == ESP_OK) break;
        ESP_LOGW(TAG, "perform %s status=%d tcp=%d attempt=%d/%d",
                 esp_err_to_name(perform_err), status, (int)sink.tcp_connected,
                 attempt + 1, tries);
        if (sink.overflow) break;
        if (attempt + 1 < tries) vTaskDelay(pdMS_TO_TICKS(800));
    }

    if (perform_err != ESP_OK) {
        strlcpy(error, sink.overflow ? "body too big" : "net error", error_size);
        return ESP_FAIL;
    }
    if (status != 200) {
        snprintf(error, error_size, "http %d", status);
        return ESP_FAIL;
    }
    if (sink.overflow) {
        strlcpy(error, "body too big", error_size);
        return ESP_FAIL;
    }
    *out_length = sink.used;
    return ESP_OK;
}

static esp_err_t fetch_lives(const fetch_job_t *job, char *body,
                             weather_cache_t *out, char *error, size_t error_size)
{
    char url[WEATHER_URL_BYTES];
    build_url(&job->cfg, "base", url, sizeof(url));
    size_t length = 0;
    const esp_err_t err = http_get(url, job->timeout_ms, job->attempts, body,
                                   WEATHER_BODY_BYTES, &length, error, error_size);
    if (err != ESP_OK) return err;
    /* Length only: the raw JSON (which never contains the key) is not printed. */
    ESP_LOGI(TAG, "lives response %u bytes", (unsigned)length);
    return parse_lives(body, length, out, error, error_size) ? ESP_OK : ESP_FAIL;
}

static esp_err_t fetch_forecast(const fetch_job_t *job, char *body,
                                weather_cache_t *out, char *error, size_t error_size)
{
    char url[WEATHER_URL_BYTES];
    build_url(&job->cfg, "all", url, sizeof(url));
    size_t length = 0;
    const esp_err_t err = http_get(url, job->timeout_ms, job->attempts, body,
                                   WEATHER_BODY_BYTES, &length, error, error_size);
    if (err != ESP_OK) return err;
    ESP_LOGI(TAG, "forecast response %u bytes", (unsigned)length);
    return parse_forecast(body, length, out, error, error_size) ? ESP_OK : ESP_FAIL;
}

static void fetch_task(void *argument)
{
    fetch_job_t *job = argument;
    weather_cache_t parsed;
    memset(&parsed, 0, sizeof(parsed));
    char error[WEATHER_ERROR_MAX + 1];
    error[0] = '\0';

    ESP_LOGI(TAG, "fetch adcode=%s timeout=%u attempts=%u clock=%lld",
             job->cfg.adcode, (unsigned)job->timeout_ms, (unsigned)job->attempts,
             (long long)time(NULL));
    log_resolution(WEATHER_API_HOST);

    char *body = malloc(WEATHER_BODY_BYTES);
    esp_err_t err = ESP_ERR_NO_MEM;
    if (body == NULL) {
        strlcpy(error, "no memory", sizeof(error));
    } else {
        err = fetch_lives(job, body, &parsed, error, sizeof(error));
        if (err == ESP_OK) {
            err = fetch_forecast(job, body, &parsed, error, sizeof(error));
        }
        free(body);
    }

    if (err == ESP_OK) {
        parsed.observed_at = clock_now();
        persist_cache(&parsed);
        ESP_LOGI(TAG, "cached temp=%d text=%s days=%u obs=%u",
                 (int)parsed.temp_x10 / 10, parsed.text,
                 (unsigned)parsed.day_count, (unsigned)parsed.observed_at);
        job->result = ESP_OK;
    } else {
        if (error[0] == '\0') strlcpy(error, "net error", sizeof(error));
        job->result = set_error(error);
    }

    xSemaphoreGive(job->done);
    vTaskDelete(NULL);
}

static esp_err_t weather_fetch_impl(uint32_t timeout_ms, uint8_t attempts)
{
    (void)weather_init();
    weather_config_t cfg;
    weather_config_get(&cfg);
    if (!cfg.enabled) return ESP_ERR_INVALID_STATE;
    if (!weather_adcode_ok(cfg.adcode)) return set_error("adcode");
    if (!weather_key_ok(cfg.key)) return set_error("no key");
    if (timeout_ms == 0) timeout_ms = WEATHER_FETCH_TIMEOUT_MS;
    if (attempts == 0) attempts = 1;

    fetch_job_t *job = calloc(1, sizeof(*job));
    if (job == NULL) return ESP_ERR_NO_MEM;
    job->cfg = cfg;
    /* The caller's timeout is one round for both endpoints: each request gets
     * half of it, floored so a short budget still allows a TLS handshake. */
    uint32_t per_request_ms = timeout_ms / 2;
    if (per_request_ms < WEATHER_HTTP_TIMEOUT_MIN_MS) {
        per_request_ms = WEATHER_HTTP_TIMEOUT_MIN_MS;
    }
    job->timeout_ms = per_request_ms;
    job->attempts = attempts;
    job->done = xSemaphoreCreateBinary();
    if (job->done == NULL) {
        free(job);
        return ESP_ERR_NO_MEM;
    }
    /* The TLS handshake needs more stack than the maintenance (app_main) and
     * job tasks can spare, so the request runs in its own short-lived task. */
    if (xTaskCreate(fetch_task, "weather", WEATHER_TASK_STACK, job, 5, NULL) != pdPASS) {
        vSemaphoreDelete(job->done);
        free(job);
        return set_error("no memory");
    }

    /* Both endpoints, each with `attempts` tries, plus the 800 ms retry delay
     * between attempts; 3 s of margin covers DNS, the TLS handshakes and the
     * task start. Derived from the effective per-request timeout so a floored
     * budget cannot time out before the worker does. */
    const uint32_t budget_ms = 2u * (uint32_t)attempts * per_request_ms +
                               (attempts > 1 ? 2u * (uint32_t)(attempts - 1) * 800u : 0u) +
                               3000u;
    const TickType_t wait = pdMS_TO_TICKS(budget_ms);
    if (xSemaphoreTake(job->done, wait) != pdTRUE) {
        /* Every attempt and the retry delay fit this budget, so this only
         * happens when the network stack itself is wedged. The worker still
         * owns job; leave it allocated instead of freeing memory it writes. */
        ESP_LOGW(TAG, "fetch overran %u ms", (unsigned)budget_ms);
        return ESP_ERR_TIMEOUT;
    }
    const esp_err_t result = job->result;
    vSemaphoreDelete(job->done);
    free(job);
    return result;
}

esp_err_t weather_fetch(uint32_t timeout_ms)
{
    return weather_fetch_impl(timeout_ms, WEATHER_FETCH_ATTEMPTS);
}

esp_err_t weather_fetch_once(uint32_t timeout_ms)
{
    return weather_fetch_impl(timeout_ms, 1);
}

/* ---- Formatting for content_page ----------------------------------------- */

/* "MON" -> "周一"; day 0..2 are replaced by 今天/明天/后天 before this runs. */
static const char *weekday_zh(const char *name)
{
    static const char *const k_week[7] = {"周日", "周一", "周二", "周三",
                                          "周四", "周五", "周六"};
    static const char *const k_en[7] = {"SUN", "MON", "TUE", "WED",
                                        "THU", "FRI", "SAT"};
    if (name) {
        for (int i = 0; i < 7; ++i) {
            if (strncmp(name, k_en[i], 3) == 0) return k_week[i];
        }
    }
    return "周--";
}

static void append_int(char *dst, size_t size, int value)
{
    char text[16];
    snprintf(text, sizeof(text), "%d", value);
    strlcat(dst, text, size);
}

/* Amap composes condition names ("雷阵雨伴有冰雹", "大雨到暴雨", "雨夹雪"), so
 * the glyph is chosen by substring rather than an exact table. Order matters:
 * a thunderstorm with hail is thunder, sleet is snow, "晴间多云" is partly. */
static content_weather_icon_t icon_for_condition(const char *text)
{
    if (text == NULL || text[0] == '\0') return CONTENT_WEATHER_ICON_NONE;
    if (strstr(text, "雷") != NULL) return CONTENT_WEATHER_ICON_THUNDER;
    if (strstr(text, "雪") != NULL) return CONTENT_WEATHER_ICON_SNOW;
    if (strstr(text, "雨") != NULL) return CONTENT_WEATHER_ICON_RAIN;
    if (strstr(text, "雾") != NULL || strstr(text, "霾") != NULL ||
        strstr(text, "沙") != NULL || strstr(text, "尘") != NULL ||
        strstr(text, "风") != NULL) {
        return CONTENT_WEATHER_ICON_HAZE;
    }
    if (strstr(text, "晴") != NULL) {
        return strstr(text, "云") != NULL ? CONTENT_WEATHER_ICON_PARTLY
                                          : CONTENT_WEATHER_ICON_SUN;
    }
    if (strstr(text, "云") != NULL) return CONTENT_WEATHER_ICON_PARTLY;
    return CONTENT_WEATHER_ICON_CLOUD;   /* 阴 and anything unmapped */
}

/* "晴 12°" — Chinese order: condition first, then the temperature. */
static void format_main(const weather_cache_t *cache, char *dst, size_t size)
{
    if (dst == NULL || size == 0) return;
    if (cache == NULL || !cache->has_data) {
        strlcpy(dst, "天气 --", size);
        return;
    }
    const int temperature = (cache->temp_x10 >= 0)
                                ? (cache->temp_x10 + 5) / 10
                                : (cache->temp_x10 - 5) / 10;
    strlcpy(dst, cache->text[0] != '\0' ? cache->text : "天气", size);
    strlcat(dst, " ", size);
    append_int(dst, size, temperature);
    strlcat(dst, "°", size);
}

/* "最高 22° / 最低 11°" */
static void format_detail(const weather_cache_t *cache, char *dst, size_t size)
{
    if (dst == NULL || size == 0) return;
    dst[0] = '\0';
    if (cache == NULL || !cache->has_data) return;
    strlcpy(dst, "最高 ", size);
    append_int(dst, size, cache->today_max);
    strlcat(dst, "° / 最低 ", size);
    append_int(dst, size, cache->today_min);
    strlcat(dst, "°", size);
}

/* Structured forecast for the page: each day gets a short label, the high/low
 * pair and the condition glyph, so the renderer can lay it out as columns. */
static int format_days(const weather_cache_t *cache, content_forecast_day_t *days,
                       int max_days)
{
    static const char *const k_day[3] = {"今天", "明天", "后天"};
    if (days == NULL || max_days <= 0) return 0;
    memset(days, 0, (size_t)max_days * sizeof(*days));
    if (cache == NULL || !cache->has_data) return 0;

    int count = 0;
    for (int i = 0; i < cache->day_count && i < WEATHER_DAY_COUNT &&
                    count < max_days; ++i) {
        const weather_day_t *src = &cache->days[i];
        if (!src->valid) continue;
        content_forecast_day_t *dst = &days[count++];
        strlcpy(dst->label, i < 3 ? k_day[i] : weekday_zh(src->weekday),
                sizeof(dst->label));
        dst->high_c = src->max_c;
        dst->low_c = src->min_c;
        dst->icon = icon_for_condition(src->text);
        dst->valid = true;
    }
    return count;
}

void weather_publish_page(void)
{
    weather_cache_t cache;
    weather_cache_get(&cache);
    char main_line[40];
    char detail_line[64];
    content_forecast_day_t days[CONTENT_FORECAST_DAYS];
    format_main(&cache, main_line, sizeof(main_line));
    format_detail(&cache, detail_line, sizeof(detail_line));
    const int day_count = format_days(&cache, days, CONTENT_FORECAST_DAYS);
    content_page_set_weather_lines(main_line, detail_line, days, day_count,
                                   cache.has_data ? icon_for_condition(cache.text)
                                                  : CONTENT_WEATHER_ICON_NONE);
}
