/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

#include <functional>
#include <memory>
#include <vector>

#include "Sensor.h"

namespace aidl::android::hardware::sensors {

/**
 * The motion sensors of the PC's input devices (/dev/input/event*): an accelerometer and a gyroscope
 * for every device that sets INPUT_PROP_ACCELEROMETER and reports them on ABS_X/Y/Z and ABS_RX/RY/RZ
 * with a resolution (a Steam Deck's "Steam Deck Motion Sensors" from hid-steam, whose IMU is not an IIO
 * device). Only devices built into the PC count: on I2C, SPI or the host bus, or on USB behind a port the kernel
 * knows is fixed (removable "fixed" or connect_type "hardwired") or a known controller (a Steam Deck's).
 * A USB or Bluetooth game controller is left out: one that is picked up must not turn the screen. A PC without them gets an empty list.
 */
std::vector<std::shared_ptr<Sensor>> makeEvdevSensors(const std::function<int32_t()>& nextHandle,
                                                      ISensorsEventCallback* callback);

}  // namespace aidl::android::hardware::sensors
