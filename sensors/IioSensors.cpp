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

#include "IioSensors.h"

#include "SensorUtil.h"

#include <android-base/file.h>
#include <android-base/parsedouble.h>
#include <android-base/properties.h>
#include <android-base/strings.h>
#include <log/log.h>

#include <unistd.h>

#include <chrono>
#include <thread>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <optional>
#include <string>

namespace aidl::android::hardware::sensors {

namespace {

using EventPayload = Sensor::EventPayload;
using SensorInfo = Sensor::SensorInfo;

constexpr const char* kIioDevices = "/sys/bus/iio/devices";
constexpr const char* kVendor = "Linux IIO";
constexpr float kStandardGravity = 9.80665f;

std::optional<double> readNumber(const std::string& path) {
    std::string text;
    if (!::android::base::ReadFileToString(path, &text)) return std::nullopt;
    double value;
    if (!::android::base::ParseDouble(::android::base::Trim(text), &value)) return std::nullopt;
    return value;
}

std::string readName(const std::string& dir) {
    std::string name;
    ::android::base::ReadFileToString(dir + "/name", &name);
    return ::android::base::Trim(name);
}

/** One IIO channel: its value is (raw + offset) * scale, or a processed input as it is. */
struct Channel {
    std::string path;
    double scale = 1;
    double offset = 0;

    std::optional<double> read() const {
        auto raw = readNumber(path);
        if (!raw) return std::nullopt;
        return (*raw + offset) * scale;
    }
};

// Enumeration only checks that a file is there: reading a HID sensor's raw value asks the sensor for a
// report, and hid-sensor-hub waits up to 5 s for it when the sensor is powered off (#128). Values are
// read once a sensor is activated.
bool hasFile(const std::string& path) {
    return access(path.c_str(), F_OK) == 0;
}

/** The channel's own scale and offset first (in_accel_x_scale), then the type's (in_accel_scale). */
std::optional<Channel> findChannel(const std::string& dir, const std::string& type,
                                   const std::string& axis) {
    std::string name = axis.empty() ? type : type + "_" + axis;
    std::string base = dir + "/in_" + name;
    std::string typeBase = dir + "/in_" + type;
    if (hasFile(base + "_input")) return Channel{base + "_input"};
    if (!hasFile(base + "_raw")) return std::nullopt;
    Channel channel{base + "_raw"};
    channel.scale = readNumber(base + "_scale").value_or(readNumber(typeBase + "_scale").value_or(1));
    channel.offset =
            readNumber(base + "_offset").value_or(readNumber(typeBase + "_offset").value_or(0));
    return channel;
}

/** The mount matrix the property sets, else the one the driver or ACPI gives, else identity. */
Matrix readMountMatrix(const std::string& dir, const std::string& type) {
    if (auto matrix = readMountMatrixProperty(dir)) return *matrix;
    std::string text;
    for (const std::string& file : {"/in_" + type + "_mount_matrix", std::string("/mount_matrix")}) {
        if (!::android::base::ReadFileToString(dir + file, &text)) continue;
        if (auto matrix = parseMountMatrix(text)) return *matrix;
    }
    return kIdentity;
}

class IioAccelerometer : public Sensor {
  public:
    IioAccelerometer(int32_t handle, ISensorsEventCallback* callback, const std::string& iioName,
                     std::array<Channel, 3> axes, Matrix mount, std::string dir = "")
        : Sensor(callback), mAxes(std::move(axes)), mMount(mount), mDir(std::move(dir)) {
        fillInfo(mSensorInfo, handle, SensorType::ACCELEROMETER, "Accelerometer (" + iioName + ")",
                 kVendor);
        mSensorInfo.maxRange = 4 * kStandardGravity;
        mSensorInfo.resolution = static_cast<float>(mAxes[0].scale);
        // HID sensor hubs answer each read with a report of their own: 20 reads a second is plenty
        // for the screen's rotation and keeps the hub quiet.
        mSensorInfo.minDelayUs = 50 * 1000;
        mSensorInfo.flags = 0;
    }

