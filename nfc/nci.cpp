/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "pn544"

#include "nci.h"

#include <hardware/nfc.h>
#include <log/log.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <algorithm>

namespace pn544 {

// NCI
static constexpr uint8_t kResponse = 0x40;
static constexpr uint8_t kNotification = 0x60;
static constexpr uint8_t kGroupCore = 0x00;
static constexpr uint8_t kGroupRf = 0x01;
static constexpr uint8_t kGroupNfcee = 0x02;

static constexpr uint8_t kStatusOk = 0x00;
static constexpr uint8_t kStatusRejected = 0x01;
static constexpr uint8_t kStatusFailed = 0x03;
static constexpr uint8_t kStatusUnknownGroup = 0x07;
static constexpr uint8_t kStatusUnknownOpcode = 0x08;
static constexpr uint8_t kStatusInvalidParam = 0x09;
static constexpr uint8_t kStatusActivationFailed = 0xA1;
static constexpr uint8_t kStatusTimeout = 0xB2;

static constexpr uint8_t kProtocolT1t = 0x01;
static constexpr uint8_t kProtocolT2t = 0x02;
static constexpr uint8_t kProtocolT3t = 0x03;
static constexpr uint8_t kProtocolIsoDep = 0x04;
static constexpr uint8_t kProtocolNfcDep = 0x05;
static constexpr uint8_t kProtocolT5t = 0x06;
static constexpr uint8_t kProtocolMifare = 0x80;

static constexpr uint8_t kInterfaceFrame = 0x01;
static constexpr uint8_t kInterfaceIsoDep = 0x02;
static constexpr uint8_t kInterfaceNfcDep = 0x03;
static constexpr uint8_t kInterfaceMifare = 0x80;

static constexpr uint8_t kModePollA = 0x00;
static constexpr uint8_t kModePollB = 0x01;
static constexpr uint8_t kModePollF = 0x02;
static constexpr uint8_t kModePollActiveA = 0x03;
static constexpr uint8_t kModePollActiveF = 0x05;
static constexpr uint8_t kModePollV = 0x06;
static constexpr uint8_t kModeListenA = 0x80;
static constexpr uint8_t kModeListenF = 0x82;
static constexpr uint8_t kModeListenActiveA = 0x83;
static constexpr uint8_t kModeListenActiveF = 0x85;

static constexpr uint8_t kDeactivateIdle = 0;
static constexpr uint8_t kDeactivateSleep = 1;
static constexpr uint8_t kDeactivateSleepAf = 2;
static constexpr uint8_t kDeactivateDiscovery = 3;
static constexpr uint8_t kReasonRequest = 0;
static constexpr uint8_t kReasonLinkLoss = 2;

static constexpr uint8_t kConfigDuration = 0x00;
static constexpr uint8_t kConfigPollFRc = 0x19;
static constexpr uint8_t kConfigAtrReq = 0x29;
static constexpr uint8_t kConfigListenASelInfo = 0x32;
static constexpr uint8_t kConfigAtrRes = 0x61;

// HCI: the events and the registers of the gates
static constexpr uint8_t kEventReaderStart = 0x10;
static constexpr uint8_t kEventReaderEnd = 0x11;
static constexpr uint8_t kEventReaderRelease = 0x35;
static constexpr uint8_t kEventDiscovered = 0x10;

static constexpr uint8_t kEventPeerSend = 0x01;
static constexpr uint8_t kEventPeerActivated = 0x02;
static constexpr uint8_t kEventPeerDeactivated = 0x03;
static constexpr uint8_t kEventPeerData = 0x04;
static constexpr uint8_t kEventPeerContinue = 0x05;

static constexpr uint8_t kEventCardData = 0x10;
static constexpr uint8_t kEventCardFieldOn = 0x11;
static constexpr uint8_t kEventCardDeactivated = 0x12;
static constexpr uint8_t kEventCardActivated = 0x13;
static constexpr uint8_t kEventCardFieldOff = 0x14;

static constexpr uint8_t kPollEmulation = 0x07;
static constexpr uint8_t kPollPause = 0x08;
static constexpr uint8_t kPollTargetOff = 0x09;
static constexpr uint8_t kPollPhases = 0x06;
static constexpr uint8_t kPhaseA = 0x01;
static constexpr uint8_t kPhaseB = 0x02;
static constexpr uint8_t kPhaseF = 0x0C;
static constexpr uint8_t kPhaseV = 0x10;
static constexpr uint8_t kPhaseActive = 0x20;
static constexpr uint8_t kPhaseNoCard = 0x80;

static constexpr uint8_t kPeerMode = 0x01;
static constexpr uint8_t kPeerAtrReq = 0x02;
static constexpr uint8_t kPeerAtrRes = 0x03;
static constexpr uint8_t kPeerNfcid3i = 0x0A;
static constexpr uint8_t kPeerNfcid3t = 0x0B;
static constexpr uint8_t kPeerParam = 0x0C;
static constexpr uint8_t kInitiatorModes = 0x27;  // passive, and active at 424 kbit/s
static constexpr uint8_t kTargetModes = 0x0E;     // passive but for 106 kbit/s, and active

static constexpr uint8_t kCardMode = 0x01;
static constexpr uint8_t kCardSak = 0x03;
static constexpr uint8_t kCardAtqa = 0x04;
static constexpr uint8_t kCardEnabled = 0x02;
static constexpr uint8_t kCardDisabled = 0xFF;

static constexpr uint8_t kSakIsoDep = 0x20;
static constexpr uint8_t kSakNfcDep = 0x40;

// The waiting times of an exchange
static constexpr uint8_t kTimeoutIsoDep = 0x1B;
static constexpr uint8_t kTimeoutRaw = 0x0B;
static constexpr uint8_t kTimeoutFelica = 0xFF;

static constexpr size_t kMaxNciPayload = 255;

static void append(Bytes* to, const Bytes& from) {
    to->insert(to->end(), from.begin(), from.end());
}

static uint16_t crcA(const Bytes& data, size_t len) {
    uint16_t crc = 0x6363;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; bit++) crc = (crc >> 1) ^ ((crc & 1) ? 0x8408 : 0);
    }
    return crc;
}

