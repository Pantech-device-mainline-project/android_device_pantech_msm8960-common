/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * IMS data calls of the Korean carriers on the legacy qcril.
 *
 * The modem only gets a P-CSCF from the network when the profile of the IMS
 * APN asks for it in the PCO, and qcril never reports it in the data call
 * response. Set up the profiles before an IMS data call, and fill the P-CSCF
 * of the calls from the modem, so that the IMS stack gets it from the link
 * properties. qcril has no SIM_AUTHENTICATION either, which the registration
 * to the IMS network needs. All go through qmi_pcscf, in its own process, to
 * stay away from the QMI clients of qcril.
 */

#define LOG_TAG "RILC_IMS"

#include "ril_ims.h"

#include <arpa/inet.h>
#include <cutils/properties.h>
#include <log/log.h>
#include <strings.h>
#include <sys/wait.h>
#include <telephony/ril_mnc.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>

namespace {

constexpr const char* kQmiPcscf = "/vendor/bin/qmi_pcscf";

std::mutex gLock;
// P-CSCF of the calls, by interface and addresses ("" when there is none)
std::map<std::string, std::string> gPcscf;

/*
 * Flags of the IMS APN profile: P-CSCF in the PCO, IM CN signalling flag.
 * The IM CN flag crashes the LG U+ modem (ps_utils.c:352).
 */
bool carrierFlags(int* pco, int* imcn) {
    char mccmnc[PROPERTY_VALUE_MAX];

    property_get("gsm.sim.operator.numeric", mccmnc, "");
    if (!strcmp(mccmnc, "45008") || !strcmp(mccmnc, "45005")) {  // KT, SKT
        *pco = 1;
        *imcn = 1;
        return true;
    }
    if (!strcmp(mccmnc, "45006")) {  // LG U+
        *pco = 1;
        *imcn = 0;
        return true;
    }
    return false;
}

/*
 * Whether the connection of the attach becomes the one of IMS, so that it has to ask
 * for the P-CSCF. KT takes an attach without an APN, which is all that qcril can do,
 * as one on its IMS APN.
 */
bool attachesToIms() {
    char mccmnc[PROPERTY_VALUE_MAX];

    property_get("gsm.sim.operator.numeric", mccmnc, "");
    return !strcmp(mccmnc, "45008");
}

/*
 * The attach did not ask for the P-CSCF, the next one will: have the system toggle the
 * airplane mode. Only once, should that not help.
 */
void askForReattach() {
    static std::atomic<bool> asked(false);

    if (asked.exchange(true)) return;
    RLOGI("No P-CSCF from the attach, asking for a new one");
    if (property_set("vendor.radio.ims_reattach", "1")) RLOGE("Cannot ask for a new attach");
}

// PDP type of the WDS profiles: 0 IPv4, 2 IPv6, 3 IPv4v6, -1 unknown
int pdpType(const char* protocol) {
    if (!protocol) return -1;
    if (!strcasecmp(protocol, "IP")) return 0;
    if (!strcasecmp(protocol, "IPV6")) return 2;
    if (!strcasecmp(protocol, "IPV4V6")) return 3;
    return -1;
}

// Only keeps the addresses: the vendor diag library prints on stdout too
std::string addressesOnly(const std::string& output) {
    std::istringstream in(output);
    std::string token, addresses;
    uint8_t buf[16];

    while (in >> token) {
        if (inet_pton(AF_INET, token.c_str(), buf) != 1 &&
            inet_pton(AF_INET6, token.c_str(), buf) != 1)
            continue;
        if (!addresses.empty()) addresses += " ";
        addresses += token;
    }
    return addresses;
}

// Runs qmi_pcscf, returns its exit status and output
int runQmiPcscf(const char* const argv[], std::string* out) {
    int pipefd[2];
    if (pipe(pipefd)) return -1;

    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return -1;
    }
    if (pid == 0) {
        dup2(pipefd[1], STDOUT_FILENO);
        close(pipefd[0]);
        close(pipefd[1]);
        execv(kQmiPcscf, const_cast<char* const*>(argv));
        _exit(127);
    }
    close(pipefd[1]);

    char buf[256];
    std::string output;
    ssize_t n;
    while ((n = read(pipefd[0], buf, sizeof(buf))) > 0) output.append(buf, n);
    close(pipefd[0]);

    int status;
    if (waitpid(pid, &status, 0) < 0 || !WIFEXITED(status)) return -1;
    if (out) *out = output;
    return WEXITSTATUS(status);
}

/*
 * The data calls, one at a time. With LG U+ the one of IMS and the one of the internet are
 * requested within 200 ms, and qcril then only answers the former with an error after two
 * and a half minutes, during which there are no calls. Each takes about a second alone.
 */
constexpr auto kDataCallTimeout = std::chrono::seconds(15);

class DataCallQueue {
  public:
    void add(int serial, std::function<void()> send) {
        std::lock_guard<std::mutex> lock(mLock);
        mQueue.emplace_back(serial, std::move(send));
        if (!mStarted) {
            mStarted = true;
            std::thread(&DataCallQueue::run, this).detach();
        }
        mCond.notify_all();
    }

    void answered(int serial) {
        std::lock_guard<std::mutex> lock(mLock);
        if (!mPending || serial != mSerial) return;
        mPending = false;
        mCond.notify_all();
    }