  protected:
    void readEventPayload(EventPayload& payload) override {
        std::array<float, 3> in = mLast;
        for (size_t i = 0; i < in.size(); i++) {
            if (auto value = mAxes[i].read()) {
                in[i] = static_cast<float>(*value);
            } else if (mReadFailures++ < kLoggedSamples) {
                ALOGW("%s: cannot read %s", mDir.c_str(), mAxes[i].path.c_str());
            }
        }
        if (mSamples++ < kLoggedSamples) {
            ALOGI("%s: accelerometer sample x=%.2f y=%.2f z=%.2f", mDir.c_str(), in[0], in[1], in[2]);
        }
        // IIO reports the gravity vector (an upright tablet reads -g on y), Android the force that
        // holds the device up (+g on y): the axes are the same, the sign is the opposite.
        std::array<float, 3> out;
        for (size_t row = 0; row < 3; row++) {
            out[row] = -(mMount[row * 3] * in[0] + mMount[row * 3 + 1] * in[1] +
                         mMount[row * 3 + 2] * in[2]);
        }
        mLast = in;
        payload.set<EventPayload::Tag::vec3>(EventPayload::Vec3{
                .x = out[0],
                .y = out[1],
                .z = out[2],
                .status = SensorStatus::ACCURACY_HIGH,
        });
    }

    // A HID sensor hub streams reports at the rate it was given when the sensor powered on (about
    // 120 a second on a Surface Pro 7), whatever the framework asks, and every report is an
    // interrupt that keeps the package out of its deep states (#190). The driver's own
    // sampling_frequency (Hz) follows the period the listeners asked for instead. A driver without
    // that file (not a HID hub) is left alone.
    void onSamplingPeriod(int64_t samplingPeriodNs) override {
        if (mDir.empty() || samplingPeriodNs <= 0) return;
        const long hertz = std::max(1L, std::lround(1e9 / static_cast<double>(samplingPeriodNs)));
        for (const char* name : {"/in_accel_sampling_frequency", "/sampling_frequency"}) {
            if (access((mDir + name).c_str(), W_OK) != 0) continue;
            ::android::base::WriteStringToFile(std::to_string(hertz), mDir + name);
            return;
        }
    }

  private:
    std::array<Channel, 3> mAxes;
    Matrix mMount;
    std::string mDir;
    std::array<float, 3> mLast = {0, 0, 0};
    // The first samples and read failures go to the log, so a report shows whether the hub answers.
    static constexpr int kLoggedSamples = 5;
    int mSamples = 0;
    int mReadFailures = 0;
};

/**
 * A sensor of three axes that reports in Android's units: the gyroscope (IIO gives rad/s, as Android
 * wants) and the magnetometer (IIO gives gauss, Android wants microtesla: 1 gauss = 100 uT). Unlike
 * gravity, nothing here changes sign: the mount matrix only turns the axes into the screen's.
 */
class IioVector3 : public Sensor {
  public:
    IioVector3(int32_t handle, ISensorsEventCallback* callback, Sensor::SensorType type,
               const std::string& label, const std::string& iioName, std::array<Channel, 3> axes,
               Matrix mount, float unitFactor, float maxRange)
        : Sensor(callback), mAxes(std::move(axes)), mMount(mount), mUnitFactor(unitFactor) {
        fillInfo(mSensorInfo, handle, type, label + " (" + iioName + ")", kVendor);
        mSensorInfo.maxRange = maxRange;
        mSensorInfo.resolution = static_cast<float>(mAxes[0].scale * unitFactor);
        // Same HID hub as the accelerometer: 20 reads a second.
        mSensorInfo.minDelayUs = 50 * 1000;
        mSensorInfo.flags = 0;
    }

  protected:
    void readEventPayload(EventPayload& payload) override {
        std::array<float, 3> in = mLast;
        for (size_t i = 0; i < in.size(); i++) {
            if (auto value = mAxes[i].read()) in[i] = static_cast<float>(*value * mUnitFactor);
        }
        std::array<float, 3> out;
        for (size_t row = 0; row < 3; row++) {
            out[row] = mMount[row * 3] * in[0] + mMount[row * 3 + 1] * in[1] +
                       mMount[row * 3 + 2] * in[2];
        }
        mLast = in;
        payload.set<EventPayload::Tag::vec3>(EventPayload::Vec3{
                .x = out[0],
                .y = out[1],
                .z = out[2],
                .status = SensorStatus::ACCURACY_HIGH,
        });
    }

  private:
    std::array<Channel, 3> mAxes;
    Matrix mMount;
    float mUnitFactor;
    std::array<float, 3> mLast = {0, 0, 0};
};

/**
 * The orientation as a unit quaternion, from in_rot_quaternion_raw: one file with four numbers in
 * the order x y z w, the same as Android's Vec4. The driver's scale is a power of ten for the HID
 * fixed-point value, so the numbers are normalized instead of trusted to be exactly 1.
 */
class IioRotationVector : public Sensor {
  public:
    IioRotationVector(int32_t handle, ISensorsEventCallback* callback, const std::string& iioName,
                      std::string path)
        : Sensor(callback), mPath(std::move(path)) {
        fillInfo(mSensorInfo, handle, SensorType::ROTATION_VECTOR, "Rotation Vector (" + iioName + ")",
                 kVendor);
        mSensorInfo.maxRange = 1.0f;
        mSensorInfo.resolution = 1.0f / (1 << 15);
        mSensorInfo.minDelayUs = 50 * 1000;
        mSensorInfo.flags = 0;
    }

