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
 * distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
 * KIND, either express or implied. See the License for the specific
 * language governing permissions and limitations under the License.
 */

// See miss_hello_bridge.h. The bridge is the owner's Cloudflare Worker +
// Durable Object (esp32-miss/bridge): state pushes over wss, events back
// over the same socket. This module owns the socket, the RGB LED and the
// face_url download; expression/message rendering stays in
// miss_hello_display.c, shared with miss_hello.set_face.

#include "miss_hello_bridge.h"

#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_websocket_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "led_strip.h"
#include "miss_hello_display.h"
#include "sdkconfig.h"
#include "wifi_mgr.h"

static const char *TAG = "mh_bridge";

// The S3-LCD-1.47B's addressable RGB LED (official schematic).
#define MH_LED_GPIO 38
#define MH_FACE_URL_MAX (2 * 1024 * 1024)  // a 172x320 GIF is ~0.5 MB

static esp_websocket_client_handle_t s_ws = NULL;
static led_strip_handle_t s_led = NULL;
static char s_face_url[512] = "";
static int s_face_version = -1;
static char s_led_hex[8] = "#000000";  // last state LED colour
static bool s_led_asleep = false;     // face down: LED held off
static bool s_led_night = false;      // bedtime dimmed: LED held off

static void mh_led_set(const char *hex) {
    if (!hex || hex[0] != '#' || strlen(hex) != 7) return;
    long rgb = strtol(hex + 1, NULL, 16);
    if (!s_led) {
        led_strip_config_t strip = {
            .strip_gpio_num = MH_LED_GPIO,
            .max_leds = 1,
        };
        led_strip_rmt_config_t rmt = {.resolution_hz = 10 * 1000 * 1000};
        if (led_strip_new_rmt_device(&strip, &rmt, &s_led) != ESP_OK) {
            ESP_LOGW(TAG, "RGB LED init failed");
            return;
        }
    }
    snprintf(s_led_hex, sizeof(s_led_hex), "%s", hex);
    if (s_led_asleep || s_led_night) return;  // remembered; restored later
    // Dim: the LED sits behind a light guide next to the screen.
    led_strip_set_pixel(s_led, 0, ((rgb >> 16) & 0xff) / 4,
                        ((rgb >> 8) & 0xff) / 4, (rgb & 0xff) / 4);
    led_strip_refresh(s_led);
}

void mh_bridge_led_sleep(bool asleep) {
    s_led_asleep = asleep;
    if (!s_led) return;
    if (asleep || s_led_night) {
        led_strip_set_pixel(s_led, 0, 0, 0, 0);
        led_strip_refresh(s_led);
    } else {
        mh_led_set(s_led_hex);
    }
}

// Download a GIF into PSRAM and hand it to the display (which copies it).
static bool mh_fetch_face_url(const char *url, const char *message) {
    // HTTPS only: a plaintext URL would let anyone on the path swap the
    // GIF (and the bridge state that carries it is already authenticated).
    if (strncmp(url, "https://", 8) != 0) {
        ESP_LOGW(TAG, "face_url rejected (not https): %s", url);
        return false;
    }
    esp_http_client_config_t cfg = {
        .url = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 15000,
    };
    esp_http_client_handle_t http = esp_http_client_init(&cfg);
    if (!http) return false;
    bool ok = false;
    uint8_t *buf = NULL;
    if (esp_http_client_open(http, 0) == ESP_OK &&
        esp_http_client_fetch_headers(http) >= 0 &&
        esp_http_client_get_status_code(http) == 200) {
        int len = esp_http_client_get_content_length(http);
        if (len > 0 && len <= MH_FACE_URL_MAX) {
            buf = heap_caps_malloc((size_t)len, MALLOC_CAP_SPIRAM);
            if (buf && esp_http_client_read_response(http, (char *)buf, len) == len) {
                ok = mh_display_set_custom_gif(buf, (size_t)len, message);
            }
        } else {
            ESP_LOGW(TAG, "face_url size %d out of range", len);
        }
    } else {
        ESP_LOGW(TAG, "face_url fetch failed: %s", url);
    }
    free(buf);
    esp_http_client_close(http);
    esp_http_client_cleanup(http);
    if (ok) ESP_LOGI(TAG, "face_url playing: %s", url);
    return ok;
}

static void mh_apply_state(cJSON *state) {
    const cJSON *face = cJSON_GetObjectItem(state, "face");
    const cJSON *message = cJSON_GetObjectItem(state, "message");
    const cJSON *led = cJSON_GetObjectItem(state, "led");
    const cJSON *face_url = cJSON_GetObjectItem(state, "face_url");
    const cJSON *face_version = cJSON_GetObjectItem(state, "face_version");
    const char *msg = cJSON_IsString(message) ? message->valuestring : NULL;

    if (cJSON_IsString(led)) mh_led_set(led->valuestring);

    int version = cJSON_IsNumber(face_version) ? face_version->valueint : -1;
    if (cJSON_IsString(face_url) && face_url->valuestring[0]) {
        if (strcmp(face_url->valuestring, s_face_url) != 0 ||
            version != s_face_version) {
            // Record the URL/version only once the download succeeds, so
            // a failed fetch is retried on the next state push instead of
            // being remembered as already-playing.
            if (mh_fetch_face_url(face_url->valuestring, msg)) {
                snprintf(s_face_url, sizeof(s_face_url), "%s",
                         face_url->valuestring);
                s_face_version = version;
                return;
            }
            // Fetch failed: fall through to the named face below.
        } else {
            // Same custom GIF already playing; the message may still
            // have changed.
            mh_display_update_custom_message(msg);
            return;
        }
    } else if (s_face_url[0]) {
        s_face_url[0] = '\0';  // face_url cleared: back to built-in faces
        s_face_version = version;
        mh_display_clear_custom_gif();
    }
    if (cJSON_IsString(face)) {
        mh_display_set_face(face->valuestring, msg, 0);
    }
}

