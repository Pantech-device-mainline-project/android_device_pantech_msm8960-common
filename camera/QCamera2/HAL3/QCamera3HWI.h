/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <CameraMetadata.h>
#include <hardware/camera3.h>
#include <linux/videodev2.h>

#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "QCamera3Channel.h"
#include "QCamera3Stream.h"
#include "QCameraImage.h"
#include "cam_types.h"
#include "mm_camera.h"

class QCamera3HardwareInterface {
  public:
    using CameraMetadata = android::hardware::camera::common::V1_0::helper::CameraMetadata;

    /* The function is called when it is closed, it is gone by then */
    QCamera3HardwareInterface(const cam_capability_t& capability, std::function<void()> closed);
    ~QCamera3HardwareInterface();

    static CameraMetadata initStaticMetadata(const cam_capability_t& capability);
    static CameraMetadata translateCapabilityToMetadata(const cam_capability_t& capability,
                                                        int type);

    bool openCamera(const hw_module_t* module, hw_device_t** device);

  private:
    struct Output {
        camera3_stream_buffer_t buffer;
        QCamera3Channel* channel;
    };
    struct PendingRequest {
        uint32_t frame;
        CameraMetadata settings;
        std::vector<Output> outputs;
    };

    static camera3_device_ops_t mCameraOps;
    static int initialize(const camera3_device* device, const camera3_callback_ops_t* callback_ops);
    static int configure_streams(const camera3_device* device,
                                 camera3_stream_configuration_t* stream_list);
    static const camera_metadata_t* construct_default_request_settings(const camera3_device* device,
                                                                       int type);
    static int process_capture_request(const camera3_device* device,
                                       camera3_capture_request_t* request);
    static int flush(const camera3_device* device);
    static int close_camera_device(hw_device_t* device);

    /* QCamera3HWI.cpp: the streams and the requests */
    int configureStreams(camera3_stream_configuration_t* streamList);
    const camera_metadata_t* defaultRequestSettings(int type);
    int processCaptureRequest(camera3_capture_request_t* request);
    int flush();
    void waitIdle();
    std::unique_ptr<QCamera3Channel> createChannel(const camera3_stream_t* stream);

    void requestThread();
    void handleRequest(PendingRequest* request);
    void handleStillRequest(PendingRequest* request);
    bool skip(PendingRequest* request);
    void prepareNext();
    static bool hasRaw(const PendingRequest& request);
    bool canBurst(const PendingRequest& request) const;
    bool startsBurst(const PendingRequest& request);
    void setNext(const std::function<void()>& set);
    bool isSingle(const cam_mode_t* mode) const {
        return mode && (mode == &mCapability.still || mode == &mCapability.raw.mode);
    }
    bool ensureStarted(const cam_mode_t* mode);
    bool nextFrame(QCamera3Stream::Frame* frame);
    void waitFor(uint32_t frames);
    void useNext();
    bool takeStill(const cam_mode_t* mode, bool byHand, QCamera3Stream::Frame* frame,
                   const std::vector<v4l2_ext_control>& next = {});
    bool wantsHdr(const CameraMetadata& settings) const;
    void fillBuffers(PendingRequest* request, const QCamera3Stream::Frame& frame,
                     QCameraImage* image, const CameraMetadata& metadata,
                     std::vector<camera3_stream_buffer_t> done = {}, bool hdr = false);
    cam_rect_t partOf(const CameraMetadata& settings, int width, int height) const;

    CameraMetadata translateFromHalMetadata(const PendingRequest& request, int64_t timestamp);
    void notifyShutter(uint32_t frame, int64_t timestamp);
    void notifyError(uint32_t frame, camera3_stream_t* stream, int error);
    void sendRequestError(PendingRequest* request);
    void sendCaptureResult(uint32_t frame, const camera_metadata_t* result,
                           const std::vector<camera3_stream_buffer_t>& buffers);

    /* QCamera3HWIMetadata.cpp */
    static bool supported(const cam_capability_t& capability, int format, int width, int height);
    /* Whether that only comes from the mode for photos */
    static bool isStill(const cam_capability_t& capability, int width, int height);

    /* QCamera3HWI3A.cpp: what the settings are for the sensor */
    void setFrameParameters(const CameraMetadata& settings);
    void applyExposure(const CameraMetadata& settings, bool burst = false);
    void applyWhiteBalance(const CameraMetadata& settings);
    void applyBurst(const CameraMetadata& settings);
    void updateBurst(int brightness);
    void applyFocus(const CameraMetadata& settings);
    void applyLamp(const CameraMetadata& settings);
    std::vector<v4l2_ext_control> exposureOf(int32_t time, int32_t iso, int32_t fine) const;
    std::vector<v4l2_ext_control> exposureFrom(int exposure, int iso, int fine,
                                              int steps) const;
    void holdForStill(const CameraMetadata& settings);
    void updateExposure(int brightness);
    void holdExposure(int longer);
    void splitExposure();
    void updateFocus(int brightness, float sharpness);
    void endFocus(bool focused, int brightness, float sharpness);
    cam_rect_t focusPart() const;
    bool canScan() const { return mCapability.processor && !mBurst; }
    void moveLens(int32_t position);
    void startScan();
    bool updateScan(float sharpness, bool* focused);
    void startFocus(uint8_t state);
    bool isFocusing() const;
    void readState();
    bool isDark() const;
    bool wantsFlash(const CameraMetadata& settings) const;
    /* Nothing if the chip does all of it */
    const QCameraGrade* gradeOf(const CameraMetadata& settings);
    /* The part of the picture that is that part of the sensor, empty if there is none */
    cam_rect_t toPicture(const cam_rect_t& rect) const;
    cam_rect_t region(const CameraMetadata& settings, uint32_t tag) const;

