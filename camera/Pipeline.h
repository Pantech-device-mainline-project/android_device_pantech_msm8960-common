/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <linux/media.h>
#include <linux/v4l2-common.h>
#include <linux/videodev2.h>

#include <string>
#include <vector>

/*
 * The way of the pictures of one sensor through the camera subsystem: sensor,
 * CSIPHY, CSID, ISPIF and the raw dump interface of the VFE.
 */
class Pipeline {
  public:
    struct Frame {
        unsigned int index;
        uint32_t sequence;
        int64_t timestamp;
        const uint8_t* data;
        size_t size;
    };

    Pipeline(const std::string& sensor, int port) : mSensor(sensor), mPort(port) {}
    ~Pipeline();

    /* Whether there is a sensor of that name */
    static bool present(const std::string& sensor);

    bool open();
    void close();

    /*
     * The code is the one of the media bus, the format the one of V4L2. A chip
     * that takes single pictures sends the smaller ones of the preview in
     * between, those are left out.
     */
    bool start(uint32_t width, uint32_t height, uint32_t code, uint32_t format, bool single);
    void stop();
    bool streaming() const { return mStreaming; }
    uint32_t stride() const { return mStride; }

    /* The newest picture, older ones are given back */
    bool dequeue(Frame* frame, int timeoutMs);
    void queue(const Frame& frame);
    /* Gives back all that is there */
    void drop();

    bool set(uint32_t id, int32_t value);
    /* All of one cluster at once */
    bool set(std::vector<v4l2_ext_control> controls);
    bool set(uint32_t id, v4l2_rect rect);
    bool get(uint32_t id, int32_t* value);
    bool get(std::vector<v4l2_ext_control>* controls);

  private:
    struct Entity {
        media_entity_desc desc;
        std::string node;
    };
    struct Buffer {
        void* data;
        size_t size;
    };

    static int openMedia(std::vector<media_entity_desc>* entities);
    const Entity* find(const std::string& name) const;
    bool link(const std::vector<std::string>& chain);
    void mark(unsigned int index);
    bool isWhole(unsigned int index) const;
    bool setFormat(const std::string& name, uint32_t width, uint32_t height, uint32_t code);

    const std::string mSensor;
    const int mPort;

    std::vector<Entity> mEntities;
    int mMedia = -1;
    int mSensorFd = -1;
    int mVideo = -1;
    uint32_t mStride = 0;
    std::vector<Buffer> mBuffers;
    bool mStreaming = false;
    bool mSingle = false;
};