static bool isMifareClassic(uint8_t sak) {
    switch (sak) {
        case 0x01:
        case 0x08:
        case 0x09:
        case 0x18:
        case 0x88:
        case 0x98:
        case 0xB8:
            return true;
        default:
            return false;
    }
}

/*
 * The thread
 */

bool Nci::start(EventCallback event, DataCallback data) {
    stop();
    mEvent = std::move(event);
    mData = std::move(data);
    mWakeFd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (mWakeFd < 0) return false;
    mStopping = false;
    mTasks.clear();
    mTasks.push_back([this] { openChip(); });
    mThread = std::thread([this] { loop(); });
    return true;
}

void Nci::stop() {
    if (!mThread.joinable()) return;
    post([this] {
        if (mAlive) stopDiscovery();
        mStopping = true;
    });
    mThread.join();
    close(mWakeFd);
    mWakeFd = -1;
}

void Nci::write(const uint8_t* packet, size_t len) {
    post([this, data = Bytes(packet, packet + len)] { handlePacket(data); });
}

void Nci::powerCycle() {
    post([this] { openChip(); });
}

void Nci::post(std::function<void()> task) {
    std::lock_guard<std::mutex> lock(mLock);
    mTasks.push_back(std::move(task));
    eventfd_write(mWakeFd, 1);
}

bool Nci::runTasks() {
    eventfd_t count;
    eventfd_read(mWakeFd, &count);
    while (!mStopping) {
        std::function<void()> task;
        {
            std::lock_guard<std::mutex> lock(mLock);
            if (mTasks.empty()) return true;
            task = std::move(mTasks.front());
            mTasks.pop_front();
        }
        task();
    }
    return false;
}

void Nci::openChip() {
    mState = State::kIdle;
    mExchanging = false;
    mConfig.clear();
    mTxData.clear();
    mRxData.clear();
    mAlive = mHci.open();
    mEvent(HAL_NFC_OPEN_CPLT_EVT, mAlive ? HAL_NFC_STATUS_OK : HAL_NFC_STATUS_FAILED);
}

void Nci::loop() {
    while (runTasks()) {
        if (!mAlive) {
            // Only another task can help
            pollfd fd = {mWakeFd, POLLIN, 0};
            poll(&fd, 1, -1);
            continue;
        }
        Message message;
        switch (mHci.receive(mWakeFd, Clock::time_point::max(), &message)) {
            case Link::Result::kPacket:
                handleMessage(message);
                break;
            case Link::Result::kDead:
                mAlive = false;
                mHci.close();
                mEvent(HAL_NFC_ERROR_EVT, HAL_NFC_STATUS_ERR_TRANSPORT);
                break;
            default:
                break;
        }
    }
    mHci.close();
    mAlive = false;
}

/*
 * NCI messages
 */

void Nci::emit(uint8_t head, uint8_t opcode, const Bytes& data) {
    Bytes packet = {head, opcode, static_cast<uint8_t>(data.size())};
    append(&packet, data);
    mData(packet);
}

void Nci::reply(uint8_t group, uint8_t opcode, const Bytes& data) {
    emit(kResponse | group, opcode, data);
}

void Nci::notify(uint8_t group, uint8_t opcode, const Bytes& data) {
    emit(kNotification | group, opcode, data);
}

