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

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "led_status.h"

// The Miss Hello character display (CONFIG_MISS_HELLO_DISPLAY) for the
// Waveshare ESP32-S3-LCD-1.47B's 172x320 ST7789: an animated GIF expression
// in the top 214 rows and a CJK status bar below it, both read from the
// littlefs "assets" partition (miss_hello_assets/). led_status.c owns the
// panel; this module only decides what to draw and hands packed RGB565
// (high byte first) rectangles to the draw callback.

// Draw w x h packed RGB565 pixels (high byte first, row-major) at (x, y).
// The buffer is only valid for the call. False when the panel write failed
// or was skipped (an image is on show instead).
typedef bool (*mh_draw_cb_t)(int x, int y, int w, int h, const uint16_t *buf, void *ctx);

// The connection state and voice state pick the expression; a non-idle
// voice state wins over the connection state. Any task.
void mh_display_set_state(led_state_t state);
void mh_display_set_voice(led_voice_t voice);
// The status-bar message (the agent's name / title), UTF-8; NULL or ""
// shows the default name. Redrawn on the next tick. Any task.
void mh_display_set_message(const char *message);
// The agent picks the expression (the miss_hello.set_face command): `name`
// is one of wink, sleep, happy, wave, think, work, shy, surprise, worried,
// proud, kiss, coffee, rain, music, or "auto" to hand the choice back to
// the connection/voice state. The pick wins over the state and the idle
// rotation, but not over a non-idle voice state or an error/disconnected/
// pairing state, which still show through. `message`, when non-NULL, is
// shown in the status bar for as long as the pick lasts ("" shows the
// default name); NULL leaves the agent-name message. `duration_s` > 0
// returns to automatic after that many seconds; 0 holds until the next
// pick or "auto". False when the name is not an expression. Any task.
bool mh_display_set_face(const char *name, const char *message, int duration_s);
// Play a downloaded GIF (the bridge's face_url) instead of a built-in
// expression, with the same priority as a pick; the bytes are copied, so
// the caller's buffer may be freed. `message` as in mh_display_set_face.
// False when the bytes are not a GIF or PSRAM is short. Any task.
bool mh_display_set_custom_gif(const uint8_t *buf, size_t len,
                               const char *message);
// Back to the built-in expressions. Any task.
void mh_display_clear_custom_gif(void);
// Repaint everything on the next tick (after an image covered the screen).
void mh_display_invalidate(void);

// Draw the next GIF frame (and the status bar when it changed) through
// `draw`, and return how long to wait before the next tick, in ms. Call
// from one task only (led_status.c's animation task); it blocks on file
// reads and on the draw callback.
int mh_display_tick(mh_draw_cb_t draw, void *ctx);
