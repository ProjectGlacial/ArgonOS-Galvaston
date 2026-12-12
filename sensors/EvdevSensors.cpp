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

#include "EvdevSensors.h"

#include <android-base/file.h>
#include <android-base/strings.h>
#include <android-base/unique_fd.h>
#include <log/log.h>

#include <fcntl.h>
#include <linux/input.h>
#include <sys/ioctl.h>

#include <array>
#include <cstdint>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>

#include "SensorUtil.h"

namespace aidl::android::hardware::sensors {

namespace {

using EventPayload = Sensor::EventPayload;

constexpr const char* kInputDevices = "/dev/input";
constexpr const char* kInputClass = "/sys/class/input";
constexpr const char* kVendor = "Linux evdev";
constexpr float kStandardGravity = 9.80665f;
constexpr float kRadiansPerDegree = static_cast<float>(M_PI / 180.0);
// The IMU of a controller reports a few hundred times a second; games read a gyroscope at 100 Hz.
constexpr int32_t kMinDelayUs = 10 * 1000;

bool hasBit(const unsigned long* bits, int bit) {
    constexpr int kBitsPerLong = sizeof(unsigned long) * 8;
    return (bits[bit / kBitsPerLong] >> (bit % kBitsPerLong)) & 1;
}

/** The kernel's own value of an axis (the last event it got), read when the sensor is polled. */
std::optional<input_absinfo> readAbsInfo(int fd, int code) {
    input_absinfo info;
    if (ioctl(fd, EVIOCGABS(code), &info) < 0) return std::nullopt;
    return info;
}

/** One axis: the value in the unit of the sensor is the raw value over the driver's resolution. */
struct Axis {
    int code;
    float scale;  // sensor unit per count
    float max;    // in the sensor unit
};

/**
 * Both the accelerometer and the gyroscope: three absolute axes of a motion device, in Android's
 * frame. The kernel's gamepad IMU drivers report the frame of the controller held in front of the
 * player (x to the right, y to the top, z out of the face), which is the frame Android gives a sensor
 * in the natural orientation of the screen that sits on that face, and what InputReader's own key
 * layouts (Generic.kl, Sony's) pass through unchanged, so the axes go in as they are and the mount
 * matrix only corrects what a board does differently. The resolution is counts per g for the
 * accelerometer and counts per degree/s for the gyroscope.
 */
class EvdevVector3 : public Sensor {
  public:
    EvdevVector3(int32_t handle, ISensorsEventCallback* callback, Sensor::SensorType type,
                 const std::string& label, std::string deviceName, std::string path,
                 std::array<Axis, 3> axes, Matrix mount)
        : Sensor(callback),
          mPath(std::move(path)),
          mLabel(label),
          mAxes(axes),
          mMount(mount) {
        fillInfo(mSensorInfo, handle, type, label + " (" + deviceName + ")", kVendor);
        mSensorInfo.maxRange = axes[0].max;
        mSensorInfo.resolution = axes[0].scale;
        mSensorInfo.minDelayUs = kMinDelayUs;
        mSensorInfo.flags = 0;
    }

    // The device is open while the sensor is on, not before: some of them (hid-steam's Steam
    // Controller) start their IMU when an input client opens them. Sensor::activate holds the lock
    // of the thread that polls, so the descriptor is never closed under a read.
    void activate(bool enable) override {
        if (enable && !mFd.ok()) {
            mFd.reset(open(mPath.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK));
            if (!mFd.ok()) ALOGW("%s: cannot open: %s", mPath.c_str(), strerror(errno));
        }
        Sensor::activate(enable);
        if (!enable) mFd.reset();
    }

  protected:
    void readEventPayload(EventPayload& payload) override {
        std::array<float, 3> in = mLast;
        for (size_t i = 0; i < in.size(); i++) {
            auto info = mFd.ok() ? readAbsInfo(mFd.get(), mAxes[i].code) : std::nullopt;
            if (info) in[i] = static_cast<float>(info->value) * mAxes[i].scale;
        }
        if (mSamples++ < kLoggedSamples) {
            ALOGI("%s: %s sample x=%.2f y=%.2f z=%.2f", mPath.c_str(), mLabel.c_str(), in[0], in[1],
                  in[2]);
        }
        mLast = in;
        auto out = applyMatrix(mMount, in);
        payload.set<EventPayload::Tag::vec3>(EventPayload::Vec3{
                .x = out[0],
                .y = out[1],
                .z = out[2],
                .status = SensorStatus::ACCURACY_HIGH,
        });
    }

