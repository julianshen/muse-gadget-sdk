/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

// Miss Hello character display for the Waveshare ESP32-S3-LCD-1.47B
// (172x320 ST7789): the top 214 rows play a GIF expression, the bottom
// 106 rows are a deep-blue status bar with the message in a 16 px CJK
// font. The GIFs and the font live in the littlefs "assets" partition
// (miss_hello_assets/, flashed with the firmware); see
// partitions_waveshare_s3_lcd_147b.csv. Everything degrades to a plain
// blue screen when the assets are missing: the gadget must keep working
// (pairing, tunnel) even with a blank or unflashed assets partition.

#include "miss_hello_display.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <string.h>

#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_littlefs.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"

static const char *TAG = "miss_hello";

#ifndef MH_ASSETS_DIR
#define MH_ASSETS_DIR "/assets"
#endif

#define MH_WIDTH        172
#define MH_HEIGHT       320
#define MH_FACE_ROWS    214                     // GIF area: y 0..213
#define MH_STATUS_Y     MH_FACE_ROWS            // status bar: y 214..319
#define MH_STATUS_ROWS  (MH_HEIGHT - MH_FACE_ROWS)
#define MH_MESSAGE_MAX  256  // a Spotify title + artist, two lines
// Connected and idle for this long: rotate through the idle expressions.
#define MH_IDLE_AFTER_MS 30000
#define MH_IDLE_STEP_MS  8000

// Status-bar colours: white text on deep blue #10264A, alpha-blended.
#define MH_BG_R 0x10
#define MH_BG_G 0x26
#define MH_BG_B 0x4A