void Nci::notifyInterfaceError(uint8_t status) {
    notify(kGroupCore, 0x08, {status, 0});
}

void Nci::notifyDeactivated(uint8_t type, uint8_t reason) {
    notify(kGroupRf, 0x06, {type, reason});
}

void Nci::notifyActivated(const Bytes& activation) {
    Bytes data = {1, mRemote.interface, mRemote.protocol, mRemote.mode, kMaxNciPayload, 1,
                  static_cast<uint8_t>(mRemote.rf.size())};
    append(&data, mRemote.rf);
    append(&data, {mRemote.mode, 0, 0, static_cast<uint8_t>(activation.size())});
    append(&data, activation);
    notify(kGroupRf, 0x05, data);
}

void Nci::handlePacket(const Bytes& packet) {
    if (!mAlive || packet.size() < 3) return;
    if ((packet[0] & 0xE0) == 0) {
        handleData(packet);
        return;
    }

    uint8_t group = packet[0] & 0x0F;
    uint8_t opcode = packet[1] & 0x3F;
    Bytes data(packet.begin() + 3, packet.end());
    switch (group) {
        case kGroupCore:
            handleCore(opcode, data);
            break;
        case kGroupRf:
            handleRf(opcode, data);
            break;
        case kGroupNfcee:
            handleNfcee(opcode, data);
            break;
        default:
            reply(group, opcode, {kStatusUnknownGroup});
            break;
    }
}

void Nci::handleCore(uint8_t opcode, const Bytes& data) {
    switch (opcode) {
        case 0x00:  // CORE_RESET
            if (mState != State::kIdle) stopDiscovery();
            mConfig.clear();
            reply(kGroupCore, opcode, {kStatusOk, 0x10, 0x01});
            break;
        case 0x01:  // CORE_INIT
            reply(kGroupCore, opcode,
                  {kStatusOk,
                   0x03, 0x0E, 0x00, 0x00,  // features: routing by technology, protocol and AID
                   4, kInterfaceFrame, kInterfaceIsoDep, kInterfaceNfcDep, kInterfaceMifare,
                   1,                       // logical connections
                   0x00, 0x02,              // routing table size
                   0xFF,                    // control payload size
                   0xFF, 0x00,              // size of the large parameters
                   0x04, 0x05, 0x44, 0x00, 0x00});
            break;
        case 0x02:  // CORE_SET_CONFIG
            reply(kGroupCore, opcode, setConfig(data));
            break;
        case 0x03:  // CORE_GET_CONFIG
            reply(kGroupCore, opcode, getConfig(data));
            break;
        case 0x04:  // CORE_CONN_CREATE
            reply(kGroupCore, opcode, {kStatusRejected, 0, 0, 0});
            break;
        default:
            reply(kGroupCore, opcode, {kStatusUnknownOpcode});
            break;
    }
}

void Nci::handleRf(uint8_t opcode, const Bytes& data) {
    switch (opcode) {
        case 0x00:  // RF_DISCOVER_MAP
        case 0x01:  // RF_SET_LISTEN_MODE_ROUTING: the host is the only card
            reply(kGroupRf, opcode, {kStatusOk});
            break;
        case 0x03:  // RF_DISCOVER
            reply(kGroupRf, opcode, {kStatusOk});
            startDiscovery(data);
            break;
        case 0x04:  // RF_DISCOVER_SELECT
            if (mState != State::kSleep || data.size() < 3) {
                reply(kGroupRf, opcode, {kStatusRejected});
                break;
            }
            reply(kGroupRf, opcode, {kStatusOk});
            select(data[1], data[2]);
            break;
        case 0x06:  // RF_DEACTIVATE
            reply(kGroupRf, opcode, {kStatusOk});
            deactivate(data.empty() ? kDeactivateIdle : data[0]);
            break;
        case 0x08:  // RF_T3T_POLLING
            if (mState != State::kPoll || mRemote.pipe != kPipeReaderF || data.size() < 4) {
                reply(kGroupRf, opcode, {kStatusRejected});
                break;
            }
            reply(kGroupRf, opcode, {kStatusOk});
            pollFelica(data);
            break;
        case 0x0B:  // RF_PARAMETER_UPDATE
            reply(kGroupRf, opcode, {kStatusOk, 0});
            break;
        default:
            reply(kGroupRf, opcode, {kStatusUnknownOpcode});
            break;
    }
}

void Nci::handleNfcee(uint8_t opcode, const Bytes& /*data*/) {
    if (opcode == 0x00)  // NFCEE_DISCOVER: there is none
        reply(kGroupNfcee, opcode, {kStatusOk, 0});
    else
        reply(kGroupNfcee, opcode, {kStatusRejected});
}

