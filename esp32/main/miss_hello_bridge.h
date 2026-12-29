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

#pragma once

#include <stdbool.h>

// The Miss Hello Cloudflare bridge (CONFIG_MISS_HELLO_BRIDGE): a second,
// owner-run channel beside the official gadget session. The board keeps a
// WebSocket to the bridge (CONFIG_MISS_HELLO_BRIDGE_URL, Bearer
// CONFIG_MISS_HELLO_BRIDGE_TOKEN); every state push
// ({type:"state",state:{face,message,led,face_url,face_version}}) picks
// the expression and status-bar message through the same display logic as
// the miss_hello.set_face command, sets the RGB LED, and, when face_url
// changes, downloads that GIF and plays it from PSRAM instead of a built-in
// expression. Button presses go back as {type:"event",event:"tap"}.
// With no token configured the bridge stays off and the gadget is purely
// official-channel.

// Start the bridge task (it waits for Wi-Fi itself). Call once at boot.
void mh_bridge_start(void);
// Report a board event ("tap", ...) to the bridge; dropped when offline.
void mh_bridge_send_event(const char *event);
// Face-down sleep (the IMU): hold the RGB LED off, restoring the last
// state colour when the board flips back up. State pushes that arrive
// while asleep update the remembered colour only.
void mh_bridge_led_sleep(bool asleep);