// RGB565 as the panel takes it: high byte first in memory.
static uint16_t mh_rgb565_be(int r, int g, int b) {
    uint16_t px = (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
    return (uint16_t)((px >> 8) | (px << 8));
}

static uint16_t mh_bg_px(void) {
    return mh_rgb565_be(MH_BG_R, MH_BG_G, MH_BG_B);
}

// --- Expressions -----------------------------------------------------------

typedef enum {
    FACE_WINK,
    FACE_SLEEP,
    FACE_HAPPY,
    FACE_WAVE,
    FACE_THINK,
    FACE_WORK,
    FACE_SHY,
    FACE_SURPRISE,
    FACE_WORRIED,
    FACE_PROUD,
    FACE_KISS,
    FACE_COFFEE,
    FACE_RAIN,
    FACE_MUSIC,
    FACE_COUNT,
    FACE_NONE = FACE_COUNT,
} face_t;

static const char *const FACE_FILES[FACE_COUNT] = {
    [FACE_WINK]     = MH_ASSETS_DIR "/face-wink.gif",
    [FACE_SLEEP]    = MH_ASSETS_DIR "/face-sleep.gif",
    [FACE_HAPPY]    = MH_ASSETS_DIR "/face-happy.gif",
    [FACE_WAVE]     = MH_ASSETS_DIR "/face-wave.gif",
    [FACE_THINK]    = MH_ASSETS_DIR "/face-think.gif",
    [FACE_WORK]     = MH_ASSETS_DIR "/face-work.gif",
    [FACE_SHY]      = MH_ASSETS_DIR "/face-shy.gif",
    [FACE_SURPRISE] = MH_ASSETS_DIR "/face-surprise.gif",
    [FACE_WORRIED]  = MH_ASSETS_DIR "/face-worried.gif",
    [FACE_PROUD]    = MH_ASSETS_DIR "/face-proud.gif",
    [FACE_KISS]     = MH_ASSETS_DIR "/face-kiss.gif",
    [FACE_COFFEE]   = MH_ASSETS_DIR "/face-coffee.gif",
    [FACE_RAIN]     = MH_ASSETS_DIR "/face-rain.gif",
    [FACE_MUSIC]    = MH_ASSETS_DIR "/face-music.gif",
};

static face_t face_for_state(led_state_t state) {
    switch (state) {
        case LED_STATE_BOOT:                      return FACE_WAVE;
        case LED_STATE_SETUP_IDLE:                return FACE_WINK;
        case LED_STATE_BLE_ADVERTISING:           return FACE_WINK;
        case LED_STATE_BLE_CONNECTED:             return FACE_SHY;
        case LED_STATE_PAIRING_CONFIRM_REQUIRED:  return FACE_SURPRISE;
        case LED_STATE_WIFI_CONNECTING:           return FACE_THINK;
        case LED_STATE_WIFI_CONNECTED:            return FACE_PROUD;
        case LED_STATE_AUTH_OK:                   return FACE_PROUD;
        case LED_STATE_VM_SWITCHING:              return FACE_WORK;
        case LED_STATE_VM_OK:                     return FACE_KISS;
        case LED_STATE_WS_CONNECTED:              return FACE_HAPPY;
        case LED_STATE_WS_DISCONNECTED:           return FACE_WORRIED;
        case LED_STATE_UNPAIRED:                  return FACE_SLEEP;
        case LED_STATE_ERROR:                     return FACE_WORRIED;
        case LED_STATE_DEVICE_RELINK_NEEDED:      return FACE_SURPRISE;
        case LED_STATE_DEVICE_WAITING_UNLOCK:     return FACE_THINK;
        case LED_STATE_DEVICE_REJECTED:           return FACE_WORRIED;
        case LED_STATE_DEVICE_AUTH_UNAVAILABLE:   return FACE_WORRIED;
        case LED_STATE_VM_PROOF_MISMATCH:         return FACE_WORRIED;
        case LED_STATE_ATTESTATION_FAILED:        return FACE_WORRIED;
    }
    return FACE_WINK;
}

static face_t face_for_voice(led_voice_t voice) {
    switch (voice) {
        case LED_VOICE_LISTENING:    return FACE_WINK;
        case LED_VOICE_TRANSCRIBING: return FACE_THINK;
        case LED_VOICE_THINKING:     return FACE_THINK;
        case LED_VOICE_BUFFERING:    return FACE_WORK;
        case LED_VOICE_SPEAKING:     return FACE_HAPPY;
        case LED_VOICE_ERROR:        return FACE_SURPRISE;
        case LED_VOICE_IDLE:         break;
    }
    return FACE_NONE;
}

static const face_t IDLE_FACES[] = {FACE_WINK, FACE_COFFEE, FACE_MUSIC, FACE_RAIN, FACE_KISS};

// The names miss_hello.set_face takes, in face_t order.
static const char *const FACE_NAMES[FACE_COUNT] = {
    [FACE_WINK]     = "wink",
    [FACE_SLEEP]    = "sleep",
    [FACE_HAPPY]    = "happy",
    [FACE_WAVE]     = "wave",
    [FACE_THINK]    = "think",
    [FACE_WORK]     = "work",
    [FACE_SHY]      = "shy",
    [FACE_SURPRISE] = "surprise",
    [FACE_WORRIED]  = "worried",
    [FACE_PROUD]    = "proud",
    [FACE_KISS]     = "kiss",
    [FACE_COFFEE]   = "coffee",
    [FACE_RAIN]     = "rain",
    [FACE_MUSIC]    = "music",
};

// States an agent-picked expression must not hide: something is wrong or
// needs the user, so the state's own face shows through the pick.
static bool state_is_urgent(led_state_t state) {
    switch (state) {
        case LED_STATE_PAIRING_CONFIRM_REQUIRED:
        case LED_STATE_WS_DISCONNECTED:
        case LED_STATE_UNPAIRED:
        case LED_STATE_ERROR:
        case LED_STATE_DEVICE_RELINK_NEEDED:
        case LED_STATE_DEVICE_WAITING_UNLOCK:
        case LED_STATE_DEVICE_REJECTED:
        case LED_STATE_DEVICE_AUTH_UNAVAILABLE:
        case LED_STATE_VM_PROOF_MISMATCH:
        case LED_STATE_ATTESTATION_FAILED:
            return true;
        default:
            return false;
    }
}

// --- Shared state (setters from any task, tick from the animation task) ---

static SemaphoreHandle_t s_mutex = NULL;
static atomic_flag s_mutex_init = ATOMIC_FLAG_INIT;

static void mh_lock(void) {
    if (!s_mutex) {
        while (atomic_flag_test_and_set(&s_mutex_init)) vTaskDelay(1);
        if (!s_mutex) s_mutex = xSemaphoreCreateMutex();
        atomic_flag_clear(&s_mutex_init);
    }
    if (s_mutex) xSemaphoreTake(s_mutex, portMAX_DELAY);
}

static void mh_unlock(void) {
    if (s_mutex) xSemaphoreGive(s_mutex);
}

static led_state_t s_state = LED_STATE_BOOT;
static led_voice_t s_voice = LED_VOICE_IDLE;
static char s_message[MH_MESSAGE_MAX] = "";
static bool s_message_dirty = true;
static bool s_invalidate = true;
// The agent's pick (miss_hello.set_face): FACE_NONE is automatic.
static face_t s_pick = FACE_NONE;
static int64_t s_pick_until_ms = 0;  // 0: holds until the next pick
static char s_pick_message[MH_MESSAGE_MAX] = "";
static bool s_pick_has_message = false;
// A downloaded GIF (the bridge's face_url), copied into PSRAM. It plays
// with the same priority as a pick; s_custom_gen bumps on every set/clear
// so the tick reopens the stream.
static uint8_t *s_custom_buf = NULL;
static size_t s_custom_len = 0;
static char s_custom_message[MH_MESSAGE_MAX] = "";
static bool s_custom_has_message = false;
static uint32_t s_custom_gen = 0;
static bool s_custom_wanted = false;  // false after clear/set_face
// Recency between the agent's pick / custom GIF and Spotify mode: the
// newer shows; when it expires the older resumes if still valid. A
// gesture reaction (set_face for a few seconds) therefore overlays the
// track and then hands the screen back to it.
static uint32_t s_seq = 0;
static uint32_t s_pick_seq = 0;
// Spotify now-playing (mh_display_set_spotify). The cover is decoded
// RGB565 (high byte first) in PSRAM; s_spotify_gen bumps on every set so
// the tick redraws the still cover once.
static bool s_spotify_active = false;
static bool s_spotify_playing = false;
static int64_t s_spotify_until_ms = 0;
static char s_spotify_message[MH_MESSAGE_MAX] = "";
static uint16_t *s_spotify_cover = NULL;
static int s_spotify_cover_w = 0;
static int s_spotify_cover_h = 0;
static uint32_t s_spotify_gen = 0;
static uint32_t s_spotify_seq = 0;
// Weather face (mh_display_set_weather): ambient context below picks,
// custom GIFs and Spotify, above the connection state / idle rotation.
static bool s_weather_active = false;
static face_t s_weather_face = FACE_NONE;
static int64_t s_weather_until_ms = 0;
static char s_weather_message[MH_MESSAGE_MAX] = "";
// Bedtime mode (mh_display_set_sleep): manual override -1 off / 0 auto
// (schedule) / 1 on; s_sleep_active and s_dimmed are recomputed every
// tick for the IMU, backlight and RGB LED to poll.
static int s_sleep_override = 0;
static volatile bool s_sleep_active = false;
static volatile bool s_dimmed = false;
// Asset replacement (mh_display_asset_updated): reopen / reload on tick.
static bool s_asset_reopen = false;
static bool s_font_reload = false;

// True once a tick has actually drawn the pairing-confirm screen (face +
// "press to confirm" status bar) to the panel. led_status.c's confirm cue
// reports lit only then, never merely because the panel exists.
static volatile bool s_pairing_drawn = false;

bool mh_display_pairing_shown(void) { return s_pairing_drawn; }

void mh_display_set_state(led_state_t state) {
    mh_lock();
    s_state = state;
    if (state != LED_STATE_PAIRING_CONFIRM_REQUIRED) s_pairing_drawn = false;
    mh_unlock();
}

void mh_display_set_voice(led_voice_t voice) {
    mh_lock();
    s_voice = voice;
    mh_unlock();
}

void mh_display_set_message(const char *message) {
    mh_lock();
    snprintf(s_message, sizeof(s_message), "%s", message ? message : "");
    s_message_dirty = true;
    mh_unlock();
}

bool mh_display_set_face(const char *name, const char *message, int duration_s) {
    if (!name) return false;
    face_t pick = FACE_NONE;
    if (strcmp(name, "auto") != 0) {
        bool found = false;
        for (int i = 0; i < FACE_COUNT; i++) {
            if (strcmp(name, FACE_NAMES[i]) == 0) {
                pick = (face_t)i;
                found = true;
                break;
            }
        }
        if (!found) return false;
    }
    mh_lock();
    // An explicit pick supersedes a downloaded GIF.
    s_custom_wanted = false;
    free(s_custom_buf);
    s_custom_buf = NULL;
    s_custom_len = 0;
    s_custom_has_message = false;
    s_custom_gen++;
    s_pick = pick;
    s_pick_until_ms = (pick != FACE_NONE && duration_s > 0)
                          ? esp_timer_get_time() / 1000 + (int64_t)duration_s * 1000
                          : 0;
    if (pick != FACE_NONE) s_pick_seq = ++s_seq;
    s_pick_has_message = pick != FACE_NONE && message != NULL;
    if (s_pick_has_message) {
        snprintf(s_pick_message, sizeof(s_pick_message), "%s", message);
    }
    s_message_dirty = true;  // the pick's message, or back to the name
    mh_unlock();
    ESP_LOGI(TAG, "set_face: %s, duration_s=%d", name, duration_s);
    return true;
}

bool mh_display_set_custom_gif(const uint8_t *buf, size_t len,
                               const char *message) {
    if (!buf || len < 13 || memcmp(buf, "GIF8", 4) != 0) return false;
    uint8_t *copy = heap_caps_malloc(len, MALLOC_CAP_SPIRAM);
    if (!copy) return false;
    memcpy(copy, buf, len);
    mh_lock();
    s_custom_wanted = true;
    free(s_custom_buf);
    s_custom_buf = copy;
    s_custom_len = len;
    s_custom_has_message = message != NULL;
    if (s_custom_has_message) {
        snprintf(s_custom_message, sizeof(s_custom_message), "%s", message);
    }
    s_custom_gen++;
    s_pick_seq = ++s_seq;
    s_message_dirty = true;
    mh_unlock();
    ESP_LOGI(TAG, "custom GIF set (%u bytes)", (unsigned)len);
    return true;
}

void mh_display_update_custom_message(const char *message) {
    mh_lock();
    s_custom_has_message = message != NULL;
    if (s_custom_has_message) {
        snprintf(s_custom_message, sizeof(s_custom_message), "%s", message);
    }
    s_message_dirty = true;
    mh_unlock();
}

void mh_display_clear_custom_gif(void) {
    mh_lock();
    s_custom_wanted = false;
    free(s_custom_buf);
    s_custom_buf = NULL;
    s_custom_len = 0;
    s_custom_has_message = false;
    s_custom_gen++;
    s_message_dirty = true;
    mh_unlock();
}

void mh_display_invalidate(void) {
    mh_lock();
    s_invalidate = true;
    mh_unlock();
}

void mh_display_set_spotify(const char *title, const char *artist,
                            bool playing, int ttl_s,
                            const uint16_t *cover, int cover_w, int cover_h,
                            bool cover_keep) {
    uint16_t *copy = NULL;
    if (cover && cover_w > 0 && cover_h > 0 &&
        cover_w <= MH_WIDTH && cover_h <= MH_FACE_ROWS) {
        copy = heap_caps_malloc((size_t)cover_w * cover_h * sizeof(uint16_t),
                                MALLOC_CAP_SPIRAM);
        if (copy) {
            memcpy(copy, cover, (size_t)cover_w * cover_h * sizeof(uint16_t));
        }
    }
    mh_lock();
    if (!cover_keep) {
        free(s_spotify_cover);
        s_spotify_cover = copy;
        s_spotify_cover_w = copy ? cover_w : 0;
        s_spotify_cover_h = copy ? cover_h : 0;
    } else {
        free(copy);
    }
    s_spotify_active = true;
    s_spotify_playing = playing;
    if (ttl_s <= 0) ttl_s = 120;
    s_spotify_until_ms = esp_timer_get_time() / 1000 + (int64_t)ttl_s * 1000;
    snprintf(s_spotify_message, sizeof(s_spotify_message), "%s%s\n%s",
             playing ? "" : "\xe6\x9a\xab\xe5\x81\x9c ",  // 暫停 (paused)
             title ? title : "", artist ? artist : "");
    s_spotify_gen++;
    s_spotify_seq = ++s_seq;
    s_message_dirty = true;
    mh_unlock();
    ESP_LOGI(TAG, "spotify: %s (%s, ttl %ds, cover %s)",
             title ? title : "", playing ? "playing" : "paused", ttl_s,
             copy || cover_keep ? "yes" : "music face");
}

void mh_display_clear_spotify(void) {
    mh_lock();
    s_spotify_active = false;
    s_spotify_until_ms = 0;
    free(s_spotify_cover);
    s_spotify_cover = NULL;
    s_spotify_cover_w = s_spotify_cover_h = 0;
    s_spotify_gen++;
    s_message_dirty = true;
    mh_unlock();
    ESP_LOGI(TAG, "spotify cleared");
}

bool mh_display_set_weather(const char *condition, bool has_temp,
                            double temp_c, const char *message, int ttl_s,
                            const char **face_name_out) {
    if (!condition) return false;
    if (strcmp(condition, "auto") == 0) {
        mh_lock();
        s_weather_active = false;
        s_weather_face = FACE_NONE;
        s_weather_until_ms = 0;
        s_message_dirty = true;
        mh_unlock();
        if (face_name_out) *face_name_out = "auto";
        ESP_LOGI(TAG, "weather cleared");
        return true;
    }

    face_t face;
    const char *label;
    const char *fallback;
    bool mild = false;  // temperature may override the expression
    if (strcmp(condition, "clear") == 0 || strcmp(condition, "sunny") == 0) {
        face = FACE_HAPPY;
        label = "\xe6\x99\xb4\xe5\xa4\xa9";  // 晴天
        fallback = "\xe4\xbb\x8a\xe5\xa4\xa9\xe9\x81\xa9\xe5\x90\x88"
                   "\xe5\x87\xba\xe9\x96\x80\xe8\xb5\xb0\xe8\xb5\xb0";
        mild = true;
    } else if (strcmp(condition, "cloudy") == 0 ||
               strcmp(condition, "overcast") == 0 ||
               strcmp(condition, "partly_cloudy") == 0) {
        face = FACE_WINK;
        label = "\xe9\x99\xb0\xe5\xa4\xa9";  // 陰天
        fallback = "\xe9\x9b\xb2\xe6\x9c\x89\xe9\xbb\x9e\xe5\xa4\x9a";
        mild = true;
    } else if (strcmp(condition, "rain") == 0 ||
               strcmp(condition, "drizzle") == 0) {
        face = FACE_RAIN;
        label = "\xe9\x9b\xa8\xe5\xa4\xa9";  // 雨天
        fallback = "\xe8\xa8\x98\xe5\xbe\x97\xe5\xb8\xb6\xe5\x82\x98";
    } else if (strcmp(condition, "thunderstorm") == 0 ||
               strcmp(condition, "storm") == 0) {
        face = FACE_WORRIED;
        label = "\xe9\x9b\xb7\xe9\x9b\xa8";  // 雷雨
        fallback = "\xe7\x9b\xa1\xe9\x87\x8f\xe5\xbe\x85\xe5\x9c\xa8"
                   "\xe5\xae\xa4\xe5\x85\xa7";
    } else if (strcmp(condition, "snow") == 0) {
        face = FACE_COFFEE;
        label = "\xe4\xb8\x8b\xe9\x9b\xaa";  // 下雪
        fallback = "\xe6\xb3\xa8\xe6\x84\x8f\xe4\xbf\x9d\xe6\x9a\x96"
                   "\xe9\x98\xb2\xe6\xbb\x91";
    } else if (strcmp(condition, "fog") == 0) {
        face = FACE_THINK;
        label = "\xe6\x9c\x89\xe9\x9c\xa7";  // 有霧
        fallback = "\xe5\x87\xba\xe9\x96\x80\xe6\xb3\xa8\xe6\x84\x8f"
                   "\xe8\xb7\xaf\xe6\xb3\x81";
    } else if (strcmp(condition, "windy") == 0) {
        face = FACE_SURPRISE;
        label = "\xe9\xa2\xa8\xe5\xa4\xa7";  // 風大
        fallback = "\xe5\xb0\x8f\xe5\xbf\x83\xe5\xbc\xb7\xe9\xa2\xa8";
        mild = true;
    } else if (strcmp(condition, "hot") == 0) {
        face = FACE_SURPRISE;
        label = "\xe7\x82\x8e\xe7\x86\xb1";  // 炎熱
        fallback = "\xe5\xa4\x9a\xe5\x96\x9d\xe6\xb0\xb4\xef\xbc\x8c"
                   "\xe5\x88\xa5\xe6\x9b\xac\xe5\xa4\xaa\xe4\xb9\x85";
    } else if (strcmp(condition, "cold") == 0) {
        face = FACE_COFFEE;
        label = "\xe5\xaf\x92\xe5\x86\xb7";  // 寒冷
        fallback = "\xe7\xa9\xbf\xe6\x9a\x96\xe4\xb8\x80\xe9\xbb\x9e";
    } else {
        return false;
    }
    if (mild && has_temp) {
        if (temp_c >= 32.0) face = FACE_SURPRISE;
        else if (temp_c <= 12.0) face = FACE_COFFEE;
    }
    if (ttl_s <= 0) ttl_s = 7200;

    char text[MH_MESSAGE_MAX];
    const char *line = message && message[0] ? message : fallback;
    if (has_temp) {
        // Round half away from zero without libm.
        int shown = (int)(temp_c + (temp_c >= 0 ? 0.5 : -0.5));
        snprintf(text, sizeof(text), "%s %d\xc2\xb0" "C\n%s",
                 label, shown, line);
    } else {
        snprintf(text, sizeof(text), "%s\n%s", label, line);
    }

    mh_lock();
    s_weather_active = true;
    s_weather_face = face;
    s_weather_until_ms = esp_timer_get_time() / 1000 + (int64_t)ttl_s * 1000;
    snprintf(s_weather_message, sizeof(s_weather_message), "%s", text);
    s_message_dirty = true;
    mh_unlock();
    if (face_name_out) *face_name_out = FACE_NAMES[face];
    ESP_LOGI(TAG, "weather: %s -> %s, ttl %ds", condition,
             FACE_NAMES[face], ttl_s);
    return true;
}

bool mh_display_set_sleep(const char *mode) {
    if (!mode) return false;
    int override;
    if (strcmp(mode, "on") == 0) override = 1;
    else if (strcmp(mode, "off") == 0) override = -1;
    else if (strcmp(mode, "auto") == 0) override = 0;
    else return false;
    mh_lock();
    s_sleep_override = override;
    s_message_dirty = true;
    mh_unlock();
    ESP_LOGI(TAG, "sleep mode: %s", mode);
    return true;
}

bool mh_display_sleep_active(void) { return s_sleep_active; }
bool mh_display_dimmed(void) { return s_dimmed; }

bool mh_display_sleep_wake(void) {
    if (!s_sleep_active) return false;
    // Startled, then shy: two picks back to back would need a timer, so
    // one shy pick with the woken message reads best on the small panel.
    mh_display_set_face("shy",
                        "\xe5\x97\xaf\xe2\x80\xa6\xe8\xa2\xab\xe4\xbd\xa0"
                        "\xe5\x90\xb5\xe9\x86\x92\xe4\xba\x86",  // 嗯…被你吵醒了
#if CONFIG_MISS_HELLO_SLEEP
                        CONFIG_MISS_HELLO_SLEEP_WAKE_S);
#else
                        6);
#endif
    ESP_LOGI(TAG, "sleep: woken by double knock");
    return true;
}