Bytes Nci::setConfig(const Bytes& data) {
    size_t i = 1;
    while (i + 2 <= data.size() && i + 2 + data[i + 1] <= data.size()) {
        auto value = data.begin() + i + 2;
        mConfig[data[i]] = Bytes(value, value + data[i + 1]);
        i += 2 + data[i + 1];
    }
    return {kStatusOk, 0};
}

Bytes Nci::getConfig(const Bytes& data) {
    Bytes known = {kStatusOk, 0};
    Bytes unknown = {kStatusInvalidParam, 0};

    for (size_t i = 1; i < data.size(); i++) {
        auto it = mConfig.find(data[i]);
        if (it == mConfig.end()) {
            append(&unknown, {data[i], 0});
            unknown[1]++;
        } else {
            append(&known, {data[i], static_cast<uint8_t>(it->second.size())});
            append(&known, it->second);
            known[1]++;
        }
    }
    return unknown[1] ? unknown : known;
}

Bytes Nci::config(uint8_t id) const {
    auto it = mConfig.find(id);
    return it == mConfig.end() ? Bytes() : it->second;
}

/*
 * Discovery
 */

void Nci::startDiscovery(const Bytes& data) {
    uint8_t phases = 0;
    bool listen = false;
    bool card = false;
    bool target = false;
    bool active = false;

    for (size_t i = 1; i + 1 < data.size(); i += 2) {
        listen |= data[i] & 0x80;
        switch (data[i]) {
            case kModePollA:
                phases |= kPhaseA;
                break;
            case kModePollB:
                phases |= kPhaseB;
                break;
            case kModePollF:
                phases |= kPhaseF;
                break;
            case kModePollV:
                phases |= kPhaseV;
                break;
            case kModePollActiveA:
            case kModePollActiveF:
                active = true;
                phases |= kPhaseActive;
                break;
            case kModeListenA:
                card = true;
                break;
            case kModeListenF:
            case kModeListenActiveA:
            case kModeListenActiveF:
                target = true;
                break;
        }
    }

    // The stack polls with RC 0 only when it looks for peers
    Bytes rc = config(kConfigPollFRc);
    Bytes atrReq = config(kConfigAtrReq);
    Bytes atrRes = config(kConfigAtrRes);
    mPeerWanted = !atrReq.empty() &&
                  (active || ((phases & kPhaseF) && !rc.empty() && rc[0] == 0));
    target &= !atrRes.empty();
    if (mPeerWanted) mHci.set(kPipeInitiator, kPeerAtrReq, atrReq);
    if (target) mHci.set(kPipeTarget, kPeerAtrRes, atrRes);

    Bytes info = config(kConfigListenASelInfo);
    card &= mHci.hasCardA() && !info.empty() && (info[0] & kSakIsoDep);
    if (mHci.hasCardA()) {
        if (card) {
            mHci.set(kPipeCardA, kCardSak, {kSakIsoDep});
            mHci.set(kPipeCardA, kCardAtqa, {0x04, 0x00});  // as sent
        }
        mHci.set(kPipeCardA, kCardMode, {card ? kCardEnabled : kCardDisabled});
    }

    // How long to listen or to pause between two polls, in units of 48 us
    Bytes total = config(kConfigDuration);
    int duration = total.size() == 2 ? total[0] | total[1] << 8 : 300;
    duration = std::clamp(duration, 100, 3000) * 1000 / 48;
    if (phases && !listen) phases |= kPhaseNoCard;
    mHci.set(kPipePolling, listen ? kPollEmulation : kPollPause,
             {static_cast<uint8_t>(duration >> 8), static_cast<uint8_t>(duration)});

    mHci.set(kPipeTarget, kPeerMode, {target ? kTargetModes : uint8_t(0)});
    mHci.set(kPipeInitiator, kPeerMode, {mPeerWanted ? kInitiatorModes : uint8_t(0)});
    mHci.set(kPipePolling, kPollTargetOff, {!target});
    mHci.set(kPipePolling, kPollPhases, {phases});
    if (phases) mHci.event(kPipeReaderA, kEventReaderStart);
    mPhases = phases;
    mPollingPaused = false;
    mState = State::kDiscovery;
    ALOGV("Discovery: phases %02x, card %d, initiator %d, target %d", phases, card, mPeerWanted,
          target);
}

void Nci::stopDiscovery() {
    cancelExchange();
    mHci.event(kPipeReaderA, kEventReaderEnd);
    mHci.set(kPipePolling, kPollPhases, {0});
    mHci.set(kPipeInitiator, kPeerMode, {0});
    mHci.set(kPipeTarget, kPeerMode, {0});
    mHci.set(kPipePolling, kPollTargetOff, {1});
    if (mHci.hasCardA()) mHci.set(kPipeCardA, kCardMode, {kCardDisabled});
    mState = State::kIdle;
}

