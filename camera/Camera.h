/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <hardware/camera3.h>

#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "Image.h"
#include "Pipeline.h"
#include "Properties.h"

class Camera {
  public:
    Camera(const Sensor& sensor, std::function<void()> closed);
    ~Camera();

    bool open(const hw_module_t* module, hw_device_t** device);

  private:
    struct Output {
        camera3_stream_buffer_t buffer;
        int width, height, format;
    };
    struct Request {
        uint32_t frame;
        CameraMetadata settings;
        std::vector<Output> outputs;
    };
    /* A JPEG takes too long to do it in between two pictures of the preview */
    struct Still {
        uint32_t frame;
        CameraMetadata settings;
        Output output;
        std::vector<uint8_t> i420;
        /* Of the same, a darker and a brighter one */
        std::vector<std::vector<uint8_t>> others;
        /* These are still to come */
        bool waiting = false;
    };

    static Camera* from(const camera3_device* device) {
        return static_cast<Camera*>(device->priv);
    }
    static int closeDevice(hw_device_t* device);
    static const camera3_device_ops_t kOps;

    int configure(camera3_stream_configuration_t* configuration);
    const camera_metadata_t* defaults(int type);
    int request(camera3_capture_request_t* request);
    int flush();

    void run();
    void encode();
    void process(Request* request);
    void processStill(Request* request);
    bool skip(Request* request);
    void prepareNext();
    bool takeStill(const Mode* mode, bool byHand, Pipeline::Frame* frame,
                   const std::vector<v4l2_ext_control>& next = {});
    bool wantsHdr(const CameraMetadata& settings) const;
    void setNext(const std::function<void()>& set);
    std::vector<v4l2_ext_control> exposureFrom(int exposure, int iso, int steps) const;
    void deliver(Request* request, const Pipeline::Frame& frame, Image* image,
                 const CameraMetadata& metadata, std::vector<camera3_stream_buffer_t> done = {},
                 bool hdr = false);
    bool isSingle(const Mode* mode) const {
        return mode && (mode == &mSensor.still || mode == &mSensor.raw.mode);
    }
    bool ensureStarted(const Mode* mode);
    void holdForStill(const CameraMetadata& settings);
    /* Nothing if the chip does all of it */
    const Grade* gradeOf(const CameraMetadata& settings);
    void applyLamp(const CameraMetadata& settings);
    bool isDark() const;
    bool wantsFlash(const CameraMetadata& settings) const;
    bool nextFrame(Pipeline::Frame* frame);
    void apply(const CameraMetadata& settings);
    void applyExposure(const CameraMetadata& settings);
    void applyWhiteBalance(const CameraMetadata& settings);
    void applyFocus(const CameraMetadata& settings);
    void updateExposure(int brightness);
    void holdExposure(int steps);
    void updateFocus(int brightness);
    void startFocus(uint8_t state);
    void readState();
    void waitFor(uint32_t frames);
    CameraMetadata result(const Request& request, int64_t timestamp);
    /* The part of the picture that is that part of the sensor, empty if there is none */
    Rect toPicture(const Rect& rect) const;
    Rect partOf(const CameraMetadata& settings, int width, int height) const;
    Rect region(const CameraMetadata& settings, uint32_t tag) const;

    void notifyShutter(uint32_t frame, int64_t timestamp);
    void notifyError(uint32_t frame, camera3_stream_t* stream, int error);
    void fail(Request* request);
    void finish(uint32_t frame, const camera_metadata_t* result,
                const std::vector<camera3_stream_buffer_t>& buffers);

    const Sensor mSensor;
    const std::function<void()> mClosed;
    camera3_device_t mDevice = {};
    const camera3_callback_ops_t* mCallbacks = nullptr;
    Pipeline mPipeline;
    CameraMetadata mDefaults[CAMERA3_TEMPLATE_COUNT];

    /* Of the framework, up to where the threads take over */
    CameraMetadata mLastSettings;

    std::mutex mLock;
    std::condition_variable mChanged;
    std::deque<Request> mRequests;
    std::deque<Still> mStills;
    bool mBusy = false;
    bool mEncoding = false;
    bool mExit = false;
    std::thread mThread;
    std::thread mEncoder;

    /* Only of the thread of the requests, or while it has nothing to do */
    const Mode* mMode = nullptr;
    const Mode* mRunning = nullptr;
    Image::Memory mMemory;
    uint32_t mSequence = 0;
    uint32_t mUsable = 0;
    unsigned int mFrames = 0;
    std::vector<std::pair<uint32_t, int32_t>> mApplied;
    /* When the chip began with the single picture that it takes now */
    int64_t mShot = 0;
    /* Until then the next raw picture is expected */
    int64_t mHoldUntil = 0;
    /* What the picture that is taken has, when the next is set already */
    int32_t mTakenExposure = 0, mTakenIso = 0;

    Grade mGrade;
    std::vector<float> mGradeKey;
    /* The last one by hand, in 100 us */
    int32_t mSet = 0;
    int32_t mExposure = 0, mIso = 0, mRed = 0, mBlue = 0, mLens = 0;
    /* The exposure is kept short enough for the rate */
    bool mSteady = false, mSteadyLocked = false, mHeld = false;
    float mHeldBrightness = 0;
    /* What the exposure is for, in the pixels of the picture */
    Rect mMeter = {};
    /* The next start goes on with what there was before a photo */
    bool mResume = false;
    /* The picture is taken with it */
    bool mFlash = false;
    bool mDark = false;
    int mHeldIso = 0, mHeldSteps = 0;
    unsigned int mHeldFrames = 0;
    uint8_t mFocusMode = ANDROID_CONTROL_AF_MODE_OFF;
    uint8_t mFocusState = ANDROID_CONTROL_AF_STATE_INACTIVE;
    bool mFocusLockWanted = false;
    v4l2_rect mFocusArea = {};
    int mFocusBrightness = -1;
    unsigned int mFocusChanged = 0;
    unsigned int mFocusFrames = 0;
};
