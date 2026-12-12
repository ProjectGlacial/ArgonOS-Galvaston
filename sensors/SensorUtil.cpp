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

#define LOG_TAG "sensors-pc"

#include "SensorUtil.h"

#include <android-base/parsedouble.h>
#include <android-base/properties.h>
#include <android-base/strings.h>
#include <log/log.h>

#include <cmath>

namespace aidl::android::hardware::sensors {

namespace {
constexpr const char* kMountMatrixProperty = "persist.vendor.pc.sensors.accel_mount_matrix";
}

std::optional<Matrix> parseMountMatrix(const std::string& text) {
    Matrix matrix;
    size_t i = 0;
    for (const auto& row : ::android::base::Split(::android::base::Trim(text), ";")) {
        for (const auto& cell : ::android::base::Split(row, ",")) {
            double value;
            // ParseDouble also takes "nan" and "inf", which SensorService must not get.
            if (i >= matrix.size() ||
                !::android::base::ParseDouble(::android::base::Trim(cell), &value) ||
                !std::isfinite(value)) {
                return std::nullopt;
            }
            matrix[i++] = static_cast<float>(value);
        }
    }
    if (i != matrix.size()) return std::nullopt;
    return matrix;
}

std::optional<Matrix> readMountMatrixProperty(const std::string& source) {
    std::string text = ::android::base::GetProperty(kMountMatrixProperty, "");
    if (text.empty()) return std::nullopt;
    auto matrix = parseMountMatrix(text);
    if (!matrix) {
        ALOGW("ignoring %s: not a 3x3 matrix of finite numbers: %s", kMountMatrixProperty,
              text.c_str());
        return std::nullopt;
    }
    ALOGI("%s: mount matrix from %s: %s", source.c_str(), kMountMatrixProperty, text.c_str());
    return matrix;
}

std::array<float, 3> applyMatrix(const Matrix& matrix, const std::array<float, 3>& in) {
    std::array<float, 3> out;
    for (size_t row = 0; row < 3; row++) {
        out[row] = matrix[row * 3] * in[0] + matrix[row * 3 + 1] * in[1] + matrix[row * 3 + 2] * in[2];
    }
    return out;
}

void fillInfo(Sensor::SensorInfo& info, int32_t handle, Sensor::SensorType type,
              const std::string& name, const std::string& vendor) {
    info.sensorHandle = handle;
    info.name = name;
    info.vendor = vendor;
    info.version = 1;
    info.type = type;
    info.typeAsString = "";
    info.power = 0.1f;  // mA
    info.maxDelayUs = kMaxDelayUs;
    info.fifoReservedEventCount = 0;
    info.fifoMaxEventCount = 0;
    info.requiredPermission = "";
}

}  // namespace aidl::android::hardware::sensors
