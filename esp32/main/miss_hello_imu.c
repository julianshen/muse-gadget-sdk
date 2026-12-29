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

// See miss_hello_imu.h. Detection thresholds are ported unchanged from
// the original Arduino firmware (esp32-miss/firmware), where they were
// tuned on this board: poll every 20 ms, a knock/shake spike is the
// acceleration magnitude crossing 1.7 g upward (at most one per 120 ms),
// 4 spikes within 900 ms is a shake (2 s cooldown), otherwise taps are
// counted and resolved after 550 ms of quiet (1 = tap, 2+ = double tap).
// Face down is az reversed past 0.7 g held for 600 ms; the upright az
// sign is calibrated over the first second after boot, so boot the board
// face up.

#include "miss_hello_imu.h"

#include <math.h>
#include <string.h>

#include "driver/i2c_master.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "miss_hello_display.h"
#include "sdkconfig.h"
#if CONFIG_MISS_HELLO_BRIDGE
#include "miss_hello_bridge.h"
#endif
#if CONFIG_MISS_HELLO_EVENT_REPORT
#include "miss_hello_event.h"
#endif

static const char *TAG = "mh_imu";

// QMI8658 on the S3-LCD-1.47B (official schematic: SDA=IO48, SCL=IO47).
#define MH_IMU_SDA_GPIO 48
#define MH_IMU_SCL_GPIO 47
#define MH_IMU_WHO_AM_I 0x00  // reads 0x05
#define MH_IMU_CTRL1 0x02
#define MH_IMU_CTRL2 0x03
#define MH_IMU_CTRL7 0x08
#define MH_IMU_AX_L 0x35  // accel XYZ, little-endian int16 each

#define MH_POLL_MS 20
#define MH_SPIKE_G 1.7f
#define MH_SPIKE_MIN_GAP_MS 120
#define MH_SHAKE_SPIKES 4
#define MH_SHAKE_WINDOW_MS 900
#define MH_SHAKE_COOLDOWN_MS 2000
#define MH_TAP_RESOLVE_MS 550
#define MH_FLIP_G 0.7f
#define MH_FLIP_HOLD_MS 600
#define MH_CALIBRATE_MS 1000

static i2c_master_dev_handle_t s_dev = NULL;

