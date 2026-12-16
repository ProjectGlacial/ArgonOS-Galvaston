#include "Controller.h"

#include "CpuTuning.h"
#include "PowerSupply.h"
#include "Sysfs.h"

#include <android-base/logging.h>
#include <android-base/parseint.h>
#include <android-base/properties.h>
#include <android-base/strings.h>

#include <algorithm>
#include <utility>

namespace pc::power {
namespace {

using android::base::GetBoolProperty;
using android::base::GetProperty;

// intel_idle's switch, present only on CPUs whose idle table says c1_demotion_supported.
constexpr char kC1Demotion[] = "/sys/devices/system/cpu/cpuidle/intel_c1_demotion";
constexpr char kHwpDynamicBoost[] = "/sys/devices/system/cpu/intel_pstate/hwp_dynamic_boost";

void setIfChanged(const char* name, const std::string& value) {
    if (GetProperty(name, "") != value) android::base::SetProperty(name, value);
}

// A fixed cap only when no control takes a percentage.
std::optional<int> fixedCapOf(const std::vector<std::unique_ptr<ChargeLimiter>>& limiters) {
    if (limiters.empty()) return std::nullopt;
    for (const std::unique_ptr<ChargeLimiter>& limiter : limiters) {
        if (!limiter->fixedCap()) return std::nullopt;
    }
    return limiters.front()->fixedCap();
}

}  // namespace

Controller::Controller()
    : tuning_(!GetBoolProperty(kBatteryTunedProp, false)),
      eppBoost_("amd-pstate epp boost", kEppBoost, kEppBoostOriginalProp) {
    // intel_pstate's HWP boost raises the clock on every wake up: off while saving.
    cpuSavings_.emplace_back("hwp dynamic boost", kHwpDynamicBoost,
                              kHwpDynamicBoostOriginalProp);
    // C1 demotion lets the hardware turn a deep sleep request into C1: off while saving, so the
    // deep states are honored.
    cpuSavings_.emplace_back("C1 demotion", kC1Demotion, kC1DemotionOriginalProp);
    booster_ = std::make_unique<Booster>([this] { startBoost(); }, [this] { endBoost(); });
}

void Controller::update(bool devicesChanged) {
    std::lock_guard<std::mutex> lock(mutex_);
    const bool profilesChanged = updateCapabilities();
    const bool profileApplied = updateProfile(devicesChanged || profilesChanged);
    updateDeviceTuning(devicesChanged);
    updateChargeLimit();
    updateTurbo();
    updateCStates();
    updateCpuSavings();
    updateEppBoost();
    updateMinFrequency();
    updateGpuCap();
    updateFanCurve(profileApplied || devicesChanged);
    updateFans(devicesChanged);
    updatePowerLimits();
}

void Controller::setLowPower(bool enabled) {
    std::lock_guard<std::mutex> lock(mutex_);
    LOG(INFO) << "battery saver " << (enabled ? "on" : "off");
    lowPower_ = enabled;
    const bool profileApplied = updateProfile(false);
    updateCpuSavings();
    updateEppBoost();
    updateMinFrequency();
    updateGpuCap();
    updateFanCurve(profileApplied);
}

void Controller::restore() {
    std::lock_guard<std::mutex> lock(mutex_);
    gpuCap_.restore();
    fans_.restore();
    eppBoost_.set(std::nullopt);
    for (auto& [policy, knob] : minFrequencies_) knob.set(std::nullopt);
}

void Controller::requestBoost(std::chrono::milliseconds duration) {
    boostRequests_++;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!appliedProfile_ || !profileBoosts(*appliedProfile_)) return;
    }
    booster_->request(duration);
}

std::string Controller::describe() {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::string profile = appliedProfile_ ? profileName(*appliedProfile_) : "none";
    std::string text = "profile: " + profile + (lowPower_ ? " (battery saver)" : "") + "\n";
    text += "boosts allowed: " +
            std::string(appliedProfile_ && profileBoosts(*appliedProfile_) ? "yes" : "no") + "\n";
    text += "boosting now: " + std::string(boosting_ ? "yes" : "no") + "\n";
    text += "boost requests: " + std::to_string(boostRequests_) + "\n";
    text += "boosts started: " + std::to_string(boostsStarted_) + "\n";
    text += "epp_boost: " + (hasEppBoost() ? readValue(kEppBoost) : std::string("none")) + "\n";
    text += "epp of policy0: " +
            readValue("/sys/devices/system/cpu/cpufreq/policy0/energy_performance_preference") + "\n";
    text += "min freq of policy0: " +
            readValue("/sys/devices/system/cpu/cpufreq/policy0/scaling_min_freq") + "\n";
    text += fans_.describe();
    return text;
}