static void mh_ws_event(void *arg, esp_event_base_t base, int32_t id, void *data) {
    (void)arg;
    (void)base;
    esp_websocket_event_data_t *ev = data;
    switch (id) {
        case WEBSOCKET_EVENT_CONNECTED: {
            ESP_LOGI(TAG, "bridge connected");
            const char *hello = "{\"type\":\"hello\",\"fw\":\"gadget-bridge\"}";
            esp_websocket_client_send_text(s_ws, hello, strlen(hello),
                                           pdMS_TO_TICKS(5000));
            break;
        }
        case WEBSOCKET_EVENT_DATA: {
            // Text frames only, including continuation fragments (0x00):
            // reassemble the whole payload before parsing, since a state
            // push can arrive split across fragments.
            if ((ev->op_code != 0x01 && ev->op_code != 0x00) ||
                ev->data_len <= 0) {
                break;
            }
            static char *frag = NULL;
            static size_t frag_len = 0, frag_cap = 0;
            if (ev->payload_offset == 0) frag_len = 0;
            if (ev->payload_len > 64 * 1024) {  // state pushes are small
                frag_len = 0;
                break;
            }
            size_t need = frag_len + (size_t)ev->data_len + 1;
            if (need > frag_cap) {
                char *grown = realloc(frag, need);
                if (!grown) {
                    frag_len = 0;
                    break;
                }
                frag = grown;
                frag_cap = need;
            }
            memcpy(frag + frag_len, ev->data_ptr, (size_t)ev->data_len);
            frag_len += (size_t)ev->data_len;
            if (ev->payload_offset + ev->data_len < ev->payload_len) {
                break;  // more fragments to come
            }
            frag[frag_len] = '\0';
            frag_len = 0;
            cJSON *root = cJSON_Parse(frag);
            if (!root) break;
            const cJSON *type = cJSON_GetObjectItem(root, "type");
            if (cJSON_IsString(type) && strcmp(type->valuestring, "state") == 0) {
                cJSON *state = cJSON_GetObjectItem(root, "state");
                if (cJSON_IsObject(state)) mh_apply_state(state);
            }
            cJSON_Delete(root);
            break;
        }
        case WEBSOCKET_EVENT_DISCONNECTED:
            ESP_LOGW(TAG, "bridge disconnected; client auto-reconnects");
            break;
        default:
            break;
    }
}

void mh_bridge_send_event(const char *event) {
    if (!s_ws || !event || !esp_websocket_client_is_connected(s_ws)) return;
    char buf[64];
    int n = snprintf(buf, sizeof(buf), "{\"type\":\"event\",\"event\":\"%s\"}", event);
    if (n > 0) {
        esp_websocket_client_send_text(s_ws, buf, (size_t)n, pdMS_TO_TICKS(2000));
    }
}

static void mh_bridge_task(void *arg) {
    (void)arg;
    while (!wifi_mgr_is_connected()) vTaskDelay(pdMS_TO_TICKS(1000));

    static char headers[256];
    snprintf(headers, sizeof(headers),
             "Authorization: Bearer %s\r\n", CONFIG_MISS_HELLO_BRIDGE_TOKEN);
    esp_websocket_client_config_t cfg = {
        .uri = CONFIG_MISS_HELLO_BRIDGE_URL,
        .headers = headers,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .reconnect_timeout_ms = 10000,
        .network_timeout_ms = 10000,
        .buffer_size = 4096,
    };
    s_ws = esp_websocket_client_init(&cfg);
    if (!s_ws) {
        ESP_LOGE(TAG, "websocket client init failed");
        vTaskDelete(NULL);
        return;
    }
    esp_websocket_register_events(s_ws, WEBSOCKET_EVENT_ANY, mh_ws_event, NULL);
    esp_websocket_client_start(s_ws);
    ESP_LOGI(TAG, "bridge client started: %s", CONFIG_MISS_HELLO_BRIDGE_URL);

    // Keepalive: the bridge answers ping with pong; the socket itself
    // auto-reconnects across Wi-Fi drops. The 5 s loop also follows the
    // bedtime dimming for the RGB LED.
    for (int tick = 0;; tick++) {
        vTaskDelay(pdMS_TO_TICKS(5000));
        bool night = mh_display_dimmed();
        if (night != s_led_night) {
            s_led_night = night;
            if (s_led) {
                if (night || s_led_asleep) {
                    led_strip_set_pixel(s_led, 0, 0, 0, 0);
                    led_strip_refresh(s_led);
                } else {
                    mh_led_set(s_led_hex);
                }
            }
        }
        if (tick % 6 == 5 && esp_websocket_client_is_connected(s_ws)) {
            const char *ping = "{\"type\":\"ping\"}";
            esp_websocket_client_send_text(s_ws, ping, strlen(ping),
                                           pdMS_TO_TICKS(2000));
        }
    }
}

void mh_bridge_start(void) {
    if (!CONFIG_MISS_HELLO_BRIDGE_TOKEN[0]) {
        ESP_LOGI(TAG, "no bridge token configured; bridge off");
        return;
    }
    xTaskCreate(mh_bridge_task, "mh_bridge", 8192, NULL, 4, NULL);
}