#if CONFIG_MISS_HELLO_SLEEP
// In the bedtime window by the wall clock? The clock is SNTP-set by
// device-key auth; before that (or with a nonsense year) stay awake.
static bool mh_sleep_scheduled(void) {
    time_t now = time(NULL);
    if (now < 1735689600) return false;  // before 2025: clock not set
    static bool tz_set = false;
    if (!tz_set) {
        setenv("TZ", CONFIG_MISS_HELLO_SLEEP_TZ, 1);
        tzset();
        tz_set = true;
    }
    struct tm tm;
    if (!localtime_r(&now, &tm)) return false;
    int start = CONFIG_MISS_HELLO_SLEEP_START_HOUR;
    int end = CONFIG_MISS_HELLO_SLEEP_END_HOUR;
    if (start == end) return false;
    return start < end ? (tm.tm_hour >= start && tm.tm_hour < end)
                       : (tm.tm_hour >= start || tm.tm_hour < end);
}
#endif

void mh_display_asset_updated(bool is_font) {
    mh_lock();
    s_asset_reopen = true;
    if (is_font) s_font_reload = true;
    s_invalidate = true;
    s_message_dirty = true;
    mh_unlock();
}

// The asset writer's lock: the tick holds it for its whole body, so an
// in-place overwrite never races a GIF/font read.
static SemaphoreHandle_t s_file_mutex = NULL;
static atomic_flag s_file_mutex_init = ATOMIC_FLAG_INIT;

void mh_display_assets_lock(void) {
    if (!s_file_mutex) {
        while (atomic_flag_test_and_set(&s_file_mutex_init)) vTaskDelay(1);
        if (!s_file_mutex) s_file_mutex = xSemaphoreCreateMutex();
        atomic_flag_clear(&s_file_mutex_init);
    }
    if (s_file_mutex) xSemaphoreTake(s_file_mutex, portMAX_DELAY);
}

void mh_display_assets_unlock(void) {
    if (s_file_mutex) xSemaphoreGive(s_file_mutex);
}

