#include "imu_app.h"

#include <math.h>
#include "esp_log.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "pin_map.h"
#include "power_mgr.h"
#include "screen_rotation.h"
#include "web_server.h"

static const char *TAG = "imu_app";

#define IMU_TASK_STACK       4096
#define IMU_TASK_PRIORITY    2
#define IMU_SAMPLE_MS        66      /* about 15 Hz while awake */
#define IMU_LOW_POWER_MS     500     /* no I2C while the radio is parked */
#define IMU_FLIP_Z_G         0.55f   /* z must point clearly up or down */
#define IMU_FACE_G           0.75f   /* |z| above this means lying flat */
#define IMU_FLIP_STABLE_MS   300     /* a sign change must hold this long */
#define IMU_FLIP_GUARD_MS    800     /* one flip per this window */
#define IMU_TAP_G            1.25f   /* |a| spike above 1 g */
#define IMU_TAP_GAP_MS       120     /* ignore the same shock twice */
#define IMU_TAP_WINDOW_MS    400     /* second impact within this = tap */
#define IMU_ACTION_GUARD_MS  800     /* one gesture action per window */
#define IMU_ACTION_WAIT_MS   2000    /* wait for an upload before giving up */
#define IMU_SHOCK_G          1.12f   /* a step, a knock, a bag impact */
#define IMU_GESTURE_ARM_MS   700     /* shocks closer than this are a "train" */

/* Motion wake gate. A walking bag trips the any-motion interrupt every few
 * hundred milliseconds, so waking into the full interactive session per bump
 * empties the battery in a day. The peek samples a little over a second and
 * demands the end state of a pickup: screen up, settled, and not shaken. */
#define IMU_PEEK_WINDOW_MS   1200
#define IMU_PEEK_SAMPLE_MS   20
#define IMU_PEEK_SETTLE_MS   300     /* quiet window at the end of the peek */
#define IMU_PEEK_MIN_Z_G     0.25f   /* screen must still face up */
#define IMU_PEEK_QUIET_G     0.30f   /* max | |a| - 1 g | while settling */
#define IMU_PEEK_IMPACT_G    1.20f
#define IMU_PEEK_IMPACT_MAX  3
#define IMU_PEEK_IMPACT_GAP_MS 100   /* one impact per this window */

static TaskHandle_t s_task;
static portMUX_TYPE s_status_lock = portMUX_INITIALIZER_UNLOCKED;
static imu_app_status_t s_status;

const char *imu_app_orientation_name(msa321_orientation_t orientation)
{
    switch (orientation) {
    case MSA321_ORIENT_PORTRAIT: return "portrait";
    case MSA321_ORIENT_LANDSCAPE: return "landscape";
    case MSA321_ORIENT_FACEUP: return "faceup";
    case MSA321_ORIENT_FACEDOWN: return "facedown";
    default: return "unknown";
    }
}

/* The register table, the LP GPIO check and the sensor answer are all static
 * properties, so this can be asked at any time, including a maintenance boot
 * where the sampling task has not been created. */
bool imu_app_wake_supported(void)
{
#if POWER_IMU_WAKE
    return msa321_int_ready() && esp_sleep_is_valid_wakeup_gpio(imu_irq);
#else
    return false;
#endif
}

void imu_app_clear_wake(void)
{
    /* Snapshot the axis that started the event before RESET_INT drops it:
     * false wakes from the desk can then be traced to a direction and the
     * threshold tuned accordingly. Only the first boot call has data. */
    uint8_t active = 0;
    if (msa321_active_status(&active) == ESP_OK && (active & 0x07) != 0) {
        const char *axis = (active & 0x04) ? "X" : (active & 0x02) ? "Y" : "Z";
        ESP_LOGI(TAG, "last motion: %s %s (0x0B=0x%02X)", axis,
                 (active & 0x08) ? "negative" : "positive", active);
    }
    if (msa321_int_clear() == ESP_OK) {
        ESP_LOGI(TAG, "latched motion interrupt cleared");
    }
}