  protected:
    void readEventPayload(EventPayload& payload) override {
        if (auto quaternion = readQuaternion()) mLast = *quaternion;
        // SensorService reads a rotation vector from data, not vec4 (vec4 is the game rotation
        // vector's): the wrong member made system_server abort (#128). data[4] is the heading
        // accuracy, which the hub does not give: -1.
        EventPayload::Data data;
        data.values = {mLast[0], mLast[1], mLast[2], mLast[3], -1.0f};
        payload.set<EventPayload::Tag::data>(data);
    }

  private:
    std::optional<std::array<float, 4>> readQuaternion() const {
        std::string text;
        if (!::android::base::ReadFileToString(mPath, &text)) return std::nullopt;
        auto words = ::android::base::Tokenize(text, " \t\n");
        if (words.size() != 4) return std::nullopt;
        std::array<float, 4> q;
        double norm = 0;
        for (size_t i = 0; i < q.size(); i++) {
            double value;
            if (!::android::base::ParseDouble(words[i], &value) || !std::isfinite(value)) {
                return std::nullopt;
            }
            q[i] = static_cast<float>(value);
            norm += value * value;
        }
        if (norm <= 0) return std::nullopt;
        for (auto& component : q) component = static_cast<float>(component / std::sqrt(norm));
        return q;
    }

    std::string mPath;
    std::array<float, 4> mLast = {0, 0, 0, 1};
};

class IioLight : public OnChangeSensor {
  public:
    IioLight(int32_t handle, ISensorsEventCallback* callback, const std::string& iioName,
             Channel channel)
        : OnChangeSensor(callback), mChannel(std::move(channel)) {
        fillInfo(mSensorInfo, handle, SensorType::LIGHT, "Light (" + iioName + ")", kVendor);
        mSensorInfo.maxRange = 100000.0f;
        mSensorInfo.resolution = 1.0f;
        mSensorInfo.minDelayUs = 200 * 1000;
        mSensorInfo.flags = static_cast<uint32_t>(SensorInfo::SENSOR_FLAG_BITS_ON_CHANGE_MODE);
    }

  protected:
    void readEventPayload(EventPayload& payload) override {
        if (auto lux = mChannel.read()) mLast = static_cast<float>(std::max(0.0, *lux));
        payload.set<EventPayload::Tag::scalar>(mLast);
    }

  private:
    Channel mChannel;
    float mLast = 0;
};

// Where a HID sensor hub (the ISH of Intel laptops, a Surface's hub) lists its sensors, before their IIO
// drivers have made the IIO devices.
constexpr const char* kPlatformDevices = "/sys/bus/platform/devices";

bool isHidSensorHubUp() {
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(kPlatformDevices, error)) {
        if (entry.path().filename().string().rfind("HID-SENSOR-", 0) == 0) return true;
    }
    return false;
}

size_t countIioDevices() {
    size_t count = 0;
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(kIioDevices, error)) {
        if (entry.path().filename().string().rfind("iio:device", 0) == 0) count++;
    }
    return count;
}

// The HAL starts long before vendor modules such as hid-sensor-accel-3d load and bind (the #174 laptop
// had its IIO devices 0.6 s after the HAL listed none). When a HID sensor hub is there, wait for the
// IIO devices to show up and stop changing. PCs without a hub do not wait.
void waitForIioDevices() {
    constexpr auto kStep = std::chrono::milliseconds(250);
    constexpr auto kTimeout = std::chrono::seconds(10);
    constexpr int kStableSteps = 6;
    if (!isHidSensorHubUp()) return;
    auto deadline = std::chrono::steady_clock::now() + kTimeout;
    size_t last = 0;
    int stable = 0;
    while (std::chrono::steady_clock::now() < deadline) {
        size_t count = countIioDevices();
        stable = (count > 0 && count == last) ? stable + 1 : 0;
        if (stable >= kStableSteps) return;
        last = count;
        std::this_thread::sleep_for(kStep);
    }
    ALOGW("IIO devices still changing after %lld s", static_cast<long long>(kTimeout.count()));
}

using NextHandle = std::function<int32_t()>;
using Factory = std::function<std::shared_ptr<Sensor>(const std::string& dir, const std::string& name,
                                                      const NextHandle&, ISensorsEventCallback*)>;

