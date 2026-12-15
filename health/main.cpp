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

// The health HAL of a PC: AOSP's default one (libhealth_aidl_impl) with two changes for ACPI batteries.
//
// A reading every minute while awake. HealthLoop's own awake poll is the epoll timeout, which every binder
// call and uevent starts over, and many laptops' firmware sends no uevent when the charge changes: the level
// could stay up to the 10 minutes of the suspend alarm behind. Our timer is CLOCK_MONOTONIC, so it neither
// counts nor wakes the PC from suspend.
//
// Charge and current from energy and power. Many ACPI batteries report energy_* (uWh) and power_now (uW)
// instead of charge_* and current_*: Android then sees a battery of a few mAh and no current. They are worked
// out with the battery's voltage (voltage_now, else voltage_min_design).

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/parseint.h>
#include <android-base/strings.h>
#include <android/binder_interface_utils.h>
#include <health-impl/Health.h>
#include <health/utils.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

using aidl::android::hardware::health::BatteryStatus;
using aidl::android::hardware::health::HalHealthLoop;
using aidl::android::hardware::health::Health;
using aidl::android::hardware::health::HealthInfo;

namespace {

constexpr char kInstanceName[] = "default";
constexpr char kPowerSupplies[] = "/sys/class/power_supply";
constexpr time_t kAwakeReadSeconds = 60;

std::string readText(const std::string& path) {
    std::string text;
    ::android::base::ReadFileToString(path, &text);
    return ::android::base::Trim(text);
}

std::optional<int64_t> readNumber(const std::string& path) {
    int64_t value = 0;
    if (!::android::base::ParseInt(readText(path), &value) || value <= 0) return std::nullopt;
    return value;
}

// The PC's own battery: type Battery, and not a device's (a mouse's or a pen's, scope Device).
std::optional<std::string> findBattery() {
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(kPowerSupplies, error)) {
        std::string dir = entry.path();
        if (readText(dir + "/type") != "Battery" || readText(dir + "/scope") == "Device") continue;
        return dir;
    }
    return std::nullopt;
}

// uWh over uV is uAh (and uW over uV is uA), kept within an int.
int toMicro(int64_t microWattish, int64_t microVolts) {
    int64_t value = microWattish * 1000000 / microVolts;
    return value > INT32_MAX ? INT32_MAX : static_cast<int>(value);
}

void fillFromEnergy(HealthInfo* info) {
    std::optional<std::string> battery = findBattery();
    if (!battery) return;
    std::optional<int64_t> energyNow = readNumber(*battery + "/energy_now");
    std::optional<int64_t> volts = readNumber(*battery + "/voltage_now");
    if (!volts) volts = readNumber(*battery + "/voltage_min_design");
    if (!energyNow || !volts) return;

    if (info->batteryChargeCounterUah <= 0) info->batteryChargeCounterUah = toMicro(*energyNow, *volts);
    std::optional<int64_t> energyFull = readNumber(*battery + "/energy_full");
    std::optional<int64_t> energyDesign = readNumber(*battery + "/energy_full_design");
    if (info->batteryFullChargeUah <= 0 && energyFull) info->batteryFullChargeUah = toMicro(*energyFull, *volts);
    if (info->batteryFullChargeDesignCapacityUah <= 0 && (energyDesign || energyFull))
        info->batteryFullChargeDesignCapacityUah = toMicro(energyDesign.value_or(*energyFull), *volts);

    // Android's current is negative while the battery discharges.
    std::optional<int64_t> power = readNumber(*battery + "/power_now");
    if (!power || info->batteryCurrentMicroamps != 0) return;
    int current = toMicro(*power, *volts);
    if (info->batteryStatus == BatteryStatus::DISCHARGING) current = -current;
    info->batteryCurrentMicroamps = current;
    if (info->batteryCurrentAverageMicroamps == 0) info->batteryCurrentAverageMicroamps = current;
}

class PcHealth : public Health {
  public:
    using Health::Health;

    void OnInit(HalHealthLoop* loop, struct healthd_config* config) override {
        Health::OnInit(loop, config);
        int fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
        if (fd < 0) {
            PLOG(ERROR) << "timerfd_create";
            return;
        }
        struct itimerspec period = {{kAwakeReadSeconds, 0}, {kAwakeReadSeconds, 0}};
        timerfd_settime(fd, 0, &period, nullptr);
        std::shared_ptr<PcHealth> thiz = ref<PcHealth>();
        auto onTimer = [thiz, fd](auto*, uint32_t) {
            uint64_t expirations = 0;
            if (read(fd, &expirations, sizeof expirations) < 0) return;
            thiz->update();
        };
        if (loop->RegisterEvent(fd, onTimer, EVENT_NO_WAKEUP_FD) != 0)
            PLOG(ERROR) << "cannot register the reading timer";
    }

  protected:
    // An old battery's firmware can report more charge left than its full capacity, and the kernel's
    // capacity then passes 100 (296% on a Dell N5110, #1): the level stays between 0 and 100.
    void UpdateHealthInfo(HealthInfo* info) override {
        info->batteryLevel = std::clamp(info->batteryLevel, 0, 100);
        fillFromEnergy(info);
    }
};

}  // namespace

int main() {
    auto config = std::make_unique<healthd_config>();
    ::android::hardware::health::InitHealthdConfig(config.get());
    // HealthLoop's wake alarm (CLOCK_BOOTTIME_ALARM) fires every periodic_chores_interval_fast,
    // 60 s, while a charger is online, so a PC on AC never slept longer than that (#323). On AC
    // there is no battery to watch during sleep, and readings while awake come from our own
    // monotonic timer in OnInit. -1 disarms the alarm on AC; the battery interval stays.
    config->periodic_chores_interval_fast = -1;
    auto binder = ndk::SharedRefBase::make<PcHealth>(kInstanceName, std::move(config));
    LOG(INFO) << "Starting health HAL.";
    auto loop = std::make_shared<HalHealthLoop>(binder, binder);
    return loop->StartLoop();
}
