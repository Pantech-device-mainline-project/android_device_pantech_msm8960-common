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
 * The way of the pictures of one sensor through the camera subsystem of the
 * mainline kernel: sensor, CSIPHY, CSID, ISPIF and the raw dump interface of
 * the VFE. There is no camera daemon, the sensor takes its settings from here.
 */
class MmCamera {
  public:
    MmCamera(const std::string& sensor, int port) : mSensor(sensor), mPort(port) {}
    ~MmCamera();

    /* Whether there is a sensor of that name */
    static bool present(const std::string& sensor);

    bool open();
    void close();
    const std::string& name() const { return mSensor; }
    /* The node that the pictures come from */
    int video() const { return mVideo; }

    /* From the sensor to that node, the code is the one of the media bus */
    bool setPath(uint32_t width, uint32_t height, uint32_t code);

    bool setParm(uint32_t id, int32_t value);
    /* All of one cluster at once */
    bool setParm(std::vector<v4l2_ext_control> controls);
    bool setParm(uint32_t id, v4l2_rect rect);
    bool getParm(uint32_t id, int32_t* value);
    bool getParm(std::vector<v4l2_ext_control>* controls);

  private:
    struct Entity {
        media_entity_desc desc;
        std::string node;
    };

    static int openMedia(std::vector<media_entity_desc>* entities);
    const Entity* find(const std::string& name) const;
    bool link(const std::vector<std::string>& chain);
    bool setFormat(const std::string& name, uint32_t width, uint32_t height, uint32_t code);

    const std::string mSensor;
    const int mPort;

    std::vector<Entity> mEntities;
    int mMedia = -1;
    int mSensorFd = -1;
    int mVideo = -1;
};
