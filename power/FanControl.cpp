#include "FanControl.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <utility>

#include <sys/stat.h>

#include <android-base/logging.h>
#include <android-base/parseint.h>
#include <android-base/properties.h>
#include <android-base/strings.h>

#include "Sysfs.h"

namespace pc::power {
namespace {

using android::base::GetProperty;
using std::chrono::seconds;

constexpr char kHwmon[] = "/sys/class/hwmon";
constexpr char kThermal[] = "/sys/class/thermal";
constexpr seconds kTick{2};
// Readings that fail this many ticks in a row hand the fans back (a sensor that went away).
constexpr int kMaxFailures = 3;
constexpr int kMaxFans = 8;
constexpr int kMaxSensors = 32;
constexpr int kMinPoints = 2;
constexpr int kMaxPoints = 10;
constexpr int kMinCelsius = 20;
constexpr int kMaxCelsius = 110;
// pwmN_enable: 1 is manual, 2 the firmware's automatic control, 0 (standard hwmon) full speed.
constexpr char kManual[] = "1";
constexpr char kFirmware[] = "2";
constexpr char kFullSpeed[] = "0";

struct Driver {
    const char* name;
    bool prefix;
    FanKind kind;
};

// Drivers whose pwm files do what the hwmon ABI says. Anything else (GPU fans follow the GPU's
// temperature, not the CPU's; asus_custom_fan_curve and applesmc have their own control in FanCurve.cpp)
// is left to the firmware.
constexpr std::array<Driver, 7> kDrivers = {{
        {"thinkpad", false, FanKind::kLevels},
        {"dell_smm", false, FanKind::kLevels},
        {"steamdeck", true, FanKind::kPwm},
        {"it8", true, FanKind::kPwm},
        {"nct6", true, FanKind::kPwm},
        {"asus", false, FanKind::kPwm},
        {"f71", true, FanKind::kPwm},
}};

std::optional<FanKind> kindOf(const std::string& name) {
    for (const Driver& driver : kDrivers) {
        const bool matches = driver.prefix ? name.rfind(driver.name, 0) == 0 : name == driver.name;
        if (matches) return driver.kind;
    }
    return std::nullopt;
}

bool isWritable(const std::string& path) {
    struct stat info;
    return stat(path.c_str(), &info) == 0 && (info.st_mode & S_IWUSR);
}

std::optional<int> readInt(const std::string& path) {
    int value = 0;
    if (!android::base::ParseInt(readValue(path), &value)) return std::nullopt;
    return value;
}

// Milli degrees; anything outside 1 to 125 degrees is a sensor that has no reading.
std::optional<int> readCelsius(const std::string& path) {
    const std::optional<int> milli = readInt(path);
    if (!milli || *milli < 1000 || *milli > 125000) return std::nullopt;
    return *milli / 1000;
}

bool isCpuSensorDriver(const std::string& name) {
    return name == "coretemp" || name == "k10temp" || name == "zenpower";
}

// Package or die temperature of coretemp and k10temp; the first sensor when a driver labels none.
void addCpuSensors(const std::string& dir, std::vector<std::string>& sensors) {
    std::vector<std::string> labelled;
    for (int n = 1; n <= kMaxSensors; n++) {
        const std::string prefix = dir + "/temp" + std::to_string(n);
        if (!exists(prefix + "_input")) continue;
        const std::string label = readValue(prefix + "_label");
        const bool isPackage = label.find("Package") != std::string::npos || label == "Tctl" ||
                               label == "Tdie";
        if (isPackage) labelled.push_back(prefix + "_input");
    }
    if (labelled.empty() && exists(dir + "/temp1_input")) labelled.push_back(dir + "/temp1_input");
    sensors.insert(sensors.end(), labelled.begin(), labelled.end());
}

// Zones of things that are not the processor or its board: their heat is no reason to spin the fans.
bool isIgnoredZone(const std::string& type) {
    for (const char* skip : {"iwlwifi", "battery", "BAT", "nvme", "ucsi", "int3400", "wifi"}) {
        if (type.find(skip) != std::string::npos) return true;
    }
    return false;
}

std::vector<std::string> findSensors() {
    std::vector<std::string> sensors;
    for (const std::string& hwmon : listDir(kHwmon)) {
        const std::string dir = std::string(kHwmon) + "/" + hwmon;
        if (isCpuSensorDriver(readValue(dir + "/name"))) addCpuSensors(dir, sensors);
    }
    for (const std::string& zone : listDir(kThermal)) {
        if (zone.rfind("thermal_zone", 0) != 0) continue;
        const std::string dir = std::string(kThermal) + "/" + zone;
        if (!isIgnoredZone(readValue(dir + "/type")) && readCelsius(dir + "/temp")) {
            sensors.push_back(dir + "/temp");
        }
    }
    return sensors;
}

struct Preset {
    FanMode mode;
    FanPoints points;
};

// Quiet: off up to 45 degrees, slow until 70. Balanced: a gentle floor from 40. Performance: fans early
// and fast, for long loads.
const std::array<Preset, 3>& presets() {
    static const std::array<Preset, 3> table = {{
            {FanMode::kQuiet, {{45, 0}, {60, 25}, {70, 45}, {78, 75}, {84, 100}}},
            {FanMode::kBalanced, {{40, 15}, {55, 30}, {65, 55}, {75, 80}, {82, 100}}},
            {FanMode::kPerformance, {{35, 30}, {50, 50}, {60, 70}, {70, 90}, {78, 100}}},
    }};
    return table;
}

struct Floor {
    int fromCelsius;
    int percent;
};

// From the hottest step down; the first one the temperature reaches is the least duty.
constexpr std::array<Floor, 4> kFloors = {{{75, 70}, {65, 40}, {55, 20}, {0, 0}}};

constexpr std::array<const char*, 5> kModeNames = {"auto", "quiet", "balanced", "performance", "custom"};

}  // namespace

const char* fanModeName(FanMode mode) {
    return kModeNames[static_cast<size_t>(mode)];
}

FanMode parseFanMode(const std::string& name) {
    for (size_t i = 0; i < kModeNames.size(); i++) {
        if (name == kModeNames[i]) return static_cast<FanMode>(i);
    }
    return FanMode::kAuto;
}

FanPoints parseFanPoints(const std::string& text) {
    FanPoints points;
    for (const std::string& pair : android::base::Split(text, ",")) {
        const std::vector<std::string> parts = android::base::Split(pair, ":");
        CurvePoint point;
        if (parts.size() != 2 || !android::base::ParseInt(parts[0], &point.celsius) ||
            !android::base::ParseInt(parts[1], &point.percent)) {
            return {};
        }
        if (point.celsius < kMinCelsius || point.celsius > kMaxCelsius || point.percent < 0 ||
            point.percent > 100) {
            return {};
        }
        points.push_back(point);
    }
    if (points.size() < kMinPoints || points.size() > kMaxPoints) return {};
    std::sort(points.begin(), points.end(),
              [](const CurvePoint& a, const CurvePoint& b) { return a.celsius < b.celsius; });
    for (size_t i = 1; i < points.size(); i++) {
        const bool isRepeated = points[i].celsius == points[i - 1].celsius;
        const bool isFalling = points[i].percent < points[i - 1].percent;
        if (isRepeated || isFalling) return {};
    }
    return points;
}

std::string formatFanPoints(const FanPoints& points) {
    std::vector<std::string> pairs;
    for (const CurvePoint& point : points) {
        pairs.push_back(std::to_string(point.celsius) + ":" + std::to_string(point.percent));
    }
    return android::base::Join(pairs, ",");
}

FanPoints presetPoints(FanMode mode) {
    for (const Preset& preset : presets()) {
        if (preset.mode == mode) return preset.points;
    }
    return {};
}

int percentAt(const FanPoints& points, int celsius) {
    if (points.empty()) return 100;
    if (celsius <= points.front().celsius) return points.front().percent;
    for (size_t i = 1; i < points.size(); i++) {
        const CurvePoint& from = points[i - 1];
        const CurvePoint& to = points[i];
        if (celsius > to.celsius) continue;
        const int span = to.celsius - from.celsius;
        return from.percent + (to.percent - from.percent) * (celsius - from.celsius) / span;
    }
    return points.back().percent;
}

int safeFloorPercent(int celsius) {
    for (const Floor& floor : kFloors) {
        if (celsius >= floor.fromCelsius) return floor.percent;
    }
    return 0;
}

int Hysteresis::apply(int celsius) {
    const bool isRising = !held_ || celsius >= *held_;
    const bool hasFallenEnough = held_ && *held_ - celsius >= kDegrees;
    if (isRising || hasFallenEnough) held_ = celsius;
    return *held_;
}

// Whether the driver accepts manual control at all. thinkpad_acpi takes it only when loaded with fan_control=1.
static bool driverTakesControl(const std::string& driver) {
    if (driver != "thinkpad") return true;
    const std::string param = readValue("/sys/module/thinkpad_acpi/parameters/fan_control");
    return param == "Y" || param == "1";
}

std::vector<FanDevice> findFanDevices() {
    std::vector<FanDevice> found;
    for (const std::string& hwmon : listDir(kHwmon)) {
        const std::string dir = std::string(kHwmon) + "/" + hwmon;
        const std::string driver = readValue(dir + "/name");
        const std::optional<FanKind> kind = kindOf(driver);
        if (!kind) continue;
        for (int n = 1; n <= kMaxFans; n++) {
            const std::string pwm = dir + "/pwm" + std::to_string(n);
            const std::string enable = pwm + "_enable";
            // thinkpad_acpi keeps pwm1 and pwm1_enable mode 0644 even without fan_control=1 and then refuses every
            // write with EPERM (#489: the Quiet mode was offered and never applied), so its module parameter decides.
            if (!isWritable(pwm) || !isWritable(enable) || !driverTakesControl(driver)) continue;
            const std::string rpm = dir + "/fan" + std::to_string(n) + "_input";
            found.push_back({driver, *kind, pwm, enable, exists(rpm) ? rpm : ""});
        }
    }
    return found;
}

FanControl::FanControl() {
    thread_ = std::thread([this] { run(); });
}

FanControl::~FanControl() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_ = true;
    }
    wake_.notify_all();
    thread_.join();
}

