/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Starts the external modem (MDM9x15), which has no flash of its own: turns
 * it on through /dev/mdm, has the kickstart of the vendor (ks) send it its
 * images, and does so again whenever it goes down.
 *
 * It takes the place of qcks, which would also run efsks to write the file
 * system of the modem back to the eMMC. Nothing does that here, and the
 * partitions with it are made read-only. The modem still hands its file system
 * over, and hangs on the way to its low power mode until somebody has taken it
 * all: it is read and dropped.
 */

#define LOG_TAG "mdm_helper"

#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>


#include <algorithm>
#include <string>
#include <thread>
#include <vector>

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/properties.h>
#include <android-base/unique_fd.h>

using android::base::ReadFully;
using android::base::SetProperty;
using android::base::unique_fd;
using android::base::WriteFully;

// The ioctls of /dev/mdm. Their numbers have an int, the kernel takes a long.
#define WAKE_CHARM _IO(0xcc, 1)
#define NORMAL_BOOT_DONE _IOW(0xcc, 5, int)
#define WAIT_FOR_RESTART _IOR(0xcc, 7, int)

static const std::string kImages = "/vendor/firmware_mnt/image/";
static const std::string kBlock = "/dev/block/by-name/";
static const char kPort[] = "/dev/ks_hsic_bridge";
static const char kEfsPort[] = "/dev/efs_hsic_bridge";
// The last of the QMI ports to come
static const char kQmi[] = "/dev/cdc-wdm3";
static const char kReady[] = "vendor.mdm.ready";

struct Image {
    int id;
    std::string file;  // in kImages, the header of what follows if there is one
    std::string data;
};

static const std::vector<Image> kList = {
        {6, "apps.mbn", ""},
        {8, "dsp1.mbn", ""},
        {12, "dsp2.mbn", ""},
        {16, "efs1.mbn", kBlock + "m9kefs1"},
        {17, "efs2.mbn", kBlock + "m9kefs2"},
        {20, "efs3.mbn", kBlock + "m9kefs3"},
        {21, "sbl1.mbn", ""},
        {22, "sbl2.mbn", ""},
        {23, "rpm.mbn", ""},
        {28, "dsp3.mbn", ""},
        {29, "acdb.mbn", kImages + "mdm_acdb.img"},
};

static bool ProtectEfs() {
    for (const char* name : {"modemst1", "modemst2", "m9kefs1", "m9kefs2", "m9kefs3"}) {
        unique_fd fd(open((kBlock + name).c_str(), O_RDONLY | O_CLOEXEC));
        int ro = 1;

        if (fd < 0 || ioctl(fd, BLKROSET, &ro) || ioctl(fd, BLKROGET, &ro) || !ro) {
            PLOG(ERROR) << "cannot make " << name << " read-only";
            return false;
        }
    }
    return true;
}

static bool Append(int out, const std::string& path) {
    unique_fd in(open(path.c_str(), O_RDONLY | O_CLOEXEC));
    std::vector<char> buf(1 << 16);
    ssize_t n;

    if (in < 0) {
        PLOG(ERROR) << "cannot open " << path;
        return false;
    }
    while ((n = TEMP_FAILURE_RETRY(read(in, buf.data(), buf.size()))) > 0) {
        if (!WriteFully(out, buf.data(), n)) {
            PLOG(ERROR) << "cannot copy " << path;
            return false;
        }
    }
    if (n < 0) PLOG(ERROR) << "cannot read " << path;
    return n == 0;
}

static bool WaitFor(const char* path, int seconds) {
    for (int i = 0; i < seconds * 10; i++) {
        if (!access(path, F_OK)) return true;
        usleep(100000);
    }
    LOG(ERROR) << path << " does not come up";
    return false;
}

static bool Load() {
    // Joined in memory only: the file system of the modem is nothing to
    // leave lying around. ks inherits the descriptors.
    std::vector<unique_fd> joined;
    std::vector<std::string> args = {"/vendor/bin/ks", "-w", "/data/vendor/tombstones/", "-p",
                                     kPort};
    std::vector<char*> argv;
    int status;

    for (const auto& image : kList) {
        std::string path = kImages + image.file;

        if (!image.data.empty()) {
            unique_fd fd(memfd_create(image.file.c_str(), 0));

            if (fd < 0 || !Append(fd, path) || !Append(fd, image.data)) return false;
            path = "/proc/self/fd/" + std::to_string(fd.get());
            joined.push_back(std::move(fd));
        }
        args.push_back("-s");
        args.push_back(std::to_string(image.id) + ":" + path);
    }
    for (auto& arg : args) argv.push_back(arg.data());
    argv.push_back(nullptr);

    pid_t pid = fork();
    if (pid < 0) {
        PLOG(ERROR) << "fork";
        return false;
    }
    if (!pid) {
        // It uses liblog without linking against it
        setenv("LD_PRELOAD", "liblog.so", 1);
        execv(argv[0], argv.data());
        _exit(127);
    }
    if (TEMP_FAILURE_RETRY(waitpid(pid, &status, 0)) != pid) return false;
    if (!WIFEXITED(status) || WEXITSTATUS(status)) {
        LOG(ERROR) << "ks failed: " << status;
        return false;
    }
    return true;
}

