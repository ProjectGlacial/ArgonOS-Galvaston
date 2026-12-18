// Device power saving on battery: PCIe ASPM, USB autosuspend, SATA link power, HD Audio power save,
// PCI runtime PM and amdgpu's panel power savings. On AC every knob goes back to the value it had
// before the HAL changed it.
#pragma once

#include <map>
#include <set>
#include <string>
#include <vector>

namespace pc::power {

class DeviceTuning {
  public:
    // valuesAreDefaults: the knobs still hold the kernel's values. False when an earlier run of the
    // HAL left battery values behind (it crashed on battery): those are not worth saving, and AC
    // then gets each knob's usual AC value instead.
    explicit DeviceTuning(bool valuesAreDefaults);

    // Applies the battery or the AC side to every knob present now, new devices included.
    void apply(bool onBattery);

    // Lets PCI devices no driver is bound to sleep, whatever the power source.
    static void suspendUnboundPci();

  private:
    struct Knob {
        std::string path;
        std::vector<std::string> battery;  // first value the driver takes wins
        std::string ac;                    // only when the kernel's own value is unknown
        // False for a knob with one fixed value on both sides (a link's L1 that the firmware left
        // off): AC writes its value as it is, never the one read after the battery policy.
        bool restores = true;
    };

    std::vector<Knob> knobs();
    void addPciDevices(std::vector<Knob>& knobs);
    static void addUsbDevices(std::vector<Knob>& knobs);
    static void addUsbKeyboard(std::vector<Knob>& knobs, const std::string& entry,
                               const std::vector<std::string>& entries);
    static void addSataHosts(std::vector<Knob>& knobs);
    static void addPanels(std::vector<Knob>& knobs);
    void rememberFirmwareL1();
    void saveL1Off() const;
    void toBattery(const Knob& knob);
    void toAc(const Knob& knob);

    bool valuesAreDefaults_;
    bool batteryApplied_ = false;  // the battery policy is in effect: ASPM states are not the firmware's
    // Storage controllers (by PCI address) whose link the firmware left with L1 off, and those looked at.
    // The first set is also kept in a property, so a HAL restarted on battery still knows the choice.
    std::set<std::string> l1Off_;
    std::set<std::string> l1Seen_;
    std::map<std::string, std::string> saved_;  // path -> the value before the battery side
};

}  // namespace pc::power
