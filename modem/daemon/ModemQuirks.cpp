#include "ModemQuirks.h"

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <fstream>

#include "Report.h"

namespace pcmodem {

namespace {

std::string readLine(const std::string& path) {
    std::ifstream file(path);
    std::string text;
    std::getline(file, text);
    return text;
}

bool writeKnob(const std::string& path, const char* value) {
    int fd = open(path.c_str(), O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        report(Level::Warn, "quirk: cannot open %s: %s", path.c_str(), std::strerror(errno));
        return false;
    }
    bool isWritten = write(fd, value, std::strlen(value)) >= 0;
    if (!isWritten) report(Level::Warn, "quirk: %s = %s refused: %s", path.c_str(), value, std::strerror(errno));
    close(fd);
    return isWritten;
}

// The Surface Go and Go 2 LTE modem (Qualcomm Snapdragon X16, cdc_mbim; USB 045e:096e on the Go, 045e:09a5 on the
// Go 2). cdc_ncm sends the NTB input
// size (SET_NTB_INPUT_SIZE) while it binds, and this modem's firmware does not take it then: it answers every
// MBIM OPEN with a failure (#238's logs). Writing rx_max sends the size again, once the modem is up; 16383 first,
// so that 16384 differs from the current value and cdc_ncm really sends it. The reporter's test and
// linux-surface's wiki (done at boot, before ModemManager opens the modem) write rx_max only.
bool isSurfaceGoX16Modem(const ModemInfo& modem) {
    // The Go's modem failed every MBIM OPEN the same way (#460's logs, "MBIM open on /dev/cdc-wdm0 failed").
    const bool isSurfaceGo = modem.id == "usb 045e:096e" || modem.id == "usb 045e:09a5";
    return isSurfaceGo && modem.controlDriver == "cdc_mbim" && !modem.networkInterface.empty();
}

void resendNtbInputSize(const ModemInfo& modem, const std::string& sysRoot) {
    const std::string knob = sysRoot + "/class/net/" + modem.networkInterface + "/cdc_ncm/rx_max";
    for (const char* value : {"16383", "16384"}) writeKnob(knob, value);
    report(Level::Info, "quirk: NTB input size sent again, rx_max %s", readLine(knob).c_str());
}

struct Quirk {
    const char* name;
    bool (*matches)(const ModemInfo& modem);
    void (*apply)(const ModemInfo& modem, const std::string& sysRoot);
};

constexpr Quirk kQuirks[] = {
        {"Surface Go LTE: NTB input size sent again (#238, #460)", isSurfaceGoX16Modem, resendNtbInputSize},
};

}  // namespace

void applyModemQuirks(const ModemInfo& modem, const std::string& sysRoot) {
    for (const Quirk& quirk : kQuirks) {
        if (!quirk.matches(modem)) continue;
        report(Level::Info, "quirk: %s", quirk.name);
        quirk.apply(modem, sysRoot);
    }
}

}  // namespace pcmodem