// --- Assets: mount, frame buffers, font -----------------------------------

static bool s_mounted = false;
static uint16_t *s_face_fb = NULL;    // MH_WIDTH x MH_FACE_ROWS, RGB565 BE
static uint16_t *s_status_fb = NULL;  // MH_WIDTH x MH_STATUS_ROWS
static uint16_t *s_snapshot = NULL;   // disposal-3 restore copy of s_face_fb
static bool s_status_drawn = false;
// Decode scratch, allocated with the frame buffers (PSRAM when available)
// instead of ~26 KB of internal BSS.
static int16_t *s_lzw_prefix = NULL;   // 4096 entries
static uint8_t *s_lzw_suffix = NULL;   // 4096
static uint8_t *s_lzw_stack = NULL;    // 4097
static uint8_t *s_glyph_alpha = NULL;  // 64x64

static void *mh_alloc(size_t size) {
    void *p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) p = heap_caps_malloc(size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    return p;
}

static bool mh_mount_assets(void) {
    if (s_mounted) return true;
    if (esp_littlefs_mounted("assets")) {
        s_mounted = true;
        return true;
    }
    const esp_vfs_littlefs_conf_t conf = {
        .base_path = MH_ASSETS_DIR,
        .partition_label = "assets",
        .format_if_mount_failed = false,  // never wipe: a failed mount means
                                          // the image was not flashed
    };
    esp_err_t err = esp_vfs_littlefs_register(&conf);
    if (err != ESP_OK) {
        static int failures = 0;  // tick retries: log at most every ~10 s
        if (failures++ % 20 == 0) {
            ESP_LOGW(TAG, "assets partition not mounted (%s); plain status screen",
                     esp_err_to_name(err));
        }
        return false;
    }
    s_mounted = true;
    s_status_drawn = false;
    ESP_LOGI(TAG, "assets mounted at " MH_ASSETS_DIR);
    return true;
}

bool mh_display_ensure_assets(void) {
    return mh_mount_assets();
}

// VLW smooth font (LovyanGFX/TFT_eSPI format, all int32 big-endian):
//   header 6x int32: gCount, version=11, fontSize, mboxY, ascent, descent
//   per glyph 7x int32: unicode, height, width, xAdvance, dY, dX, padding
//     (dY = baseline to glyph top, positive up; dX = cursor to glyph left)
//   bitmaps: width*height alpha bytes per glyph, row-major, glyph order
//   footer: name strings + smooth flag (unused here)
// Glyphs are sorted by unicode. The glyph table is parsed into PSRAM once;
// bitmaps are read from the file on demand.
typedef struct {
    uint32_t unicode;
    uint32_t bitmap_off;  // absolute file offset of the alpha bitmap
    int16_t height;
    int16_t width;
    int16_t x_advance;
    int16_t dy;
    int16_t dx;
} glyph_t;

static FILE *s_font_file = NULL;
static glyph_t *s_glyphs = NULL;
static int s_glyph_count = 0;
static int s_font_ascent = 16;
static int s_font_descent = 5;
static bool s_font_tried = false;
static uint16_t s_blend[256];  // alpha -> white over the status blue

