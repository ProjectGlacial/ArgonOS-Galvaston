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

#include <array>
#include <optional>
#include <string>

#include "Sensor.h"

namespace aidl::android::hardware::sensors {

constexpr int32_t kMaxDelayUs = 1000 * 1000;

using Matrix = std::array<float, 9>;
constexpr Matrix kIdentity = {1, 0, 0, 0, 1, 0, 0, 0, 1};

/**
 * The mount matrix that persist.vendor.pc.sensors.accel_mount_matrix sets, written
 * "x1, y1, z1; x2, y2, z2; x3, y3, z3", for PCs whose driver or ACPI tables give none or a wrong one
 * (e.g. "0, 1, 0; 1, 0, 0; 0, 0, 1" swaps x and y). It holds for every sensor of the PC's board: the
 * IIO ones and the evdev motion sensors. An invalid value is logged and ignored; `source` names the
 * sensor in the log.
 */
std::optional<Matrix> readMountMatrixProperty(const std::string& source);

/** A mount matrix written "x1, y1, z1; x2, y2, z2; x3, y3, z3", if the text is one. */
std::optional<Matrix> parseMountMatrix(const std::string& text);

/** The matrix times the vector. */
std::array<float, 3> applyMatrix(const Matrix& matrix, const std::array<float, 3>& in);

void fillInfo(Sensor::SensorInfo& info, int32_t handle, Sensor::SensorType type,
              const std::string& name, const std::string& vendor);

}  // namespace aidl::android::hardware::sensors
