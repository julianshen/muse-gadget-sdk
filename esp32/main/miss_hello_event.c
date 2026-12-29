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

// See miss_hello_event.h. One /chat/stream message per burst of
// gestures: events collect for MH_EVENT_DEBOUNCE_MS, sends are at least
// MH_EVENT_MIN_INTERVAL_MS apart, and a burst that can't go out (no
// session, no node id yet) is dropped after MH_EVENT_MAX_AGE_MS rather
// than reported stale. The bridge keeps its own immediate /events
// report; this channel is for Muse to react in context.

#include "miss_hello_event.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "identity.h"
#include "noise_control.h"

static const char *TAG = "miss_hello_event";

#define MH_EVENT_DEBOUNCE_MS 2500
#define MH_EVENT_MIN_INTERVAL_MS 30000
#define MH_EVENT_MAX_AGE_MS (5 * 60 * 1000)
#define MH_EVENT_NODE_ID_MAX 96

static const char *const k_events[] = {
    "tap", "double_tap", "shake", "flip_down", "flip_up", "button",
};
#define MH_EVENT_KINDS (sizeof(k_events) / sizeof(k_events[0]))

static SemaphoreHandle_t s_mux;
static uint32_t s_counts[MH_EVENT_KINDS];
static int64_t s_first_ms;    // oldest pending event; 0 = none pending
static int64_t s_last_ms;     // newest pending event (debounce anchor)
static int64_t s_sent_ms;     // last send; 0 = never
static bool s_in_flight;

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }

// `in` as a JSON string's contents into `out` (daily_wake_core's
// json_str): '"' and '\\' escaped, control characters as \u00XX.
static bool json_str(char *out, size_t cap, const char *in) {
    size_t k = 0;
    for (const unsigned char *c = (const unsigned char *)in; *c; c++) {
        char esc[7];
        size_t n;
        if (*c == '"' || *c == '\\') {
            esc[0] = '\\';
            esc[1] = (char)*c;
            n = 2;
        } else if (*c < 0x20) {
            n = (size_t)snprintf(esc, sizeof(esc), "\\u%04x", *c);
        } else {
            esc[0] = (char)*c;
            n = 1;
        }
        if (k + n + 1 > cap) return false;
        memcpy(out + k, esc, n);
        k += n;
    }
    out[k] = '\0';
    return true;
}

size_t mh_event_body(char *out, size_t cap, const char *events,
                     const char *gadget_name, const char *node_id) {
    if (!events || !events[0]) return 0;
    if (!node_id || !node_id[0] || strlen(node_id) > MH_EVENT_NODE_ID_MAX) return 0;
    char node[MH_EVENT_NODE_ID_MAX * 6 + 1], name[48], ev[160];
    if (!json_str(node, sizeof(node), node_id)) return 0;
    if (!json_str(name, sizeof(name), gadget_name ? gadget_name : "")) return 0;
    if (!json_str(ev, sizeof(ev), events)) return 0;
    int n = snprintf(out, cap,
                     "{\"node_id\":\"%s\",\"message\":\"[device event] %s "
                     "(gadget: %s) -- a gesture/button event from the Miss Hello "
                     "gadget, not typed by the owner. React on the gadget with "
                     "miss_hello.set_face if it fits the moment; no reply to "
                     "the owner is needed for the event itself.\","
                     "\"output_modality\":\"text\"}",
                     node, ev, name[0] ? name : "this one");
    return n > 0 && (size_t)n < cap ? (size_t)n : 0;
}

// "tap x3, shake" from the pending counts; clears them. Caller holds s_mux.
static bool take_summary(char *out, size_t cap) {
    size_t k = 0;
    bool any = false;
    for (size_t i = 0; i < MH_EVENT_KINDS; i++) {
        if (!s_counts[i]) continue;
        int n = s_counts[i] > 1
                    ? snprintf(out + k, cap - k, "%s%s x%u", any ? ", " : "",
                               k_events[i], (unsigned)s_counts[i])
                    : snprintf(out + k, cap - k, "%s%s", any ? ", " : "", k_events[i]);
        if (n < 0 || (size_t)n >= cap - k) return false;
        k += (size_t)n;
        any = true;
        s_counts[i] = 0;
    }
    s_first_ms = 0;
    return any;
}

