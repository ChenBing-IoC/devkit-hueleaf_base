#ifndef WEATHER_H
#define WEATHER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#define WEATHER_LABEL_MAX        16
#define WEATHER_ADCODE_LEN       6
#define WEATHER_KEY_MAX          64
#define WEATHER_DAY_COUNT        4
#define WEATHER_TEXT_MAX         31   /* UTF-8 bytes of one condition string */
#define WEATHER_ERROR_MAX        24
/* One fetch round: the two Amap endpoints (current conditions and the 4-day
 * forecast) split this budget, so each HTTP request gets half of it and is
 * retried once on transport errors. Worst case is therefore roughly
 * 2 endpoints x 2 attempts x (timeout/2) + retry delays (~32 s at 15 s), which
 * still fits the 120 s maintenance session. */
#define WEATHER_FETCH_TIMEOUT_MS 15000

/* Persisted under NVS namespace "weather". The city is addressed by Amap
 * adcode (6 digits); `key` is the Amap Web-service key. Both are printable
 * ASCII, so NVS stores them without blobs. */
typedef struct {
    bool enabled;                             /* default true */
    char adcode[WEATHER_ADCODE_LEN + 1];      /* "110000" (Beijing) by default */
    char label[WEATHER_LABEL_MAX + 1];        /* printable ASCII, may be empty */
    char key[WEATHER_KEY_MAX + 1];            /* Amap key, may be empty */
} weather_config_t;

/* One forecast day. weekday is three uppercase letters (the formatter maps it
 * to 周一… and replaces days 0..2 with 今天/明天/后天). text is the Chinese
 * condition from Amap ("晴", "雷阵雨伴有冰雹", …). Struct layout is part of
 * the NVS blob, bump WEATHER_CACHE_VERSION when it changes. */
typedef struct {
    char weekday[4];
    int8_t max_c;
    int8_t min_c;
    char text[WEATHER_TEXT_MAX + 1];
    uint8_t valid;
} weather_day_t;

typedef struct {
    bool has_data;
    int16_t temp_x10;                         /* current temperature x 10 */
    char text[WEATHER_TEXT_MAX + 1];          /* current condition */
    int8_t today_max;
    int8_t today_min;
    uint8_t day_count;                        /* 0..WEATHER_DAY_COUNT */
    weather_day_t days[WEATHER_DAY_COUNT];
    uint32_t observed_at;                     /* Unix seconds, 0 = no clock */
    char last_error[WEATHER_ERROR_MAX + 1];   /* last failed fetch, "" = ok */
    uint32_t last_error_at;
} weather_cache_t;

/* Load config and cache from NVS once. Safe to call repeatedly; every getter
 * also lazily loads, so calling it early is only an optimisation. */
esp_err_t weather_init(void);

esp_err_t weather_config_get(weather_config_t *out);
/* Validates ranges, the adcode and the key, writes NVS, then updates the RAM
 * copy. An empty key is allowed (weather is simply not fetched until set). */
esp_err_t weather_config_set(const weather_config_t *cfg);
bool weather_label_ok(const char *text);
/* 6 digits, first digit non-zero. */
bool weather_adcode_ok(const char *text);
/* 8..64 ASCII letters/digits/'-'/'_'. */
bool weather_key_ok(const char *text);

/* HTTPS fetch from Amap (current conditions + 4-day forecast) and parse.
 * `timeout_ms` is one round for both endpoints: each HTTP request gets half of
 * it (with a floor for the TLS handshake). Updates the cache and NVS only on
 * success; on failure the old cache is kept and the error text is recorded.
 * Transport errors are retried once per request, so the call can take up to
 * ~2.3 x timeout_ms before it returns ESP_ERR_TIMEOUT. */
esp_err_t weather_fetch(uint32_t timeout_ms);

/* Same request with a single attempt: used when a button press must not wait
 * for a retry (the standby page is drawn straight afterwards). */
esp_err_t weather_fetch_once(uint32_t timeout_ms);

void weather_cache_get(weather_cache_t *out);
/* Seconds since observed_at, or -1 when unknown / clock unset. */
int weather_age_seconds(const weather_cache_t *cache);

/* Builds the three standby-page lines: "多云 18°", "最高 22° / 最低 11°"
 * and "今天 22/11  明天 20/11 ...". Without data: main "天气 --" and both
 * detail and forecast empty. UTF-8 throughout. */
void weather_format_lines(const weather_cache_t *cache,
                          char *main_line, size_t main_size,
                          char *detail_line, size_t detail_size,
                          char *forecast_line, size_t forecast_size);

/* Push the cached result into content_page_set_weather_lines(). */
void weather_publish_page(void);

#endif /* WEATHER_H */