void FanControl::refresh() {
    std::lock_guard<std::mutex> lock(mutex_);
    fans_ = findFanDevices();
    sensors_ = findSensors();
    const bool isLeftManual = !engaged_ && GetProperty(kFanManualProp, "0") == "1";
    if (isLeftManual) {
        // A HAL that died with the fans in manual: they are given back before anything else.
        engaged_ = true;
        handBack("previous run left the fans in manual");
    }
    wake_.notify_all();
}

void FanControl::setMode(FanMode mode, const FanPoints& custom) {
    std::lock_guard<std::mutex> lock(mutex_);
    FanPoints points = mode == FanMode::kCustom ? custom : presetPoints(mode);
    // Custom without a curve of its own, or no curve at all: the firmware keeps the fans.
    if (points.empty()) mode = FanMode::kAuto;
    if (mode == mode_ && points == points_) return;
    LOG(INFO) << "fan mode " << fanModeName(mode);
    mode_ = mode;
    points_ = points;
    hysteresis_.reset();
    latched_ = false;
    failures_ = 0;
    if (mode_ == FanMode::kAuto) handBack("mode auto");
    wake_.notify_all();
}

void FanControl::restore() {
    std::lock_guard<std::mutex> lock(mutex_);
    mode_ = FanMode::kAuto;
    points_.clear();
    handBack("service stops");
}

