/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include "link.h"

namespace pn544 {

// The pipes in the order they are created, which gives them their numbers
enum Pipe : uint8_t {
    kPipeAdmin = 1,
    kPipeIdentity,
    kPipeSystem,
    kPipePolling,
    kPipeReaderA,
    kPipeReaderB,
    kPipeReaderF,
    kPipeJewel,
    kPipeReaderV,
    kPipeInitiator,
    kPipeTarget,
    kPipeWi,
    kPipeSwp,
    kPipeCardA,
    kPipeEnd,
};

enum Command : uint8_t {
    kCmdSet = 0x01,
    kCmdGet = 0x02,
    kCmdOpen = 0x03,
    kCmdExchange = 0x10,
    kCmdActivate = 0x12,
    kCmdDepActivate = 0x13,
    kCmdRaw = 0x20,
    kCmdMifare = 0x21,
    kCmdJewel = 0x23,
    kCmdPresence = 0x30,
    kCmdActivateId = 0x32,
    kCmdRead = 0x3E,
    kCmdWrite = 0x3F,
};

struct Message {
    enum Type : uint8_t { kCommand, kEvent, kResponse };

    uint8_t pipe;
    uint8_t type;
    uint8_t code;
    Bytes data;
};

class Hci {
  public:
    static constexpr int kFailed = -1;

    bool open();
    void close() { mLink.close(); }

    // Whether the chip lets the host be a card
    bool hasCardA() const { return mCardA; }

    void send(uint8_t pipe, uint8_t type, uint8_t code, const Bytes& data = {});
    void event(uint8_t pipe, uint8_t code, const Bytes& data = {}) {
        send(pipe, Message::kEvent, code, data);
    }

    // Sends a command and waits for its response: 0, an HCI error or kFailed
    int command(uint8_t pipe, uint8_t code, const Bytes& data = {}, Bytes* response = nullptr);
    bool set(uint8_t pipe, uint8_t reg, Bytes value);
    bool get(uint8_t pipe, uint8_t reg, Bytes* value);

    // The next message that is not the response to command()
    Link::Result receive(int wakeFd, Clock::time_point until, Message* message);

    // Drops the response of a command nobody waits for anymore
    void drain(uint8_t pipe);

  private:
    bool openSession();
    bool createSession();
    bool releaseCardA();
    bool configure();
    bool readSetting(uint16_t address, Bytes* value);
    bool writeSetting(uint16_t address, uint8_t value);
    Link::Result next(int wakeFd, Clock::time_point until, Message* message);
    bool waitResponse(uint8_t pipe, Clock::time_point until, Message* message);

    Link mLink;
    bool mCardA = false;
    Bytes mPartial;
    std::deque<Message> mPending;
};

}  // namespace pn544
