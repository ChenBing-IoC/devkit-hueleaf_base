#include "board.h"
#include "content_page.h"
#include "axp2101.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "nfc_driver.h"
#include "pcf8563.h"
#include "msa321.h"
#include "imu_app.h"
#include "netcfg.h"
#include "pin_map.h"
#include "power_mgr.h"
#include "screen_driver.h"
#include "screen_ui.h"
#include "screen_rotation.h"
#include "tf_card.h"
#include "weather.h"
#include "web_server.h"
#include "wifi_mgr.h"

static const char *TAG = "main";
static TaskHandle_t s_screen_task;
/* Set when the AP password changed from the web page: the next screen pass
 * must show the setup text, otherwise the user sees a panel that no longer
 * matches the password they just set. */
static bool s_force_setup;
static bool s_factory_reset;
/* A cold boot opens on the information page; a deep-sleep wake resumes the
 * page that was left on the glass (see screen_rotation_last_page()). */
static bool s_boot_content;
/* Boot sync/page handshake: one SNTP+weather pass per boot, one page request. */
static bool s_boot_sync_started;
static bool s_boot_page_requested;

#define SCREEN_EVENT_NETWORK  (1u << 0)
#define SCREEN_EVENT_PMIC_IRQ (1u << 1)
#define SCREEN_EVENT_CLOCK    (1u << 2)
#define SCREEN_EVENT_SHOW_PAGE (1u << 3)

/* Cached weather younger than this is reused when the page is requested. */
#define PAGE_WEATHER_MAX_AGE_S 1800

static void show_content_page(bool refresh_weather);
static void request_content_page(void);

static void IRAM_ATTR pmic_irq_handler(void *arg)
{
    BaseType_t woken = pdFALSE;
    xTaskNotifyFromISR((TaskHandle_t)arg, SCREEN_EVENT_PMIC_IRQ, eSetBits, &woken);
    if (woken) {
        portYIELD_FROM_ISR();
    }
}

static esp_err_t setup_pmic_irq(void)
{
    esp_err_t err = gpio_install_isr_service(0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }
    err = gpio_set_intr_type(pmic_irq, GPIO_INTR_NEGEDGE);
    if (err != ESP_OK) return err;
    err = gpio_isr_handler_add(pmic_irq, pmic_irq_handler, xTaskGetCurrentTaskHandle());
    if (err != ESP_OK) return err;
    err = axp2101_pwron_init();
    if (err != ESP_OK) {
        (void)gpio_isr_handler_remove(pmic_irq);
        return err;
    }
    /* Service a latched event even if IRQ was already low before registration. */
    if (gpio_get_level(pmic_irq) == 0) {
        xTaskNotify(xTaskGetCurrentTaskHandle(), SCREEN_EVENT_PMIC_IRQ, eSetBits);
    }
    ESP_LOGI(TAG, "AXP2101 IRQ on GPIO%d, falling edge", (int)pmic_irq);
    return ESP_OK;
}

static void network_strip(char *dst, size_t size)
{
    char ip[16];
    if (!dst || size == 0) return;
    wifi_mgr_get_ip(ip, sizeof(ip));
    if (ip[0] == '\0') {
        dst[0] = '\0';   /* no address yet: no strip rather than "AP " */
        return;
    }
    snprintf(dst, size, "%s %s", wifi_mgr_is_sta_up() ? "STA" : "AP", ip);
}

