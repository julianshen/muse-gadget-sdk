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
// True once the pairing-confirm screen has actually been drawn to the
// panel (the confirm cue must not report lit before that). Any task.
bool mh_display_pairing_shown(void);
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
// Update only the status-bar message of the playing custom GIF (the GIF
// itself is unchanged). Any task.
void mh_display_update_custom_message(const char *message);
// Spotify now-playing (the miss_hello.set_spotify command): the album
// cover (packed RGB565 high-byte-first, w x h, copied; NULL clears it and
// the music expression plays instead) in the face area, "title\nartist"
// in the status bar. It holds for ttl_s seconds from this call, then
// returns to automatic on its own, so the agent refreshes it while music
// plays and simply stops when playback stops. Priority is by recency
// against a set_face pick / custom GIF: the newer one shows, and when it
// expires the older one resumes if it is still valid. Voice and urgent
// states still show through. playing=false with a title shows the track
// as paused; use mh_display_clear_spotify to leave the mode at once.
// cover_keep=true keeps the previous cover (a refresh of the same track
// whose cover was not downloaded again). Any task.
void mh_display_set_spotify(const char *title, const char *artist,
                            bool playing, int ttl_s,
                            const uint16_t *cover, int cover_w, int cover_h,
                            bool cover_keep);
void mh_display_clear_spotify(void);
// Weather face (the miss_hello.set_weather command): condition picks the
// expression (rain -> rain, clear -> happy, cold -> coffee, hot ->
// surprise, and so on; a very hot/cold temperature can override a mild
// condition), and the status bar shows the condition, temperature when
// given, and `message` or a short default line. It is ambient context,
// so it sits below a set_face pick / custom GIF, Spotify, voice and
// urgent states, but above the connection state and idle rotation: when
// a higher-priority display expires, the weather resumes. ttl_s <= 0
// uses two hours; condition "auto" clears it at once. On success
// *face_name_out (when non-NULL) points at the chosen expression name,
// or "auto" when cleared. False for an unknown condition. Any task.
bool mh_display_set_weather(const char *condition, bool has_temp,
                            double temp_c, const char *message, int ttl_s,
                            const char **face_name_out);
// Bedtime mode (CONFIG_MISS_HELLO_SLEEP, the miss_hello.set_sleep
// command): mode "on" forces sleep, "off" forces awake, "auto" follows
// the nightly schedule (start/end hours in the configured time zone).
// While asleep she shows the sleep expression dimmed; an agent pick,
// Spotify, voice or an urgent state shows through undimmed and sleep
// resumes after. False for an unknown mode. Any task.
bool mh_display_set_sleep(const char *mode);
// True while bedtime mode is in effect (schedule or forced on). Any task.
bool mh_display_sleep_active(void);
// True while the screen should be dimmed: asleep and nothing
// higher-priority (pick / Spotify / voice / urgent) is showing. The
// backlight and RGB LED follow this. Any task.
bool mh_display_dimmed(void);
// A double knock while asleep: startled awake for a few seconds
// (surprise, then shy), then back to sleep. No-op when not asleep.
// Returns true when it woke her. Any task.
bool mh_display_sleep_wake(void);
// An asset file was replaced in place (miss_hello.update_asset): reopen
// the playing expression on the next tick, and reload the font when
// is_font. Any task.
void mh_display_asset_updated(bool is_font);
// Mount the assets partition if needed (for the asset writer). Any task.
bool mh_display_ensure_assets(void);
// Hold off the tick's file access while an asset is being overwritten in
// place. The tick takes this around its whole body; the writer takes it
// only for the write itself (downloads happen outside it).
void mh_display_assets_lock(void);
void mh_display_assets_unlock(void);
// Repaint everything on the next tick (after an image covered the screen).
void mh_display_invalidate(void);

// Draw the next GIF frame (and the status bar when it changed) through
// `draw`, and return how long to wait before the next tick, in ms. Call
// from one task only (led_status.c's animation task); it blocks on file
// reads and on the draw callback.
int mh_display_tick(mh_draw_cb_t draw, void *ctx);