static uint32_t now_ms(void) {
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static bool imu_write(uint8_t reg, uint8_t val) {
    uint8_t buf[2] = {reg, val};
    return i2c_master_transmit(s_dev, buf, sizeof(buf), 100) == ESP_OK;
}

static bool imu_read(uint8_t reg, uint8_t *buf, size_t len) {
    return i2c_master_transmit_receive(s_dev, &reg, 1, buf, len, 100) == ESP_OK;
}

static void send_event(const char *event) {
    ESP_LOGI(TAG, "event %s", event);
#if CONFIG_MISS_HELLO_BRIDGE
    mh_bridge_send_event(event);
#endif
#if CONFIG_MISS_HELLO_EVENT_REPORT
    mh_event_report(event);
#endif
}

static void react(const char *face, int duration_s) {
    mh_display_set_face(face, NULL, duration_s);
}

static void mh_imu_task(void *arg) {
    (void)arg;
    float base_az_sign = 1.0f;
    float base_az_sum = 0;
    int base_count = 0;
    uint32_t base_until = now_ms() + MH_CALIBRATE_MS;
    bool face_down = false;
    uint32_t flip_since = 0;
    float prev_mag = 1.0f;
    uint32_t spike_times[6] = {0};
    int pending_taps = 0;
    uint32_t last_tap_at = 0;
    uint32_t shake_cooldown_until = 0;

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(MH_POLL_MS));
        uint8_t b[6];
        if (!imu_read(MH_IMU_AX_L, b, sizeof(b))) continue;
        // CTRL2 below sets +-8 g, 4096 LSB/g.
        float ax = (int16_t)(b[1] << 8 | b[0]) / 4096.0f;
        float ay = (int16_t)(b[3] << 8 | b[2]) / 4096.0f;
        float az = (int16_t)(b[5] << 8 | b[4]) / 4096.0f;
        float mag = sqrtf(ax * ax + ay * ay + az * az);
        uint32_t now = now_ms();

        if (now < base_until) {
            base_az_sum += az;
            base_count++;
            continue;
        }
        if (base_count > 0) {
            base_az_sign = (base_az_sum / base_count) >= 0 ? 1.0f : -1.0f;
            base_count = 0;
            ESP_LOGI(TAG, "upright az sign=%+.0f", (double)base_az_sign);
        }

        // Flip: az reversed (or restored) and held steady.
        bool down_now = (az * base_az_sign < -MH_FLIP_G);
        bool up_now = (az * base_az_sign > MH_FLIP_G);
        if (!face_down && down_now) {
            if (!flip_since) flip_since = now;
            if (now - flip_since > MH_FLIP_HOLD_MS) {
                face_down = true;
                flip_since = 0;
                pending_taps = 0;
                react("sleep", 0);  // holds until flip_up
#if CONFIG_MISS_HELLO_BRIDGE
                mh_bridge_led_sleep(true);
#endif
                send_event("flip_down");
            }
        } else if (face_down && up_now) {
            if (!flip_since) flip_since = now;
            if (now - flip_since > MH_FLIP_HOLD_MS) {
                face_down = false;
                flip_since = 0;
#if CONFIG_MISS_HELLO_BRIDGE
                mh_bridge_led_sleep(false);
#endif
                react("wave", 3);
                send_event("flip_up");
            }
        } else {
            flip_since = 0;
        }
        if (face_down) continue;

        // Knock/shake: upward crossings of the magnitude spike threshold.
        if (mag > MH_SPIKE_G && prev_mag <= MH_SPIKE_G &&
            now - last_tap_at > MH_SPIKE_MIN_GAP_MS &&
            now >= shake_cooldown_until) {
            last_tap_at = now;
            memmove(spike_times, spike_times + 1,
                    sizeof(spike_times) - sizeof(uint32_t));
            spike_times[5] = now;
            int recent = 0;
            for (int i = 0; i < 6; i++) {
                if (spike_times[i] && now - spike_times[i] < MH_SHAKE_WINDOW_MS) {
                    recent++;
                }
            }
            if (recent >= MH_SHAKE_SPIKES) {
                pending_taps = 0;
                shake_cooldown_until = now + MH_SHAKE_COOLDOWN_MS;
                react("surprise", 3);
                send_event("shake");
            } else {
                pending_taps++;
            }
            ESP_LOGI(TAG, "spike mag=%.2fg pending=%d", (double)mag, pending_taps);
        }
        prev_mag = mag;

        // Quiet for a while: resolve single vs double knock.
        if (pending_taps > 0 && now - last_tap_at > MH_TAP_RESOLVE_MS) {
            if (pending_taps >= 2) {
                // Asleep, a double knock wakes her briefly instead of
                // the usual happy reaction; she drifts back to sleep.
                if (!mh_display_sleep_wake()) react("happy", 3);
                send_event("double_tap");
            } else {
                react("wink", 3);
                send_event("tap");
            }
            pending_taps = 0;
        }
    }
}

void mh_imu_start(void) {
    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = -1,  // any free port
        .sda_io_num = MH_IMU_SDA_GPIO,
        .scl_io_num = MH_IMU_SCL_GPIO,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    i2c_master_bus_handle_t bus = NULL;
    if (i2c_new_master_bus(&bus_cfg, &bus) != ESP_OK) {
        ESP_LOGW(TAG, "I2C bus init failed; IMU interactions off");
        return;
    }
    // SA0 strap picks 0x6B or 0x6A; this board answers at 0x6B.
    const uint8_t addrs[] = {0x6B, 0x6A};
    for (size_t i = 0; i < sizeof(addrs) && !s_dev; i++) {
        i2c_device_config_t dev_cfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address = addrs[i],
            .scl_speed_hz = 400000,
        };
        i2c_master_dev_handle_t dev = NULL;
        if (i2c_master_bus_add_device(bus, &dev_cfg, &dev) != ESP_OK) continue;
        s_dev = dev;
        uint8_t who = 0;
        if (imu_read(MH_IMU_WHO_AM_I, &who, 1) && who == 0x05) {
            ESP_LOGI(TAG, "QMI8658 @0x%02X ready", addrs[i]);
        } else {
            i2c_master_bus_rm_device(dev);
            s_dev = NULL;
        }
    }
    if (!s_dev) {
        ESP_LOGW(TAG, "QMI8658 not found; IMU interactions off");
        i2c_del_master_bus(bus);
        return;
    }
    imu_write(MH_IMU_CTRL1, 0x40);  // register address auto-increment
    imu_write(MH_IMU_CTRL2, 0x23);  // accel +-8 g (4096 LSB/g)
    imu_write(MH_IMU_CTRL7, 0x01);  // accelerometer only
    if (xTaskCreate(mh_imu_task, "mh_imu", 4096, NULL, 3, NULL) != pdPASS) {
        ESP_LOGE(TAG, "failed to start the IMU task");
    }
}
