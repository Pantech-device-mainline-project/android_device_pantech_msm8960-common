/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <CameraMetadata.h>
#include <hardware/camera3.h>

#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

/*
 * Makes the JPEG pictures, and merges the ones of HDR before that. This takes too
 * long to do it in between two pictures of the preview.
 */
class QCamera3PostProcessor {
  public:
    using CameraMetadata = android::hardware::camera::common::V1_0::helper::CameraMetadata;
    using Done = std::function<void(uint32_t frame, camera3_stream_buffer_t buffer, bool ok)>;

    struct Job {
        uint32_t frame;
        CameraMetadata settings;
        camera3_stream_buffer_t buffer;
        int width, height;
        std::vector<uint8_t> i420;
        /* Of the same, a darker and a brighter one */
        std::vector<std::vector<uint8_t>> others;
        /* These are still to come */
        bool waiting = false;
    };

    explicit QCamera3PostProcessor(Done done);
    ~QCamera3PostProcessor();

    void processData(Job job);
    /* The others of a job that waits for them, none if that did not work */
    void processHdrData(uint32_t frame, std::vector<std::vector<uint8_t>> others);
    void waitIdle();

  private:
    void dataProcessRoutine();

    const Done mDone;
    std::mutex mLock;
    std::condition_variable mChanged;
    std::deque<Job> mJobs;
    bool mBusy = false;
    bool mExit = false;
    std::thread mThread;
};
