/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <functional>
#include <map>
#include <mutex>
#include <thread>

#include "hci.h"

namespace pn544 {

/*
 * An NCI 1.0 controller on top of the PN544, which only knows HCI. Everything
 * runs on one thread, that alone talks to the chip.
 */
class Nci {
  public:
    using EventCallback = std::function<void(uint8_t event, uint8_t status)>;
    using DataCallback = std::function<void(Bytes& packet)>;

    ~Nci() { stop(); }

    bool start(EventCallback event, DataCallback data);
    void stop();
    void write(const uint8_t* packet, size_t len);
    void powerCycle();

  private:
    enum class State { kIdle, kDiscovery, kPoll, kSleep, kListen };

    // A tag or a peer, or the reader in front of the card
    struct Remote {
        uint8_t pipe = 0;
        uint8_t mode = 0;
        uint8_t protocol = 0;
        uint8_t interface = 0;
        uint8_t sak = 0;
        Bytes id;
        Bytes rf;
        size_t maxPayload = 0;
    };

    void loop();
    void post(std::function<void()> task);
    bool runTasks();
    void openChip();

    void reply(uint8_t group, uint8_t opcode, const Bytes& data);
    void notify(uint8_t group, uint8_t opcode, const Bytes& data);
    void emit(uint8_t head, uint8_t opcode, const Bytes& data);
    void notifyInterfaceError(uint8_t status);
    void notifyDeactivated(uint8_t type, uint8_t reason);
    void notifyActivated(const Bytes& activation);

    void handlePacket(const Bytes& packet);
    void handleCore(uint8_t opcode, const Bytes& data);
    void handleRf(uint8_t opcode, const Bytes& data);
    void handleNfcee(uint8_t opcode, const Bytes& data);
    Bytes setConfig(const Bytes& data);
    Bytes getConfig(const Bytes& data);
    Bytes config(uint8_t id) const;

    void startDiscovery(const Bytes& data);
    void stopDiscovery();
    void restartDiscovery();
    void pausePolling(bool pause);
    void select(uint8_t protocol, uint8_t interface);
    void deactivate(uint8_t type);
    void pollFelica(const Bytes& data);

    void handleMessage(const Message& message);
    void handleCard(const Message& message);
    void handlePeer(const Message& message);
    void discovered(uint8_t pipe);
    bool readRemoteA(Remote* remote);
    bool readRemoteB(Remote* remote);
    bool readRemoteF(Remote* remote);
    bool readRemoteV(Remote* remote);
    bool readRemoteJewel(Remote* remote);
    bool activate(Bytes* activation);
    bool activatePeer(Bytes* activation);
    void linkLost();

    void handleData(const Bytes& packet);
    void exchange(Bytes data);
    void exchanged(const Message& message);
    void sendPeer();
    void deliver(const Bytes& data);
    void cancelExchange();

    Hci mHci;
    std::thread mThread;
    std::mutex mLock;
    std::deque<std::function<void()>> mTasks;
    int mWakeFd = -1;
    bool mStopping = false;
    bool mAlive = false;
    EventCallback mEvent;
    DataCallback mData;

    State mState = State::kIdle;
    Remote mRemote;
    std::map<uint8_t, Bytes> mConfig;
    bool mPeerWanted = false;
    uint8_t mPhases = 0;
    bool mPollingPaused = false;
    bool mExchanging = false;
    uint8_t mExchangePipe = 0;
    Bytes mTxData;
    Bytes mRxData;
};

}  // namespace pn544