std::string FanControl::kind() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (fans_.empty() || sensors_.empty()) return "";
    const bool hasLevels = std::any_of(fans_.begin(), fans_.end(),
                                       [](const FanDevice& fan) { return fan.kind == FanKind::kLevels; });
    return hasLevels ? "levels" : "pwm";
}

std::string FanControl::describe() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::string text = std::string("fan mode: ") + fanModeName(mode_) + (engaged_ ? " (fans in manual)" : "") +
                       (latched_ ? " (firmware has the fans: too hot)" : "") + "\n";
    text += "fans of ours: " + std::to_string(fans_.size()) + ", temperature sensors: " +
            std::to_string(sensors_.size()) + "\n";
    for (const FanDevice& fan : fans_) text += "  " + fan.driver + " " + fan.pwm + "\n";
    text += "fan curve: " + formatFanPoints(points_) + "\n";
    return text;
}

void FanControl::run() {
    std::unique_lock<std::mutex> lock(mutex_);
    while (!stop_) {
        const bool isActive = mode_ != FanMode::kAuto && !fans_.empty() && !sensors_.empty();
        if (!isActive) {
            wake_.wait(lock);
            continue;
        }
        tick();
        wake_.wait_for(lock, kTick);
    }
}

std::optional<FanReading> FanControl::read() {
    int hottest = 0;
    for (const std::string& sensor : sensors_) {
        const std::optional<int> celsius = readCelsius(sensor);
        if (celsius) hottest = std::max(hottest, *celsius);
    }
    if (hottest == 0) return std::nullopt;
    int fastest = 0;
    for (const FanDevice& fan : fans_) fastest = std::max(fastest, readInt(fan.rpm).value_or(0));
    return FanReading{hottest, fastest};
}