    const cam_capability_t mCapability;
    const std::function<void()> mClosed;
    camera3_device_t mCameraDevice = {};
    const camera3_callback_ops_t* mCallbackOps = nullptr;
    MmCamera mCameraHandle;
    QCamera3Stream mStream;
    CameraMetadata mDefaultMetadata[CAMERA3_TEMPLATE_COUNT];

    /* Of the framework, up to where the threads take over */
    CameraMetadata mLastSettings;
    /* One for each stream, they only change while there is nothing to do */
    std::vector<std::unique_ptr<QCamera3Channel>> mChannels;

    std::mutex mLock;
    std::condition_variable mChanged;
    std::deque<PendingRequest> mPendingRequests;
    bool mBusy = false;
    bool mExit = false;
    std::thread mThread;

    /* Only of the thread of the requests, or while it has nothing to do */
    const cam_mode_t* mMode = nullptr;
    const cam_mode_t* mRunning = nullptr;
    QCameraImage::Memory mMemory;
    uint32_t mSequence = 0;
    uint32_t mUsable = 0;
    uint32_t mWait = 0;
    int64_t mSetTime = 0;
    unsigned int mFrames = 0;
    std::vector<std::pair<uint32_t, int32_t>> mApplied;
    /* When the chip began with the single picture that it takes now */
    int64_t mShot = 0;
    /* Until then the next raw picture is expected */
    int64_t mHoldUntil = 0;
    /* The chip sends large pictures without a pause, raw ones all with these settings */
    bool mBurst = false;
    /* The others still have the exposure of the preview */
    bool mBurstHeld = false;
    int mBurstBrightness = 0;
    unsigned int mBurstChanged = 0;
    CameraMetadata mBurstSettings;
    unsigned int mBurstFrames = 0;
    /* What the picture that is taken has, when the next is set already */
    int32_t mTakenExposure = 0, mTakenIso = 0, mTakenIsoFine = 0;

    QCameraGrade::Tables mGradeTables;
    QCameraGrade mGrade;
    std::vector<float> mGradeKey;
    /* The last one by hand, in 100 us */
    int32_t mSet = 0;
    int32_t mExposure = 0, mIso = 0, mIsoFine = 0, mRed = 0, mBlue = 0, mLens = 0;
    /* The exposure is automatic, but not the one of the chip. It starts with that */
    bool mSteady = false, mSteadyLocked = false, mHeld = false, mHeldMoving = false;
    /* The longest one for the rate */
    int32_t mSteadyLimit = 0;
    /* As a whole, in hundredths of a stop over ISO 100 at kExposureSteady */
    float mHeldTotal = 0, mHeldStart = 0;
    /* The ones of the last pictures, as it takes some until there is a new one */
    float mHeldPast[8] = {};
    /* What is made of it: the time in 100 us, and hundredths of a stop over ISO 100 */
    int32_t mHeldTime = 0, mHeldGain = 0;
    /* How bright it was with the chip */
    float mHeldBrightness = 0;
    int mLastBrightness = 0;
    int mCalm = 0;
    int64_t mFrameTime = 0;
    /* What the exposure is for, in the pixels of the picture */
    cam_rect_t mMeter = {};
    /* The next start goes on with what there was before a photo */
    bool mResume = false;
    /* The picture is taken with it */
    bool mFlash = false;
    bool mLamp = false;
    bool mDark = false;
    int mHeldSteps = 0;
    /* It was not set while the chip focused, or that is lost */
    bool mHeldRenew = false;
    /* Somebody asked for another one and waits for it */
    bool mHeldQuick = false;
    uint8_t mFocusMode = ANDROID_CONTROL_AF_MODE_OFF;
    uint8_t mFocusState = ANDROID_CONTROL_AF_STATE_INACTIVE;
    bool mFocusLockWanted = false;
    /*
     * The chip ignores the exposure while it focuses, so the preview does that here:
     * once through all of it, and then slowly where it was the best
     */
    enum class Scan { kNone, kCoarse, kFine, kArrive };
    Scan mScan = Scan::kNone;
    int mScanStep = 0, mScanEnd = 0, mScanStart = 0;
    /* One position for every picture, and what the pictures were like */
    std::vector<int32_t> mScanSent;
    std::vector<std::pair<int32_t, float>> mScanSeen;
    size_t mScanSkip = 0;
    bool mScanFound = false;
    float mFocusSharpness = 0;
    v4l2_rect mFocusArea = {};
    int mFocusBrightness = -1;
    float mFocusLight = 0;
    /* The next picture has another one that is not from the scene */
    bool mFocusRenew = false;
    unsigned int mFocusChanged = 0;
    unsigned int mFocusFrames = 0;
};
