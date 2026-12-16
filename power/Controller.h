// Ties the Power HAL's pieces together: Settings' choices (persist.sys.pc.power.*), Android's battery
// saver (Mode::LOW_POWER), the power source and the devices present. Everything runs under one lock,
// from the binder thread, the property watcher and the uevent watcher.
#pragma once

#include "Boost.h"
#include "ChargeLimit.h"
#include "CpuTuning.h"
#include "DeviceTuning.h"
#include "FanControl.h"
#include "FanCurve.h"
#include "GpuCap.h"
#include "PowerLimits.h"
#include "Profiles.h"
#include "SavedKnob.h"

#include <array>
#include <atomic>
#include <chrono>
#include <map>

#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace pc::power {

// Set by Settings (system_ext policy: pc_power_settings_prop), read here.
constexpr char kProfileProp[] = "persist.sys.pc.power.profile";
constexpr char kChargeLimitProp[] = "persist.sys.pc.power.charge_limit";
// 1 or 0; unset leaves the firmware's turbo as it is.
constexpr char kTurboProp[] = "persist.sys.pc.power.turbo";
constexpr char kCStatesProp[] = "persist.sys.pc.power.cstates";
constexpr char kFanCurveProp[] = "persist.sys.pc.power.fan_curve";
// Watts; 0 or unset is the firmware's limit.
constexpr char kSustainedAcProp[] = "persist.sys.pc.power.pl1_ac";
constexpr char kSustainedBatteryProp[] = "persist.sys.pc.power.pl1_battery";
constexpr char kBoostAcProp[] = "persist.sys.pc.power.pl2_ac";
constexpr char kBoostBatteryProp[] = "persist.sys.pc.power.pl2_battery";

// Every choice above: a change to any of them runs the Controller.
constexpr std::array<const char*, 11> kSettingsProps = {
        kProfileProp,          kChargeLimitProp,  kTurboProp,
        kCStatesProp,          kFanCurveProp,     kSustainedAcProp,
        kSustainedBatteryProp, kBoostAcProp,      kBoostBatteryProp,
        kFanModeProp,          kFanPointsProp,
};

// Set here (vendor policy: vendor_pc_power_prop), read by Settings.
constexpr char kProfilesProp[] = "vendor.pc.power.profiles";
constexpr char kChargeLimitSupportedProp[] = "vendor.pc.power.charge_limit";
constexpr char kChargeLimitFixedProp[] = "vendor.pc.power.charge_limit_fixed";
// 1 when this PC has the control.
constexpr char kTurboSupportedProp[] = "vendor.pc.power.turbo";
constexpr char kCStatesSupportedProp[] = "vendor.pc.power.cstates";
constexpr char kFanCurveSupportedProp[] = "vendor.pc.power.fan_curve";
// "min,max" in watts, empty without a control.
constexpr char kSustainedRangeProp[] = "vendor.pc.power.pl1";
constexpr char kBoostRangeProp[] = "vendor.pc.power.pl2";
// The firmware's limits, as found the first time this boot: what the default puts back.
constexpr char kSustainedFirmwareProp[] = "vendor.pc.power.pl1_firmware";
constexpr char kBoostFirmwareProp[] = "vendor.pc.power.pl2_firmware";
// Only for this HAL: the device knobs hold battery values. It outlives a crash of the HAL, not a
// reboot, and tells the next run that the values it finds are not the kernel's.
constexpr char kBatteryTunedProp[] = "vendor.pc.power.battery_tuned";
// What hwp_dynamic_boost and intel_c1_demotion held before the HAL first turned them off: the record
// that lets a restarted HAL give back the real value. Lives until reboot, like the kernel's state.
constexpr char kHwpDynamicBoostOriginalProp[] = "vendor.pc.power.hwp_boost_original";
constexpr char kC1DemotionOriginalProp[] = "vendor.pc.power.c1_demotion_original";
// What amd-pstate's epp_boost held before the HAL first wrote it, and what each policy's
// scaling_min_freq held before power saving raised the floor's freedom (one property per policy,
// the prefix plus its name, "policy0"). Same idea as the two above.
constexpr char kEppBoostOriginalProp[] = "vendor.pc.power.epp_boost_original";
constexpr char kMinFreqOriginalPrefix[] = "vendor.pc.power.min_freq_original.";
// The Intel GPU cap in effect, "card0:i915:75" (percent of the original maximum, 100 is no cap), empty without one.
// `logcat -s PowerPcGpuCap` has the frequencies written.
constexpr char kGpuCapProp[] = "vendor.pc.power.gpu_cap";

class Controller {
  public:
    Controller();

    // Applies whatever changed since the last call: Settings' choices, the power source, knobs that
    // showed up. devicesChanged: devices or drivers came up, so their knobs get the current values.
    void update(bool devicesChanged);

    void setLowPower(bool enabled);

    // On the HAL's stop: puts back what was changed on the way, the GPU's maximum frequency.
    void restore();

    // Raises the CPU's response for this long (Android's boosts, ADPF sessions that overran their
    // target). Nothing in the saving profile, which is the point of it.
    void requestBoost(std::chrono::milliseconds duration);

    // Whether this PC has a CPU setting the boosts can move.
    bool canBoost();

    // The state `dumpsys android.hardware.power.IPower/default` shows: profile, boosts, knobs.
    std::string describe();

    // Whether battery saver has a profile to switch to on this PC.
    bool canSave();

  private:
    // Returns whether the profiles this PC can apply changed (a driver with a platform profile
    // came up), so the profile is applied again.
    bool updateCapabilities();
    // Returns whether the profile was applied (the firmware then has the profile's fan curve).
    bool updateProfile(bool force);
    void updateDeviceTuning(bool force);
    void updateChargeLimit();
    void updateTurbo();
    void updateCStates();
    void updateCpuSavings();
    void updateEppBoost();
    void updateMinFrequency();
    void startBoost();
    void endBoost();
    void updateGpuCap();
    void updateFanCurve(bool force);
    void updateFans(bool devicesChanged);
    void publishFanModes();
    void updatePowerLimits();
    void publishPowerLimits();

    std::mutex mutex_;
    bool lowPower_ = false;
    std::vector<Profile> profiles_;
    std::vector<std::unique_ptr<ChargeLimiter>> limiters_;
    std::optional<Profile> appliedProfile_;
    std::optional<bool> appliedOnBattery_;
    std::optional<bool> onBattery_;
    bool unboundPciApplied_ = false;
    std::string appliedChargeLimit_;
    std::string appliedTurbo_;
    std::optional<CStates> appliedCStates_;
    std::optional<FanCurve> appliedFanCurve_;
    FanControl fans_;
    std::string appliedPowerLimits_;
    // Per limit: whether the firmware's value is still being read (the HAL has not written it).
    std::array<std::optional<bool>, 2> firmwareOpen_;
    std::unique_ptr<PowerLimitControl> powerLimits_;
    DeviceTuning tuning_;
    std::vector<SavedKnob> cpuSavings_;
    GpuCap gpuCap_;
    SavedKnob eppBoost_;
    std::map<std::string, SavedKnob> minFrequencies_;  // policy directory -> its scaling_min_freq
    bool boosting_ = false;
    std::atomic<int64_t> boostRequests_{0};
    int64_t boostsStarted_ = 0;
    // Last: its thread calls startBoost and endBoost, which use everything above.
    std::unique_ptr<Booster> booster_;
};

}  // namespace pc::power
