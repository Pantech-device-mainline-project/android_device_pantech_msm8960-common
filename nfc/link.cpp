/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "pn544"

#include "link.h"

#include <errno.h>
#include <fcntl.h>
#include <log/log.h>
#include <poll.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace pn544 {

using std::chrono::milliseconds;

static constexpr const char* kDevice = "/dev/pn544";
static constexpr unsigned long kSetPower = _IOW(0xE9, 0x01, unsigned int);

static constexpr size_t kMaxFrame = 32;  // without the length byte
static constexpr size_t kMinFrame = 3;
static constexpr size_t kWindow = 4;
static constexpr int kMaxRetries = 10;
static constexpr milliseconds kAckDelay(2);
static constexpr milliseconds kResendDelay(300);

static constexpr uint8_t kFrameI = 0x80;
static constexpr uint8_t kFrameRr = 0xC0;
static constexpr uint8_t kFrameRej = 0xC8;
static constexpr uint8_t kFrameRnr = 0xD0;
static constexpr uint8_t kFrameUa = 0xE6;
static constexpr uint8_t kFrameRset = 0xF9;

static void trace(const char* direction, const uint8_t* frame, size_t len) {
    char text[3 * kMaxFrame + 4];
    for (size_t i = 0; i < len; i++) snprintf(text + 3 * i, 4, "%02x ", frame[i]);
    ALOGD("%s %s", direction, text);
}

static uint16_t crc16(const uint8_t* data, size_t len) {
    uint16_t crc = 0xFFFF;
    while (len--) {
        crc ^= *data++;
        for (int i = 0; i < 8; i++) crc = (crc >> 1) ^ ((crc & 1) ? 0x8408 : 0);
    }
    return ~crc;
}

bool Link::setPower(bool on) {
    if (ioctl(mFd, kSetPower, on ? 1UL : 0UL) == 0) return true;
    ALOGE("Cannot switch the power: %s", strerror(errno));
    return false;
}

bool Link::open() {
    close();
    mTrace = __android_log_is_loggable(ANDROID_LOG_VERBOSE, LOG_TAG, ANDROID_LOG_INFO);
    mFd = ::open(kDevice, O_RDWR | O_CLOEXEC);
    if (mFd < 0) {
        ALOGE("Cannot open %s: %s", kDevice, strerror(errno));
        return false;
    }
    if (setPower(false) && setPower(true) && connect()) return true;
    close();
    return false;
}

void Link::close() {
    if (mFd < 0) return;
    setPower(false);
    ::close(mFd);
    mFd = -1;
}

bool Link::connect() {
    mDead = mPeerBusy = mAckPending = false;
    mNs = mNr = 0;
    mRetries = 0;
    mTxQueue.clear();
    mUnacked.clear();
    mRxQueue.clear();

    for (int i = 0; i < 5; i++) {
        if (!writeFrame(kFrameRset, {kWindow, 0})) continue;
        pollfd fd = {mFd, POLLIN, 0};
        while (poll(&fd, 1, 100) > 0) {
            Bytes frame;
            if (!readFrame(&frame)) break;
            if (frame[0] == kFrameUa) return true;
            if (frame[0] == kFrameRset) return writeFrame(kFrameUa, {});
        }
    }
    ALOGE("No answer from the chip");
    return false;
}

bool Link::writeFrame(uint8_t control, const Bytes& data) {
    uint8_t frame[kMaxFrame + 1];
    size_t len = 0;

    frame[len++] = data.size() + 3;
    frame[len++] = control;
    for (uint8_t b : data) frame[len++] = b;
    uint16_t crc = crc16(frame, len);
    frame[len++] = crc & 0xFF;
    frame[len++] = crc >> 8;

    if (mTrace) trace(">", frame, len);

    // In standby the chip does not answer the first write, which wakes it up
    for (int i = 0; i < 5; i++) {
        if (write(mFd, frame, len) == static_cast<ssize_t>(len)) return true;
        usleep(5000);
    }
    ALOGE("Cannot write a frame: %s", strerror(errno));
    return false;
}