static int32_t read_be32(const uint8_t *p) {
    return (int32_t)(((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
                     ((uint32_t)p[2] << 8) | (uint32_t)p[3]);
}

static bool mh_load_font(void) {
    if (s_glyphs) return true;
    if (s_font_tried) return false;
    s_font_tried = true;

    for (int a = 0; a < 256; a++) {
        int r = MH_BG_R + (255 - MH_BG_R) * a / 255;
        int g = MH_BG_G + (255 - MH_BG_G) * a / 255;
        int b = MH_BG_B + (255 - MH_BG_B) * a / 255;
        s_blend[a] = mh_rgb565_be(r, g, b);
    }

    FILE *f = fopen(MH_ASSETS_DIR "/font16.vlw", "rb");
    if (!f) {
        ESP_LOGW(TAG, "font16.vlw missing; status bar without text");
        return false;
    }
    uint8_t header[24];
    if (fread(header, 1, sizeof(header), f) != sizeof(header)) goto fail;
    int32_t count = read_be32(header);
    int32_t version = read_be32(header + 4);
    if (count <= 0 || count > 100000 || version != 11) {
        ESP_LOGW(TAG, "font16.vlw: bad header (count=%ld version=%ld)",
                 (long)count, (long)version);
        goto fail;
    }
    s_font_ascent = read_be32(header + 16);
    s_font_descent = read_be32(header + 20);
    if (s_font_ascent <= 0 || s_font_ascent > 64) s_font_ascent = 16;
    if (s_font_descent < 0 || s_font_descent > 64) s_font_descent = 5;

    glyph_t *glyphs = mh_alloc((size_t)count * sizeof(glyph_t));
    if (!glyphs) goto fail;
    uint32_t bitmap_off = (uint32_t)sizeof(header) + (uint32_t)count * 28;
    for (int32_t i = 0; i < count; i++) {
        uint8_t rec[28];
        if (fread(rec, 1, sizeof(rec), f) != sizeof(rec)) {
            free(glyphs);
            goto fail;
        }
        glyphs[i].unicode = (uint32_t)read_be32(rec);
        glyphs[i].height = (int16_t)read_be32(rec + 4);
        glyphs[i].width = (int16_t)read_be32(rec + 8);
        glyphs[i].x_advance = (int16_t)read_be32(rec + 12);
        glyphs[i].dy = (int16_t)read_be32(rec + 16);
        glyphs[i].dx = (int16_t)read_be32(rec + 20);
        glyphs[i].bitmap_off = bitmap_off;
        if (glyphs[i].width > 0 && glyphs[i].height > 0) {
            bitmap_off += (uint32_t)glyphs[i].width * (uint32_t)glyphs[i].height;
        }
    }
    s_glyphs = glyphs;
    s_glyph_count = (int)count;
    s_font_file = f;
    ESP_LOGI(TAG, "font16.vlw: %d glyphs, ascent %d descent %d",
             s_glyph_count, s_font_ascent, s_font_descent);
    return true;

fail:
    fclose(f);
    ESP_LOGW(TAG, "font16.vlw load failed; status bar without text");
    return false;
}

static const glyph_t *mh_glyph(uint32_t unicode) {
    if (!s_glyphs) return NULL;
    int lo = 0, hi = s_glyph_count - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (s_glyphs[mid].unicode == unicode) return &s_glyphs[mid];
        if (s_glyphs[mid].unicode < unicode) lo = mid + 1;
        else hi = mid - 1;
    }
    return NULL;
}

// Glyph for a codepoint, falling back to '?' so unknown characters still
// show (and advance) instead of vanishing.
static const glyph_t *mh_glyph_or_fallback(uint32_t unicode) {
    const glyph_t *g = mh_glyph(unicode);
    if (!g && unicode != '?') g = mh_glyph('?');
    return g;
}

static int mh_advance(uint32_t unicode) {
    const glyph_t *g = mh_glyph_or_fallback(unicode);
    if (g && g->x_advance > 0) return g->x_advance;
    return unicode < 0x80 ? 8 : 16;
}

// Decode one UTF-8 codepoint; invalid bytes become U+FFFD and consume one
// byte, so a truncated title can never wedge the renderer.
static uint32_t mh_utf8_next(const char **pp) {
    const uint8_t *p = (const uint8_t *)*pp;
    uint8_t c = p[0];
    if (c < 0x80) {
        *pp += 1;
        return c;
    }
    int len;
    uint32_t cp;
    if ((c & 0xE0) == 0xC0)      { len = 2; cp = c & 0x1F; }
    else if ((c & 0xF0) == 0xE0) { len = 3; cp = c & 0x0F; }
    else if ((c & 0xF8) == 0xF0) { len = 4; cp = c & 0x07; }
    else {
        *pp += 1;
        return 0xFFFD;
    }
    for (int i = 1; i < len; i++) {
        if ((p[i] & 0xC0) != 0x80) {
            *pp += 1;
            return 0xFFFD;
        }
        cp = (cp << 6) | (p[i] & 0x3F);
    }
    *pp += len;
    return cp;
}

// Draw one glyph with its baseline at (x, baseline) in the status buffer.
static void mh_draw_glyph(const glyph_t *g, int x, int baseline) {
    if (!g || !s_font_file || g->width <= 0 || g->height <= 0) return;
    if (g->width > 64 || g->height > 64) return;
    if (!s_glyph_alpha) return;
    uint8_t *alpha = s_glyph_alpha;
    size_t bytes = (size_t)g->width * (size_t)g->height;
    if (fseek(s_font_file, (long)g->bitmap_off, SEEK_SET) != 0) return;
    if (fread(alpha, 1, bytes, s_font_file) != bytes) return;
    int x0 = x + g->dx;
    int y0 = baseline - g->dy;
    for (int row = 0; row < g->height; row++) {
        int y = y0 + row;
        if (y < 0 || y >= MH_STATUS_ROWS) continue;
        uint16_t *line = s_status_fb + y * MH_WIDTH;
        const uint8_t *src = alpha + row * g->width;
        for (int col = 0; col < g->width; col++) {
            int px = x0 + col;
            if (px < 0 || px >= MH_WIDTH) continue;
            if (src[col]) line[px] = s_blend[src[col]];
        }
    }
}

#define MH_TEXT_PAD_X 8
#define MH_TEXT_MAX_LINES 2

// Render the message into s_status_fb: centred, wrapped to at most two
// lines, truncated with an ellipsis when it still does not fit.
static void mh_render_status(const char *message) {
    uint16_t bg = mh_bg_px();
    for (int i = 0; i < MH_WIDTH * MH_STATUS_ROWS; i++) s_status_fb[i] = bg;
    if (!message || !message[0]) message = "Miss \xe5\x93\x88\xe5\x9b\x89";  // Miss 哈囉
    if (!s_glyphs) return;

    uint32_t cps[MH_MESSAGE_MAX];
    int n = 0;
    const char *p = message;
    while (*p && n < MH_MESSAGE_MAX) cps[n++] = mh_utf8_next(&p);

    const int avail = MH_WIDTH - 2 * MH_TEXT_PAD_X;
    // Greedy wrap into line ranges over cps[].
    int line_start[MH_TEXT_MAX_LINES], line_end[MH_TEXT_MAX_LINES], line_width[MH_TEXT_MAX_LINES];
    int lines = 0;
    int i = 0;
    bool truncated = false;
    while (i < n && lines < MH_TEXT_MAX_LINES) {
        while (i < n && cps[i] == ' ') i++;  // no leading spaces
        if (i >= n) break;
        int start = i, width = 0;
        while (i < n && cps[i] != '\n') {
            int adv = mh_advance(cps[i]);
            if (width + adv > avail && i > start) break;
            width += adv;
            i++;
            if (width >= avail) break;
        }
        // Trim trailing spaces from the measured width.
        int end = i;
        while (end > start && cps[end - 1] == ' ') {
            end--;
            width -= mh_advance(' ');
        }
        line_start[lines] = start;
        line_end[lines] = end;
        line_width[lines] = width;
        lines++;
        if (i < n && cps[i] == '\n') i++;
    }
    if (i < n) truncated = true;

    if (truncated && lines == MH_TEXT_MAX_LINES) {
        int ell = mh_advance(0x2026);  // …
        int last = lines - 1;
        while (line_end[last] > line_start[last] &&
               line_width[last] + ell > avail) {
            line_end[last]--;
            line_width[last] = 0;
            for (int k = line_start[last]; k < line_end[last]; k++) {
                line_width[last] += mh_advance(cps[k]);
            }
        }
        line_width[last] += ell;
    }

    const int line_h = s_font_ascent + s_font_descent + 1;
    int block_h = lines * line_h;
    int top = (MH_STATUS_ROWS - block_h) / 2;
    if (top < 0) top = 0;
    for (int l = 0; l < lines; l++) {
        int baseline = top + l * line_h + s_font_ascent;
        int x = (MH_WIDTH - line_width[l]) / 2;
        if (x < MH_TEXT_PAD_X) x = MH_TEXT_PAD_X;
        for (int k = line_start[l]; k < line_end[l]; k++) {
            mh_draw_glyph(mh_glyph_or_fallback(cps[k]), x, baseline);
            x += mh_advance(cps[k]);
        }
        if (truncated && l == lines - 1) {
            mh_draw_glyph(mh_glyph_or_fallback(0x2026), x, baseline);
        }
    }
}

// --- GIF decoder -----------------------------------------------------------
//
// Streaming GIF87a/89a decoder: header, global/local colour tables,
// graphic control extensions (delay, transparency, disposal), image
// descriptors and LZW, compositing into s_face_fb. Only rows above the
// status bar (y < MH_FACE_ROWS) are composited; the rest of each frame is
// decoded and discarded. Interlaced frames are de-interlaced by row
// mapping. The file loops by seeking back to the first block.

typedef struct {
    FILE *f;
    long data_start;          // offset of the first block after the header
    uint16_t gct[256];
    int gct_size;
    uint8_t bg_index;
    // Pending disposal from the frame last drawn.
    int pending_disposal;
    int pending_x, pending_y, pending_w, pending_h;
    // Sub-block reader for image data.
    uint8_t block[255];
    int block_len;
    int block_pos;
    bool block_done;
} gif_t;

static gif_t s_gif;
static face_t s_playing = FACE_NONE;

// Dirty rectangle in s_face_fb coordinates, reset each tick.
static int s_dirty_x0, s_dirty_y0, s_dirty_x1, s_dirty_y1;

static void mh_dirty_reset(void) {
    s_dirty_x0 = MH_WIDTH;
    s_dirty_y0 = MH_FACE_ROWS;
    s_dirty_x1 = 0;
    s_dirty_y1 = 0;
}

static void mh_dirty_add(int x, int y, int w, int h) {
    int x1 = x + w, y1 = y + h;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x1 > MH_WIDTH) x1 = MH_WIDTH;
    if (y1 > MH_FACE_ROWS) y1 = MH_FACE_ROWS;
    if (x >= x1 || y >= y1) return;
    if (x < s_dirty_x0) s_dirty_x0 = x;
    if (y < s_dirty_y0) s_dirty_y0 = y;
    if (x1 > s_dirty_x1) s_dirty_x1 = x1;
    if (y1 > s_dirty_y1) s_dirty_y1 = y1;
}

static bool gif_read_exact(FILE *f, uint8_t *buf, size_t n) {
    return fread(buf, 1, n, f) == n;
}

static int gif_read_palette(FILE *f, int size, uint16_t *pal) {
    uint8_t rgb[256 * 3];
    if (size > 256 || !gif_read_exact(f, rgb, (size_t)size * 3)) return -1;
    for (int i = 0; i < size; i++) {
        pal[i] = mh_rgb565_be(rgb[i * 3], rgb[i * 3 + 1], rgb[i * 3 + 2]);
    }
    return size;
}

// Skip extension sub-blocks (size byte + data, ended by a zero size).
// When `first` is non-NULL the first sub-block is copied there (up to
// first_cap bytes) and its size returned; -1 on EOF/corruption.
static int gif_skip_sub_blocks(FILE *f, uint8_t *first, int first_cap) {
    int first_size = -1;
    for (;;) {
        int size = fgetc(f);
        if (size == EOF) return -1;
        if (size == 0) return first_size < 0 ? 0 : first_size;
        uint8_t buf[255];
        if (!gif_read_exact(f, buf, (size_t)size)) return -1;
        if (first_size < 0) {
            first_size = size;
            if (first) memcpy(first, buf, (size_t)(size < first_cap ? size : first_cap));
        }
    }
}

static bool gif_open_stream(FILE *f, face_t face, const char *label) {
    if (s_gif.f) {
        fclose(s_gif.f);
        s_gif.f = NULL;
    }
    s_playing = face;
    if (!f) {
        static face_t last_failed = FACE_NONE;
        static int failures = 0;
        if (face != last_failed || failures++ % 20 == 0) {
            ESP_LOGW(TAG, "%s missing", label);
        }
        last_failed = face;
        return false;
    }
    uint8_t header[13];
    if (!gif_read_exact(f, header, sizeof(header)) ||
        memcmp(header, "GIF8", 4) != 0) {
        ESP_LOGW(TAG, "%s: not a GIF", label);
        fclose(f);
        return false;
    }
    s_gif.bg_index = header[11];
    s_gif.gct_size = 0;
    if (header[10] & 0x80) {
        int size = 2 << (header[10] & 0x07);
        if (gif_read_palette(f, size, s_gif.gct) < 0) {
            fclose(f);
            return false;
        }
        s_gif.gct_size = size;
    }
    s_gif.f = f;
    s_gif.data_start = ftell(f);
    s_gif.pending_disposal = 0;
    // A new expression starts from a clean slate; its first frame is a
    // full opaque image in our assets, and transparency over the status
    // blue is the least surprising fallback.
    uint16_t bg = mh_bg_px();
    for (int i = 0; i < MH_WIDTH * MH_FACE_ROWS; i++) s_face_fb[i] = bg;
    mh_dirty_add(0, 0, MH_WIDTH, MH_FACE_ROWS);
    return true;
}