static void show_network_page(bool force_setup)
{
    char url[48], strip[24], ap_pass[64];
    wifi_mgr_service_url(url, sizeof(url));
    (void)netcfg_get_ap_password(ap_pass, sizeof(ap_pass));
    screen_rotation_lock();
    /* A deliberately blanked panel stays blank until the next key press. */
    if (screen_rotation_hidden()) {
        screen_rotation_unlock();
        return;
    }
    /* The standby page is the default screen whether or not a router is
     * reachable: in AP-only mode it carries the SSID/password line, so the
     * old provisioning screen is only needed when the credentials just
     * changed (force_setup). */
    if (!force_setup) {
        /* A cold boot opens on the standby page; a wake resumes whatever the
         * viewer left on the glass. Both draw their own status/address, so no
         * driver overlay is needed. */
        const bool boot_page = s_boot_content;
        s_boot_content = false;
        if (boot_page || screen_rotation_last_page() == SCREEN_PAGE_CONTENT) {
            const bool drawn = content_page_redraw(true);
            screen_rotation_unlock();
            if (!drawn) ESP_LOGW(TAG, "content page + address failed");
            return;
        }
        if (screen_rotation_has_images()) {
            network_strip(strip, sizeof(strip));
            screen_rotation_set_overlay(strip);
            esp_err_t err = screen_rotation_show_image();
            screen_rotation_unlock();
            if (err != ESP_OK) ESP_LOGW(TAG, "picture + address: %s", esp_err_to_name(err));
            return;
        }
        /* The remembered picture is gone (cache erased): fall back to the page. */
        const bool drawn = content_page_redraw(true);
        screen_rotation_unlock();
        if (!drawn) ESP_LOGW(TAG, "content fallback failed");
        return;
    }
    /* Password changed or factory reset: the credentials must be on the glass
     * before the user leaves the page. */
    screen_rotation_set_overlay(NULL);
    ESP_LOGI(TAG, "setup text %s", url);
    esp_err_t err = screen_ui_show_setup(url, WIFI_AP_SSID, ap_pass);
    screen_rotation_unlock();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "network page failed: %s", esp_err_to_name(err));
    }
}

static void screen_task(void *arg)
{
    (void)arg;

    const esp_err_t pwron_err = setup_pmic_irq();
    if (pwron_err != ESP_OK) {
        ESP_LOGE(TAG, "PWRON init failed: %s", esp_err_to_name(pwron_err));
    }
    while (1) {
        uint32_t events = 0;
        xTaskNotifyWait(0, UINT32_MAX, &events, portMAX_DELAY);
        bool pressed = false;
        /* GPIO ISR only notifies; I2C and display work run here, never in the ISR. */
        if (pwron_err == ESP_OK && (events & SCREEN_EVENT_PMIC_IRQ) && !power_mgr_low_power()) {
            esp_err_t err = axp2101_take_pwron_short_press(&pressed);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "PWRON read failed: %s", esp_err_to_name(err));
                vTaskDelay(pdMS_TO_TICKS(1000));
                xTaskNotify(xTaskGetCurrentTaskHandle(), SCREEN_EVENT_PMIC_IRQ, eSetBits);
            } else if (gpio_get_level(pmic_irq) == 0) {
                /* A new source may have latched while the previous snapshot was acknowledged. */
                vTaskDelay(pdMS_TO_TICKS(10));
                xTaskNotify(xTaskGetCurrentTaskHandle(), SCREEN_EVENT_PMIC_IRQ, eSetBits);
            }
        }
        if (pressed) {
            power_mgr_note_activity();
            /* Preserve the source for the next short press. */
            for (;;) {
                while (web_server_screen_busy()) vTaskDelay(pdMS_TO_TICKS(25));
                screen_rotation_lock();
                if (!web_server_screen_busy()) break;
                screen_rotation_unlock();
            }
            esp_err_t err = screen_rotation_toggle_blank();
            bool hidden = screen_rotation_hidden();
            const bool shows_image = screen_rotation_shows_image();
            screen_rotation_unlock();
            if (err == ESP_OK) {
                ESP_LOGI(TAG, "PWRON screen %s", hidden ? "white (source retained)" : "image restored");
                /* Unblanking after a sleep may find no strip stored yet; the
                 * network page adds it (and is a no-op when already there). */
                if (!hidden && shows_image) show_network_page(s_force_setup);
            } else {
                ESP_LOGE(TAG, "PWRON toggle failed: %s", esp_err_to_name(err));
            }
        }
        /* Handle every pending bit, not just the first: a wake that brings the
         * link up while a button press is queued sets NETWORK and SHOW_PAGE
         * together, and an else-if chain silently dropped the page request. */
        if (events & SCREEN_EVENT_NETWORK) {
            show_network_page(s_force_setup);
            s_force_setup = false;
        }
        if (events & SCREEN_EVENT_CLOCK) {
            /* SNTP corrected the clock after the page was drawn (a board
             * without an RTC cell boots on the firmware build time): refresh
             * only when the date/lunar/term fingerprint actually changed. */
            for (;;) {
                while (web_server_screen_busy()) vTaskDelay(pdMS_TO_TICKS(25));
                screen_rotation_lock();
                if (!web_server_screen_busy()) break;
                screen_rotation_unlock();
            }
            if (!screen_rotation_hidden() && screen_rotation_shows_content()) {
                if (!content_page_show(true)) ESP_LOGI(TAG, "clock: page unchanged");
            }
            screen_rotation_unlock();
        }
        if (events & SCREEN_EVENT_SHOW_PAGE) {
            show_content_page(true);
        }
    }
}