  private:
    void run() {
        std::unique_lock<std::mutex> lock(mLock);

        while (true) {
            mCond.wait(lock, [this] { return !mQueue.empty(); });
            auto call = std::move(mQueue.front());
            mQueue.pop_front();
            mSerial = call.first;
            mPending = true;
            lock.unlock();
            call.second();
            lock.lock();
            if (!mCond.wait_for(lock, kDataCallTimeout, [this] { return !mPending; }))
                RLOGW("No answer to the data call %d, going on with the next", mSerial);
            mPending = false;
        }
    }

    std::mutex mLock;
    std::condition_variable mCond;
    std::deque<std::pair<int, std::function<void()>>> mQueue;
    bool mStarted = false;
    bool mPending = false;
    int mSerial = 0;
};

// Never destroyed, its thread does not end
DataCallQueue& dataCallQueue() {
    static DataCallQueue* queue = new DataCallQueue();
    return *queue;
}

}  // namespace

void queueDataCall(int serial, std::function<void()> send) {
    dataCallQueue().add(serial, std::move(send));
}

void dataCallAnswered(int serial) {
    dataCallQueue().answered(serial);
}

int fixMnc(int mcc, int mnc) {
    // All the MNCs of Korea have two digits. Elsewhere there is no telling.
    if (mcc != 450 || mnc < 15 || mnc % 10 != 5) return mnc;
    return ril::util::mnc::encode((mnc - 15) / 10, 2);
}

int lteTac(int ci) {
    static std::mutex lock;
    static int lastCi = -1, lastTac = 0;
    static time_t lastTime = 0;
    std::lock_guard<std::mutex> guard(lock);
    struct timespec now;

    clock_gettime(CLOCK_BOOTTIME, &now);
    // The modem is not asked again for the same cell, nor too often when it does not know
    if (ci == lastCi && (lastTac || now.tv_sec - lastTime < 10)) return lastTac;

    const char* const argv[] = {kQmiPcscf, "lte-cell", nullptr};
    std::string output, token;
    int cell = -1, tac = 0;
    if (!runQmiPcscf(argv, &output)) {
        std::istringstream in(output);
        while (in >> token) {
            if (token == "lte-cell") {
                in >> cell >> tac;
                break;
            }
        }
    }
    lastCi = ci;
    lastTac = cell == ci ? tac : 0;
    lastTime = now.tv_sec;
    return lastTac;
}

void imsBeforeSetupDataCall(const char* apn, const char* protocol) {
    int pco, imcn;

    // "ims", or "ims.ktfwing.com"
    if (!apn || strncasecmp(apn, "ims", 3) || (apn[3] && apn[3] != '.')) return;
    if (!carrierFlags(&pco, &imcn)) return;

    /*
     * qcril reuses its own profiles for the calls of any APN and resets them: the
     * flags only stick on a profile of the modem, qmi_pcscf creates one for the ims
     * APN with the PDP type of the call when there is none (LG U+, whose attach APN
     * is not ims).
     */
    std::string pcoStr = std::to_string(pco), imcnStr = std::to_string(imcn);
    std::string pdpStr = std::to_string(pdpType(protocol));
    const char* const argv[] = {kQmiPcscf, "setup", pcoStr.c_str(), imcnStr.c_str(),
                                pdpStr.c_str(), attachesToIms() ? "attach" : nullptr, nullptr};
    int rc = runQmiPcscf(argv, nullptr);
    RLOGI("IMS profiles set up (P-CSCF in PCO %d, IM CN %d, PDP type %s): %d", pco, imcn,
          pdpStr.c_str(), rc);

    // 10: the profile of the attach was without the P-CSCF
    if (rc == 10) askForReattach();
}

void imsFillPcscf(android::hardware::radio::V1_0::SetupDataCallResult& dcResult) {
    int pco, imcn;

    if (!dcResult.pcscf.empty() || dcResult.active == 0 || (int)dcResult.status != 0) return;
    if (strncmp(dcResult.ifname.c_str(), "rmnet_usb", 9) || !carrierFlags(&pco, &imcn)) return;

    std::string key = std::string(dcResult.ifname) + " " + std::string(dcResult.addresses);
    std::lock_guard<std::mutex> lock(gLock);

    auto it = gPcscf.find(key);
    if (it == gPcscf.end()) {
        // rmnet_usbN is the QMI data port N
        std::string port = dcResult.ifname.c_str() + 9;
        std::string pcscf;
        const char* const argv[] = {kQmiPcscf, "pcscf", port.c_str(), nullptr};
        int rc = runQmiPcscf(argv, &pcscf);
        pcscf = rc ? "" : addressesOnly(pcscf);
        RLOGI("P-CSCF of %s: [%s]", dcResult.ifname.c_str(), pcscf.c_str());
        it = gPcscf.emplace(key, pcscf).first;
        // 10: it is the one of IMS. That of SKT comes with the attach, which the modem does
        // on its own, before its profiles are set up when it has not saved them yet.
        if (rc == 10 && imcn) askForReattach();
    }
    if (!it->second.empty()) dcResult.pcscf = it->second;
}

bool imsSimAuthenticate(const std::string& aid, const std::string& challenge, int* sw1, int* sw2,
                        std::string* response) {
    const char* const argv[] = {kQmiPcscf, "sim-auth", aid.c_str(), challenge.c_str(), nullptr};
    std::string output, token;
    int rc = runQmiPcscf(argv, &output);

    RLOGI("SIM authentication: %d", rc);
    if (rc) return false;

    std::istringstream in(output);
    while (in >> token) {
        if (token == "sim-auth") return !!(in >> *sw1 >> *sw2 >> *response);
    }
    return false;
}