// Whether s_gif.f is the custom GIF's stream. An urgent/voice/Spotify
// interlude opens a named face over it (closing the custom stream); when
// the interlude ends the custom GIF must reopen from s_playing_buf, not
// keep playing the interlude's face.
static bool s_gif_is_custom = false;

static bool gif_open(face_t face) {
    s_gif_is_custom = false;
    return gif_open_stream(fopen(FACE_FILES[face], "rb"), face,
                           FACE_FILES[face]);
}

// The downloaded GIF, decoded from PSRAM. Ownership: setters replace the
// pending s_custom_buf under the lock (freeing only a never-played copy);
// the tick steals it into s_playing_buf when the generation moves and
// frees the previous playing copy itself, so no stream ever reads freed
// memory.
static uint8_t *s_playing_buf = NULL;
static size_t s_playing_len = 0;
static uint32_t s_playing_custom_gen = 0;
static bool gif_open_custom(uint8_t *buf, size_t len, uint32_t gen) {
    s_playing_custom_gen = gen;
    bool ok = gif_open_stream(fmemopen(buf, len, "rb"), FACE_NONE,
                              "custom GIF");
    s_gif_is_custom = ok;
    return ok;
}

// Next byte of LZW image data, or -1 at the block terminator / EOF.
static int gif_data_byte(gif_t *g) {
    if (g->block_done) return -1;
    if (g->block_pos >= g->block_len) {
        int size = fgetc(g->f);
        if (size == EOF || size == 0) {
            g->block_done = true;
            return -1;
        }
        if (!gif_read_exact(g->f, g->block, (size_t)size)) {
            g->block_done = true;
            return -1;
        }
        g->block_len = size;
        g->block_pos = 0;
    }
    return g->block[g->block_pos++];
}

static int gif_interlace_row(int seq_row, int height) {
    static const int start[4] = {0, 4, 2, 1};
    static const int stride[4] = {8, 8, 4, 2};
    for (int pass = 0; pass < 4; pass++) {
        if (start[pass] >= height) continue;
        int count = (height - 1 - start[pass]) / stride[pass] + 1;
        if (seq_row < count) return start[pass] + seq_row * stride[pass];
        seq_row -= count;
    }
    return height - 1;
}

// Apply the previous frame's disposal before drawing the next one.
static void gif_apply_disposal(gif_t *g) {
    if (g->pending_disposal == 2) {
        // Restore to background colour.
        uint16_t bg = g->bg_index < g->gct_size ? g->gct[g->bg_index] : mh_bg_px();
        int y1 = g->pending_y + g->pending_h;
        if (y1 > MH_FACE_ROWS) y1 = MH_FACE_ROWS;
        for (int y = g->pending_y; y < y1; y++) {
            if (y < 0) continue;
            for (int x = g->pending_x; x < g->pending_x + g->pending_w; x++) {
                if (x >= 0 && x < MH_WIDTH) s_face_fb[y * MH_WIDTH + x] = bg;
            }
        }
        mh_dirty_add(g->pending_x, g->pending_y, g->pending_w, g->pending_h);
    } else if (g->pending_disposal == 3 && s_snapshot) {
        // Restore the snapshot taken before that frame was drawn.
        memcpy(s_face_fb, s_snapshot, MH_WIDTH * MH_FACE_ROWS * sizeof(uint16_t));
        mh_dirty_add(g->pending_x, g->pending_y, g->pending_w, g->pending_h);
    }
    g->pending_disposal = 0;
}

// Decode one image's LZW data into s_face_fb. Returns false on corruption
// (the caller reopens the file next tick rather than trusting the stream).
static bool gif_decode_image(gif_t *g, int fx, int fy, int fw, int fh,
                             bool interlaced, const uint16_t *pal, int pal_size,
                             int trans_index) {
    int min_code = fgetc(g->f);
    if (min_code < 2 || min_code > 8) return false;
    g->block_len = g->block_pos = 0;
    g->block_done = false;

    const int clear = 1 << min_code;
    const int eoi = clear + 1;
    int16_t *prefix = s_lzw_prefix;
    uint8_t *suffix = s_lzw_suffix;
    uint8_t *stack = s_lzw_stack;
    if (!prefix || !suffix || !stack) return false;

    int code_size = min_code + 1;
    int next_code = eoi + 1;
    int prev_code = -1;
    uint8_t first_char = 0;
    uint32_t bit_buf = 0;
    int bit_cnt = 0;

    const long total = (long)fw * fh;
    long out = 0;
    int out_x = 0, seq_row = 0;
    int row = interlaced ? gif_interlace_row(0, fh) : 0;

    while (out < total) {
        while (bit_cnt < code_size) {
            int byte = gif_data_byte(g);
            if (byte < 0) return out >= total;  // truncated stream
            bit_buf |= (uint32_t)byte << bit_cnt;
            bit_cnt += 8;
        }
        int code = (int)(bit_buf & ((1u << code_size) - 1));
        bit_buf >>= code_size;
        bit_cnt -= code_size;

        if (code == clear) {
            code_size = min_code + 1;
            next_code = eoi + 1;
            prev_code = -1;
            continue;
        }
        if (code == eoi) break;
        if (code > next_code || (code == next_code && prev_code < 0)) {
            return false;  // corrupt stream
        }

        int sp = 0;
        int walk = code;
        if (code == next_code) {  // KwKwK: entry not in the table yet
            stack[sp++] = first_char;
            walk = prev_code;
        }
        while (walk > eoi) {
            if (sp >= 4097) return false;
            stack[sp++] = suffix[walk];
            walk = prefix[walk];
        }
        first_char = (uint8_t)walk;  // root symbol (< clear, or clear/eoi
                                     // never reach here as table roots)
        if (walk >= clear) return false;
        stack[sp++] = first_char;

        while (sp > 0 && out < total) {
            uint8_t idx = stack[--sp];
            int ax = fx + out_x;
            int ay = fy + row;
            if (idx != trans_index && ax >= 0 && ax < MH_WIDTH &&
                ay >= 0 && ay < MH_FACE_ROWS && idx < pal_size) {
                s_face_fb[ay * MH_WIDTH + ax] = pal[idx];
            }
            out++;
            if (++out_x >= fw) {
                out_x = 0;
                seq_row++;
                if (seq_row < fh) {
                    row = interlaced ? gif_interlace_row(seq_row, fh) : seq_row;
                }
            }
        }

        if (prev_code >= 0 && next_code < 4096) {
            prefix[next_code] = (int16_t)prev_code;
            suffix[next_code] = first_char;
            next_code++;
            if (next_code == (1 << code_size) && code_size < 12) code_size++;
        }
        prev_code = code;
    }
    // Drain any remaining sub-blocks so the next block starts cleanly.
    while (gif_data_byte(g) >= 0) {
    }
    return true;
}

// Decode the next frame; returns its delay in ms, or -1 when the stream is
// unusable (caller reopens). Loops at the trailer.
static int gif_next_frame(gif_t *g) {
    int delay_ms = 100;
    int disposal = 0;
    int trans_index = -1;
    int loops = 0;

    for (;;) {
        int marker = fgetc(g->f);
        if (marker == EOF || marker == 0x3B) {  // EOF or trailer: loop
            if (++loops > 1) return -1;         // no frames in the file
            if (fseek(g->f, g->data_start, SEEK_SET) != 0) return -1;
            delay_ms = 100;
            disposal = 0;
            trans_index = -1;
            continue;
        }
        if (marker == 0x21) {  // extension
            int label = fgetc(g->f);
            if (label == EOF) return -1;
            uint8_t first[16];
            int size = gif_skip_sub_blocks(g->f, first, sizeof(first));
            if (size < 0) return -1;
            if (label == 0xF9 && size >= 4) {  // graphic control
                disposal = (first[0] >> 2) & 0x07;
                delay_ms = (first[1] | (first[2] << 8)) * 10;
                trans_index = (first[0] & 0x01) ? first[3] : -1;
            }
            continue;
        }
        if (marker != 0x2C) return -1;  // unknown block: stream is lost

        uint8_t desc[9];
        if (!gif_read_exact(g->f, desc, sizeof(desc))) return -1;
        int fx = desc[0] | (desc[1] << 8);
        int fy = desc[2] | (desc[3] << 8);
        int fw = desc[4] | (desc[5] << 8);
        int fh = desc[6] | (desc[7] << 8);
        bool interlaced = (desc[8] & 0x40) != 0;
        if (fw <= 0 || fh <= 0 || fw > 1024 || fh > 1024) return -1;

        static uint16_t lct[256];
        const uint16_t *pal = g->gct;
        int pal_size = g->gct_size;
        if (desc[8] & 0x80) {
            int size = 2 << (desc[8] & 0x07);
            if (gif_read_palette(g->f, size, lct) < 0) return -1;
            pal = lct;
            pal_size = size;
        }
        if (pal_size == 0) return -1;

        gif_apply_disposal(g);
        if (disposal == 3 && s_snapshot) {
            memcpy(s_snapshot, s_face_fb, MH_WIDTH * MH_FACE_ROWS * sizeof(uint16_t));
        }
        if (!gif_decode_image(g, fx, fy, fw, fh, interlaced, pal, pal_size,
                              trans_index)) {
            return -1;
        }
        mh_dirty_add(fx, fy, fw, fh);
        g->pending_disposal = disposal;
        g->pending_x = fx;
        g->pending_y = fy;
        g->pending_w = fw;
        g->pending_h = fh;
        // Browsers treat a 0-1 cs delay as 100 ms; clamp for sanity.
        if (delay_ms < 20) delay_ms = 100;
        if (delay_ms > 1000) delay_ms = 1000;
        return delay_ms;
    }
}

