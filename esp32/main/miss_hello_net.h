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

// Network jobs for the Miss Hello display, run on a worker task with an
// internal stack (the command handler's session task must not block on a
// download or write flash): Spotify cover art and asset updates. Both
// commands answer asynchronously through the done callback.

// What a job reports back. `code`/`message` describe the first failure
// (empty when ok); updated/failed count assets; cover says whether a
// Spotify cover is on show.
typedef struct {
    bool ok;
    char code[32];
    char message[192];
    int bytes;
    int updated;
    int failed;
    bool cover;
} mh_net_result_t;

typedef void (*mh_net_done_cb_t)(void *ctx, const mh_net_result_t *result);

// miss_hello.set_spotify: show the track (title/artist in the status
// bar, the cover_url JPEG decoded into the face area, or the music
// expression when there is no cover). The cover is downloaded only when
// cover_url changes; a refresh of the same track may omit it. The mode
// expires ttl_s after the last call (default 120 when <= 0), so the
// agent refreshes while playing and stops when playback stops.
// playing=false with an empty title clears the mode at once. False when
// the job queue is full (the callback is not called then).
bool mh_net_set_spotify(const char *title, const char *artist,
                        const char *cover_url, bool playing, int ttl_s,
                        mh_net_done_cb_t done, void *ctx);

// One asset to replace: name is an expression (wink, sleep, ..., music)
// or "font16"; url is an https URL of the new GIF / VLW font; sha256 is
// an optional expected hex digest ("" for none).
typedef struct {
    char name[16];
    char url[512];
    char sha256[65];
} mh_asset_req_t;

// miss_hello.update_asset: download each asset into PSRAM, validate it
// (format, dimensions, sha256 when given), and only then overwrite the
// file in the littlefs "assets" partition in place, so a failed
// download or a bad file leaves the old asset untouched and the weekly
// outfit needs no USB reflash. Assets are applied one by one; a failure
// stops nothing already applied and is reported with the counts.
bool mh_net_update_assets(const mh_asset_req_t *reqs, int count,
                          mh_net_done_cb_t done, void *ctx);
