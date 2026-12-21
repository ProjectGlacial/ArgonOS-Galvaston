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

#include "IioBuffer.h"

#include <android-base/file.h>
#include <android-base/parseint.h>
#include <android-base/strings.h>
#include <log/log.h>

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>

namespace aidl::android::hardware::sensors {

namespace {

// How many scans one read takes; a hub that streams faster than the HAL reads leaves a few.
constexpr size_t kScansPerRead = 32;
// Reads per sample at most, so a hub that never stops cannot keep the HAL in the loop.
constexpr int kMaxReads = 8;

std::optional<std::string> readText(const std::string& path) {
    std::string text;
    if (!::android::base::ReadFileToString(path, &text)) return std::nullopt;
    return ::android::base::Trim(text);
}

// The kernel's ALIGN(): what iio_compute_scan_bytes() uses.
size_t alignTo(size_t value, size_t alignment) {
    return (value + alignment - 1) & ~(alignment - 1);
}

}  // namespace

std::optional<ScanElement> parseScanType(const std::string& name, int index, const std::string& type) {
    auto colon = type.find(':');
    if (colon == std::string::npos) return std::nullopt;
    std::string endian = type.substr(0, colon);
    std::string rest = type.substr(colon + 1);
    if (endian != "le" && endian != "be") return std::nullopt;
    char sign = 0;
    unsigned bits = 0, storage = 0, repeat = 1, shift = 0;
    if (std::sscanf(rest.c_str(), "%c%u/%uX%u>>%u", &sign, &bits, &storage, &repeat, &shift) != 5) {
        repeat = 1;
        if (std::sscanf(rest.c_str(), "%c%u/%u>>%u", &sign, &bits, &storage, &shift) != 4) {
            return std::nullopt;
        }
    }
    if ((sign != 's' && sign != 'u') || (storage != 8 && storage != 16 && storage != 32 && storage != 64) ||
        bits == 0 || bits > storage || shift >= storage || repeat == 0) {
        return std::nullopt;
    }
    ScanElement element;
    element.name = name;
    element.index = index;
    element.bigEndian = endian == "be";
    element.isSigned = sign == 's';
    element.bits = bits;
    element.storageBytes = storage / 8;
    element.repeat = repeat;
    element.shift = shift;
    return element;
}

size_t layOutScan(std::vector<ScanElement>& elements) {
    std::sort(elements.begin(), elements.end(),
              [](const ScanElement& a, const ScanElement& b) { return a.index < b.index; });
    size_t bytes = 0;
    size_t largest = 0;
    for (auto& element : elements) {
        size_t length = element.storageBytes * element.repeat;
        bytes = alignTo(bytes, length);
        element.offset = bytes;
        bytes += length;
        largest = std::max(largest, length);
    }
    return largest == 0 ? 0 : alignTo(bytes, largest);
}

int64_t readScanElement(const ScanElement& element, const uint8_t* scan) {
    const uint8_t* data = scan + element.offset;
    uint64_t value = 0;
    for (unsigned i = 0; i < element.storageBytes; i++) {
        unsigned byte = element.bigEndian ? i : element.storageBytes - 1 - i;
        value = (value << 8) | data[byte];
    }
    value >>= element.shift;
    if (element.bits < 64) {
        const uint64_t mask = (uint64_t{1} << element.bits) - 1;
        value &= mask;
        if (element.isSigned && (value & (uint64_t{1} << (element.bits - 1)))) value |= ~mask;
    }
    return static_cast<int64_t>(value);
}

IioBuffer::IioBuffer(std::string dir, std::array<std::string, 3> channels)
    : mDir(std::move(dir)), mChannels(std::move(channels)) {}

IioBuffer::~IioBuffer() {
    stop();
}

bool IioBuffer::writeAttribute(const std::string& name, const std::string& value) const {
    return ::android::base::WriteStringToFile(value, mDir + "/" + name);
}

bool IioBuffer::start() {
    stop();
    // A buffer left on (a HAL that died) takes no new channels.
    writeAttribute("buffer/enable", "0");
    for (const auto& channel : mChannels) {
        if (!writeAttribute("scan_elements/" + channel + "_en", "1")) {
            ALOGW("%s: cannot turn on %s in the buffer: %s", mDir.c_str(), channel.c_str(),
                  strerror(errno));
            return false;
        }
    }
    // The timestamp is not needed: the HAL stamps each event itself. Left on, it is laid out too.
    writeAttribute("scan_elements/in_timestamp_en", "0");
    if (!readLayout()) return false;

    const std::string node = "/dev/" + std::filesystem::path(mDir).filename().string();
    mFd.reset(TEMP_FAILURE_RETRY(open(node.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC)));
    if (mFd.get() < 0) {
        ALOGW("%s: cannot open %s: %s", mDir.c_str(), node.c_str(), strerror(errno));
        return false;
    }
    if (!writeAttribute("buffer/enable", "1")) {
        ALOGW("%s: cannot turn the buffer on: %s", mDir.c_str(), strerror(errno));
        mFd.reset();
        return false;
    }
    mData.resize(mScanBytes * kScansPerRead);
    ALOGI("%s: reading %s, %s, %s through %s (%zu bytes a scan)", mDir.c_str(), mChannels[0].c_str(),
          mChannels[1].c_str(), mChannels[2].c_str(), node.c_str(), mScanBytes);
    return true;
}

void IioBuffer::stop() {
    if (mFd.get() < 0) return;
    writeAttribute("buffer/enable", "0");
    mFd.reset();
}

bool IioBuffer::readLayout() {
    const std::string scanDir = mDir + "/scan_elements/";
    std::vector<ScanElement> enabled;
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(scanDir, error)) {
        const std::string file = entry.path().filename().string();
        if (!::android::base::EndsWith(file, "_en")) continue;
        if (readText(entry.path().string()).value_or("0") != "1") continue;
        const std::string name = file.substr(0, file.size() - 3);
        int index;
        if (!::android::base::ParseInt(readText(scanDir + name + "_index").value_or(""), &index)) {
            ALOGW("%s: no index for %s", mDir.c_str(), name.c_str());
            return false;
        }
        const std::string type = readText(scanDir + name + "_type").value_or("");
        auto element = parseScanType(name, index, type);
        if (!element) {
            ALOGW("%s: unknown type of %s: %s", mDir.c_str(), name.c_str(), type.c_str());
            return false;
        }
        enabled.push_back(*element);
    }
    mScanBytes = layOutScan(enabled);
    for (size_t i = 0; i < mChannels.size(); i++) {
        auto found = std::find_if(enabled.begin(), enabled.end(),
                                  [&](const ScanElement& e) { return e.name == mChannels[i]; });
        if (found == enabled.end()) {
            ALOGW("%s: %s is not in the buffer", mDir.c_str(), mChannels[i].c_str());
            return false;
        }
        mElements[i] = *found;
    }
    return mScanBytes > 0;
}

std::optional<std::array<int64_t, 3>> IioBuffer::readNewest() {
    if (mFd.get() < 0 || mScanBytes == 0) return std::nullopt;
    std::optional<std::array<int64_t, 3>> newest;
    for (int i = 0; i < kMaxReads; i++) {
        // The IIO core hands out whole scans only; nothing new is EAGAIN.
        ssize_t n = TEMP_FAILURE_RETRY(read(mFd.get(), mData.data(), mData.size()));
        if (n < static_cast<ssize_t>(mScanBytes)) break;
        const uint8_t* scan = mData.data() + (static_cast<size_t>(n) / mScanBytes - 1) * mScanBytes;
        std::array<int64_t, 3> values;
        for (size_t axis = 0; axis < values.size(); axis++) {
            values[axis] = readScanElement(mElements[axis], scan);
        }
        newest = values;
        if (static_cast<size_t>(n) < mData.size()) break;
    }
    return newest;
}

}  // namespace aidl::android::hardware::sensors