/*
 * The chip goes on to poll when the time to listen is over, even with a reader
 * talking to the card: keep it from that as long as there is a field.
 */
void Nci::pausePolling(bool pause) {
    if (!mPhases || mPollingPaused == pause) return;
    if (mState != State::kDiscovery && mState != State::kListen) return;

    mPollingPaused = pause;
    mHci.set(kPipePolling, kPollPhases, {pause ? uint8_t(0) : mPhases});
    if (!pause) mHci.event(kPipeReaderA, kEventReaderStart);
}

// Leaves the tag and lets the chip go on with the discovery
void Nci::restartDiscovery() {
    cancelExchange();
    if (mRemote.mode < kModeListenA) mHci.event(mRemote.pipe, kEventReaderRelease, {1});
    mState = State::kDiscovery;
}

void Nci::deactivate(uint8_t type) {
    bool activated = mState == State::kPoll || mState == State::kListen;

    switch (type) {
        case kDeactivateSleep:
        case kDeactivateSleepAf:
            if (mState == State::kPoll) {
                cancelExchange();
                mState = State::kSleep;
            }
            break;
        case kDeactivateDiscovery:
            if (activated)
                restartDiscovery();
            else if (mState == State::kSleep)
                stopDiscovery();
            break;
        default:
            if (mState != State::kIdle) stopDiscovery();
            break;
    }
    if (activated) notifyDeactivated(type, kReasonRequest);
}

void Nci::linkLost() {
    mExchanging = false;
    restartDiscovery();
    notifyDeactivated(kDeactivateDiscovery, kReasonLinkLoss);
}

/*
 * Tags
 */

void Nci::handleMessage(const Message& message) {
    if (message.type == Message::kResponse) {
        if (mExchanging && message.pipe == mExchangePipe) exchanged(message);
        return;
    }
    if (message.type != Message::kEvent) return;

    switch (message.pipe) {
        case kPipeReaderA:
        case kPipeReaderB:
        case kPipeReaderF:
        case kPipeReaderV:
        case kPipeJewel:
            if (message.code == kEventDiscovered && mState == State::kDiscovery)
                discovered(message.pipe);
            break;
        case kPipeInitiator:
        case kPipeTarget:
            handlePeer(message);
            break;
        case kPipeCardA:
            handleCard(message);
            break;
        default:
            ALOGV("Event %02x on pipe %u", message.code, message.pipe);
            break;
    }
}

void Nci::discovered(uint8_t pipe) {
    Remote remote;
    Bytes activation;
    bool found = false;

    remote.pipe = pipe;
    switch (pipe) {
        case kPipeReaderA:
            found = readRemoteA(&remote);
            break;
        case kPipeReaderB:
            found = readRemoteB(&remote);
            break;
        case kPipeReaderF:
            found = readRemoteF(&remote);
            break;
        case kPipeReaderV:
            found = readRemoteV(&remote);
            break;
        case kPipeJewel:
            found = readRemoteJewel(&remote);
            break;
    }
    mRemote = std::move(remote);
    if (!found || !activate(&activation)) {
        ALOGW("Lost a tag on pipe %u", pipe);
        restartDiscovery();
        return;
    }
    mState = State::kPoll;
    notifyActivated(activation);
}

bool Nci::readRemoteA(Remote* remote) {
    Bytes sak, atqa;

    if (!mHci.get(kPipeReaderA, 0x02, &remote->id) || !mHci.get(kPipeReaderA, 0x03, &sak) ||
        !mHci.get(kPipeReaderA, 0x04, &atqa) || sak.size() != 1 || atqa.size() != 2)
        return false;

    remote->mode = kModePollA;
    remote->sak = sak[0];
    remote->rf = {atqa[0], atqa[1], static_cast<uint8_t>(remote->id.size())};
    append(&remote->rf, remote->id);
    append(&remote->rf, {1, remote->sak});

    if (mPeerWanted && (remote->sak & kSakNfcDep)) {
        remote->pipe = kPipeInitiator;
        remote->protocol = kProtocolNfcDep;
        remote->interface = kInterfaceNfcDep;
    } else if (remote->sak & kSakIsoDep) {
        remote->protocol = kProtocolIsoDep;
        remote->interface = kInterfaceIsoDep;
    } else if (isMifareClassic(remote->sak)) {
        remote->protocol = kProtocolMifare;
        remote->interface = kInterfaceMifare;
    } else {
        remote->protocol = kProtocolT2t;
        remote->interface = kInterfaceFrame;
    }
    return true;
}

