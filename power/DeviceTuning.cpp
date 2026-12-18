#include "DeviceTuning.h"

#include <climits>
#include <cstdlib>
#include <cstring>

#include "Sysfs.h"

#include <android-base/logging.h>
#include <android-base/properties.h>
#include <android-base/strings.h>

#include <array>

namespace pc::power {
namespace {

constexpr char kPciDevices[] = "/sys/bus/pci/devices";
constexpr char kUsbDevices[] = "/sys/bus/usb/devices";
constexpr char kScsiHosts[] = "/sys/class/scsi_host";
constexpr char kDrmClass[] = "/sys/class/drm";
constexpr char kPanelPowerSavings[] = "3";

// USB classes that stay awake: audio (headsets) clicks and drops the start of a sound; mass storage
// (card readers, drives) rescans its partitions on resume (the Surface Pro 7's card reader did, #190);
// wireless controllers (class e0, the Bluetooth adapters): an Intel 7260 asleep with a speaker connected
// answered the next connect with page timeouts and lost the link at the first sound (#167).
constexpr std::array<const char*, 3> kAwakeUsbClasses = {"01", "08", "e0"};
// HID (keyboards, mice, touchpads) would lag on the first move after a pause, so it stays awake too,
// except the keyboards below.
constexpr std::array<const char*, 1> kHidUsbClasses = {"03"};
// A keyboard sleeps after this long without a key, in milliseconds. Long enough that typing never
// meets a sleeping device, short enough for the USB controller to reach D3 before the PC sleeps.
constexpr char kKeyboardAutosuspendMs[] = "3000";

// The Mobile Demand Flex10A (Cherry Trail rugged laptop, #294): its keyboard dock is on USB, and its
// controller cut the port power of the dock in D3cold, so the dock came back as a new device.
constexpr char kDmiVendor[] = "/sys/class/dmi/id/sys_vendor";
constexpr char kDmiProduct[] = "/sys/class/dmi/id/product_name";
constexpr char kDockKeyboardId[] = "0603:0002";  // the dock's keyboard and touchpad, one composite

// The Surface keyboard covers (Type Cover, Go and Pro) are Microsoft USB devices, vendor 045e, and
// they only exist on a Surface, whose DMI vendor is Microsoft Corporation. Their touchpad shows up
// as a boot mouse interface, like the mouse of a wireless receiver does, and sysfs has no other
// difference to read, so the cover is told apart by what it is plugged into (#416).
constexpr char kSurfaceDmiVendor[] = "Microsoft Corporation";
constexpr char kMicrosoftUsbVendor[] = "045e";

bool isFlex10A() {
    static const bool flex10a =
            readValue(kDmiVendor) == "MobileDemand" && readValue(kDmiProduct) == "Flex10A";
    return flex10a;
}

bool isSurface() {
    static const bool surface = readValue(kDmiVendor) == kSurfaceDmiVendor;
    return surface;
}

std::string readUsbId(const std::string& device) {
    const std::string base = std::string(kUsbDevices) + "/" + device;
    return readValue(base + "/idVendor") + ":" + readValue(base + "/idProduct");
}

template <size_t N>
bool isOneOf(const std::string& usbClass, const std::array<const char*, N>& classes) {
    for (const char* each : classes) {
        if (usbClass == each) return true;
    }
    return false;
}

// Whether the device itself or any of its interfaces ("1-2:1.0" next to "1-2") has one of the
// classes.
template <size_t N>
bool hasClass(const std::string& device, const std::vector<std::string>& entries,
              const std::array<const char*, N>& classes) {
    if (isOneOf(readValue(std::string(kUsbDevices) + "/" + device + "/bDeviceClass"), classes)) {
        return true;
    }
    const std::string prefix = device + ":";
    for (const std::string& entry : entries) {
        if (entry.rfind(prefix, 0) != 0) continue;
        const std::string path = std::string(kUsbDevices) + "/" + entry + "/bInterfaceClass";
        if (isOneOf(readValue(path), classes)) return true;
    }
    return false;
}

// Whether the device has a boot keyboard interface (HID class, subclass 1, protocol 1). A Type Cover
// has one next to its touchpad. Mice and touchpads alone do not count: they would then wake the PC.
bool hasKeyboardInterface(const std::string& device, const std::vector<std::string>& entries) {
    const std::string prefix = device + ":";
    for (const std::string& entry : entries) {
        if (entry.rfind(prefix, 0) != 0) continue;
        const std::string path = std::string(kUsbDevices) + "/" + entry;
        if (readValue(path + "/bInterfaceClass") == "03" &&
            readValue(path + "/bInterfaceProtocol") == "01") {
            return true;
        }
    }
    return false;
}

// Whether the device has a boot mouse interface (HID class, protocol 2). A wireless mouse receiver
// has one, and often a boot keyboard interface too (media and macro keys), so a keyboard interface
// alone does not make it a keyboard: asleep after 3 s, the first move of the mouse lagged or was
// lost (#416).
bool hasMouseInterface(const std::string& device, const std::vector<std::string>& entries) {
    const std::string prefix = device + ":";
    for (const std::string& entry : entries) {
        if (entry.rfind(prefix, 0) != 0) continue;
        const std::string path = std::string(kUsbDevices) + "/" + entry;
        if (readValue(path + "/bInterfaceClass") == "03" &&
            readValue(path + "/bInterfaceProtocol") == "02") {
            return true;
        }
    }
    return false;
}

bool isSurfaceKeyboardCover(const std::string& device) {
    return isSurface() && readValue(std::string(kUsbDevices) + "/" + device + "/idVendor") ==
                                  kMicrosoftUsbVendor;
}

}  // namespace

void DeviceTuning::apply(bool onBattery) {
    LOG(INFO) << (onBattery ? "on battery: device power saving" : "on AC: device defaults");
    // Before the policy is written: this is the only time the links show what the firmware chose.
    rememberFirmwareL1();
    for (const Knob& knob : knobs()) {
        onBattery ? toBattery(knob) : toAc(knob);
    }
    batteryApplied_ = onBattery;
    if (onBattery) return;
    // Once AC has put every knob back, what the knobs hold are AC values again, worth saving.
    // Values of devices unplugged on battery go too: a new device on that port has its own.
    valuesAreDefaults_ = true;
    saved_.clear();
}

std::vector<DeviceTuning::Knob> DeviceTuning::knobs() {
    // ASPM's powersupersave adds the L1 substates; kernels or firmware without them take powersave.
    std::vector<Knob> knobs = {
            {"/sys/module/pcie_aspm/parameters/policy", {"powersupersave", "powersave"}, "default"},
            {"/sys/module/snd_hda_intel/parameters/power_save", {"1"}, "0"},
            {"/sys/module/snd_hda_intel/parameters/power_save_controller", {"Y"}, "N"},
    };
    addSataHosts(knobs);
    addPanels(knobs);
    addPciDevices(knobs);
    addUsbDevices(knobs);
    return knobs;
}

void DeviceTuning::addSataHosts(std::vector<Knob>& knobs) {
    for (const std::string& host : listDir(kScsiHosts)) {
        knobs.push_back({std::string(kScsiHosts) + "/" + host + "/link_power_management_policy",
                         {"med_power_with_dipm"},
                         "max_performance"});
    }
}

// amdgpu's adaptive backlight (ABM) on each built-in panel that offers it: the backlight goes down and
// the picture's contrast up, which saves power on bright content. 0 is off; 4 is the strongest level and
// shifts colors visibly. power-profiles-daemon and tuned's powersave profile take 3 on battery. The
// kernel takes the level into the next commit that carries the connector (the screen going on, a mode
// change); the write sends a drm "change" uevent, which the watchers ignore.
void DeviceTuning::addPanels(std::vector<Knob>& knobs) {
    for (const std::string& connector : listDir(kDrmClass)) {
        if (connector.rfind("card", 0) != 0 || connector.find("-eDP-") == std::string::npos) continue;
        const std::string path =
                std::string(kDrmClass) + "/" + connector + "/amdgpu/panel_power_savings";
        if (exists(path)) knobs.push_back({path, {kPanelPowerSavings}, "0"});
    }
}

// PCI classes that keep running while the PC sleeps with S3 (pc-wakeup.sh selects it when the firmware
// offers it): S3 needs no device in D3, and what sleeps at runtime only risks the wake path. The bridges
// carry every device behind them, the power button's and keyboard's path included (a PC whose bridges
// slept stopped waking from the power button after a while); the signal processing controllers (class
// 0x1180, the LPSS I2C and SPI hosts) are what ACPI methods reach the embedded controller's neighbours
// through (a Galaxy Book 12 kept "charging" without charging after a replug); the SMBus host and the PMC
// (0x0c05, 0x0580) are of the same kind. With s2idle every one of them goes to D3: S0ix needs it.
static constexpr std::array<const char*, 4> kAwakePciClasses = {"0x06", "0x1180", "0x0c05", "0x0580"};
// A USB controller that sleeps must still be able to wake the PC for the keyboard behind it.
static constexpr char kUsbControllerClass[] = "0x0c03";
// Storage controllers (SATA/AHCI 0x0106, NVMe 0x0108, RAID, SCSI) never sleep: the system image is
// mapped from the disk behind one, and a drive that leaves the bus mid-run kills init with SIGBUS. A
// disk that sleeps is not worth that. Their link keeps the ASPM states the policy gives it.
static constexpr char kStorageControllerClass[] = "0x01";
// Wired network cards (Ethernet, 0x0200) never sleep at runtime. r8169 suspends a card that is up without a
// link after 10 seconds and leaves its PHY linked at 10 Mb/s for wake-on-LAN, so only a PME brings it back
// when a cable is plugged in. Where that PME never arrives (the RTL8411 of an ASUS X550CC, #389) the other
// end shows a link and Android never sees one. An idle card costs little; a cable that does nothing is a
// broken network. Wi-Fi cards (0x0280) are not matched.
static constexpr char kEthernetControllerClass[] = "0x0200";
// A storage link keeps the L1 state its firmware gave it. The policy written on battery
// (powersupersave) turns L1 on for every link, also for one the firmware left off, and some drives do
// not come back from it: the Samsung AHCI SSD of the MacBook Air 7,2 (#184) left the bus and init died
// with SIGBUS; the DRAM-less SSD of an HP 245 G8 (AMD AHCI 1022:7901, #410) stopped writing the second
// the charger came out. A link the firmware left with L1 on (an NVMe link spends most of its time in
// L1) keeps it, which is what #351 asked for. The L1 state is read before the policy is written, and
// the addresses of the links with L1 off are kept in this property for a HAL that restarts on battery.
static constexpr char kL1OffProp[] = "vendor.pc.power.l1_off";
// The MacBook's SSD stays off even if its firmware had L1 on: the log of #184 never showed that state.
static constexpr char kNoL1StorageId[] = "0x144d:0xa801";

static std::string readPciId(const std::string& base) {
    return readValue(base + "/vendor") + ":" + readValue(base + "/device");
}

static bool isStorageController(const std::string& base) {
    return readValue(base + "/class").rfind(kStorageControllerClass, 0) == 0;
}

static bool isSleepingWithS3() {
    return readValue("/sys/power/mem_sleep").find("[deep]") != std::string::npos;
}

static bool isAwakePciClass(const std::string& pciClass) {
    for (const char* each : kAwakePciClasses) {
        if (pciClass.rfind(each, 0) == 0) return true;
    }
    return false;
}

// Every other PCI device, GPUs and USB controllers included: a driver without runtime PM support just
// ignores auto. If a machine loses USB devices on battery, the USB controllers (class 0x0c03) are
// the first ones to leave out here.
void DeviceTuning::addPciDevices(std::vector<Knob>& knobs) {
    for (const std::string& device : listDir(kPciDevices)) {
        const std::string base = std::string(kPciDevices) + "/" + device;
        const std::string pciClass = readValue(base + "/class");
        if (isSleepingWithS3() && isAwakePciClass(pciClass)) continue;
        if (pciClass.rfind(kStorageControllerClass, 0) == 0) {
            // Last in the list, so it wins over the global policy written first.
            if (l1Off_.count(device) > 0 || readPciId(base) == kNoL1StorageId) {
                knobs.push_back({base + "/link/l1_aspm", {"0"}, "0", false});
            }
            continue;
        }
        if (pciClass.rfind(kEthernetControllerClass, 0) == 0) continue;
        knobs.push_back({base + "/power/control", {"auto"}, "on"});
        if (pciClass.rfind(kUsbControllerClass, 0) == 0) {
            knobs.push_back({base + "/power/wakeup", {"enabled"}, "enabled"});
            // D3hot only: D3cold cuts the dock's port power and the dock re-enumerates (#294).
            if (isFlex10A()) knobs.push_back({base + "/d3cold_allowed", {"0"}, "1"});
        }
    }
}

DeviceTuning::DeviceTuning(bool valuesAreDefaults) : valuesAreDefaults_(valuesAreDefaults) {
    // The property outlives the HAL until reboot, as the kernel's ASPM state does.
    for (const std::string& address :
         android::base::Split(android::base::GetProperty(kL1OffProp, ""), ",")) {
        if (!address.empty()) l1Off_.insert(address);
    }
}

// Reads each storage link's L1 state the first time it is seen, while it is still the firmware's: on
// AC, or on battery before the battery side has been applied. A link that shows up later on battery
// (hot plug) already carries the policy and counts as L1 on. After a restart on battery with the
// battery values left behind, the property has the answer.
void DeviceTuning::rememberFirmwareL1() {
    if (!valuesAreDefaults_ || batteryApplied_) return;
    bool changed = false;
    for (const std::string& device : listDir(kPciDevices)) {
        const std::string base = std::string(kPciDevices) + "/" + device;
        if (!isStorageController(base) || !l1Seen_.insert(device).second) continue;
        if (readValue(base + "/link/l1_aspm") != "0") continue;
        changed = l1Off_.insert(device).second || changed;
    }
    if (changed) saveL1Off();
}

void DeviceTuning::saveL1Off() const {
    android::base::SetProperty(kL1OffProp, android::base::Join(l1Off_, ","));
}

void DeviceTuning::addUsbDevices(std::vector<Knob>& knobs) {
    const std::vector<std::string> entries = listDir(kUsbDevices);
    for (const std::string& entry : entries) {
        // Interfaces ("1-2:1.0") have no power control of their own.
        if (entry.find(':') != std::string::npos || hasClass(entry, entries, kAwakeUsbClasses)) {
            continue;
        }
        if (hasClass(entry, entries, kHidUsbClasses)) {
            addUsbKeyboard(knobs, entry, entries);
            continue;
        }
        knobs.push_back({std::string(kUsbDevices) + "/" + entry + "/power/control", {"auto"}, "on"});
    }
}

// A USB keyboard (the Surface Type Cover) that can wake the PC sleeps after a short pause: its
// controller then reaches D3, which s2idle's deepest state (S0ix) needs, and it saves about 0.8 W.
// The kernel only suspends an open HID device that may wake the system, so wakeup is turned on;
// that is the usual meaning of a keyboard here. A device without a wakeup switch (no remote wakeup)
// and every other HID device stay awake. So does a device with a mouse interface that is not a
// Surface cover: a mouse receiver with media keys looks like a keyboard too, and a mouse that
// sleeps lags on its first move (#416). The cover's touchpad is a mouse interface as well, which is
// why the cover is let through by what it is.
void DeviceTuning::addUsbKeyboard(std::vector<Knob>& knobs, const std::string& entry,
                                  const std::vector<std::string>& entries) {
    const std::string base = std::string(kUsbDevices) + "/" + entry + "/power/";
    // The dock sleeps as a whole and a touchpad move does not wake it. No usbcore quirk instead: it
    // would turn remote wakeup off too.
    if (isFlex10A() && readUsbId(entry) == kDockKeyboardId) return;
    if (!exists(base + "wakeup") || !hasKeyboardInterface(entry, entries)) return;
    if (hasMouseInterface(entry, entries) && !isSurfaceKeyboardCover(entry)) return;
    knobs.push_back({base + "wakeup", {"enabled"}, "disabled"});
    knobs.push_back({base + "autosuspend_delay_ms", {kKeyboardAutosuspendMs}, "2000"});
    knobs.push_back({base + "control", {"auto"}, "on"});
}

// An unbound PCI device (no driver wants it, such as the Surface Pro 7's IPU4 camera bridge) stays in
// D0 for good, and a PC cannot reach S0ix with one awake. Nothing uses it, so it sleeps on AC and on
// battery alike. Bridges stay as they are: they carry the devices behind them.
void DeviceTuning::suspendUnboundPci() {
    for (const std::string& device : listDir(kPciDevices)) {
        const std::string base = std::string(kPciDevices) + "/" + device;
        if (exists(base + "/driver")) continue;
        if (readValue(base + "/class").rfind("0x06", 0) == 0) continue;
        if (readValue(base + "/class").rfind(kStorageControllerClass, 0) == 0) continue;
        if (isSleepingWithS3() && isAwakePciClass(readValue(base + "/class"))) continue;
        writeValue(base + "/power/control", "auto");
    }
}

void DeviceTuning::toBattery(const Knob& knob) {
    if (!exists(knob.path)) return;
    if (knob.restores && valuesAreDefaults_ && saved_.count(knob.path) == 0) {
        saved_[knob.path] = readCurrentChoice(knob.path);
    }
    for (const std::string& value : knob.battery) {
        if (writeValue(knob.path, value)) return;
    }
}

void DeviceTuning::toAc(const Knob& knob) {
    if (!knob.restores) {
        writeValue(knob.path, knob.ac);
        return;
    }
    auto saved = saved_.find(knob.path);
    if (saved != saved_.end()) {
        writeValue(knob.path, saved->second);
        saved_.erase(saved);
        return;
    }
    // Never changed by this run: the kernel's value stays, unless an earlier run changed it.
    if (!valuesAreDefaults_) writeValue(knob.path, knob.ac);
}

}  // namespace pc::power
