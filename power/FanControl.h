// Fan speed control for PCs whose fans a driver lets us drive (hwmon pwmN + pwmN_enable): Quiet, Balanced,
// Performance or a custom curve of temperature points, run by a small loop of the Power HAL. Auto is the
// firmware's own control and the default. Laptops whose firmware only takes a curve or a floor (asus-wmi's
// asus_custom_fan_curve, applesmc) stay with FanCurve.h.
#pragma once

#include <condition_variable>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace pc::power {

// Set by Settings (system_ext policy: pc_power_settings_prop), read here. The points are the custom curve.
constexpr char kFanModeProp[] = "persist.sys.pc.power.fan_mode";
constexpr char kFanPointsProp[] = "persist.sys.pc.power.fan_points";
// Set here (vendor policy: vendor_pc_power_prop), read by Settings.
// The modes this PC offers, comma separated; empty without a fan to control.
constexpr char kFanModesProp[] = "vendor.pc.power.fan_modes";
// "pwm" (any duty) or "levels" (the driver rounds to a few steps), empty without a fan of ours.
constexpr char kFanKindProp[] = "vendor.pc.power.fan_kind";
// "temp=62 percent=40 rpm=3100" while a mode of ours runs; the temperature in degrees Celsius.
constexpr char kFanStatusProp[] = "vendor.pc.power.fan_status";
// 1 while the fans are in manual: outlives a crash of the HAL (not a reboot), so the next run gives them back.
constexpr char kFanManualProp[] = "vendor.pc.power.fan_manual";

enum class FanMode { kAuto, kQuiet, kBalanced, kPerformance, kCustom };

// What a driver lets us do with its fan.
enum class FanKind {
    kPwm,     // any duty from 0 to 255 (it87, nct6775, asus, steamdeck-hwmon)
    kLevels,  // the driver rounds to a few steps (thinkpad_acpi's eight levels, dell-smm's three)
};

struct CurvePoint {
    int celsius;
    int percent;
    bool operator==(const CurvePoint&) const = default;
};
using FanPoints = std::vector<CurvePoint>;

const char* fanModeName(FanMode mode);
// Unknown or empty names are the firmware's control.
FanMode parseFanMode(const std::string& name);

// "45:0,60:30,75:100": temperature in degrees Celsius, then fan duty in percent. Sorted by
// temperature; empty when the text is not a usable curve (fewer than two points, a value out of
// range, a duty that falls as the temperature rises).
FanPoints parseFanPoints(const std::string& text);
std::string formatFanPoints(const FanPoints& points);
// The curve of a mode; empty for Auto, and for Custom (which brings its own).
FanPoints presetPoints(FanMode mode);

// Duty from the curve, linear between points, flat beyond the first and last.
int percentAt(const FanPoints& points, int celsius);

// The least duty the fans may have at this temperature, whatever the curve says: no fan stops on a hot CPU.
int safeFloorPercent(int celsius);
// From this temperature on, the firmware takes the fans back (until it cools down well below).
constexpr int kHandoffCelsius = 85;
constexpr int kHandoffReleaseCelsius = 75;

// Holds the temperature the curve is read at: it follows a rise at once and a fall only when the
// temperature is kHysteresis degrees below, so the fan does not hunt around a point.
class Hysteresis {
  public:
    static constexpr int kDegrees = 3;
    int apply(int celsius);
    void reset() { held_.reset(); }

  private:
    std::optional<int> held_;
};

struct FanDevice {
    std::string driver;
    FanKind kind;
    std::string pwm;     // pwmN: duty 0 to 255
    std::string enable;  // pwmN_enable: 1 manual, 2 firmware
    std::string rpm;     // fanN_input, empty when the driver has none
};

// Fans a driver on the allowed list lets this HAL write (the enable file is writable).
std::vector<FanDevice> findFanDevices();

struct FanReading {
    int celsius;  // the hottest relevant sensor
    int rpm;      // the fastest fan, 0 when unknown
};

// The loop. Idle (no thread work, no sysfs access) while the mode is Auto.
class FanControl {
  public:
    FanControl();
    ~FanControl();

    // Finds the fans again (drivers came up) and publishes what this PC can do.
    void refresh();
    // The choice from Settings. Custom without a valid curve is Auto.
    void setMode(FanMode mode, const FanPoints& custom);
    // Gives the firmware its fans back and stays in Auto until the next setMode.
    void restore();

    // "pwm", "levels" or empty: the least capable fan decides what Settings may offer.
    std::string kind();
    std::string describe();

  private:
    void run();
    // Under mutex_.
    void tick();
    void engage(int percent);
    void handBack(const char* why);
    void publishStatus(int celsius, int percent, int rpm);
    std::optional<FanReading> read();

    std::mutex mutex_;
    std::condition_variable wake_;
    bool stop_ = false;
    FanMode mode_ = FanMode::kAuto;
    FanPoints points_;
    std::vector<FanDevice> fans_;
    std::vector<std::string> sensors_;
    Hysteresis hysteresis_;
    bool engaged_ = false;      // the fans are in manual
    bool latched_ = false;      // the firmware has them after an emergency, until it cools down
    int failures_ = 0;
    std::thread thread_;
};

}  // namespace pc::power