bool imu_app_prepare_wake(void)
{
    if (!imu_app_wake_supported()) {
        return false;
    }
    /* board.c configures every shared IRQ input with an internal pull-up.
     * INT1 is push-pull and active high here, so the pull-up only sinks about
     * 70 uA while the sensor drives the line low all night, and it reads as
     * "motion" if the sensor ever loses power. A pull-down is the correct
     * bias for this signal. */
    esp_err_t pull = gpio_set_pull_mode(imu_irq, GPIO_PULLDOWN_ONLY);
    if (pull != ESP_OK) {
        ESP_LOGW(TAG, "GPIO%d pull-down: %s", (int)imu_irq, esp_err_to_name(pull));
    }
    esp_err_t err = msa321_int_config_motion();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "motion interrupt: %s", esp_err_to_name(err));
        return false;
    }
    /* The sensor latches INT1, and a sample can latch while the interrupt is
     * being programmed. The pin must read low before it is armed, otherwise
     * the chip wakes the moment it sleeps. */
    if (msa321_int_clear() != ESP_OK) {
        ESP_LOGW(TAG, "motion interrupt latch not cleared, wake disabled");
        return false;
    }
    ESP_LOGI(TAG, "motion interrupt armed on GPIO%d", (int)imu_irq);
    return true;
}

/* Decides whether a GPIO4 wake was a pickup: the device must end the window
 * face-up, quiet, and with few shocks. A hand pickup is one or two bumps and
 * then a settled hold; walking in a bag is a shock train and rarely face-up.
 * Every decision is logged with the measured values so the thresholds can be
 * tuned from UART0 without a debugger. */
bool imu_app_pickup_confirmed(void)
{
    if (!msa321_present()) {
        /* Nothing to judge by: keep the old behaviour instead of parking a
         * chip that may have no working interrupt anyway. */
        return true;
    }

    const int64_t start_ms = esp_timer_get_time() / 1000;
    int64_t last_impact_ms = start_ms - IMU_PEEK_IMPACT_GAP_MS;
    unsigned impacts = 0;
    float settle_peak = 0.0f;
    float z = 0.0f;
    bool have = false;

    for (;;) {
        const int64_t elapsed = esp_timer_get_time() / 1000 - start_ms;
        if (elapsed >= IMU_PEEK_WINDOW_MS) {
            break;
        }
        msa321_sample_t sample;
        if (msa321_read(&sample) == ESP_OK) {
            const float magnitude = sqrtf(sample.x_g * sample.x_g +
                                          sample.y_g * sample.y_g +
                                          sample.z_g * sample.z_g);
            const int64_t now = esp_timer_get_time() / 1000;
            if (magnitude >= IMU_PEEK_IMPACT_G &&
                now - last_impact_ms >= IMU_PEEK_IMPACT_GAP_MS) {
                last_impact_ms = now;
                impacts++;
                if (impacts > IMU_PEEK_IMPACT_MAX) {
                    /* Already a shock train: this is a bag, not a hand. Stop
                     * early so a walking day only pays a few hundred ms per
                     * bump instead of the full window. */
                    break;
                }
            }
            if (elapsed >= IMU_PEEK_WINDOW_MS - IMU_PEEK_SETTLE_MS) {
                const float dev = fabsf(magnitude - 1.0f);
                if (dev > settle_peak) settle_peak = dev;
            }
            z = sample.z_g;
            have = true;
        }
        vTaskDelay(pdMS_TO_TICKS(IMU_PEEK_SAMPLE_MS));
    }

    const bool face_up = have && z >= IMU_PEEK_MIN_Z_G;
    const bool quiet = settle_peak <= IMU_PEEK_QUIET_G;
    const bool steady = impacts <= IMU_PEEK_IMPACT_MAX;
    const bool pickup = face_up && quiet && steady;
    ESP_LOGI(TAG, "pickup check: z=%.2f settle=%.2f impacts=%u -> %s",
             (double)z, (double)settle_peak, impacts,
             pickup ? "pickup, interactive" : "not a pickup, sleep again");
    return pickup;
}