// Returns the control byte and the data of the next frame
bool Link::readFrame(Bytes* frame) {
    uint8_t buf[kMaxFrame + 1];

    if (read(mFd, buf, 1) != 1) return false;
    size_t len = buf[0];
    if (len >= kMinFrame && len <= kMaxFrame &&
        read(mFd, buf + 1, len) == static_cast<ssize_t>(len)) {
        if (mTrace) trace("<", buf, len + 1);
        uint16_t crc = crc16(buf, len - 1);
        if (buf[len - 1] == (crc & 0xFF) && buf[len] == (crc >> 8)) {
            frame->assign(buf + 1, buf + len - 1);
            return true;
        }
    }
    ALOGW("Bad frame, length %zu", len);

    // Read the rest of it, so that the next read starts with a frame
    pollfd fd = {mFd, POLLIN, 0};
    if (poll(&fd, 1, 0) > 0 && read(mFd, buf, kMaxFrame) < 0) ALOGW("Cannot flush the bus");
    return false;
}

// The chip has everything before nr
void Link::acknowledge(uint8_t nr) {
    uint8_t oldest = (mNs - mUnacked.size()) & 7;
    size_t count = (nr - oldest) & 7;

    if (count == 0 || count > mUnacked.size()) return;
    mUnacked.erase(mUnacked.begin(), mUnacked.begin() + count);
    mRetries = 0;
    mResendDue = Clock::now() + kResendDelay;
}

void Link::requeue() {
    mNs = (mNs - mUnacked.size()) & 7;
    mTxQueue.insert(mTxQueue.begin(), mUnacked.begin(), mUnacked.end());
    mUnacked.clear();
}

void Link::handleFrame(const Bytes& frame) {
    uint8_t control = frame[0];
    uint8_t nr = control & 7;

    if ((control & 0xC0) == kFrameI) {
        acknowledge(nr);
        if (((control >> 3) & 7) != mNr) {
            mDead |= !writeFrame(kFrameRej | mNr, {});
            return;
        }
        mNr = (mNr + 1) & 7;
        if (!mAckPending) mAckDue = Clock::now() + kAckDelay;
        mAckPending = true;
        if (frame.size() > 1) mRxQueue.emplace_back(frame.begin() + 1, frame.end());
        return;
    }

    switch (control & 0xF8) {
        case kFrameRr:
            acknowledge(nr);
            mPeerBusy = false;
            break;
        case kFrameRnr:
            acknowledge(nr);
            mPeerBusy = true;
            break;
        case kFrameRej:
            acknowledge(nr);
            requeue();
            break;
        default:
            if (control == kFrameRset) {
                ALOGE("The chip has reset the link");
                mDead = true;
            }
            break;
    }
}

bool Link::flush() {
    while (!mTxQueue.empty() && mUnacked.size() < kWindow && !mPeerBusy) {
        if (!writeFrame(kFrameI | (mNs << 3) | mNr, mTxQueue.front())) return false;
        mAckPending = false;
        if (mUnacked.empty()) mResendDue = Clock::now() + kResendDelay;
        mUnacked.push_back(std::move(mTxQueue.front()));
        mTxQueue.pop_front();
        mNs = (mNs + 1) & 7;
    }
    return true;
}

Link::Result Link::run(int wakeFd, Clock::time_point until, Bytes* packet) {
    while (!mDead) {
        if (!mRxQueue.empty()) {
            *packet = std::move(mRxQueue.front());
            mRxQueue.pop_front();
            return Result::kPacket;
        }
        if (!flush()) break;

        Clock::time_point now = Clock::now();
        if (mAckPending && now >= mAckDue) {
            if (!writeFrame(kFrameRr | mNr, {})) break;
            mAckPending = false;
        }
        if (!mUnacked.empty() && now >= mResendDue) {
            if (++mRetries > kMaxRetries) break;
            requeue();
            continue;
        }
        if (now >= until) return Result::kTimeout;

        Clock::time_point next = until;
        if (mAckPending) next = std::min(next, mAckDue);
        if (!mUnacked.empty()) next = std::min(next, mResendDue);
        int timeout = -1;
        if (next != Clock::time_point::max())
            timeout = std::chrono::ceil<milliseconds>(next - now).count();

        pollfd fds[] = {{mFd, POLLIN, 0}, {wakeFd, POLLIN, 0}};
        if (poll(fds, wakeFd < 0 ? 1 : 2, timeout) < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (fds[0].revents & POLLIN) {
            Bytes frame;
            if (readFrame(&frame)) handleFrame(frame);
        } else if (fds[0].revents) {
            break;
        } else if (wakeFd >= 0 && fds[1].revents) {
            return Result::kWake;
        }
    }
    if (!mDead) ALOGE("The link to the chip is dead");
    mDead = true;
    return Result::kDead;
}

}  // namespace pn544
