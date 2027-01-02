/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "pn544"

#include "hci.h"

#include <log/log.h>

namespace pn544 {

using std::chrono::milliseconds;

static constexpr size_t kMaxPacket = 29;
static constexpr uint8_t kLastFragment = 0x80;
static constexpr milliseconds kCommandTimeout(1000);
static constexpr milliseconds kDrainTimeout(100);

static constexpr uint8_t kAdminCreatePipe = 0x10;
static constexpr uint8_t kAdminClearPipes = 0x14;
static constexpr uint8_t kAdminSession = 0x01;

static constexpr uint8_t kHostUicc = 0x02;
static constexpr uint8_t kGateCardA = 0x23;
static constexpr uint16_t kUiccPipes = 0x9DD2;
static constexpr uint16_t kUiccPipesEnd = 0x9DFF;

// The gates behind the pipes from kPipeIdentity on
static constexpr uint8_t kGates[] = {
    0x05,  // identity management
    0x90,  // system management
    0x94,  // polling loop
    0x13,  // reader A
    0x11,  // reader B
    0x14,  // reader F
    0x15,  // Jewel reader
    0x12,  // ISO 15693 reader
    0x30,  // NFCIP-1 initiator
    0x31,  // NFCIP-1 target
    0xA1,  // NFC-WI
    0xA0,  // SWP
    kGateCardA,
};
static_assert(sizeof(kGates) == kPipeEnd - kPipeIdentity, "one gate for each pipe");

// Names the set of pipes above, change it along with them
static const Bytes kSession = {'P', 'T', 'H', 'A', 'L', '0', '0', '1'};

// The values of the stock firmware of the EF52
static constexpr struct {
    uint16_t address;
    uint8_t value;
} kSettings[] = {
    // The crystal of the chip, without a clock to ask for
    {0x9E71, 0x00}, {0x9809, 0x00}, {0x9810, 0xBC},
    // The antenna: the current thresholds and the GSP setting for each
    {0x9BD1, 0x0D}, {0x9BD2, 0x24}, {0x9BD3, 0x0A}, {0x9BD4, 0x22},
    {0x9BD5, 0x08}, {0x9BD6, 0x1E}, {0x9BDD, 0x1C}, {0x9B84, 0x13},
    {0x9981, 0x7F}, {0x9931, 0x70},
    // Card emulation without power, and its field detector
    {0x9800, 0x3F}, {0x9F0A, 0x05}, {0x9ED1, 0xA1}, {0x9923, 0x00},
    // Low power polling
    {0x9E74, 0xB0}, {0x9E7D, 0xB0}, {0x9F28, 0x01},
    // How long to stay a card after the field is gone: 50 ms
    {0x9F35, 0x04}, {0x9F36, 0x11},
    // The timeouts and the retries of the link
    {0x9C31, 0x00}, {0x9C32, 0xC8}, {0x9C19, 0x40}, {0x9C1A, 0x40},
    {0x9C0C, 0x00}, {0x9C0D, 0x00}, {0x9C12, 0x00}, {0x9C13, 0x00},
    // The waiting time and the ATQA as an NFC-DEP target
    {0x98A2, 0x0E}, {0x987D, 0x02}, {0x987E, 0x00},
    {0x9893, 0x40}, {0x9FC8, 0x00}, {0x9F9A, 0x00}, {0x9F09, 0x00},
};

void Hci::send(uint8_t pipe, uint8_t type, uint8_t code, const Bytes& data) {
    Bytes packet = {pipe, static_cast<uint8_t>(type << 6 | code)};

    for (uint8_t b : data) {
        if (packet.size() == kMaxPacket) {
            mLink.send(std::move(packet));
            packet = {pipe};
        }
        packet.push_back(b);
    }
    packet[0] |= kLastFragment;
    mLink.send(std::move(packet));
}

// The next whole message from the link
Link::Result Hci::next(int wakeFd, Clock::time_point until, Message* message) {
    for (;;) {
        Bytes packet;
        Link::Result result = mLink.run(wakeFd, until, &packet);
        if (result != Link::Result::kPacket) return result;

        bool last = packet[0] & kLastFragment;
        packet[0] &= ~kLastFragment;
        if (!mPartial.empty() && mPartial[0] == packet[0])
            mPartial.insert(mPartial.end(), packet.begin() + 1, packet.end());
        else
            mPartial = std::move(packet);
        if (!last) continue;

        packet = std::move(mPartial);
        mPartial.clear();
        if (packet.size() < 2) continue;
        message->pipe = packet[0];
        message->type = packet[1] >> 6;
        message->code = packet[1] & 0x3F;
        message->data.assign(packet.begin() + 2, packet.end());
        if (message->type == Message::kCommand) {
            // The chip tells about the pipes of the other hosts
            send(message->pipe, Message::kResponse, 0);
            continue;
        }
        return result;
    }
}

Link::Result Hci::receive(int wakeFd, Clock::time_point until, Message* message) {
    if (mPending.empty()) return next(wakeFd, until, message);
    *message = std::move(mPending.front());
    mPending.pop_front();
    return Link::Result::kPacket;
}

bool Hci::waitResponse(uint8_t pipe, Clock::time_point until, Message* message) {
    while (next(-1, until, message) == Link::Result::kPacket) {
        if (message->type == Message::kResponse && message->pipe == pipe) return true;
        mPending.push_back(std::move(*message));
    }
    return false;
}

void Hci::drain(uint8_t pipe) {
    for (auto it = mPending.begin(); it != mPending.end(); ++it) {
        if (it->type == Message::kResponse && it->pipe == pipe) {
            mPending.erase(it);
            return;
        }
    }
    Message message;
    waitResponse(pipe, Clock::now() + kDrainTimeout, &message);
}

int Hci::command(uint8_t pipe, uint8_t code, const Bytes& data, Bytes* response) {
    Message message;

    send(pipe, Message::kCommand, code, data);
    if (!waitResponse(pipe, Clock::now() + kCommandTimeout, &message)) {
        ALOGE("No response to command %02x on pipe %u", code, pipe);
        mLink.fail();
        return kFailed;
    }
    if (message.code) ALOGV("Error %02x to command %02x on pipe %u", message.code, code, pipe);
    if (response) *response = std::move(message.data);
    return message.code;
}

bool Hci::set(uint8_t pipe, uint8_t reg, Bytes value) {
    value.insert(value.begin(), reg);
    int status = command(pipe, kCmdSet, value);
    if (status) ALOGE("Cannot set register %02x of pipe %u: %d", reg, pipe, status);
    return !status;
}

bool Hci::get(uint8_t pipe, uint8_t reg, Bytes* value) {
    int status = command(pipe, kCmdGet, {reg}, value);
    if (status) ALOGW("Cannot get register %02x of pipe %u: %d", reg, pipe, status);
    return !status;
}

bool Hci::open() {
    mPartial.clear();
    mPending.clear();
    bool ok = mLink.open() && openSession();
    if (ok && !mCardA && releaseCardA()) ok = mLink.open() && openSession();
    if (ok && configure()) return true;
    close();
    return false;
}

// The chip keeps the pipes of a session
bool Hci::openSession() {
    Bytes session;

    if (command(kPipeAdmin, kCmdOpen) || !get(kPipeAdmin, kAdminSession, &session)) return false;
    mCardA = true;
    return session == kSession || createSession();
}

bool Hci::createSession() {
    ALOGI("Creating the pipes");
    if (command(kPipeAdmin, kAdminClearPipes) || command(kPipeAdmin, kCmdOpen)) return false;

    uint8_t pipe = kPipeIdentity;
    for (uint8_t gate : kGates) {
        Bytes response;
        int status = command(kPipeAdmin, kAdminCreatePipe, {gate, 0x00, gate}, &response);
        if (!status && (response.size() != 5 || response[4] != pipe)) status = kFailed;
        if (!status) status = command(pipe, kCmdOpen);
        if (status) {
            ALOGE("Cannot create the pipe to gate %02x: %d", gate, status);
            if (pipe != kPipeCardA) return false;
            // The session stays incomplete, to try again the next time
            mCardA = false;
            return true;
        }
        pipe++;
    }
    return set(kPipeAdmin, kAdminSession, kSession);
}

/*
 * A UICC that once was a card keeps its pipe to the gate of card A, which has
 * room for one, long after it is gone. Takes that pipe out of the table of the
 * chip: three bytes for each, the host, the state and the gate.
 */
bool Hci::releaseCardA() {
    static const Bytes kStale = {kHostUicc, 0x02, kGateCardA};

    for (uint16_t address = kUiccPipes; address < kUiccPipesEnd; address += kStale.size()) {
        Bytes entry;
        for (size_t i = 0; i < kStale.size(); i++) {
            Bytes value;
            if (!readSetting(address + i, &value)) return false;
            entry.push_back(value[0]);
        }
        if (entry != kStale) continue;
        ALOGI("Removing the pipe of the UICC at %04x", address);
        for (size_t i = 0; i < kStale.size(); i++)
            if (!writeSetting(address + i, 0)) return false;
        return true;
    }
    return false;
}

bool Hci::readSetting(uint16_t address, Bytes* value) {
    return command(kPipeSystem, kCmdRead,
                   {0, static_cast<uint8_t>(address >> 8), static_cast<uint8_t>(address)},
                   value) == 0 &&
           value->size() == 1;
}

bool Hci::writeSetting(uint16_t address, uint8_t value) {
    return command(kPipeSystem, kCmdWrite,
                   {0, static_cast<uint8_t>(address >> 8), static_cast<uint8_t>(address),
                    value}) == 0;
}

bool Hci::configure() {
    for (const auto& setting : kSettings) {
        Bytes value;
        if (readSetting(setting.address, &value) && value[0] == setting.value) continue;
        ALOGI("Setting %04x to %02x", setting.address, setting.value);
        if (!writeSetting(setting.address, setting.value)) return false;
    }

    Bytes version;
    if (get(kPipeIdentity, 0x01, &version) && version.size() == 3)
        ALOGI("Firmware %02x%02x%02x", version[0], version[1], version[2]);

    return set(kPipeWi, 0x01, {0}) &&          // no secure element
           set(kPipeSwp, 0x01, {0}) &&         // no UICC
           set(kPipeReaderA, 0x10, {0}) &&     // the host activates the tags
           set(kPipeTarget, 0x0D, {1});        // one SAK for both kinds of card A
}

}  // namespace pn544