void imu_app_status(imu_app_status_t *out)
{
    if (out == NULL) {
        return;
    }
    portENTER_CRITICAL(&s_status_lock);
    *out = s_status;
    portEXIT_CRITICAL(&s_status_lock);
    out->present = msa321_present();
    out->int_ready = msa321_int_ready();
    out->wake_armed = imu_app_wake_supported();
}

static void publish_sample(const msa321_sample_t *sample,
                           msa321_orientation_t orientation)
{
    portENTER_CRITICAL(&s_status_lock);
    s_status.x_g = sample->x_g;
    s_status.y_g = sample->y_g;
    s_status.z_g = sample->z_g;
    s_status.orientation = orientation;
    portEXIT_CRITICAL(&s_status_lock);
}

static void count_event(bool flip)
{
    portENTER_CRITICAL(&s_status_lock);
    if (flip) {
        s_status.flip_events++;
    } else {
        s_status.tap_events++;
    }
    portEXIT_CRITICAL(&s_status_lock);
}

/* The panel is remapped nowhere: names describe the gravity direction in the
 * sensor frame. Flat means the panel faces up or down, otherwise the stronger
 * horizontal axis decides between portrait and landscape. */
static msa321_orientation_t classify(const msa321_sample_t *sample)
{
    if (sample->z_g >= IMU_FACE_G) {
        return MSA321_ORIENT_FACEUP;
    }
    if (sample->z_g <= -IMU_FACE_G) {
        return MSA321_ORIENT_FACEDOWN;
    }
    return fabsf(sample->x_g) >= fabsf(sample->y_g) ? MSA321_ORIENT_LANDSCAPE
                                                    : MSA321_ORIENT_PORTRAIT;
}

/* Same path as the BOOT key: wait for an upload, hold the rotation lock for
 * the whole refresh, and never add a second slideshow route. The address
 * strip stays on, because the device is awake. */
static void next_picture(const char *why)
{
    power_mgr_note_activity();
    const int64_t deadline = esp_timer_get_time() + (int64_t)IMU_ACTION_WAIT_MS * 1000;
    while (web_server_screen_busy() && esp_timer_get_time() < deadline) {
        vTaskDelay(pdMS_TO_TICKS(25));
    }
    screen_rotation_lock();
    if (web_server_screen_busy()) {
        screen_rotation_unlock();
        ESP_LOGW(TAG, "%s: screen busy, gesture ignored", why);
        return;
    }
    esp_err_t err;
    if (screen_rotation_hidden()) {
        err = ESP_OK;   /* a deliberately blanked panel stays blank */
    } else if (screen_rotation_has_images()) {
        err = screen_rotation_show_picture();
    } else {
        err = ESP_ERR_INVALID_STATE;
    }
    screen_rotation_unlock();
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "%s: next picture", why);
    } else {
        ESP_LOGW(TAG, "%s: next picture: %s", why, esp_err_to_name(err));
    }
}