// --- Blitting --------------------------------------------------------------

#define MH_BLIT_ROWS 16
static uint16_t *s_pack_buf = NULL;  // MH_WIDTH x MH_BLIT_ROWS

// Send a rectangle of a full-width frame buffer through the draw callback,
// packing rows when the rectangle is not full width.
static bool mh_blit(mh_draw_cb_t draw, void *ctx, const uint16_t *fb,
                    int fb_y0, int x, int y, int w, int h) {
    bool ok = true;
    for (int done = 0; done < h; done += MH_BLIT_ROWS) {
        int rows = h - done < MH_BLIT_ROWS ? h - done : MH_BLIT_ROWS;
        const uint16_t *src = fb + (size_t)(y - fb_y0 + done) * MH_WIDTH + x;
        if (x == 0 && w == MH_WIDTH) {
            if (!draw(x, y + done, w, rows, src, ctx)) ok = false;
        } else {
            for (int r = 0; r < rows; r++) {
                memcpy(s_pack_buf + r * w, src + (size_t)r * MH_WIDTH,
                       (size_t)w * sizeof(uint16_t));
            }
            if (!draw(x, y + done, w, rows, s_pack_buf, ctx)) ok = false;
        }
    }
    return ok;
}

// Plain blue screen when the assets are unavailable.
static bool mh_draw_fallback(mh_draw_cb_t draw, void *ctx) {
    if (!s_pack_buf) return false;
    uint16_t bg = mh_bg_px();
    for (int i = 0; i < MH_WIDTH * MH_BLIT_ROWS; i++) s_pack_buf[i] = bg;
    bool ok = true;
    for (int y = 0; y < MH_HEIGHT; y += MH_BLIT_ROWS) {
        int rows = MH_HEIGHT - y < MH_BLIT_ROWS ? MH_HEIGHT - y : MH_BLIT_ROWS;
        if (!draw(0, y, MH_WIDTH, rows, s_pack_buf, ctx)) ok = false;
    }
    return ok;
}

// --- Tick ------------------------------------------------------------------

static led_state_t s_prev_state = LED_STATE_BOOT;
static int64_t s_state_since_ms = 0;
static bool s_fallback_drawn = false;

static uint32_t s_spotify_drawn_gen = 0;
static bool s_spotify_showing = false;  // the cover is what is on screen