/* Long press on the side button: draw the page from the cache at once, then
 * refresh stale weather (one attempt, short budget, only when the STA link is
 * up) and redraw only when the page text actually changed. Drawing first keeps
 * the button responsive: a TLS attempt against an unreachable host used to sit
 * in front of the panel refresh for its whole timeout. The caller is the screen
 * task; the rotation lock is taken only around the panel draws. */
static void request_content_page(void)
{
    if (s_screen_task) xTaskNotify(s_screen_task, SCREEN_EVENT_SHOW_PAGE, eSetBits);
}

static void show_content_page(bool refresh_weather)
{
    for (;;) {
        while (web_server_screen_busy()) vTaskDelay(pdMS_TO_TICKS(25));
        screen_rotation_lock();
        if (!web_server_screen_busy()) break;
        screen_rotation_unlock();
    }
    if (!screen_rotation_hidden()) {
        if (!content_page_redraw(true)) ESP_LOGW(TAG, "content page request failed");
    }
    screen_rotation_unlock();

    if (!refresh_weather) return;
    weather_config_t cfg;
    weather_cache_t cache;
    weather_config_get(&cfg);
    weather_cache_get(&cache);
    const int age = (cfg.enabled && cache.has_data) ? weather_age_seconds(&cache) : -1;
    if (!cfg.enabled || !wifi_mgr_is_sta_up() ||
        (age >= 0 && age <= PAGE_WEATHER_MAX_AGE_S)) {
        return;
    }
    if (weather_fetch_once(6000) == ESP_OK) {
        screen_rotation_lock();
        weather_publish_page();
        /* Fingerprint-gated: no second 20 s refresh when the text is the same. */
        const bool redrawn = !screen_rotation_hidden() &&
                             screen_rotation_shows_content() &&
                             content_page_show(true);
        screen_rotation_unlock();
        ESP_LOGI(TAG, "weather page %s", redrawn ? "refreshed" : "unchanged");
    }
}

/* Boot sequence: sync the clock first, then request the first page, then (if
 * the cached weather is old) fetch it and let the CLOCK event redraw when the
 * fingerprint changed. A timer covers AP-only boots where on_lan_ready never
 * fires. Without the SNTP step an interactive session (USB charging, or a key
 * wake on a board without an RTC cell) would keep the compile-time date. */
#define BOOT_SNTP_BUDGET_MS       5000
#define BOOT_PAGE_TIMEOUT_MS      10000

static void request_boot_page(void)
{
    if (__atomic_exchange_n(&s_boot_page_requested, true, __ATOMIC_ACQ_REL)) return;
    if (s_screen_task) xTaskNotify(s_screen_task, SCREEN_EVENT_NETWORK, eSetBits);
}