void FanControl::tick() {
    const std::optional<FanReading> reading = read();
    if (!reading) {
        // The watchdog: no temperature, no manual fans.
        if (++failures_ >= kMaxFailures) handBack("no temperature reading");
        return;
    }
    failures_ = 0;
    const int celsius = reading->celsius;
    if (latched_ && celsius > kHandoffReleaseCelsius) return;
    latched_ = false;
    if (celsius >= kHandoffCelsius) {
        latched_ = true;
        handBack("too hot for a curve of ours");
        return;
    }
    const int percent = std::max(percentAt(points_, hysteresis_.apply(celsius)), safeFloorPercent(celsius));
    engage(percent);
    publishStatus(celsius, percent, reading->rpm);
}

void FanControl::engage(int percent) {
    const std::string duty = std::to_string(percent * 255 / 100);
    // The property first: a crash between the first write and it would leave the fans in manual unrecorded.
    if (!engaged_) android::base::SetProperty(kFanManualProp, "1");
    engaged_ = true;
    for (const FanDevice& fan : fans_) {
        // Written on every tick: firmware and resume put the enable file back, and writeValue skips what holds.
        if (!writeValue(fan.enable, kManual)) {
            handBack("driver refused manual control");
            mode_ = FanMode::kAuto;
            return;
        }
        writeValue(fan.pwm, duty);
    }
}

void FanControl::handBack(const char* why) {
    if (!engaged_) return;
    LOG(INFO) << "fans back to the firmware: " << why;
    for (const FanDevice& fan : fans_) {
        // A driver without an automatic setting gets full speed: loud, never hot.
        if (!writeValue(fan.enable, kFirmware)) writeValue(fan.enable, kFullSpeed);
    }
    engaged_ = false;
    android::base::SetProperty(kFanManualProp, "0");
    android::base::SetProperty(kFanStatusProp, "");
}

void FanControl::publishStatus(int celsius, int percent, int rpm) {
    const std::string status = "temp=" + std::to_string(celsius) + " percent=" + std::to_string(percent) +
                               " rpm=" + std::to_string(rpm / 100 * 100);
    if (GetProperty(kFanStatusProp, "") != status) android::base::SetProperty(kFanStatusProp, status);
}

}  // namespace pc::power
