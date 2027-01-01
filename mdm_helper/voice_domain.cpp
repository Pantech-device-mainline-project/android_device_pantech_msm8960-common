/*
 * Copyright (C) 2027 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The voice domain preference of the modem (3GPP TS 24.008 10.5.5.28). Its QMI
 * does not know of it, and the AT command for it can crash the modem: write
 * the item in its file system over the diagnostic interface. Nothing else uses
 * that interface, so it goes through usbfs.
 */

#define LOG_TAG "mdm_helper"

#include "voice_domain.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/usbdevice_fs.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <memory>
#include <vector>

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/properties.h>
#include <android-base/stringprintf.h>
#include <android-base/unique_fd.h>

using android::base::GetProperty;
using android::base::ReadFileToString;
using android::base::SetProperty;
using android::base::StringPrintf;
using android::base::unique_fd;

static const std::string kDevices = "/sys/bus/usb/devices/";
static const char kItem[] = "/nv/item_files/modem/mmode/voice_domain_pref";
// Has init start mdm_helper, and with it the modem, over
static const char kRestart[] = "vendor.mdm.restart";

static constexpr int kDiagInterface = 0;
static constexpr int kSaveSeconds = 60;

// Commands of the file system (EFS2) subsystem of the diagnostic protocol
static constexpr uint8_t kSubsysCommand = 0x4b;
static constexpr uint8_t kSubsysEfs = 0x13;
static constexpr uint16_t kEfsPut = 38;
static constexpr uint16_t kEfsGet = 39;
static constexpr uint16_t kEfsSync = 48;
// O_CREAT, for an item
static constexpr uint32_t kItemFlags = 0x80040;
// The errno of the modem for no such file
static constexpr uint32_t kNoEntry = 2;

using Bytes = std::vector<uint8_t>;

static void Put16(Bytes* out, uint16_t value) {
    out->push_back(value & 0xff);
    out->push_back(value >> 8);
}

static void Put32(Bytes* out, uint32_t value) {
    Put16(out, value & 0xffff);
    Put16(out, value >> 16);
}

static uint32_t Get32(const Bytes& in, size_t at) {
    return in[at] | in[at + 1] << 8 | in[at + 2] << 16 | static_cast<uint32_t>(in[at + 3]) << 24;
}

static uint16_t Crc(const Bytes& data, size_t length) {
    uint16_t crc = 0xffff;

    for (size_t i = 0; i < length; i++) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; bit++) crc = crc & 1 ? crc >> 1 ^ 0x8408 : crc >> 1;
    }
    return ~crc;
}

class Diag {
  public:
    bool Open();
    // The answer without its header, empty when there is none
    Bytes Efs(uint16_t command, const Bytes& request);

  private:
    int Bulk(uint8_t endpoint, uint8_t* data, unsigned int length, unsigned int timeout) {
        struct usbdevfs_bulktransfer transfer = {endpoint, length, timeout, data};
        return TEMP_FAILURE_RETRY(ioctl(fd_, USBDEVFS_BULK, &transfer));
    }

    // Given back when it is closed
    unique_fd fd_;
    uint8_t in_ = 0, out_ = 0;
};

static int ReadNumber(const std::string& path, int base) {
    std::string text;

    if (!ReadFileToString(path, &text)) return -1;
    return static_cast<int>(strtol(text.c_str(), nullptr, base));
}

bool Diag::Open() {
    std::unique_ptr<DIR, decltype(&closedir)> dir(opendir(kDevices.c_str()), closedir);
    struct dirent* entry;
    std::string device;

    while (dir && (entry = readdir(dir.get()))) {
        std::string path = kDevices + entry->d_name;
        if (strchr(entry->d_name, ':') || ReadNumber(path + "/idVendor", 16) != 0x05c6 ||
            ReadNumber(path + "/idProduct", 16) != 0x9048)
            continue;
        device = entry->d_name;
        break;
    }
    if (device.empty()) {
        LOG(ERROR) << "DIAG: no modem";
        return false;
    }

    std::string endpoints =
            kDevices + device + "/" + device + ":1." + std::to_string(kDiagInterface) + "/ep_";
    for (int i = 1; i < 16; i++) {
        if (ReadNumber(endpoints + StringPrintf("%02x/bmAttributes", i), 16) == 2) out_ = i;
        if (ReadNumber(endpoints + StringPrintf("%02x/bmAttributes", i | 0x80), 16) == 2)
            in_ = i | 0x80;
    }

    std::string node = StringPrintf("/dev/bus/usb/%03d/%03d",
                                    ReadNumber(kDevices + device + "/busnum", 10),
                                    ReadNumber(kDevices + device + "/devnum", 10));
    unsigned int interface = kDiagInterface;
    fd_.reset(open(node.c_str(), O_RDWR | O_CLOEXEC));
    if (!in_ || !out_ || fd_ < 0 || ioctl(fd_, USBDEVFS_CLAIMINTERFACE, &interface)) {
        PLOG(ERROR) << "DIAG: cannot use " << node;
        return false;
    }
    return true;
}