bool Controller::canBoost() {
    std::lock_guard<std::mutex> lock(mutex_);
    return !profiles_.empty();
}

void Controller::startBoost() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!appliedProfile_ || !profileBoosts(*appliedProfile_)) return;
    LOG(INFO) << "boost on";
    boosting_ = true;
    boostsStarted_++;
    // The performance profile's EPP, on AC's side of a hybrid CPU: this is for responsiveness.
    applyEpp(Profile::kPerformance, false);
    updateEppBoost();
}

void Controller::endBoost() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!boosting_) return;
    LOG(INFO) << "boost off";
    boosting_ = false;
    if (appliedProfile_) applyEpp(*appliedProfile_, appliedOnBattery_.value_or(false));
    updateEppBoost();
}

bool Controller::canSave() {
    std::lock_guard<std::mutex> lock(mutex_);
    return std::find(profiles_.begin(), profiles_.end(), Profile::kSaving) != profiles_.end();
}

bool Controller::updateCapabilities() {
    std::vector<Profile> profiles = availableProfiles();
    const bool profilesChanged = profiles != profiles_;
    profiles_ = std::move(profiles);
    limiters_ = findChargeLimiters();

    std::vector<std::string> names;
    for (Profile profile : profiles_) names.emplace_back(profileName(profile));
    setIfChanged(kProfilesProp, android::base::Join(names, ","));
    setIfChanged(kChargeLimitSupportedProp, limiters_.empty() ? "0" : "1");
    // A property cannot be removed; Settings reads 0 like an unset one.
    const std::optional<int> fixedCap = fixedCapOf(limiters_);
    if (fixedCap || !GetProperty(kChargeLimitFixedProp, "").empty()) {
        setIfChanged(kChargeLimitFixedProp, std::to_string(fixedCap.value_or(0)));
    }
    setIfChanged(kTurboSupportedProp, hasTurboControl() ? "1" : "0");
    setIfChanged(kCStatesSupportedProp, hasCStates() ? "1" : "0");
    setIfChanged(kFanCurveSupportedProp, hasFanCurves() ? "1" : "0");
    if (!powerLimits_) powerLimits_ = findPowerLimitControl();
    publishPowerLimits();
    return profilesChanged;
}

bool Controller::updateProfile(bool force) {
    const Profile target =
            lowPower_ ? Profile::kSaving : parseProfile(GetProperty(kProfileProp, ""));
    // The balanced profile's EPP on a hybrid CPU follows the power source.
    const bool onBattery = isOnBattery();
    if (!force && appliedProfile_ == target && appliedOnBattery_ == onBattery) return false;
    applyProfile(target, onBattery);
    appliedProfile_ = target;
    appliedOnBattery_ = onBattery;
    // A boost in progress stays on top of the new profile, unless this one does not boost.
    if (boosting_ && profileBoosts(target)) applyEpp(Profile::kPerformance, false);
    return true;
}

void Controller::updateDeviceTuning(bool force) {
    const bool onBattery = isOnBattery();
    // New devices on battery get the battery values too; on AC they keep the kernel's.
    const bool newDevicesOnBattery = force && onBattery;
    const bool apply = onBattery_ != onBattery || newDevicesOnBattery;
    if (apply) {
        tuning_.apply(onBattery);
        onBattery_ = onBattery;
        setIfChanged(kBatteryTunedProp, onBattery ? "1" : "0");
    }
    // After the AC side, which gives every PCI device its old value back.
    if (apply || force || !unboundPciApplied_) {
        DeviceTuning::suspendUnboundPci();
        unboundPciApplied_ = true;
    }
}

void Controller::updateChargeLimit() {
    const std::string text = GetProperty(kChargeLimitProp, "");
    // Never chosen in Settings: the firmware keeps what it has, which another system on this PC
    // may have set.
    if (text.empty()) return;
    int limit = 0;
    if (!android::base::ParseInt(text, &limit, 0, 100)) return;
    // Applied again when a battery or a control shows up (a laptop driver loading late).
    std::string applied = text;
    for (const std::unique_ptr<ChargeLimiter>& limiter : limiters_) applied += "|" + limiter->path();
    if (applied == appliedChargeLimit_) return;
    LOG(INFO) << "charge limit " << limit << " on " << limiters_.size() << " control(s)";
    for (const std::unique_ptr<ChargeLimiter>& limiter : limiters_) limiter->apply(limit);
    appliedChargeLimit_ = applied;
}

