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

#include <stddef.h>

// Miss Hello device events on the official gadget channel
// (CONFIG_MISS_HELLO_EVENT_REPORT): IMU gestures and the BOOT button are
// reported to Muse itself, beside the Cloudflare bridge's /events. The
// SDK has no telemetry/event endpoint; the gadget-to-agent path it does
// have is a daemon request on the Noise session (noise_control.h), and
// the one that reaches the agent is POST /chat/stream -- the same path
// the daily-wake refresh button and the picture test use. That opens an
// agent turn, so events are coalesced: a burst becomes one message, and
// at most one message goes out per MH_EVENT_MIN_INTERVAL_MS. The message
// names the gesture(s) so Muse can react in context (e.g. answer a
// double knock with miss_hello.set_face) instead of treating it as the
// owner typing.

// Report one gesture/button event: "tap", "double_tap", "shake",
// "flip_down", "flip_up" or "button". Unknown names are ignored. Never
// blocks; safe from any task.
void mh_event_report(const char *event);

// The JSON body of the /chat/stream request for `events` (a pre-built,
// comma-separated summary such as "double_tap" or "tap x3, shake"):
// {"node_id":...,"message":...,"output_modality":"text"}, the shape
// daily_wake_core's dw_refresh_body() sends. 0 when it doesn't fit or
// node_id is empty. Exposed for host tests.
size_t mh_event_body(char *out, size_t cap, const char *events,
                     const char *gadget_name, const char *node_id);