bool Nci::readRemoteB(Remote* remote) {
    Bytes application;

    if (!mHci.get(kPipeReaderB, 0x03, &remote->id) || remote->id.size() != 4 ||
        !mHci.get(kPipeReaderB, 0x04, &application))
        return false;

    // The chip keeps the protocol info to itself: 256 bytes, ISO 14443-4
    application.resize(4);
    remote->mode = kModePollB;
    remote->protocol = kProtocolIsoDep;
    remote->interface = kInterfaceIsoDep;
    remote->rf = {11};
    append(&remote->rf, remote->id);
    append(&remote->rf, application);
    append(&remote->rf, {0x00, 0x81, 0x70});
    return true;
}

bool Nci::readRemoteF(Remote* remote) {
    Bytes pmm;

    if (!mHci.get(kPipeReaderF, 0x04, &remote->id) || remote->id.size() != 8 ||
        !mHci.get(kPipeReaderF, 0x05, &pmm) || pmm.size() != 8)
        return false;

    remote->mode = kModePollF;
    remote->rf = {1, 16};  // the chip does not tell the bit rate
    append(&remote->rf, remote->id);
    append(&remote->rf, pmm);
    if (mPeerWanted && remote->id[0] == 0x01 && remote->id[1] == 0xFE) {
        remote->pipe = kPipeInitiator;
        remote->protocol = kProtocolNfcDep;
        remote->interface = kInterfaceNfcDep;
    } else {
        remote->protocol = kProtocolT3t;
        remote->interface = kInterfaceFrame;
    }
    return true;
}

bool Nci::readRemoteV(Remote* remote) {
    // The flags, the DSFID and the UID
    if (!mHci.get(kPipeReaderV, 0x01, &remote->rf) || remote->rf.size() != 10) return false;

    remote->id.assign(remote->rf.begin() + 2, remote->rf.end());
    remote->mode = kModePollV;
    remote->protocol = kProtocolT5t;
    remote->interface = kInterfaceFrame;
    return true;
}

bool Nci::readRemoteJewel(Remote* remote) {
    // RID: the two header bytes and the UID
    if (mHci.command(kPipeJewel, kCmdJewel, {0x78, 0, 0, 0, 0, 0, 0}, &remote->id) ||
        remote->id.size() < 6)
        return false;

    remote->mode = kModePollA;
    remote->protocol = kProtocolT1t;
    remote->interface = kInterfaceFrame;
    remote->rf = {0x00, 0x0C, 0, 0, 2, remote->id[0], remote->id[1]};
    return true;
}

// Selects the tag for the protocol of mRemote
bool Nci::activate(Bytes* activation) {
    if (mRemote.protocol == kProtocolNfcDep) return activatePeer(activation);
    if (mRemote.interface != kInterfaceIsoDep) {
        return (mRemote.pipe != kPipeReaderA && mRemote.pipe != kPipeReaderF) ||
               mHci.command(mRemote.pipe, kCmdActivateId, mRemote.id) == 0;
    }

    if (mRemote.pipe == kPipeReaderB) {
        *activation = {1, 0};
        return mHci.command(kPipeReaderB, kCmdPresence) == 0;
    }

    if (mHci.command(kPipeReaderA, kCmdActivate)) return false;
    // The ATS from T0 on: 256 bytes, the waiting time, CID, and the historical bytes
    Bytes history, waiting;
    if (!mHci.get(kPipeReaderA, 0x05, &history) || !mHci.get(kPipeReaderA, 0x06, &waiting) ||
        waiting.size() != 1)
        return false;
    history.resize(std::min<size_t>(history.size(), 15));
    *activation = {static_cast<uint8_t>(3 + history.size()), 0x68, waiting[0], 0x02};
    append(activation, history);
    return true;
}

// Wakes up the tag that was put to sleep
void Nci::select(uint8_t protocol, uint8_t interface) {
    Bytes activation;
    bool ok = true;

    mRemote.protocol = protocol;
    mRemote.interface = interface;
    switch (mRemote.pipe) {
        case kPipeReaderA:
        case kPipeReaderB:
        case kPipeReaderF:
            ok = mHci.command(mRemote.pipe, kCmdActivateId, mRemote.id) == 0;
            break;
        case kPipeReaderV: {
            // An addressed read of a block, any answer will do
            Bytes read = {0x22, 0x20};
            append(&read, mRemote.id);
            read.push_back(0);
            ok = mHci.command(kPipeReaderV, kCmdRaw, read) == 0;
            break;
        }
        case kPipeJewel:
            ok = mHci.command(kPipeJewel, kCmdJewel, {0x78, 0, 0, 0, 0, 0, 0}) == 0;
            break;
    }
    if (ok && (interface == kInterfaceIsoDep || protocol == kProtocolNfcDep))
        ok = activate(&activation);
    if (!ok) {
        notify(kGroupCore, 0x07, {kStatusActivationFailed});
        return;
    }
    mState = State::kPoll;
    notifyActivated(activation);
}