static void boot_sync_task(void *arg)
{
    (void)arg;
    const bool synced = power_mgr_sync_time(BOOT_SNTP_BUDGET_MS);
    ESP_LOGI(TAG, "boot clock sync %s", synced ? "ok" : "not synced");

    weather_config_t cfg;
    weather_cache_t cache;
    weather_config_get(&cfg);
    weather_cache_get(&cache);
    const int age = (cfg.enabled && cache.has_data) ? weather_age_seconds(&cache) : -1;
    const bool stale = cfg.enabled && (age < 0 || age > PAGE_WEATHER_MAX_AGE_S);

    if (cfg.enabled && !synced) {
        /* SNTP is blocked: the HTTPS Date header is the only clock source, so
         * fetch before the first draw instead of painting the wrong date. */
        const esp_err_t err = weather_fetch(WEATHER_FETCH_TIMEOUT_MS);
        ESP_LOGI(TAG, "boot weather (clock fallback) %s", esp_err_to_name(err));
        if (err == ESP_OK) {
            screen_rotation_lock();
            weather_publish_page();
            screen_rotation_unlock();
        }
    }

    /* Draw now: with a working SNTP the date is already correct, and waiting
     * for the weather round trip would delay the panel on every boot. */
    request_boot_page();
    /* When the page timeout drew before the link came up, the glass still
     * carries the build date. Correct it here even if the weather fetch below
     * fails: the handler redraws only when the fingerprint changed. */
    if (synced && s_screen_task) {
        xTaskNotify(s_screen_task, SCREEN_EVENT_CLOCK, eSetBits);
    }

    if (cfg.enabled && synced && stale) {
        const esp_err_t err = weather_fetch(WEATHER_FETCH_TIMEOUT_MS);
        ESP_LOGI(TAG, "boot weather %s (cache age %d s)", esp_err_to_name(err), age);
        if (err == ESP_OK) {
            screen_rotation_lock();
            weather_publish_page();
            screen_rotation_unlock();
            /* Redraw only when the page is on the glass and the fingerprint
             * changed; the handler checks both. */
            if (s_screen_task) xTaskNotify(s_screen_task, SCREEN_EVENT_CLOCK, eSetBits);
        }
    }
    vTaskDelete(NULL);
}

static void boot_page_timeout(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(BOOT_PAGE_TIMEOUT_MS));
    if (!__atomic_load_n(&s_boot_sync_started, __ATOMIC_ACQUIRE)) request_boot_page();
    vTaskDelete(NULL);
}

static void on_lan_ready(void)
{
    if (!__atomic_exchange_n(&s_boot_sync_started, true, __ATOMIC_ACQ_REL)) {
        if (xTaskCreate(boot_sync_task, "boot_sync", 4096, NULL, 4, NULL) != pdPASS) {
            ESP_LOGW(TAG, "boot sync task not started");
            request_boot_page();
        }
        return;
    }
    /* Later link-up events (reconnect, wake) just redraw with the new address. */
    if (s_screen_task) {
        xTaskNotify(s_screen_task, SCREEN_EVENT_NETWORK, eSetBits);
    }
}

/* Called from the HTTP task after the AP password changed. Only the running
 * SoftAP needs the credentials on the glass; in STA mode the standby page
 * stays as it is. */
static void on_net_config_changed(void)
{
    if (!wifi_mgr_is_ap_up()) {
        return;
    }
    s_force_setup = true;
    if (s_screen_task) {
        xTaskNotify(s_screen_task, SCREEN_EVENT_NETWORK, eSetBits);
    }
}