static void imu_task(void *arg)
{
    (void)arg;
    int stable_sign = 0;
    int candidate = 0;
    int64_t candidate_since = 0;
    bool candidate_armed = false;
    bool impact_armed = false;
    int64_t last_flip_ms = 0;
    int64_t last_impact_ms = 0;
    int64_t last_tap_ms = 0;
    const int64_t start_ms = esp_timer_get_time() / 1000;
    int64_t last_shock_ms = start_ms;
    int64_t prev_shock_ms = start_ms;
    float previous_mag = 1.0f;
    bool have_previous = false;

    for (;;) {
        /* Light sleep polls the power key; sampling I2C during that loop would
         * defeat it, and a deep sleep wake restarts this task anyway. */
        if (power_mgr_low_power()) {
            vTaskDelay(pdMS_TO_TICKS(IMU_LOW_POWER_MS));
            continue;
        }
        msa321_sample_t sample;
        if (msa321_read(&sample) != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        const int64_t now = esp_timer_get_time() / 1000;
        publish_sample(&sample, classify(&sample));

        const float magnitude = sqrtf(sample.x_g * sample.x_g +
                                      sample.y_g * sample.y_g +
                                      sample.z_g * sample.z_g);
        /* A gesture only counts away from a train of impacts. Walking in a bag
         * delivers one every few hundred milliseconds, and each accepted
         * gesture refreshes the whole panel and restarts the idle countdown, so
         * the device would never sleep. A single bump (the wrist flick of a
         * deliberate flip) is tolerated: it only disqualifies gestures when the
         * previous shock was also recent. Smooth rotations stay below the shock
         * threshold on purpose, so a flip in the hand still works. */
        const bool shock = magnitude >= IMU_SHOCK_G;
        const bool armed = now - last_shock_ms >= IMU_GESTURE_ARM_MS ||
                           last_shock_ms - prev_shock_ms >= IMU_GESTURE_ARM_MS;
        if (shock) {
            prev_shock_ms = last_shock_ms;
            last_shock_ms = now;
        }

        /* Flip: z must cross the threshold and hold the new sign for 300 ms.
         * The first stable sign is the baseline, not an event. The quiet state
         * is captured when the candidate appears, before its own motion. */
        const int sign = sample.z_g > IMU_FLIP_Z_G ? 1
                       : sample.z_g < -IMU_FLIP_Z_G ? -1 : 0;
        if (sign == 0) {
            candidate = 0;
        } else {
            if (sign != candidate) {
                candidate = sign;
                candidate_since = now;
                candidate_armed = armed;
            }
            if (candidate != stable_sign &&
                now - candidate_since >= IMU_FLIP_STABLE_MS) {
                const bool turned = stable_sign != 0;
                stable_sign = candidate;
                if (turned && !candidate_armed) {
                    ESP_LOGD(TAG, "flip while moving, ignored");
                } else if (turned && now - last_flip_ms >= IMU_FLIP_GUARD_MS) {
                    last_flip_ms = now;
                    count_event(true);
                    next_picture("flip");
                }
            }
        }

        /* Double tap: two shocks (|a| above 1.25 g) 120..400 ms apart, with
         * the same 800 ms lockout as a flip so walking cannot chain events.
         * The first impact decides whether the pair started from a quiet
         * device; a shock train in a bag never qualifies. */
        if (have_previous && previous_mag < IMU_TAP_G && magnitude >= IMU_TAP_G &&
            now - last_impact_ms >= IMU_TAP_GAP_MS) {
            if (last_impact_ms > 0 && now - last_impact_ms <= IMU_TAP_WINDOW_MS &&
                now - last_tap_ms >= IMU_ACTION_GUARD_MS &&
                now - last_flip_ms >= IMU_FLIP_GUARD_MS) {
                const bool first_armed = impact_armed;
                last_tap_ms = now;
                last_impact_ms = 0;
                if (first_armed) {
                    count_event(false);
                    next_picture("double tap");
                } else {
                    ESP_LOGD(TAG, "double tap while moving, ignored");
                }
            } else {
                last_impact_ms = now;
                impact_armed = armed;
            }
        }
        previous_mag = magnitude;
        have_previous = true;
        vTaskDelay(pdMS_TO_TICKS(IMU_SAMPLE_MS));
    }
}

esp_err_t imu_app_start(void)
{
    if (s_task != NULL) {
        return ESP_OK;
    }
    if (!msa321_present()) {
        return ESP_ERR_NOT_FOUND;
    }
    const bool int_ready = msa321_int_ready();
    const bool wake = imu_app_wake_supported();
    portENTER_CRITICAL(&s_status_lock);
    s_status.present = true;
    s_status.int_ready = int_ready;
    s_status.wake_armed = wake;
    portEXIT_CRITICAL(&s_status_lock);

    if (xTaskCreate(imu_task, "imu", IMU_TASK_STACK, NULL,
                    IMU_TASK_PRIORITY, &s_task) != pdPASS) {
        s_task = NULL;
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "sampling at %d Hz, motion wake %s", 1000 / IMU_SAMPLE_MS,
             wake ? "available" : "unavailable");
    return ESP_OK;
}