void Nci::pollFelica(const Bytes& data) {
    // The system code, the request code and the slots as they are
    Bytes response;
    Bytes result = {kStatusFailed, 0};
    int status = mHci.command(kPipeReaderF, kCmdRaw,
                              {kTimeoutFelica, 0, 6, 0, data[0], data[1], data[2], data[3]},
                              &response);
    // The status, the length, the response code, IDm, PMm and what was asked for
    if (!status && response.size() >= 19 && response[0] == 0 && response[2] == 0x01) {
        result = {kStatusOk, 1, static_cast<uint8_t>(response.size() - 3)};
        result.insert(result.end(), response.begin() + 3, response.end());
    }
    notify(kGroupRf, 0x08, result);
}

/*
 * NFC-DEP
 */

// Joins an ATR from what the chip tells about it
bool Nci::activatePeer(Bytes* activation) {
    bool initiator = mRemote.pipe == kPipeInitiator;
    Bytes id, general, param;

    if (initiator && mRemote.mode != kModePollActiveF &&
        mHci.command(kPipeInitiator, kCmdDepActivate))
        return false;
    if (!mHci.get(mRemote.pipe, initiator ? kPeerNfcid3t : kPeerNfcid3i, &id) ||
        !mHci.get(mRemote.pipe, initiator ? kPeerAtrRes : kPeerAtrReq, &general) ||
        !mHci.get(mRemote.pipe, kPeerParam, &param) || param.size() != 1)
        return false;

    static constexpr size_t kPayloads[] = {64, 128, 192, 254};
    mRemote.maxPayload = kPayloads[param[0] >> 6] - 5;
    id.resize(10);
    general.resize(std::min<size_t>(general.size(), 47));

    Bytes atr = id;
    if (initiator)
        append(&atr, {0, 0, 0, 0x0E, static_cast<uint8_t>((param[0] >> 6) << 4 | 0x02)});
    else
        append(&atr, {0, 0, 0, static_cast<uint8_t>((param[0] >> 6) << 4 | 0x02)});
    append(&atr, general);
    *activation = {static_cast<uint8_t>(atr.size())};
    append(activation, atr);
    return true;
}

void Nci::handlePeer(const Message& message) {
    bool current = (mState == State::kPoll || mState == State::kListen) &&
                   mRemote.protocol == kProtocolNfcDep && mRemote.pipe == message.pipe;

    switch (message.code) {
        case kEventPeerActivated: {
            if (mState != State::kDiscovery) break;
            bool active = !message.data.empty() && message.data[0];
            Bytes activation;

            mRemote = Remote();
            mRemote.pipe = message.pipe;
            mRemote.protocol = kProtocolNfcDep;
            mRemote.interface = kInterfaceNfcDep;
            if (message.pipe == kPipeInitiator) {
                mRemote.mode = kModePollActiveF;
                mRemote.rf = {1, 16};
                mRemote.rf.resize(18);
            } else {
                mRemote.mode = active ? kModeListenActiveF : kModeListenF;
                mRemote.rf = {0};
            }
            if (!activatePeer(&activation)) {
                ALOGW("Lost a peer");
                restartDiscovery();
                break;
            }
            mState = message.pipe == kPipeInitiator ? State::kPoll : State::kListen;
            notifyActivated(activation);
            break;
        }
        case kEventPeerDeactivated:
            if (current) linkLost();
            break;
        case kEventPeerData:
            if (!current || message.data.size() < 2) break;
            if (message.data[0]) {
                mRxData.clear();
                notifyInterfaceError(kStatusTimeout);
                break;
            }
            mRxData.insert(mRxData.end(), message.data.begin() + 2, message.data.end());
            if (message.data[1]) break;  // more to come
            deliver(mRxData);
            mRxData.clear();
            break;
        case kEventPeerContinue:
            if (current && mExchanging) sendPeer();
            break;
    }
}

// Sends the next part of mTxData, the chip asks for each one after the first
void Nci::sendPeer() {
    size_t len = std::min(mTxData.size(), mRemote.maxPayload);
    Bytes part = {mTxData.size() > len};

    part.insert(part.end(), mTxData.begin(), mTxData.begin() + len);
    mTxData.erase(mTxData.begin(), mTxData.begin() + len);
    mExchanging = !mTxData.empty();
    mHci.event(mRemote.pipe, kEventPeerSend, part);
}

/*
 * Card emulation
 */