void app_main(void)
{
    ESP_LOGI(TAG, "Eink E6 3.7  ESP32-C5");

    /* Deep sleep keeps the panel pixels and the RTC page marker, so a timer or
     * key wake can resume the page on the glass. Every other reset starts on
     * the information page. */
    s_boot_content = esp_reset_reason() != ESP_RST_DEEPSLEEP;

    /* The standby information page, lunar calendar and countdown all use the
     * local calendar date. China Standard Time is UTC+8 without DST; set this
     * before the RTC restore so every localtime_r() call agrees. */
    setenv("TZ", "CST-8", 1);
    tzset();

    /* Network identity first: the AP password and API token live in NVS, and
     * the BOOT safety valve has to run before the radio comes up. A normal tap
     * only costs the two GPIO reads below. */
    esp_err_t net_err = netcfg_init();
    if (net_err != ESP_OK) {
        ESP_LOGW(TAG, "netcfg init: %s", esp_err_to_name(net_err));
    }
    s_factory_reset = netcfg_boot_recovery();
    if (s_factory_reset) {
        ESP_LOGW(TAG, "factory reset from BOOT long press");
    }

    /* First: the stored sleep policy, the deep sleep wake pins and the reason
     * this boot happened decide between the interactive and the maintenance
     * session, so both are known before any subsystem starts. */
    power_mgr_boot_init();

    /* Seed the weather block from the NVS cache before the first page draw.
     * Interactive boots never fetch at startup: the radio and the panel come
     * up faster without a TLS handshake, and the cache survives deep sleep. */
    weather_publish_page();

    esp_err_t board_err = board_init();

    if (board_err != ESP_OK) {
        ESP_LOGE(TAG, "board_init: %s, retry", esp_err_to_name(board_err));
        vTaskDelay(pdMS_TO_TICKS(200));
        board_err = board_init();
    }

    if (board_err != ESP_OK) {
        ESP_LOGE(TAG, "board_init failed: %s", esp_err_to_name(board_err));
        if (power_mgr_boot_maintenance()) {
            (void)power_mgr_deep_sleep();
        }
        return;
    }

    /* The PMIC is reachable: read the power key latch before anything else so
     * a press during the sleep upgrades this timer or motion wake to an
     * interactive session (the only key path when GPIO25 cannot wake the MCU).
     * Reading also consumes the latch, so a rejected motion wake must not read
     * it first: the next timer wake would lose the press otherwise. */
    const bool maintenance = power_mgr_boot_maintenance();
    bool pwron_latched = false;
    if (maintenance || power_mgr_motion_wake()) {
        esp_err_t pwr_err = axp2101_take_pwron_short_press(&pwron_latched);
        if (pwr_err != ESP_OK) {
            ESP_LOGW(TAG, "PWRON read: %s", esp_err_to_name(pwr_err));
        }
    }

    /* Optional I2C peripherals share the bus and lock created by board_init. */
    esp_err_t rtc_err = pcf8563_init();
    if (rtc_err != ESP_OK) {
        ESP_LOGW(TAG, "RTC init failed: %s", esp_err_to_name(rtc_err));
    } else {
        /* The RTC runs through deep sleep and power cycles; a plausible value
         * seeds the system clock before SNTP gets a chance. */
        esp_err_t clock_err = pcf8563_restore_system_time();
        if (clock_err != ESP_OK) {
            ESP_LOGD(TAG, "clock from RTC: %s", esp_err_to_name(clock_err));
        }
    }

    /* The IMU shares I2C0: initialise it before the maintenance branch so a
     * timer wake can arm motion wake for its next sleep too. */
    esp_err_t imu_err = msa321_init();
    if (imu_err != ESP_OK) {
        ESP_LOGW(TAG, "IMU init failed: %s", esp_err_to_name(imu_err));
    } else {
        /* A GPIO wake leaves INT1 latched; drop the event now so the next
         * sleep is not woken immediately by the same one. */
        imu_app_clear_wake();
        msa321_sample_t sample;
        imu_err = msa321_read(&sample);
        if (imu_err == ESP_OK) {
            ESP_LOGI(TAG, "IMU acceleration x=%.3f y=%.3f z=%.3f g",
                     (double)sample.x_g, (double)sample.y_g, (double)sample.z_g);
        } else {
            ESP_LOGW(TAG, "IMU read failed: %s", esp_err_to_name(imu_err));
        }
    }

    /* A motion wake is only worth a full session when the sensor agrees that
     * the device was picked up. A bag that keeps bumping would otherwise boot
     * WiFi, the web server and the panel per step and drain the cell in a day;
     * reject before any of that starts and go straight back to deep sleep.
     * A latched POWER press always wins over the pickup check. */
    if (power_mgr_motion_wake() && !pwron_latched && !imu_app_pickup_confirmed()) {
        ESP_LOGI(TAG, "motion wake rejected: back to deep sleep");
        esp_err_t sleep_err = power_mgr_deep_sleep();
        ESP_LOGW(TAG, "motion wake rejected but sleep failed: %s, continuing",
                 esp_err_to_name(sleep_err));
    }

    /* A scheduled wake runs the maintenance session and returns to deep sleep;
     * a latched key turns it into the normal interactive boot below. */
    if (maintenance) {
        if (pwron_latched) {
            power_mgr_promote_wake();
        } else {
            /* Connects, sets the clock, then deep sleeps: no return. */
            power_mgr_maintenance_session();
        }
    }

    esp_err_t tf_err = tf_card_mount();

    if (tf_err != ESP_OK) {
        ESP_LOGW(TAG, "TF mount failed: %s  NFC will log only", esp_err_to_name(tf_err));
    }

    esp_err_t nfc_err = nfc_driver_init();

    if (nfc_err != ESP_OK) {
        ESP_LOGW(TAG, "NFC init failed: %s", esp_err_to_name(nfc_err));
    }

    ESP_ERROR_CHECK(screen_driver_init());
    ESP_ERROR_CHECK(screen_rotation_init());
    /* The side button's long press draws the standby page; register before the
     * first draw so the button works even while the panel shows a notice.
     * The strip callback keeps the awake marker on pictures the button shows. */
    screen_rotation_set_content_redraw(content_page_redraw);
    screen_rotation_set_page_request(request_content_page);
    screen_rotation_set_strip_cb(network_strip);
    if (s_factory_reset) {
        /* Keep the notice on the glass long enough to read before the setup
         * page (which shows the new default password) replaces it. */
        (void)screen_ui_show_message("FACTORY RESET", "SECRETS CLEARED",
                                     "AP PASS DEFAULT", "WIFI SETUP NEEDED");
        vTaskDelay(pdMS_TO_TICKS(8000));
        /* The setup page (SSID + new password) must win over the standby
         * page until the credentials are back on the router. */
        s_force_setup = true;
    }
    ESP_ERROR_CHECK(wifi_mgr_start());
    ESP_ERROR_CHECK(web_server_start());
    if (xTaskCreate(screen_task, "screen_ui", 4096, NULL, 3, &s_screen_task) != pdPASS) {
        ESP_LOGE(TAG, "screen task; PWRON clear unavailable");
        s_screen_task = NULL;
        show_network_page(s_force_setup);
    } else {
        wifi_mgr_set_ready_cb(on_lan_ready);
        web_server_set_net_changed_cb(on_net_config_changed);
        /* The page is requested by boot_sync_task (after SNTP) or by this
         * timeout when no router link ever comes up (AP-only). */
        if (xTaskCreate(boot_page_timeout, "boot_page", 2048, NULL, 2, NULL) != pdPASS) {
            request_boot_page();
        }
    }

    /* Gestures need the panel rotation lock and the web server: start after
     * both exist, and keep running when the sensor is absent. */
    esp_err_t imu_app_err = imu_app_start();
    if (imu_app_err != ESP_OK) {
        ESP_LOGW(TAG, "IMU app: %s", esp_err_to_name(imu_app_err));
    }

    char url[48];
    wifi_mgr_service_url(url, sizeof(url));
    ESP_LOGI(TAG, "HTTP %s", url);

    /* A power key press in low power reopens the network and restores this
     * page; the same idle timer then closes the AP again after two minutes. */
    power_mgr_set_wake_cb(on_lan_ready);
    if (power_mgr_start() != ESP_OK) {
        ESP_LOGW(TAG, "power manager task; low power disabled");
    }
}
