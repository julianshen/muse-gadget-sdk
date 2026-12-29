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

// The Miss Hello IMU interactions (CONFIG_MISS_HELLO_IMU): the
// S3-LCD-1.47B's QMI8658 accelerometer (I2C SDA48/SCL47, official
// schematic) drives the same reactions as the original Arduino firmware:
// single knock -> wink, double knock -> happy, shake -> surprise, face
// down -> sleep with the RGB LED off, flip back -> wave. Reactions go
// through mh_display_set_face (shared with miss_hello.set_face and the
// bridge); each gesture is also reported to the Cloudflare bridge as an
// event ("tap", "double_tap", "shake", "flip_down", "flip_up") when the
// bridge is configured.

// Start the IMU poll task. Call once at boot; a missing QMI8658 just
// disables the interactions, everything else keeps working.
void mh_imu_start(void);