void Nci::handleCard(const Message& message) {
    bool current = mState == State::kListen && mRemote.pipe == kPipeCardA;

    switch (message.code) {
        case kEventCardFieldOn:
        case kEventCardFieldOff:
            pausePolling(message.code == kEventCardFieldOn);
            notify(kGroupRf, 0x07, {message.code == kEventCardFieldOn});
            break;
        case kEventCardActivated:
            if (mState != State::kDiscovery) break;
            mRemote = Remote();
            mRemote.pipe = kPipeCardA;
            mRemote.mode = kModeListenA;
            mRemote.protocol = kProtocolIsoDep;
            mRemote.interface = kInterfaceIsoDep;
            mState = State::kListen;
            notifyActivated({0x80});
            break;
        case kEventCardDeactivated:
            if (current) linkLost();
            break;
        case kEventCardData:
            // The last byte is the RF error
            if (!current || message.data.empty()) break;
            if (message.data.back()) {
                ALOGW("RF error %02x from the reader", message.data.back());
                break;
            }
            deliver(Bytes(message.data.begin(), message.data.end() - 1));
            break;
    }
}

/*
 * Data
 */

void Nci::handleData(const Bytes& packet) {
    if (mState != State::kPoll && mState != State::kListen) return;

    mTxData.insert(mTxData.end(), packet.begin() + 3, packet.end());
    if (!(packet[0] & 0x10)) {
        if (mRemote.protocol == kProtocolNfcDep) {
            sendPeer();
        } else {
            Bytes data = std::move(mTxData);
            mTxData.clear();
            exchange(std::move(data));
        }
    }
    notify(kGroupCore, 0x06, {1, 0, 1});  // CORE_CONN_CREDITS
}

void Nci::exchange(Bytes data) {
    if (mRemote.pipe == kPipeCardA) {
        mHci.event(kPipeCardA, kEventCardData, data);
        return;
    }
    if (mExchanging) cancelExchange();

    uint8_t code = kCmdRaw;
    Bytes command;
    if (mRemote.interface == kInterfaceIsoDep) {
        code = data.empty() ? kCmdPresence : kCmdExchange;
        if (!data.empty()) command = {kTimeoutIsoDep};
    } else if (mRemote.interface == kInterfaceMifare) {
        code = kCmdMifare;
    } else if (mRemote.pipe == kPipeJewel) {
        code = kCmdJewel;
    } else if (mRemote.pipe == kPipeReaderF) {
        command = {kTimeoutFelica, 0};
    } else if (mRemote.pipe == kPipeReaderA) {
        uint16_t crc = crcA(data, data.size());
        command = {kTimeoutRaw, 0};
        append(&data, {static_cast<uint8_t>(crc), static_cast<uint8_t>(crc >> 8)});
    }
    append(&command, data);
    mHci.send(mRemote.pipe, Message::kCommand, code, command);
    mExchanging = true;
    mExchangePipe = mRemote.pipe;
}

void Nci::exchanged(const Message& message) {
    Bytes data = message.data;
    bool ok = message.code == 0;

    mExchanging = false;
    if (mRemote.interface == kInterfaceMifare) {
        // Without data the status is the answer
        if (!ok || data.empty()) data = {static_cast<uint8_t>(ok ? kStatusOk : kStatusFailed)};
        deliver(data);
        return;
    }

    if (mRemote.interface == kInterfaceIsoDep) {
        if (!data.empty()) {
            ok &= data.back() == 0;
            data.pop_back();
        }
    } else if (mRemote.pipe == kPipeReaderF || mRemote.pipe == kPipeReaderA) {
        ok &= !data.empty() && data[0] == 0;
        if (ok) data.erase(data.begin());
        if (ok && mRemote.pipe == kPipeReaderA && data.size() > 2) {
            uint16_t crc = crcA(data, data.size() - 2);
            if (data[data.size() - 2] == (crc & 0xFF) && data.back() == crc >> 8)
                data.resize(data.size() - 2);
        }
    }
    if (!ok) {
        ALOGV("Exchange failed: %02x", message.code);
        notifyInterfaceError(kStatusTimeout);
        return;
    }
    // The stack takes a status off the end of these
    if (mRemote.protocol >= kProtocolT1t && mRemote.protocol <= kProtocolT3t)
        data.push_back(kStatusOk);
    deliver(data);
}

void Nci::cancelExchange() {
    if (mExchanging && mRemote.protocol != kProtocolNfcDep) mHci.drain(mExchangePipe);
    mExchanging = false;
    mTxData.clear();
    mRxData.clear();
}

void Nci::deliver(const Bytes& data) {
    size_t sent = 0;
    do {
        size_t len = std::min(data.size() - sent, kMaxNciPayload);
        bool more = sent + len < data.size();
        emit(more ? 0x10 : 0x00, 0, Bytes(data.begin() + sent, data.begin() + sent + len));
        sent += len;
    } while (sent < data.size());
}

}  // namespace pn544