// On the session task: the status only (the turn's events come on
// /chat/subscribe, as daily_wake.c notes).
static void on_chat(void *ctx, int status, const uint8_t *data, size_t len, bool end) {
    (void)ctx;
    (void)data;
    (void)len;
    if (status) {
        if (status >= 200 && status < 300) {
            ESP_LOGI(TAG, "Muse took the device event: HTTP %d", status);
        } else {
            ESP_LOGW(TAG, "device event not taken: %d", status);
        }
    }
    if (end || status < 0) {
        xSemaphoreTake(s_mux, portMAX_DELAY);
        s_in_flight = false;
        xSemaphoreGive(s_mux);
    }
}

static void mh_event_task(void *arg) {
    (void)arg;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(500));
        int64_t now = now_ms();
        char summary[160];
        xSemaphoreTake(s_mux, portMAX_DELAY);
        bool due = s_first_ms && !s_in_flight &&
                   now - s_last_ms >= MH_EVENT_DEBOUNCE_MS &&
                   (!s_sent_ms || now - s_sent_ms >= MH_EVENT_MIN_INTERVAL_MS);
        bool stale = s_first_ms && now - s_first_ms > MH_EVENT_MAX_AGE_MS;
        bool have = false;
        if (stale && !due) {
            ESP_LOGW(TAG, "dropping stale device events");
            take_summary(summary, sizeof(summary));
        } else if (due) {
            have = take_summary(summary, sizeof(summary));
            if (have) {
                s_in_flight = true;
                s_sent_ms = now;
            }
        }
        xSemaphoreGive(s_mux);
        if (!have) continue;

        const char *node = identity_paired_node_id();
        static char body[640];
        size_t len = mh_event_body(body, sizeof(body), summary, identity_ble_name(), node);
        int64_t id = 0;
        if (len && noise_ctrl_is_connected()) {
            static const char *const headers[] = {"Content-Type", "application/json", NULL};
            id = noise_ctrl_req_open("POST", "/chat/stream", headers, false, on_chat, NULL);
            if (id && !noise_ctrl_req_send(id, body, len, true, 200)) {
                noise_ctrl_req_cancel(id);
                id = 0;
            }
        }
        if (id) {
            ESP_LOGI(TAG, "reported device event to Muse: %s", summary);
        } else {
            // Not sent (offline, unpaired, busy): the burst is dropped,
            // the bridge already has it; never queue a stale knock.
            ESP_LOGW(TAG, "device event not sent (%s): %s",
                     len ? "session down or busy" : "no node id yet", summary);
            xSemaphoreTake(s_mux, portMAX_DELAY);
            s_in_flight = false;
            xSemaphoreGive(s_mux);
        }
    }
}

void mh_event_report(const char *event) {
    if (!event) return;
    size_t kind = MH_EVENT_KINDS;
    for (size_t i = 0; i < MH_EVENT_KINDS; i++) {
        if (strcmp(event, k_events[i]) == 0) kind = i;
    }
    if (kind == MH_EVENT_KINDS) return;
    if (!s_mux) {
        s_mux = xSemaphoreCreateMutex();
        if (!s_mux) return;
        xTaskCreate(mh_event_task, "mh_event", 4096, NULL, 3, NULL);
    }
    int64_t now = now_ms();
    xSemaphoreTake(s_mux, portMAX_DELAY);
    if (!s_first_ms) s_first_ms = now;
    s_last_ms = now;
    if (s_counts[kind] < 999) s_counts[kind]++;
    xSemaphoreGive(s_mux);
}
