/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <chrono>
#include <cstdint>
#include <deque>
#include <vector>

namespace pn544 {

using Bytes = std::vector<uint8_t>;
using Clock = std::chrono::steady_clock;

/*
 * The SHDLC link to the chip behind /dev/pn544. A frame on the bus is a length
 * byte, a control byte, up to 29 bytes of an HCP packet and a CRC.
 */
class Link {
  public:
    enum class Result { kPacket, kWake, kTimeout, kDead };

    ~Link() { close(); }

    bool open();
    void close();

    // The chip no longer answers
    void fail() { mDead = true; }

    void send(Bytes packet) { mTxQueue.push_back(std::move(packet)); }

    // Runs the link until a packet came in, wakeFd is readable or the time is over
    Result run(int wakeFd, Clock::time_point until, Bytes* packet);

  private:
    bool connect();
    bool setPower(bool on);
    bool writeFrame(uint8_t control, const Bytes& data);
    bool readFrame(Bytes* frame);
    void handleFrame(const Bytes& frame);
    void acknowledge(uint8_t nr);
    void requeue();
    bool flush();

    int mFd = -1;
    bool mTrace = false;  // setprop log.tag.pn544 VERBOSE
    bool mDead = false;
    bool mPeerBusy = false;
    uint8_t mNs = 0;
    uint8_t mNr = 0;
    int mRetries = 0;
    bool mAckPending = false;
    Clock::time_point mAckDue;
    Clock::time_point mResendDue;
    std::deque<Bytes> mTxQueue;
    std::deque<Bytes> mUnacked;
    std::deque<Bytes> mRxQueue;
};

}  // namespace pn544