Bytes Diag::Efs(uint16_t command, const Bytes& request) {
    Bytes packet = {kSubsysCommand, kSubsysEfs};
    Bytes frame, answer;
    uint8_t buffer[4096];

    Put16(&packet, command);
    packet.insert(packet.end(), request.begin(), request.end());
    Put16(&packet, Crc(packet, packet.size()));
    for (uint8_t byte : packet) {
        if (byte == 0x7d || byte == 0x7e) {
            frame.push_back(0x7d);
            byte ^= 0x20;
        }
        frame.push_back(byte);
    }
    frame.push_back(0x7e);
    if (Bulk(out_, frame.data(), frame.size(), 2000) != static_cast<int>(frame.size())) {
        PLOG(ERROR) << "DIAG: cannot send";
        return {};
    }

    // What else the modem has to say comes in between
    bool escaped = false;
    for (int tries = 0; tries < 50; tries++) {
        int length = Bulk(in_, buffer, sizeof(buffer), 200);

        if (length < 0 && errno != ETIMEDOUT) {
            PLOG(ERROR) << "DIAG: cannot receive";
            return {};
        }
        for (int i = 0; i < length; i++) {
            if (buffer[i] == 0x7d) {
                escaped = true;
                continue;
            }
            if (buffer[i] != 0x7e) {
                answer.push_back(escaped ? buffer[i] ^ 0x20 : buffer[i]);
                escaped = false;
                continue;
            }
            size_t size = answer.size();
            if (size >= 6 && std::equal(packet.begin(), packet.begin() + 4, answer.begin()) &&
                Crc(answer, size - 2) == (answer[size - 2] | answer[size - 1] << 8))
                return Bytes(answer.begin() + 4, answer.end() - 2);
            answer.clear();
            escaped = false;
        }
    }
    LOG(ERROR) << "DIAG: no answer to " << command;
    return {};
}

static void PutPath(Bytes* out, const char* path) {
    out->insert(out->end(), path, path + strlen(path) + 1);
}

// The preference, 0 when the modem has none, or -1
static int GetItem(Diag* diag) {
    Bytes request;

    Put32(&request, 1);  // size
    Put32(&request, 0);
    Put16(&request, 1);  // sequence
    PutPath(&request, kItem);
    // size, error, sequence, data
    Bytes answer = diag->Efs(kEfsGet, request);
    if (answer.size() == 11 && Get32(answer, 0) == 1) return answer[10];
    if (answer.size() >= 8 && Get32(answer, 4) == kNoEntry) return 0;
    LOG(ERROR) << "cannot read the voice domain preference";
    return -1;
}

static bool PutItem(Diag* diag, uint8_t value) {
    Bytes request, sync;

    Put32(&request, 1);
    Put32(&request, kItemFlags);
    Put16(&request, 1);
    request.push_back(value);
    PutPath(&request, kItem);
    diag->Efs(kEfsPut, request);
    if (GetItem(diag) != value) return false;

    Put16(&sync, 2);  // sequence
    PutPath(&sync, "/");
    return !diag->Efs(kEfsSync, sync).empty();
}

// Changes with each file that mdm_helper puts there
static std::string SavedState(const std::string& saved) {
    std::string state;

    for (const char* name : {"efs1.img", "efs2.img"}) {
        struct stat st = {};
        if (stat((saved + name).c_str(), &st)) st = {};
        state += StringPrintf("%llu %lld.%09ld ", static_cast<unsigned long long>(st.st_ino),
                              static_cast<long long>(st.st_mtim.tv_sec), st.st_mtim.tv_nsec);
    }
    return state;
}

int SetVoiceDomain(uint8_t preference, const std::string& saved) {
    std::string before = SavedState(saved);

    {
        Diag diag;
        if (!diag.Open()) return 1;
        int current = GetItem(&diag);
        if (current < 0) return 1;
        if (current == preference) {
            LOG(INFO) << "the voice domain preference is " << current;
            return 0;
        }
        if (GetProperty(kRestart, "") == "1") {
            LOG(ERROR) << "the modem does not keep the voice domain preference";
            return 1;
        }
        if (!PutItem(&diag, preference)) {
            LOG(ERROR) << "cannot write the voice domain preference";
            return 1;
        }
        LOG(INFO) << "the voice domain preference was " << current << ", now "
                  << static_cast<int>(preference);
    }

    // The modem only reads it as it starts, from what it handed over before
    for (int i = 0; i < kSaveSeconds; i++) {
        if (SavedState(saved) != before) {
            sleep(1);
            return SetProperty(kRestart, "1") ? 0 : 1;
        }
        sleep(1);
    }
    LOG(ERROR) << "the modem did not save the voice domain preference";
    return 1;
}