void Controller::updateTurbo() {
    const std::string text = GetProperty(kTurboProp, "");
    // Never chosen in Settings: the firmware's turbo stays.
    if (text.empty() || text == appliedTurbo_ || !hasTurboControl()) return;
    applyTurbo(text != "0");
    appliedTurbo_ = text;
}

void Controller::updateCStates() {
    const CStates target = parseCStates(GetProperty(kCStatesProp, ""));
    // Every state allowed is the kernel's own setting: nothing to undo on a first run.
    if (appliedCStates_ == target || (!appliedCStates_ && target == CStates::kAll)) return;
    applyCStates(target);
    appliedCStates_ = target;
}

void Controller::updateCpuSavings() {
    // Power saver, and the balanced profile on battery; the others get the kernel's value back.
    const bool saving = appliedProfile_ == Profile::kSaving ||
                        (appliedProfile_ == Profile::kBalanced && isOnBattery());
    for (SavedKnob& knob : cpuSavings_) knob.apply(saving);
}

void Controller::updateEppBoost() {
    if (!appliedProfile_ || !hasEppBoost()) return;
    // A boost turns it on whatever the profile says; the end of the boost gives the profile's back.
    const bool boostsNow = boosting_ && profileBoosts(*appliedProfile_);
    eppBoost_.set(std::string(boostsNow ? "1" : profileEppBoost(*appliedProfile_)));
}

// Power saving lets every policy go down to the CPU's lowest frequency; the other profiles keep the
// floor the driver started with (amd-pstate raises it to the lowest non-linear frequency).
void Controller::updateMinFrequency() {
    if (!appliedProfile_) return;
    const bool saving = *appliedProfile_ == Profile::kSaving;
    for (const std::string& policy : listCpuPolicies()) {
        const std::string name = policy.substr(policy.rfind('/') + 1);
        auto knob = minFrequencies_.try_emplace(policy, "min frequency of " + name,
                                                policy + "/scaling_min_freq",
                                                kMinFreqOriginalPrefix + name);
        const std::string lowest = readValue(policy + "/cpuinfo_min_freq");
        const bool lowered = saving && !lowest.empty();
        knob.first->second.set(lowered ? std::optional<std::string>(lowest) : std::nullopt);
    }
}

namespace {

// Percent of the GPU's own maximum: power saver more on battery than on AC, balanced a little on
// battery, and the rest as the GPU came.
int gpuCapPercent(std::optional<Profile> profile, bool onBattery) {
    if (profile == Profile::kSaving) return onBattery ? 75 : 82;
    if (profile == Profile::kBalanced && onBattery) return 90;
    return 100;
}

}  // namespace

void Controller::updateGpuCap() {
    const int percent = gpuCapPercent(appliedProfile_, isOnBattery());
    const std::string state = gpuCap_.apply(percent);
    // Empty without an Intel GPU: a property cannot be removed, so one never set stays unset.
    if (state.empty() && GetProperty(kGpuCapProp, "").empty()) return;
    setIfChanged(kGpuCapProp, state);
}

namespace {

// The firmware-curve laptops (asus_custom_fan_curve, applesmc) know a quiet and a cool curve only:
// the new modes map onto them. Balanced is the firmware's own.
FanCurve fanCurveOfMode(FanMode mode) {
    static const std::map<FanMode, FanCurve> curves = {
            {FanMode::kQuiet, FanCurve::kQuiet},
            {FanMode::kPerformance, FanCurve::kCool},
    };
    const auto found = curves.find(mode);
    return found == curves.end() ? FanCurve::kAuto : found->second;
}

}  // namespace

void Controller::updateFanCurve(bool force) {
    // fan_mode, when Settings has set it, replaces the older fan_curve choice.
    const std::string mode = GetProperty(kFanModeProp, "");
    const FanCurve target = mode.empty() ? parseFanCurve(GetProperty(kFanCurveProp, ""))
                                         : fanCurveOfMode(parseFanMode(mode));
    const bool untouched = !appliedFanCurve_ && target == FanCurve::kAuto;
    if (untouched || (!force && appliedFanCurve_ == target)) return;
    applyFanCurve(target);
    appliedFanCurve_ = target;
}

void Controller::updateFans(bool devicesChanged) {
    if (devicesChanged) fans_.refresh();
    fans_.setMode(parseFanMode(GetProperty(kFanModeProp, "")),
                  parseFanPoints(GetProperty(kFanPointsProp, "")));
    publishFanModes();
}