static int mh_tick_locked(mh_draw_cb_t draw, void *ctx) {
    if (!draw) return 100;

    int64_t now_ms = esp_timer_get_time() / 1000;
    char message[MH_MESSAGE_MAX];
#if CONFIG_MISS_HELLO_SLEEP
    bool sleep_scheduled = mh_sleep_scheduled();
#endif
    mh_lock();
    led_state_t state = s_state;
    led_voice_t voice = s_voice;
    bool message_dirty = s_message_dirty;
    bool invalidate = s_invalidate;
    if (s_pick != FACE_NONE && s_pick_until_ms > 0 && now_ms >= s_pick_until_ms) {
        s_pick = FACE_NONE;  // the pick's time is up: back to automatic
        s_pick_until_ms = 0;
        s_pick_has_message = false;
        message_dirty = true;
    }
    if (s_spotify_active && now_ms >= s_spotify_until_ms) {
        s_spotify_active = false;  // no refresh: playback stopped / agent gone
        free(s_spotify_cover);
        s_spotify_cover = NULL;
        s_spotify_cover_w = s_spotify_cover_h = 0;
        s_spotify_gen++;
        message_dirty = true;
        ESP_LOGI(TAG, "spotify expired; back to automatic");
    }
    if (s_weather_active && now_ms >= s_weather_until_ms) {
        s_weather_active = false;  // stale weather: back to automatic
        s_weather_face = FACE_NONE;
        message_dirty = true;
        ESP_LOGI(TAG, "weather expired; back to automatic");
    }
    face_t pick = s_pick;
    bool custom_active = s_custom_wanted &&
                         (s_custom_buf != NULL || s_playing_buf != NULL);
    uint32_t custom_gen = s_custom_gen;
    bool spotify_active = s_spotify_active;
    bool spotify_has_cover = s_spotify_cover != NULL;
    uint32_t spotify_gen = s_spotify_gen;
    bool weather_active = s_weather_active;
    face_t weather_face = s_weather_face;
    int sleep_override = s_sleep_override;
    // Recency: Spotify vs the agent's pick / custom GIF.
    bool spotify_wins = spotify_active &&
                        ((pick == FACE_NONE && !custom_active) ||
                         s_spotify_seq > s_pick_seq);
    // Weather is ambient: any pick / custom GIF / Spotify display, a
    // voice state or an urgent state covers it (face and message alike).
    bool weather_wins = weather_active && pick == FACE_NONE &&
                        !custom_active && !spotify_active &&
                        voice == LED_VOICE_IDLE && !state_is_urgent(state);
#if CONFIG_MISS_HELLO_SLEEP
    // Bedtime: forced, or the nightly schedule (checked each tick; the
    // wall-clock read is cheap next to a GIF frame). It sits below a
    // pick / custom GIF / Spotify / voice / urgent state (those show
    // through undimmed, e.g. the double-knock wake reaction) and above
    // weather, the connection state and the idle rotation.
    bool sleep_active = sleep_override > 0 ||
                        (sleep_override == 0 && sleep_scheduled);
#else
    bool sleep_active = sleep_override > 0;
#endif
    bool sleep_showing = sleep_active && pick == FACE_NONE &&
                         !custom_active && !spotify_active &&
                         voice == LED_VOICE_IDLE && !state_is_urgent(state);
    if (sleep_active != s_sleep_active) {
        ESP_LOGI(TAG, "sleep %s", sleep_active ? "on" : "off");
        message_dirty = true;
    }
    s_sleep_active = sleep_active;
    s_dimmed = sleep_showing;
    if (sleep_showing) weather_wins = false;
    memcpy(message,
           spotify_wins ? s_spotify_message
           : s_custom_has_message ? s_custom_message
           : s_pick_has_message ? s_pick_message
           : weather_wins ? s_weather_message
           : sleep_showing ? "\xe6\x99\x9a\xe5\xae\x89\xef\xbc\x8c"
                             "Julian\n\xe6\x98\x8e\xe5\xa4\xa9\xe8\xa6\x8b"
                             // 晚安，Julian / 明天見
                          : s_message,
           sizeof(message));
    bool asset_reopen = s_asset_reopen;
    bool font_reload = s_font_reload;
    s_asset_reopen = false;
    s_font_reload = false;
    s_message_dirty = false;
    s_invalidate = false;
    mh_unlock();

    if (state != s_prev_state) {
        s_prev_state = state;
        s_state_since_ms = now_ms;
    }

    face_t face = face_for_voice(voice);
    bool urgent = state_is_urgent(state);
    bool show_spotify = face == FACE_NONE && spotify_wins && !urgent;
    bool play_custom = face == FACE_NONE && custom_active && !urgent &&
                       !show_spotify;
    if (face == FACE_NONE && pick != FACE_NONE && !urgent && !show_spotify) {
        face = pick;  // the agent's pick beats the state and idle rotation
    }
    if (show_spotify && !spotify_has_cover) {
        face = FACE_MUSIC;  // no cover: she dances to it instead
    }
    if (face == FACE_NONE && weather_wins && !show_spotify) {
        face = weather_face;  // ambient weather, below pick/Spotify/urgent
    }
    if (face == FACE_NONE && sleep_showing && !show_spotify) {
        face = FACE_SLEEP;  // bedtime, above weather/state/idle
    }
    if (face == FACE_NONE && !show_spotify) {
        face = face_for_state(state);
        if (state == LED_STATE_WS_CONNECTED &&
            now_ms - s_state_since_ms > MH_IDLE_AFTER_MS) {
            int64_t idle = now_ms - s_state_since_ms - MH_IDLE_AFTER_MS;
            face = IDLE_FACES[(idle / MH_IDLE_STEP_MS) %
                              (int)(sizeof(IDLE_FACES) / sizeof(IDLE_FACES[0]))];
        }
    }

    if (!s_face_fb || !s_status_fb || !s_pack_buf || !s_lzw_prefix) {
        if (!s_face_fb) s_face_fb = mh_alloc(MH_WIDTH * MH_FACE_ROWS * sizeof(uint16_t));
        if (!s_status_fb) s_status_fb = mh_alloc(MH_WIDTH * MH_STATUS_ROWS * sizeof(uint16_t));
        if (!s_snapshot) s_snapshot = mh_alloc(MH_WIDTH * MH_FACE_ROWS * sizeof(uint16_t));
        if (!s_pack_buf) s_pack_buf = mh_alloc(MH_WIDTH * MH_BLIT_ROWS * sizeof(uint16_t));
        if (!s_lzw_prefix) s_lzw_prefix = mh_alloc(4096 * sizeof(int16_t));
        if (!s_lzw_suffix) s_lzw_suffix = mh_alloc(4096);
        if (!s_lzw_stack) s_lzw_stack = mh_alloc(4097);
        if (!s_glyph_alpha) s_glyph_alpha = mh_alloc(64 * 64);
        if (!s_face_fb || !s_status_fb || !s_pack_buf || !s_lzw_prefix ||
            !s_lzw_suffix || !s_lzw_stack) {
            ESP_LOGE(TAG, "frame buffer alloc failed");
            if (invalidate || message_dirty || !s_fallback_drawn) {
                s_fallback_drawn = mh_draw_fallback(draw, ctx);
            }
            if (s_fallback_drawn &&
                state == LED_STATE_PAIRING_CONFIRM_REQUIRED) {
                s_pairing_drawn = true;
            }
            return 500;
        }
        // s_snapshot is optional: without it disposal 3 keeps the frame.
    }

    if (!mh_mount_assets()) {
        if (invalidate || message_dirty || !s_fallback_drawn) {
            s_fallback_drawn = mh_draw_fallback(draw, ctx);
        }
        if (s_fallback_drawn &&
            state == LED_STATE_PAIRING_CONFIRM_REQUIRED) {
            s_pairing_drawn = true;
        }
        return 500;
    }
    s_fallback_drawn = false;
    if (font_reload) {
        if (s_font_file) fclose(s_font_file);
        s_font_file = NULL;
        free(s_glyphs);
        s_glyphs = NULL;
        s_glyph_count = 0;
        s_font_tried = false;
        s_status_drawn = false;
    }
    mh_load_font();
    if (asset_reopen && s_gif.f && s_playing != FACE_NONE) {
        fclose(s_gif.f);  // the file under it was replaced in place
        s_gif.f = NULL;
        s_playing = FACE_NONE;  // reopened below; a custom GIF is in PSRAM
    }

    mh_dirty_reset();
    if (play_custom &&
        (custom_gen != s_playing_custom_gen || !s_gif.f ||
         !s_gif_is_custom)) {
        // Steal the pending copy; free the previous playing one here, in
        // the tick task, after closing its stream. With no pending copy
        // (an urgent/voice/Spotify interlude covered the custom GIF),
        // reopen the retained playing copy instead.
        if (s_gif.f) {
            fclose(s_gif.f);
            s_gif.f = NULL;
        }
        mh_lock();
        uint8_t *buf = s_custom_buf;
        size_t len = s_custom_len;
        s_custom_buf = NULL;
        s_custom_len = 0;
        mh_unlock();
        if (buf) {
            free(s_playing_buf);
            s_playing_buf = buf;
            s_playing_len = len;
        }
        if (!s_playing_buf ||
            !gif_open_custom(s_playing_buf, s_playing_len, custom_gen)) {
            free(s_playing_buf);
            s_playing_buf = NULL;
            s_playing_len = 0;
            play_custom = false;  // fall through to the named face
        }
    }
    if (!play_custom && !(show_spotify && spotify_has_cover) &&
        (face != s_playing || !s_gif.f)) {
        if (!gif_open(face)) {
            // Missing/corrupt expression: blue face area, status bar below,
            // retry the open on a later tick.
            uint16_t bg = mh_bg_px();
            for (int i = 0; i < MH_WIDTH * MH_FACE_ROWS; i++) s_face_fb[i] = bg;
            mh_blit(draw, ctx, s_face_fb, 0, 0, 0, MH_WIDTH, MH_FACE_ROWS);
            if (message_dirty || invalidate || !s_status_drawn) {
                mh_render_status(message);
                s_status_drawn = mh_blit(draw, ctx, s_status_fb, MH_STATUS_Y,
                                         0, MH_STATUS_Y, MH_WIDTH, MH_STATUS_ROWS);
            }
            return 500;
        }
    }

    if (show_spotify && spotify_has_cover) {
        // Still cover, centred in the face area, integer-upscaled when
        // small. Redrawn only when it changes or was covered.
        if (spotify_gen != s_spotify_drawn_gen || invalidate ||
            !s_spotify_showing) {
            mh_lock();
            const uint16_t *cover = s_spotify_cover;
            int cw = s_spotify_cover_w, ch = s_spotify_cover_h;
            uint16_t bg = mh_bg_px();
            for (int i = 0; i < MH_WIDTH * MH_FACE_ROWS; i++) s_face_fb[i] = bg;
            if (cover && cw > 0 && ch > 0) {
                int scale = MH_WIDTH / cw;
                int scale_h = MH_FACE_ROWS / ch;
                if (scale_h < scale) scale = scale_h;
                if (scale < 1) scale = 1;
                if (scale > 3) scale = 3;
                int dw = cw * scale, dh = ch * scale;
                int x0 = (MH_WIDTH - dw) / 2, y0 = (MH_FACE_ROWS - dh) / 2;
                for (int y = 0; y < dh; y++) {
                    const uint16_t *src = cover + (size_t)(y / scale) * cw;
                    uint16_t *dst = s_face_fb + (size_t)(y0 + y) * MH_WIDTH + x0;
                    for (int x = 0; x < dw; x++) dst[x] = src[x / scale];
                }
            }
            mh_unlock();
            if (s_gif.f) {
                fclose(s_gif.f);
                s_gif.f = NULL;
            }
            s_playing = FACE_NONE;
            bool ok = mh_blit(draw, ctx, s_face_fb, 0, 0, 0,
                              MH_WIDTH, MH_FACE_ROWS);
            if (message_dirty || invalidate || !s_status_drawn) {
                mh_render_status(message);
                if (!mh_blit(draw, ctx, s_status_fb, MH_STATUS_Y, 0,
                             MH_STATUS_Y, MH_WIDTH, MH_STATUS_ROWS)) {
                    ok = false;
                } else {
                    s_status_drawn = true;
                }
            }
            if (ok) {
                s_spotify_drawn_gen = spotify_gen;
                s_spotify_showing = true;
            } else {
                mh_display_invalidate();
            }
        }
        return 500;
    }

    s_spotify_showing = false;
    int delay_ms = gif_next_frame(&s_gif);
    if (delay_ms < 0) {
        ESP_LOGW(TAG, "GIF decode failed, reopening");
        fclose(s_gif.f);
        s_gif.f = NULL;
        return 500;  // back off: a corrupt file would fail every tick
    }

    if (invalidate) mh_dirty_add(0, 0, MH_WIDTH, MH_FACE_ROWS);
    bool ok = true;
    if (s_dirty_x1 > s_dirty_x0 && s_dirty_y1 > s_dirty_y0) {
        ok = mh_blit(draw, ctx, s_face_fb, 0, s_dirty_x0, s_dirty_y0,
                     s_dirty_x1 - s_dirty_x0, s_dirty_y1 - s_dirty_y0);
    }
    if (message_dirty || invalidate || !s_status_drawn) {
        mh_render_status(message);
        if (!mh_blit(draw, ctx, s_status_fb, MH_STATUS_Y, 0, MH_STATUS_Y,
                     MH_WIDTH, MH_STATUS_ROWS)) {
            ok = false;
        } else {
            s_status_drawn = true;
        }
    }
    if (!ok) mh_display_invalidate();  // repaint next tick (e.g. image mode
                                       // covered the screen mid-frame)
    if (ok && state == LED_STATE_PAIRING_CONFIRM_REQUIRED) {
        s_pairing_drawn = true;  // the confirm screen really is on show
    }
    return delay_ms;
}

int mh_display_tick(mh_draw_cb_t draw, void *ctx) {
    mh_display_assets_lock();
    int delay_ms = mh_tick_locked(draw, ctx);
    mh_display_assets_unlock();
    return delay_ms;
}