// A factory takes a handle only for a sensor it makes, so handles stay 1, 2, 3...
std::shared_ptr<Sensor> makeAccelerometer(const std::string& dir, const std::string& name,
                                          const NextHandle& nextHandle,
                                          ISensorsEventCallback* callback) {
    auto x = findChannel(dir, "accel", "x");
    auto y = findChannel(dir, "accel", "y");
    auto z = findChannel(dir, "accel", "z");
    if (!x || !y || !z) return nullptr;
    Matrix mount = readMountMatrix(dir, "accel");
    ALOGI("%s (%s): accelerometer mount matrix [%g %g %g; %g %g %g; %g %g %g]", dir.c_str(),
          name.c_str(), mount[0], mount[1], mount[2], mount[3], mount[4], mount[5], mount[6],
          mount[7], mount[8]);
    return std::make_shared<IioAccelerometer>(nextHandle(), callback, name,
                                              std::array<Channel, 3>{*x, *y, *z}, mount, dir);
}

std::shared_ptr<Sensor> makeLight(const std::string& dir, const std::string& name,
                                  const NextHandle& nextHandle, ISensorsEventCallback* callback) {
    auto channel = findChannel(dir, "illuminance", "");
    if (!channel) return nullptr;
    return std::make_shared<IioLight>(nextHandle(), callback, name, *channel);
}

std::shared_ptr<Sensor> makeVector3(const std::string& dir, const std::string& name,
                                    const NextHandle& nextHandle, ISensorsEventCallback* callback,
                                    const std::string& type, Sensor::SensorType sensorType,
                                    const std::string& label, float unitFactor, float maxRange) {
    auto x = findChannel(dir, type, "x");
    auto y = findChannel(dir, type, "y");
    auto z = findChannel(dir, type, "z");
    if (!x || !y || !z) return nullptr;
    return std::make_shared<IioVector3>(nextHandle(), callback, sensorType, label, name,
                                        std::array<Channel, 3>{*x, *y, *z},
                                        readMountMatrix(dir, type), unitFactor, maxRange);
}

// rad/s both in IIO and in Android. HID gyroscopes reach 2000 degrees per second.
std::shared_ptr<Sensor> makeGyroscope(const std::string& dir, const std::string& name,
                                      const NextHandle& nextHandle,
                                      ISensorsEventCallback* callback) {
    return makeVector3(dir, name, nextHandle, callback, "anglvel", Sensor::SensorType::GYROSCOPE,
                       "Gyroscope", 1.0f, 34.9f);
}

// IIO reports gauss, Android microtesla: 1 gauss = 100 uT.
std::shared_ptr<Sensor> makeMagnetometer(const std::string& dir, const std::string& name,
                                         const NextHandle& nextHandle,
                                         ISensorsEventCallback* callback) {
    return makeVector3(dir, name, nextHandle, callback, "magn", Sensor::SensorType::MAGNETIC_FIELD,
                       "Magnetometer", 100.0f, 4900.0f);
}

std::shared_ptr<Sensor> makeRotationVector(const std::string& dir, const std::string& name,
                                           const NextHandle& nextHandle,
                                           ISensorsEventCallback* callback) {
    std::string path = dir + "/in_rot_quaternion_raw";
    if (!hasFile(path)) return nullptr;
    return std::make_shared<IioRotationVector>(nextHandle(), callback, name, path);
}

// One entry per kind of sensor: a device that has its channels gets one.
const std::array<std::pair<const char*, Factory>, 5> kFactories = {{
        {"accelerometer", makeAccelerometer},
        {"gyroscope", makeGyroscope},
        {"magnetometer", makeMagnetometer},
        {"rotation vector", makeRotationVector},
        {"light", makeLight},
}};

}  // namespace

std::vector<std::shared_ptr<Sensor>> makeIioSensors(const std::function<int32_t()>& nextHandle,
                                                    ISensorsEventCallback* callback) {
    std::vector<std::shared_ptr<Sensor>> sensors;
    waitForIioDevices();
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(kIioDevices, error)) {
        std::string dir = entry.path().string();
        if (entry.path().filename().string().rfind("iio:device", 0) != 0) continue;
        std::string name = readName(dir);
        for (const auto& [kind, factory] : kFactories) {
            auto sensor = factory(dir, name, nextHandle, callback);
            if (!sensor) continue;
            sensors.push_back(std::move(sensor));
            ALOGI("%s: %s (%s)", dir.c_str(), kind, name.c_str());
        }
    }
    if (sensors.empty()) ALOGI("no IIO sensors");
    return sensors;
}

}  // namespace aidl::android::hardware::sensors