// The Sahara protocol, as far as the modem uses it to hand its file system over:
// as a dump of its memory, a table of regions and then what they hold
enum : uint32_t {
    SAHARA_HELLO = 1,
    SAHARA_HELLO_RESP = 2,
    SAHARA_RESET = 7,
    SAHARA_RESET_RESP = 8,
    SAHARA_MEMORY_DEBUG = 9,
    SAHARA_MEMORY_READ = 10,
};
static constexpr uint32_t kSaharaMemoryDebug = 2;

struct SaharaRegion {
    uint32_t preference;
    uint32_t base;
    uint32_t length;
    char description[20];
    char name[20];
};

static constexpr uint32_t kMaxRegions = 32;
static constexpr uint32_t kMaxRegion = 16 << 20;

static bool ReadPacket(int fd, uint32_t (&packet)[32], uint32_t command) {
    memset(packet, 0, sizeof(packet));
    ssize_t n = TEMP_FAILURE_RETRY(read(fd, packet, sizeof(packet)));

    if (n >= 8 && packet[0] == command) return true;
    // Nothing is left to read once the modem goes away
    if (n > 0) LOG(ERROR) << "EFS: got " << packet[0] << " rather than " << command;
    return false;
}

// Reads from the memory of the modem, into nowhere without a buffer
static bool ReadMemory(int fd, uint32_t address, uint32_t length, char* out) {
    char buf[16384];

    while (length) {
        uint32_t chunk = std::min<uint32_t>(length, sizeof(buf));
        uint32_t request[] = {SAHARA_MEMORY_READ, 16, address, chunk};

        if (!WriteFully(fd, request, sizeof(request)) || !ReadFully(fd, buf, chunk)) return false;
        if (out) {
            memcpy(out, buf, chunk);
            out += chunk;
        }
        address += chunk;
        length -= chunk;
    }
    return true;
}

static bool TakeEfs(int fd) {
    SaharaRegion regions[kMaxRegions];
    uint32_t packet[32];
    uint32_t total = 0;

    if (!ReadPacket(fd, packet, SAHARA_HELLO)) return false;
    if (packet[5] != kSaharaMemoryDebug) {
        LOG(ERROR) << "EFS: mode " << packet[5];
        return false;
    }

    uint32_t hello[12] = {SAHARA_HELLO_RESP, sizeof(hello), packet[2], packet[3],
                          0, kSaharaMemoryDebug};
    if (!WriteFully(fd, hello, sizeof(hello)) || !ReadPacket(fd, packet, SAHARA_MEMORY_DEBUG))
        return false;

    uint32_t table = packet[2];
    uint32_t size = packet[3];
    if (!size || size > sizeof(regions) || size % sizeof(SaharaRegion)) {
        LOG(ERROR) << "EFS: table of " << size;
        return false;
    }
    if (!ReadMemory(fd, table, size, reinterpret_cast<char*>(regions))) return false;

    for (uint32_t i = 0; i < size / sizeof(SaharaRegion); i++) {
        if (regions[i].length > kMaxRegion) {
            LOG(ERROR) << "EFS: region of " << regions[i].length;
            return false;
        }
        if (!ReadMemory(fd, regions[i].base, regions[i].length, nullptr)) return false;
        total += regions[i].length;
    }

    uint32_t reset[2] = {SAHARA_RESET, sizeof(reset)};
    if (!WriteFully(fd, reset, sizeof(reset)) || !ReadPacket(fd, packet, SAHARA_RESET_RESP))
        return false;

    LOG(INFO) << "EFS: dropped " << size / sizeof(SaharaRegion) << " regions, " << total
              << " bytes";
    return true;
}

static void TakeEfsForever() {
    while (true) {
        unique_fd fd(open(kEfsPort, O_RDWR | O_CLOEXEC));

        while (fd >= 0 && TakeEfs(fd)) {
        }
        fd.reset();
        usleep(200000);
    }
}

static bool Start(int mdm) {
    unsigned long failed = 0;

    if (ioctl(mdm, WAKE_CHARM)) {
        PLOG(ERROR) << "cannot turn the modem on";
        return false;
    }
    if (!WaitFor(kPort, 5) || !Load()) return false;
    if (ioctl(mdm, NORMAL_BOOT_DONE, &failed)) {
        PLOG(ERROR) << "NORMAL_BOOT_DONE";
        return false;
    }
    return WaitFor(kQmi, 15);
}

int main(int, char** argv) {
    android::base::InitLogging(argv, android::base::LogdLogger());

    SetProperty(kReady, "0");
    if (!ProtectEfs()) return 1;

    unique_fd mdm(open("/dev/mdm", O_RDWR | O_CLOEXEC));
    if (mdm < 0) {
        PLOG(ERROR) << "/dev/mdm";
        return 1;
    }

    std::thread(TakeEfsForever).detach();

    for (int tries = 0; tries < 5;) {
        unsigned long reason;

        if (!Start(mdm)) {
            tries++;
            sleep(1);
            continue;
        }
        LOG(INFO) << "the modem is up";
        tries = 0;
        SetProperty(kReady, "1");

        while (ioctl(mdm, WAIT_FOR_RESTART, &reason)) {
            if (errno != EINTR && errno != ERANGE) {
                PLOG(ERROR) << "WAIT_FOR_RESTART";
                sleep(1);
            }
        }
        LOG(ERROR) << "the modem went down";
        SetProperty(kReady, "0");
    }

    LOG(ERROR) << "the modem does not start";
    // init would start it again over and over: leave the modem alone
    while (true) pause();
}