  private:
    std::string mPath;
    std::string mLabel;
    std::array<Axis, 3> mAxes;
    Matrix mMount;
    ::android::base::unique_fd mFd;
    std::array<float, 3> mLast = {0, 0, 0};
    // The first samples go to the log, so a report shows whether the device answers.
    static constexpr int kLoggedSamples = 5;
    int mSamples = 0;
};

/** The three axes a kind of sensor reads, in the unit of Android (the driver's resolution is per unit). */
std::optional<std::array<Axis, 3>> findAxes(int fd, const std::array<int, 3>& codes, float unit) {
    std::array<Axis, 3> axes;
    for (size_t i = 0; i < codes.size(); i++) {
        auto info = readAbsInfo(fd, codes[i]);
        // Without a resolution the counts have no unit: nothing to scale them with.
        if (!info || info->resolution <= 0) return std::nullopt;
        float scale = unit / static_cast<float>(info->resolution);
        axes[i] = Axis{codes[i], scale, static_cast<float>(info->maximum) * scale};
    }
    return axes;
}

// Controllers known to be part of the PC although their USB port does not say so (the firmware gives no
// _UPC/_PLD, so the kernel reports "unknown"): a Steam Deck's own controller, which sits on the root hub
// port 3 of its xHCI (usb 3-3) and is told apart by its vendor and product like a touch screen's IDC.
struct KnownBuiltIn {
    uint16_t vendor;
    uint16_t product;
};
constexpr std::array<KnownBuiltIn, 1> kKnownBuiltIn = {{{0x28de, 0x1205}}};

std::string readTrimmed(const std::filesystem::path& path) {
    std::string text;
    ::android::base::ReadFileToString(path.string(), &text);
    return ::android::base::Trim(text);
}

// The sysfs folder of the hub port a USB device (3-3, 3-1.2) hangs off: usb3/3-0:1.0/usb3-port3,
// 3-1/3-1:1.0/3-1-port2.
std::filesystem::path usbPortOf(const std::filesystem::path& usbDevice) {
    const std::string name = usbDevice.filename().string();
    const std::string hub = usbDevice.parent_path().filename().string();
    const size_t dot = name.find_last_of(".-");
    if (dot == std::string::npos) return {};
    return usbDevice.parent_path() / (hub + ":1.0") / (hub + "-port" + name.substr(dot + 1));
}

// A USB device is on the PC's board when the kernel knows its port is not removable: the device says
// "fixed" (ACPI's _UPC/_PLD, or the hub's descriptor), or its port is "hardwired". Most desktops and
// laptops without _PLD say "unknown" for every port, a game controller plugged in included, so
// "unknown" is not enough.
bool isFixedUsbDevice(const std::filesystem::path& device) {
    for (auto path = device; path.has_relative_path(); path = path.parent_path()) {
        if (!std::filesystem::exists(path / "busnum")) continue;
        if (readTrimmed(path / "removable") == "fixed") return true;
        auto port = usbPortOf(path);
        if (!port.empty() && readTrimmed(port / "connect_type") == "hardwired") return true;
    }
    return false;
}

bool isBuiltIn(const std::string& event, const input_id& id) {
    switch (id.bustype) {
        case BUS_I2C:
        case BUS_SPI:
        case BUS_HOST:
            return true;
        case BUS_USB:
            break;
        default:  // Bluetooth, uinput and the rest are not the PC's board
            return false;
    }
    for (const auto& known : kKnownBuiltIn) {
        if (known.vendor == id.vendor && known.product == id.product) return true;
    }
    std::error_code error;
    auto device = std::filesystem::canonical(std::string(kInputClass) + "/" + event + "/device", error);
    return !error && isFixedUsbDevice(device);
}

struct Kind {
    const char* label;
    Sensor::SensorType type;
    std::array<int, 3> codes;
    float unit;  // Android's unit per the driver's unit
};

// One entry per kind of sensor: a device that reports its three axes gets one.
const std::array<Kind, 2> kKinds = {{
        {"Accelerometer", Sensor::SensorType::ACCELEROMETER, {ABS_X, ABS_Y, ABS_Z}, kStandardGravity},
        {"Gyroscope", Sensor::SensorType::GYROSCOPE, {ABS_RX, ABS_RY, ABS_RZ}, kRadiansPerDegree},
}};

std::string readDeviceName(int fd) {
    char name[256] = "";
    if (ioctl(fd, EVIOCGNAME(sizeof(name)), name) < 0) return "";
    return name;
}

void makeSensorsOf(const std::string& path, const std::string& event,
                   const std::function<int32_t()>& nextHandle, ISensorsEventCallback* callback,
                   std::vector<std::shared_ptr<Sensor>>& sensors) {
    ::android::base::unique_fd fd(open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK));
    if (!fd.ok()) return;

    unsigned long props[(INPUT_PROP_MAX + 8 * sizeof(unsigned long)) / (8 * sizeof(unsigned long))] = {};
    if (ioctl(fd.get(), EVIOCGPROP(sizeof(props)), props) < 0 || !hasBit(props, INPUT_PROP_ACCELEROMETER)) {
        return;
    }
    input_id id;
    if (ioctl(fd.get(), EVIOCGID, &id) < 0 || !isBuiltIn(event, id)) {
        ALOGI("%s: motion sensors of a device that is not built in left out (bus %u %04x:%04x)", path.c_str(),
              id.bustype, id.vendor, id.product);
        return;
    }
    std::string name = readDeviceName(fd.get());
    for (const auto& kind : kKinds) {
        auto axes = findAxes(fd.get(), kind.codes, kind.unit);
        if (!axes) continue;
        Matrix mount = readMountMatrixProperty(path).value_or(kIdentity);
        sensors.push_back(std::make_shared<EvdevVector3>(nextHandle(), callback, kind.type,
                                                         kind.label, name, path, *axes, mount));
        ALOGI("%s: %s (%s)", path.c_str(), kind.label, name.c_str());
    }
}

}  // namespace

std::vector<std::shared_ptr<Sensor>> makeEvdevSensors(const std::function<int32_t()>& nextHandle,
                                                      ISensorsEventCallback* callback) {
    std::vector<std::shared_ptr<Sensor>> sensors;
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(kInputDevices, error)) {
        std::string event = entry.path().filename().string();
        if (event.rfind("event", 0) != 0) continue;
        makeSensorsOf(entry.path().string(), event, nextHandle, callback, sensors);
    }
    if (sensors.empty()) ALOGI("no evdev motion sensors");
    return sensors;
}

}  // namespace aidl::android::hardware::sensors