// Everything our loop can do where it has fans; quiet and performance (the firmware's curves) where the
// laptop only takes a curve; nothing otherwise. A property cannot be removed, so empty is set explicitly.
void Controller::publishFanModes() {
    const std::string kind = fans_.kind();
    const char* modes = !kind.empty() ? "auto,quiet,balanced,performance,custom"
                                       : hasFanCurves() ? "auto,quiet,performance" : "";
    setIfChanged(kFanKindProp, kind);
    setIfChanged(kFanModesProp, modes);
}

namespace {

struct LimitProps {
    Limit limit;
    const char* rangeProp;
    const char* firmwareProp;
    const char* acProp;
    const char* batteryProp;
};

constexpr std::array<LimitProps, 2> kLimitProps = {{
        {Limit::kSustained, kSustainedRangeProp, kSustainedFirmwareProp, kSustainedAcProp,
         kSustainedBatteryProp},
        {Limit::kBoost, kBoostRangeProp, kBoostFirmwareProp, kBoostAcProp, kBoostBatteryProp},
}};

}  // namespace

void Controller::publishPowerLimits() {
    for (size_t i = 0; i < kLimitProps.size(); i++) {
        const LimitProps& props = kLimitProps[i];
        std::optional<WattRange> range =
                powerLimits_ ? powerLimits_->range(props.limit) : std::nullopt;
        if (!range && GetProperty(props.rangeProp, "").empty()) continue;
        // The firmware's value, kept for the whole boot even if the HAL restarts after a change.
        // Until the HAL writes a limit, the highest value seen is the firmware's: a PC booted on
        // battery may have it lowered already, and the AC value shows once it is plugged in.
        std::optional<bool>& open = firmwareOpen_[i];
        if (!open) open = GetProperty(props.firmwareProp, "").empty();
        const std::optional<int> now = powerLimits_ ? powerLimits_->current(props.limit) : std::nullopt;
        int firmware = 0;
        android::base::ParseInt(GetProperty(props.firmwareProp, ""), &firmware);
        if (now && *open && *now > firmware) {
            android::base::SetProperty(props.firmwareProp, std::to_string(*now));
            firmware = *now;
        }
        // The range reaches the firmware's value: RAPL's maximum is the TDP or, without one,
        // twice the limit in force, which a low battery limit had lowered. A Dell Latitude 7490
        // (PL1 22 W, PL2 44 W from the firmware) offered 5 to 15 W and, once on 5 W, 5 to 10 W
        // for the boost.
        if (range) range->max = std::max(range->max, firmware);
        setIfChanged(props.rangeProp,
                     range ? std::to_string(range->min) + "," + std::to_string(range->max) : "");
    }
}

void Controller::updatePowerLimits() {
    if (!powerLimits_) return;
    const bool onBattery = isOnBattery();
    std::string applied = onBattery ? "battery" : "ac";
    for (const LimitProps& props : kLimitProps) {
        applied += "|" + GetProperty(onBattery ? props.batteryProp : props.acProp, "");
    }
    const bool changed = applied != appliedPowerLimits_;
    for (size_t i = 0; i < kLimitProps.size(); i++) {
        const LimitProps& props = kLimitProps[i];
        int watts = 0;
        android::base::ParseInt(GetProperty(onBattery ? props.batteryProp : props.acProp, ""), &watts);
        int firmware = 0;
        android::base::ParseInt(GetProperty(props.firmwareProp, ""), &firmware);
        // The default keeps the firmware's value: nothing is written while the limit holds it or
        // more (a firmware that raises it on AC stays in charge), and it is written back when the
        // firmware lets it fall, as an EC does on battery (a Chromebook with an Apollo Lake went to
        // 2 W and 398 MHz). A setting from Settings is written when it changes.
        const std::optional<int> now = powerLimits_->current(props.limit);
        const bool isFallen = watts <= 0 && now && *now < firmware;
        if (watts > 0 ? !changed : !isFallen) continue;
        if (watts > 0) firmwareOpen_[i] = false;
        const int target = watts > 0 ? watts : firmware;
        LOG(INFO) << powerLimits_->name() << (props.limit == Limit::kSustained ? " PL1 " : " PL2 ")
                  << target << " W" << (onBattery ? " on battery" : " on AC");
        powerLimits_->set(props.limit, target);
    }
    appliedPowerLimits_ = applied;
}

}  // namespace pc::power

