/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "QCamera3HWI"

#include "QCamera3HWI.h"

#include <errno.h>
#include <linux/media-bus-format.h>
#include <log/log.h>
#include <math.h>
#include <string.h>
#include <sync/sync.h>
#include <system/graphics.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>

#include "QCamera3HALHeader.h"

camera3_device_ops_t QCamera3HardwareInterface::mCameraOps = {
        .initialize = QCamera3HardwareInterface::initialize,
        .configure_streams = QCamera3HardwareInterface::configure_streams,
        .register_stream_buffers = nullptr,
        .construct_default_request_settings =
                QCamera3HardwareInterface::construct_default_request_settings,
        .process_capture_request = QCamera3HardwareInterface::process_capture_request,
        .get_metadata_vendor_tag_ops = nullptr,
        .dump = [](const camera3_device*, int) {},
        .flush = QCamera3HardwareInterface::flush,
        .reserved = {},
};

static QCamera3HardwareInterface* from(const camera3_device* device) {
    return static_cast<QCamera3HardwareInterface*>(device->priv);
}

int QCamera3HardwareInterface::initialize(const camera3_device* device,
                                          const camera3_callback_ops_t* callback_ops) {
    from(device)->mCallbackOps = callback_ops;

    return 0;
}

int QCamera3HardwareInterface::configure_streams(const camera3_device* device,
                                                 camera3_stream_configuration_t* stream_list) {
    return from(device)->configureStreams(stream_list);
}

const camera_metadata_t* QCamera3HardwareInterface::construct_default_request_settings(
        const camera3_device* device, int type) {
    return from(device)->defaultRequestSettings(type);
}

int QCamera3HardwareInterface::process_capture_request(const camera3_device* device,
                                                       camera3_capture_request_t* request) {
    return from(device)->processCaptureRequest(request);
}

int QCamera3HardwareInterface::flush(const camera3_device* device) {
    return from(device)->flush();
}

int QCamera3HardwareInterface::close_camera_device(hw_device_t* device) {
    QCamera3HardwareInterface* hw = from(reinterpret_cast<camera3_device*>(device));

    hw->flush();
    auto closed = hw->mClosed;
    delete hw;
    closed();

    return 0;
}

QCamera3HardwareInterface::QCamera3HardwareInterface(const cam_capability_t& capability,
                                                     std::function<void()> closed)
    : mCapability(capability),
      mClosed(std::move(closed)),
      mCameraHandle(capability.name, capability.port),
      mStream(&mCameraHandle) {}

QCamera3HardwareInterface::~QCamera3HardwareInterface() {
    {
        std::lock_guard lock(mLock);
        mExit = true;
    }
    mChanged.notify_all();
    if (mThread.joinable()) mThread.join();
    /* What they still have to do is done before that */
    mChannels.clear();
}

bool QCamera3HardwareInterface::openCamera(const hw_module_t* module, hw_device_t** device) {
    if (!mCameraHandle.open()) return false;

    mCameraDevice.common.tag = HARDWARE_DEVICE_TAG;
    mCameraDevice.common.version = CAMERA_DEVICE_API_VERSION_3_4;
    mCameraDevice.common.module = const_cast<hw_module_t*>(module);
    mCameraDevice.common.close = close_camera_device;
    mCameraDevice.ops = &mCameraOps;
    mCameraDevice.priv = this;
    *device = &mCameraDevice.common;

    mThread = std::thread(&QCamera3HardwareInterface::requestThread, this);

    return true;
}

const camera_metadata_t* QCamera3HardwareInterface::defaultRequestSettings(int type) {
    if (type <= 0 || type >= CAMERA3_TEMPLATE_COUNT) return nullptr;
    if (mDefaultMetadata[type].isEmpty())
        mDefaultMetadata[type] = translateCapabilityToMetadata(mCapability, type);
    if (mDefaultMetadata[type].isEmpty()) return nullptr;

    /* It stays where it is as long as the camera is open */
    const camera_metadata_t* metadata = mDefaultMetadata[type].getAndLock();
    mDefaultMetadata[type].unlock(metadata);

    return metadata;
}

/* Until there is nothing left to do, the JPEG pictures come last */
void QCamera3HardwareInterface::waitIdle() {
    {
        std::unique_lock lock(mLock);
        mChanged.wait(lock, [&] { return mPendingRequests.empty() && !mBusy; });
    }
    for (auto& channel : mChannels) channel->waitIdle();
}

int QCamera3HardwareInterface::configureStreams(camera3_stream_configuration_t* streamList) {
    const cam_mode_t& small = mCapability.modes.front();
    bool large = false;

    if (!streamList || !streamList->num_streams || !streamList->streams) return -EINVAL;
    if (streamList->operation_mode != CAMERA3_STREAM_CONFIGURATION_NORMAL_MODE) return -EINVAL;

    for (uint32_t i = 0; i < streamList->num_streams; i++) {
        camera3_stream_t* stream = streamList->streams[i];

        if (stream->stream_type != CAMERA3_STREAM_OUTPUT ||
            stream->rotation != CAMERA3_STREAM_ROTATION_0 ||
            !supported(mCapability, stream->format, stream->width, stream->height)) {
            ALOGE("No stream of type %d, format 0x%x, %ux%u", stream->stream_type, stream->format,
                  stream->width, stream->height);
            return -EINVAL;
        }
        stream->max_buffers = kMaxRequests;
        stream->usage |= GRALLOC_USAGE_SW_WRITE_OFTEN | GRALLOC_USAGE_HW_CAMERA_WRITE;
        stream->data_space = stream->format == HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED
                                     ? HAL_DATASPACE_V0_BT601_625
                                     : HAL_DATASPACE_V0_JFIF;
        if (isRaw(stream->format)) {
            stream->data_space = HAL_DATASPACE_ARBITRARY;
            continue;
        }
        if (isStill(mCapability, stream->width, stream->height)) continue;
        large |= stream->width > static_cast<uint32_t>(small.width) ||
                 stream->height > static_cast<uint32_t>(small.height);
    }

    waitIdle();
    mMode = large ? &mCapability.modes.back() : &small;
    mLastSettings.clear();
    mChannels.clear();
    for (uint32_t i = 0; i < streamList->num_streams; i++) {
        camera3_stream_t* stream = streamList->streams[i];

        mChannels.push_back(createChannel(stream));
        stream->priv = mChannels.back().get();
    }

    return 0;
}

std::unique_ptr<QCamera3Channel> QCamera3HardwareInterface::createChannel(
        const camera3_stream_t* stream) {
    if (isRaw(stream->format)) return std::make_unique<QCamera3RawChannel>(stream, mCapability);
    if (stream->format != HAL_PIXEL_FORMAT_BLOB)
        return std::make_unique<QCamera3RegularChannel>(stream);

    return std::make_unique<QCamera3PicChannel>(
            stream, [this](uint32_t frame, camera3_stream_buffer_t buffer, bool ok) {
                buffer.status = ok ? CAMERA3_BUFFER_STATUS_OK : CAMERA3_BUFFER_STATUS_ERROR;
                if (!ok) notifyError(frame, buffer.stream, CAMERA3_MSG_ERROR_BUFFER);
                sendCaptureResult(frame, nullptr, {buffer});
            });
}

int QCamera3HardwareInterface::processCaptureRequest(camera3_capture_request_t* request) {
    PendingRequest next;

    if (!request || request->input_buffer || !request->num_output_buffers || !mMode) return -EINVAL;

    if (request->settings) mLastSettings = request->settings;
    if (mLastSettings.isEmpty()) {
        ALOGE("No settings with the first request");
        return -EINVAL;
    }

    next.frame = request->frame_number;
    next.settings = mLastSettings;
    for (uint32_t i = 0; i < request->num_output_buffers; i++) {
        const camera3_stream_buffer_t& buffer = request->output_buffers[i];

        next.outputs.push_back({buffer, static_cast<QCamera3Channel*>(buffer.stream->priv)});
    }

    std::unique_lock lock(mLock);
    mChanged.wait(lock, [&] { return mPendingRequests.size() < kMaxRequests - 1; });
    mPendingRequests.push_back(std::move(next));
    mChanged.notify_all();

    return 0;
}

int QCamera3HardwareInterface::flush() {
    std::deque<PendingRequest> requests;

    {
        std::lock_guard lock(mLock);
        requests.swap(mPendingRequests);
    }
    mChanged.notify_all();
    for (auto& request : requests) sendRequestError(&request);
    waitIdle();

    return 0;
}

void QCamera3HardwareInterface::requestThread() {
    std::unique_lock lock(mLock);

    while (true) {
        mChanged.wait(lock, [&] { return mExit || !mPendingRequests.empty(); });
        if (mExit) break;

        PendingRequest request = std::move(mPendingRequests.front());
        mPendingRequests.pop_front();
        mBusy = true;
        mChanged.notify_all();
        lock.unlock();
        handleRequest(&request);
        lock.lock();
        mBusy = false;
        mChanged.notify_all();
    }
    lock.unlock();
    if (mCapability.flash) mCameraHandle.setParm(V4L2_CID_FLASH_LED_MODE, V4L2_FLASH_LED_MODE_NONE);
    mStream.stop();
    mCameraHandle.close();
}

bool QCamera3HardwareInterface::ensureStarted(const cam_mode_t* mode) {
    bool still = isSingle(mode), raw = mode == &mCapability.raw.mode;

    if (mRunning == mode && mStream.streaming()) {
        /* It goes over to that after the picture that it takes now */
        if (mBurst && !mBurstFrames) mCameraHandle.setParm(V4L2_CID_CE1502_BURST, 1);
        return true;
    }

    /* What is set while the chip takes single pictures waits for one each time */
    if (mScan != Scan::kNone) {
        /* The best there is so far, for a photo that did not wait for it */
        auto best = std::max_element(mScanSeen.begin(), mScanSeen.end(),
                                     [](auto& a, auto& b) { return a.second < b.second; });
        if (mScan != Scan::kArrive && best != mScanSeen.end()) moveLens(best->first);
        mScan = Scan::kNone;
    }
    if (mCapability.processor) mStream.stop();
    /* The driver of a sensor sets everything again when it starts */
    if (mCapability.processor || !still) mApplied.clear();
    mSequence = 0;
    useNext();
    mFrames = 0;
    if (!still && !mResume) {
        mHeld = false;
        mFocusState = ANDROID_CONTROL_AF_STATE_INACTIVE;
        mFocusMode = ANDROID_CONTROL_AF_MODE_OFF;
    } else if (!still && mHeld) {
        std::fill(std::begin(mHeldPast), std::end(mHeldPast), mHeldTotal);
        mHeldMoving = false;
        holdExposure(0);
    } else if (!still && mCapability.manual) {
        /* The one of the photo is for that only */
        mCameraHandle.setParm(V4L2_CID_EXPOSURE_AUTO, V4L2_EXPOSURE_AUTO);
    }
    mResume = still;
    mRunning = nullptr;
    if (!still) mBurst = false;
    mBurstFrames = 0;
    if (still && mCapability.processor) mCameraHandle.setParm(V4L2_CID_CE1502_BURST, mBurst);
    if (!mStream.start(
                mode->width, mode->height, raw ? mCapability.raw.code : MEDIA_BUS_FMT_UYVY8_1X16,
                raw ? mCapability.raw.format : V4L2_PIX_FMT_UYVY, still && mCapability.processor))
        return false;
    mRunning = mode;
    mShot = monotonic();
    /* A sensor sends the first ones with the exposure from before */
    if (still && !mCapability.processor) waitFor(kExposureLatency);

    return true;
}

/* The next one that has what was set */
bool QCamera3HardwareInterface::nextFrame(QCamera3Stream::Frame* frame) {
    while (mStream.getBuf(frame, kFrameTimeoutMs)) {
        mSequence = frame->sequence;
        mFrames++;
        /* From before the last of the settings, so it does not count for them */
        if (frame->timestamp < mSetTime) mUsable = mSequence + mWait;
        if (static_cast<int32_t>(mSequence - mUsable) >= 0) return true;
        mStream.bufDone(*frame);
    }
    ALOGE("No picture of %s", mCapability.name.c_str());

    return false;
}

void QCamera3HardwareInterface::waitFor(uint32_t frames) {
    if (static_cast<int32_t>(mSequence + frames - mUsable) > 0) mUsable = mSequence + frames;
    /* The settings take a while, and there can be pictures that nobody took yet */
    mWait = static_cast<int32_t>(mUsable - mSequence) > 0 ? mUsable - mSequence : frames;
    mSetTime = monotonic();
}

void QCamera3HardwareInterface::useNext() {
    mUsable = mSequence;
    mSetTime = 0;
}

void QCamera3HardwareInterface::handleRequest(PendingRequest* request) {
    QCamera3Stream::Frame frame;

    for (auto& output : request->outputs) {
        int fence = output.buffer.acquire_fence;

        if (fence < 0) continue;
        if (sync_wait(fence, 3000)) ALOGW("A buffer is still in use");
        ::close(fence);
        output.buffer.acquire_fence = -1;
    }

    bool still =
            std::any_of(request->outputs.begin(), request->outputs.end(), [&](const auto& output) {
                return isRaw(output.channel->format()) ||
                       isStill(mCapability, output.channel->width(), output.channel->height());
            });
    /* The flash is only for those too */
    if (still || wantsFlash(request->settings) || wantsHdr(request->settings)) {
        handleStillRequest(request);
        return;
    }

    if (skip(request)) return;

    if (!ensureStarted(mMode)) {
        sendRequestError(request);
        return;
    }
    setFrameParameters(request->settings);

    /* The rate does not matter for a photo, the noise does */
    int longer = 0;
    if (mHeld && isPhoto(request->settings)) {
        if (mHeldTime == kExposureSteady) longer = std::clamp(mHeldGain, 0, 100);
        if (longer) {
            holdExposure(longer);
            waitFor(kExposureLatency);
        }
    }
    if (!nextFrame(&frame)) {
        /* Start it again for the next one */
        mStream.stop();
        sendRequestError(request);
        return;
    }

    /* The time is the one of the end of the picture */
    int64_t timestamp = frame.timestamp - kFrameDuration;
    mFrameTime = frame.timestamp;
    notifyShutter(request->frame, timestamp);

    QCameraImage image(frame.data, mStream.stride(), mRunning->width, mRunning->height, &mMemory);
    image.setGrade(gradeOf(request->settings));
    if (mCapability.manual) {
        int brightness = image.brightness(
                mMeter.width ? mMeter : cam_rect_t{0, 0, mRunning->width, mRunning->height});

        if (mCapability.processor) updateFocus(brightness, image.sharpness(focusPart()));
        if (mFrames < 3 || mFrames % 4 == 0 || longer) readState();
        if (longer)
            holdExposure(0);
        else
            updateExposure(brightness);
    }
    fillBuffers(request, frame, &image, translateFromHalMetadata(*request, timestamp));
}

/*
 * HDR+ measures with a few raw pictures, and takes the ones for the photo right
 * after. Going back to the preview for the requests in between takes two
 * seconds, so these get no picture.
 */
bool QCamera3HardwareInterface::skip(PendingRequest* request) {
    if (mRunning != &mCapability.raw.mode || monotonic() > mHoldUntil) return false;
    /* These have to do something */
    if (value<uint8_t>(request->settings, ANDROID_CONTROL_AF_TRIGGER, 0) ||
        value<uint8_t>(request->settings, ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER, 0)) {
        mHoldUntil = 0;
        return false;
    }

    {
        std::unique_lock lock(mLock);
        mChanged.wait_for(lock, std::chrono::nanoseconds(kFrameDuration), [&] {
            return mExit ||
                   std::any_of(mPendingRequests.begin(), mPendingRequests.end(), hasRaw);
        });
    }

    int64_t timestamp = monotonic() - kFrameDuration;
    std::vector<camera3_stream_buffer_t> buffers;

    notifyShutter(request->frame, timestamp);
    for (auto& output : request->outputs) {
        output.buffer.release_fence = -1;
        output.buffer.status = CAMERA3_BUFFER_STATUS_ERROR;
        notifyError(request->frame, output.buffer.stream, CAMERA3_MSG_ERROR_BUFFER);
        buffers.push_back(output.buffer);
    }
    CameraMetadata metadata = translateFromHalMetadata(*request, timestamp);
    const camera_metadata_t* settings = metadata.getAndLock();
    sendCaptureResult(request->frame, settings, buffers);
    metadata.unlock(settings);

    return true;
}

/* What cannot change in a burst of raw pictures, and what starts one */
static bool isSameShot(const CameraMetadata& a, const CameraMetadata& b) {
    return value<int64_t>(a, ANDROID_SENSOR_EXPOSURE_TIME, 0) ==
                   value<int64_t>(b, ANDROID_SENSOR_EXPOSURE_TIME, 0) &&
           value<int32_t>(a, ANDROID_SENSOR_SENSITIVITY, 0) ==
                   value<int32_t>(b, ANDROID_SENSOR_SENSITIVITY, 0) &&
           value<int32_t>(a, ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION, 0) ==
                   value<int32_t>(b, ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION, 0) &&
           value<uint8_t>(a, ANDROID_CONTROL_AF_MODE, 0) ==
                   value<uint8_t>(b, ANDROID_CONTROL_AF_MODE, 0) &&
           value<float>(a, ANDROID_LENS_FOCUS_DISTANCE, 0) ==
                   value<float>(b, ANDROID_LENS_FOCUS_DISTANCE, 0);
}

bool QCamera3HardwareInterface::hasRaw(const PendingRequest& request) {
    return std::any_of(request.outputs.begin(), request.outputs.end(),
                       [](const auto& output) { return isRaw(output.channel->format()); });
}

/*
 * Without a flash, and all from the same kind of picture. For the raw ones the
 * chip cannot find the exposure, for the others it does.
 */
bool QCamera3HardwareInterface::canBurst(const PendingRequest& request) const {
    if (!mCapability.processor || wantsFlash(request.settings) || wantsHdr(request.settings))
        return false;
    if (hasRaw(request)) return request.outputs.size() == 1 && exposureIsOff(request.settings);

    return std::any_of(request.outputs.begin(), request.outputs.end(), [&](const auto& output) {
        return isStill(mCapability, output.channel->width(), output.channel->height());
    });
}

/*
 * Whether enough pictures with the same settings come after this one, which the
 * framework sends a bit later.
 */
bool QCamera3HardwareInterface::startsBurst(const PendingRequest& request) {
    if (!canBurst(request)) return false;

    size_t count = 0;
    std::unique_lock lock(mLock);
    mChanged.wait_for(lock, std::chrono::nanoseconds(kBurstWait), [&] {
        count = 0;
        for (const auto& next : mPendingRequests) {
            if (!canBurst(next) || hasRaw(next) != hasRaw(request) ||
                !isSameShot(request.settings, next.settings))
                return true;
            count++;
        }
        return mExit || count >= kBurstLeast;
    });

    return count >= kBurstLeast;
}

/*
 * Sets the exposure of the next raw picture while the chip still takes this one,
 * or it would take one more with the exposure of this one.
 */
void QCamera3HardwareInterface::prepareNext() {
    CameraMetadata settings;

    {
        std::lock_guard lock(mLock);
        if (mPendingRequests.empty()) return;
        const PendingRequest& next = mPendingRequests.front();
        if (!exposureIsOff(next.settings) || !hasRaw(next)) return;
        settings = next.settings;
    }

    if (monotonic() - mShot <= kShotLate) setNext([&] { applyExposure(settings); });
    useNext();
}

/* It has to have begun with this one */
void QCamera3HardwareInterface::setNext(const std::function<void()>& set) {
    int64_t age = monotonic() - mShot;

    if (age < kShotBegun) {
        usleep((kShotBegun - age) / 1000);
        /* There is only a rest of the preview yet, and the picture needs a buffer */
        mStream.flushBufs();
    }
    /* From then on it reads as the one of the next */
    readState();
    int32_t exposure = mExposure, iso = mIso, fine = mIsoFine;
    set();
    mTakenExposure = exposure;
    mTakenIso = iso;
    mTakenIsoFine = fine;
}

/* Of a size that the chip only sends as single pictures */
void QCamera3HardwareInterface::handleStillRequest(PendingRequest* request) {
    std::vector<camera3_stream_buffer_t> done;
    QCamera3Stream::Frame frame;
    CameraMetadata metadata;

    /* The settings of the raw ones only change without it */
    const bool ofRaw = hasRaw(*request);
    const bool goesOn = mBurst && mStream.streaming() &&
                        mRunning == (ofRaw ? &mCapability.raw.mode : &mCapability.still) &&
                        canBurst(*request) &&
                        (!ofRaw || isSameShot(request->settings, mBurstSettings));

    if (mBurst && !goesOn) {
        const bool found = mRunning == &mCapability.still && mStream.streaming();

        if (found) readState();
        mStream.stop();
        mBurst = false;
        if (found) holdForStill(request->settings);
    }

    if (!isSingle(mRunning)) {
        /* The preview is what finds the exposure, the colours and the focus */
        if (!ensureStarted(mMode)) {
            sendRequestError(request);
            return;
        }
        const bool lamp = mLamp;
        setFrameParameters(request->settings);
        /* The start sets it again, there is nothing to wait for */
        if (mCapability.processor && exposureIsOff(request->settings)) useNext();
        waitFor(mFrames < 15 ? 15 - mFrames : 1);
        /* With the lamp it is another one, and the chip has to find that */
        if (lamp != mLamp && !exposureIsOff(request->settings)) {
            mHeld = false;
            applyExposure(request->settings);
            waitFor(kLampLatency);
        }
        if (!nextFrame(&frame)) {
            mStream.stop();
            sendRequestError(request);
            return;
        }
        mStream.bufDone(frame);
        readState();
        mFlash = wantsFlash(request->settings);
        mStream.stop();
        holdForStill(request->settings);
        mBurst = startsBurst(*request);
    } else if (!goesOn) {
        mFlash = wantsFlash(request->settings);
        if (mCapability.balance &&
            whiteBalanceMode(request->settings) == ANDROID_CONTROL_AWB_MODE_OFF)
            applyWhiteBalance(request->settings);
        if (mCapability.processor && focusMode(request->settings) == ANDROID_CONTROL_AF_MODE_OFF)
            applyFocus(request->settings);
        /* What is automatic stays as it is for a series */
        mBurst = startsBurst(*request);
        if (exposureIsOff(request->settings)) applyExposure(request->settings, mBurst);
        /* A chip that takes single pictures has it with the next one */
        if (mCapability.processor) useNext();
    } else if (!ofRaw) {
        applyBurst(request->settings);
    }
    if (mBurst && !goesOn) {
        mBurstSettings = request->settings;
        mBurstHeld = !exposureIsOff(request->settings);
    }

    /* Both are not from the same moment, but the chip has no other way */
    auto raw = std::find_if(request->outputs.begin(), request->outputs.end(),
                            [](const auto& output) { return isRaw(output.channel->format()); });
    if (raw != request->outputs.end()) {
        if (!takeStill(&mCapability.raw.mode, exposureIsOff(request->settings), &frame)) {
            sendRequestError(request);
            return;
        }
        int64_t timestamp = frame.timestamp - kFrameDuration;
        notifyShutter(request->frame, timestamp);
        readState();
        metadata = translateFromHalMetadata(*request, timestamp);
        bool ok = static_cast<QCamera3RawChannel*>(raw->channel)
                          ->request(*raw->buffer.buffer, frame.data, mStream.stride());
        mStream.bufDone(frame);
        raw->buffer.release_fence = -1;
        raw->buffer.status = ok ? CAMERA3_BUFFER_STATUS_OK : CAMERA3_BUFFER_STATUS_ERROR;
        if (!ok) notifyError(request->frame, raw->buffer.stream, CAMERA3_MSG_ERROR_BUFFER);
        done.push_back(raw->buffer);
        request->outputs.erase(raw);
        if (request->outputs.empty()) {
            const camera_metadata_t* settings = metadata.getAndLock();
            sendCaptureResult(request->frame, settings, done);
            metadata.unlock(settings);
            mFlash = false;
            if (mCapability.processor && exposureIsOff(request->settings))
                mHoldUntil = monotonic() + kRawHold;
            return;
        }
    }

    /* What the first of the three has is known, a flash is only for one */
    bool hdr = !mFlash && done.empty() && mExposure && wantsHdr(request->settings);
    std::vector<v4l2_ext_control> darker, brighter;
    if (hdr) {
        int32_t exposure = 0, iso = 0, fine = 0;
        hdr = mCameraHandle.getParm(V4L2_CID_EXPOSURE_ABSOLUTE, &exposure) &&
              mCameraHandle.getParm(V4L2_CID_ISO_SENSITIVITY, &iso) && exposure;
        if (mCapability.processor) mCameraHandle.getParm(V4L2_CID_CE1502_ISO_FINE, &fine);
        darker = exposureFrom(exposure, iso, fine, kHdrDarker);
        brighter = exposureFrom(exposure, iso, fine, kHdrBrighter);
    }

    if (!takeStill(mCapability.still.width ? &mCapability.still : mMode,
                   exposureIsOff(request->settings), &frame, darker)) {
        mFlash = false;
        if (done.empty()) {
            sendRequestError(request);
            return;
        }
        for (auto& output : request->outputs) {
            output.buffer.release_fence = -1;
            output.buffer.status = CAMERA3_BUFFER_STATUS_ERROR;
            notifyError(request->frame, output.buffer.stream, CAMERA3_MSG_ERROR_BUFFER);
            done.push_back(output.buffer);
        }
        const camera_metadata_t* settings = metadata.getAndLock();
        sendCaptureResult(request->frame, settings, done);
        metadata.unlock(settings);
        return;
    }
    if (done.empty()) {
        int64_t timestamp = frame.timestamp - kFrameDuration;
        notifyShutter(request->frame, timestamp);
        readState();
        metadata = translateFromHalMetadata(*request, timestamp);
    }
    QCameraImage image(frame.data, mStream.stride(), mRunning->width, mRunning->height, &mMemory);
    image.setGrade(gradeOf(request->settings));
    if (mBurst) {
        int brightness = image.brightness(
                mMeter.width ? mMeter : cam_rect_t{0, 0, mRunning->width, mRunning->height});

        updateFocus(brightness, 0);
        updateBurst(brightness);
    }
    fillBuffers(request, frame, &image, metadata, std::move(done), hdr);
    mFlash = false;
    if (!hdr) return;

    /* The preview goes on when these are taken, and the rest is for the other thread */
    std::vector<std::vector<uint8_t>> others;
    std::vector<QCamera3PicChannel*> channels;
    for (const auto& output : request->outputs)
        if (output.channel->format() == HAL_PIXEL_FORMAT_BLOB)
            channels.push_back(static_cast<QCamera3PicChannel*>(output.channel));
    for (const auto& next : {brighter, {}}) {
        if (channels.empty() || !takeStill(&mCapability.still, false, &frame, next)) break;
        const int width = channels.back()->width(), height = channels.back()->height();
        mTakenExposure = 0;
        QCameraImage other(frame.data, mStream.stride(), mRunning->width, mRunning->height,
                           &mMemory);
        other.setGrade(gradeOf(request->settings));
        others.push_back(other.toI420(partOf(request->settings, width, height), width, height));
        mStream.bufDone(frame);
    }
    /* They are of the size of the last one, any other one has to go on without them */
    for (auto* channel : channels)
        channel->requestHdr(request->frame, channel == channels.back()
                                                    ? std::move(others)
                                                    : std::vector<std::vector<uint8_t>>());
}

bool QCamera3HardwareInterface::wantsHdr(const CameraMetadata& settings) const {
    return hasHdr(mCapability) && isPhoto(settings) && !exposureIsOff(settings) &&
           value<uint8_t>(settings, ANDROID_CONTROL_MODE, 0) ==
                   ANDROID_CONTROL_MODE_USE_SCENE_MODE &&
           value<uint8_t>(settings, ANDROID_CONTROL_SCENE_MODE, 0) ==
                   ANDROID_CONTROL_SCENE_MODE_HDR;
}

bool QCamera3HardwareInterface::takeStill(const cam_mode_t* mode, bool byHand,
                                          QCamera3Stream::Frame* frame,
                                          const std::vector<v4l2_ext_control>& next) {
    if (mFlash) {
        mCameraHandle.setParm(V4L2_CID_FLASH_LED_MODE, V4L2_FLASH_LED_MODE_FLASH);
        mCameraHandle.setParm(V4L2_CID_FLASH_STROBE, 0);
    }

    /* What was set is for the pictures that are taken from here on */
    int64_t start = monotonic();
    /* In a burst it is on its way, or here already */
    if (mBurst && mBurstFrames) start = mode == &mCapability.raw.mode ? 0 : start - kBurstAge;
    /* In a series with one exposure a sensor has the next one already */
    if (!mCapability.processor && byHand && mode == &mCapability.raw.mode && mRunning == mode &&
        static_cast<int32_t>(mSequence - mUsable) >= 0 && start - mShot < kRawHold)
        start = 0;
    bool found = ensureStarted(mode);
    mTakenExposure = 0;
    if (found && mCapability.processor && byHand && !mBurst && mode == &mCapability.raw.mode)
        prepareNext();
    if (found && !next.empty()) setNext([&] { mCameraHandle.setParm(next); });
    while (found) {
        found = nextFrame(frame);
        if (!found || frame->timestamp > start + kStillMargin) break;
        mStream.bufDone(*frame);
    }
    if (mFlash) mCameraHandle.setParm(V4L2_CID_FLASH_LED_MODE, V4L2_FLASH_LED_MODE_NONE);
    if (!found) mStream.stop();
    /* The chip goes on with the next one right away */
    if (found) mShot = std::max(mShot, frame->timestamp);
    if (found && mBurst) mBurstFrames++;

    return found;
}

void QCamera3HardwareInterface::fillBuffers(PendingRequest* request,
                                            const QCamera3Stream::Frame& frame, QCameraImage* image,
                                            const CameraMetadata& metadata,
                                            std::vector<camera3_stream_buffer_t> done, bool hdr) {
    for (auto& output : request->outputs) {
        cam_rect_t part =
                partOf(request->settings, output.channel->width(), output.channel->height());

        output.buffer.release_fence = -1;
        if (output.channel->format() == HAL_PIXEL_FORMAT_BLOB) {
            static_cast<QCamera3PicChannel*>(output.channel)
                    ->request(request->frame, output.buffer, metadata, image, part, hdr);
            continue;
        }
        bool ok = static_cast<QCamera3RegularChannel*>(output.channel)
                          ->request(*output.buffer.buffer, image, part);
        output.buffer.status = ok ? CAMERA3_BUFFER_STATUS_OK : CAMERA3_BUFFER_STATUS_ERROR;
        if (!ok) notifyError(request->frame, output.buffer.stream, CAMERA3_MSG_ERROR_BUFFER);
        done.push_back(output.buffer);
    }
    mStream.bufDone(frame);

    const camera_metadata_t* raw = metadata.getAndLock();
    sendCaptureResult(request->frame, raw, done);
    metadata.unlock(raw);
}

/* The part of the picture of the sensor that a stream of that size shows */
cam_rect_t QCamera3HardwareInterface::partOf(const CameraMetadata& settings, int width,
                                             int height) const {
    cam_rect_t crop = {0, 0, mCapability.width, mCapability.height};
    camera_metadata_ro_entry entry = settings.find(ANDROID_SCALER_CROP_REGION);

    if (entry.count == 4 && entry.data.i32[2] > 0 && entry.data.i32[3] > 0)
        crop = {entry.data.i32[0], entry.data.i32[1], entry.data.i32[2], entry.data.i32[3]};

    cam_rect_t part = toPicture(crop);
    if (!part.width) part = {0, 0, mRunning->width, mRunning->height};

    return cropTo(part, width, height);
}

CameraMetadata QCamera3HardwareInterface::translateFromHalMetadata(const PendingRequest& request,
                                                                   int64_t timestamp) {
    CameraMetadata m(request.settings);
    bool off = modeIsOff(m);
    bool aeOff =
            off || value<uint8_t>(m, ANDROID_CONTROL_AE_MODE, 1) == ANDROID_CONTROL_AE_MODE_OFF;
    bool awbOff =
            off || value<uint8_t>(m, ANDROID_CONTROL_AWB_MODE, 1) == ANDROID_CONTROL_AWB_MODE_OFF;
    uint8_t aeState = ANDROID_CONTROL_AE_STATE_CONVERGED;
    uint8_t awbState = ANDROID_CONTROL_AWB_STATE_CONVERGED;

    if (aeOff || !mCapability.manual)
        aeState = aeOff ? ANDROID_CONTROL_AE_STATE_INACTIVE : ANDROID_CONTROL_AE_STATE_CONVERGED;
    else if ((mHeld ? mHeldMoving : mFrames < (mSteady ? 60 : 10)) && !isSingle(mRunning))
        aeState = ANDROID_CONTROL_AE_STATE_SEARCHING;
    if (!aeOff && value<uint8_t>(m, ANDROID_CONTROL_AE_LOCK, 0))
        aeState = ANDROID_CONTROL_AE_STATE_LOCKED;
    if (awbOff)
        awbState = ANDROID_CONTROL_AWB_STATE_INACTIVE;
    else if (value<uint8_t>(m, ANDROID_CONTROL_AWB_LOCK, 0))
        awbState = ANDROID_CONTROL_AWB_STATE_LOCKED;
    else if (mFrames < 10 && !isSingle(mRunning))
        awbState = ANDROID_CONTROL_AWB_STATE_SEARCHING;
    if (aeState == ANDROID_CONTROL_AE_STATE_CONVERGED && mDark &&
        value<uint8_t>(m, ANDROID_CONTROL_AE_MODE, 1) == ANDROID_CONTROL_AE_MODE_ON_AUTO_FLASH)
        aeState = ANDROID_CONTROL_AE_STATE_FLASH_REQUIRED;
    put(&m, ANDROID_CONTROL_AE_STATE, aeState);
    put(&m, ANDROID_CONTROL_AWB_STATE, awbState);
    put(&m, ANDROID_CONTROL_AF_STATE, mFocusState);

    uint8_t flashState = ANDROID_FLASH_STATE_UNAVAILABLE;
    if (mCapability.flash)
        flashState = mFlash || value<uint8_t>(m, ANDROID_FLASH_MODE, 0) == ANDROID_FLASH_MODE_TORCH
                             ? ANDROID_FLASH_STATE_FIRED
                             : ANDROID_FLASH_STATE_READY;
    put(&m, ANDROID_FLASH_STATE, flashState);
    put<uint8_t>(
            &m, ANDROID_LENS_STATE,
            isScanning(mFocusState) ? ANDROID_LENS_STATE_MOVING : ANDROID_LENS_STATE_STATIONARY);
    put<uint8_t>(&m, ANDROID_REQUEST_PIPELINE_DEPTH, kMaxRequests);
    put<int64_t>(&m, ANDROID_SENSOR_TIMESTAMP, timestamp);
    put<int64_t>(&m, ANDROID_SENSOR_ROLLING_SHUTTER_SKEW, kFrameDuration);
    put<uint8_t>(&m, ANDROID_STATISTICS_SCENE_FLICKER, ANDROID_STATISTICS_SCENE_FLICKER_NONE);
    const int64_t duration =
            mBurst && mRunning == &mCapability.still ? kBurstDuration : kFrameDuration;
    put<int64_t>(&m, ANDROID_SENSOR_FRAME_DURATION, duration);

    if (!mCapability.manual) return m;

    if (mExposure) {
        const float gains[4] = {float(mRed) / kGainOne, 1.0f, 1.0f, float(mBlue) / kGainOne};

        put<int64_t>(&m, ANDROID_SENSOR_EXPOSURE_TIME, mExposure * 100000LL);
        put<int64_t>(&m, ANDROID_SENSOR_FRAME_DURATION,
                     std::max(duration, static_cast<int64_t>(mExposure) * 100000LL));
        const float sensitivity = std::clamp<float>(
                kIsos[std::clamp<int>(mIso, 0, std::size(kIsos) - 1)] * exp2f(mIsoFine / 100.0f),
                kIsos[0], *(std::end(kIsos) - 1));

        put<int32_t>(&m, ANDROID_SENSOR_SENSITIVITY, lroundf(sensitivity));
        m.update(ANDROID_COLOR_CORRECTION_GAINS, gains, 4);
        if (mCapability.raw.mode.width && mRed && mBlue) {
            const double iso = sensitivity / 100.0;
            const bool balanced = mCapability.raw.balanced;
            const camera_metadata_rational neutral[3] = {{kGainOne, balanced ? kGainOne : mRed},
                                                         {1, 1},
                                                         {kGainOne, balanced ? kGainOne : mBlue}};
            double noise[8];

            for (int i = 0; i < 4; i++) {
                noise[i * 2] = mCapability.raw.shot[(i + 1) / 2] * iso;
                noise[i * 2 + 1] = mCapability.raw.read * iso * iso;
            }
            m.update(ANDROID_SENSOR_NEUTRAL_COLOR_POINT, neutral, 3);
            m.update(ANDROID_SENSOR_NOISE_PROFILE, noise, 8);
            put<float>(&m, ANDROID_SENSOR_GREEN_SPLIT, 1.0f);
        }
    }
    if (!isFull(mCapability)) return m;

    /* What the chip uses, where the app leaves it to that */
    if (value<uint8_t>(m, ANDROID_TONEMAP_MODE, ANDROID_TONEMAP_MODE_FAST) !=
        ANDROID_TONEMAP_MODE_CONTRAST_CURVE)
        for (uint32_t tag :
             {ANDROID_TONEMAP_CURVE_RED, ANDROID_TONEMAP_CURVE_GREEN, ANDROID_TONEMAP_CURVE_BLUE})
            m.update(tag, mCapability.colour.tone.data(), mCapability.colour.tone.size());
    if (!awbOff ||
        value<uint8_t>(m, ANDROID_COLOR_CORRECTION_MODE, ANDROID_COLOR_CORRECTION_MODE_FAST) !=
                ANDROID_COLOR_CORRECTION_MODE_TRANSFORM_MATRIX) {
        camera_metadata_rational colours[9];
        for (int i = 0; i < 9; i++)
            colours[i] = {static_cast<int32_t>(lroundf(mCapability.colour.matrix[i] * 1000)), 1000};
        m.update(ANDROID_COLOR_CORRECTION_TRANSFORM, colours, 9);
    }
    if (value<uint8_t>(m, ANDROID_STATISTICS_LENS_SHADING_MAP_MODE,
                       ANDROID_STATISTICS_LENS_SHADING_MAP_MODE_OFF) ==
        ANDROID_STATISTICS_LENS_SHADING_MAP_MODE_ON) {
        const std::vector<float> map(kShadingWidth * kShadingHeight * 4, 1.0f);
        m.update(ANDROID_STATISTICS_LENS_SHADING_MAP, map.data(), map.size());
    }
    if (!mCapability.processor) return m;
    put<float>(&m, ANDROID_LENS_FOCUS_DISTANCE,
               std::clamp(float(mLens - kLensFar) / (kLensNear - kLensFar), 0.0f, 1.0f) *
                       kDioptersMax);

    return m;
}

void QCamera3HardwareInterface::notifyShutter(uint32_t frame, int64_t timestamp) {
    camera3_notify_msg_t message = {};

    message.type = CAMERA3_MSG_SHUTTER;
    message.message.shutter.frame_number = frame;
    message.message.shutter.timestamp = timestamp;
    mCallbackOps->notify(mCallbackOps, &message);
}

void QCamera3HardwareInterface::notifyError(uint32_t frame, camera3_stream_t* stream, int error) {
    camera3_notify_msg_t message = {};

    message.type = CAMERA3_MSG_ERROR;
    message.message.error.frame_number = frame;
    message.message.error.error_stream = stream;
    message.message.error.error_code = error;
    mCallbackOps->notify(mCallbackOps, &message);
}

void QCamera3HardwareInterface::sendRequestError(PendingRequest* request) {
    std::vector<camera3_stream_buffer_t> buffers;

    notifyError(request->frame, nullptr, CAMERA3_MSG_ERROR_REQUEST);
    for (auto& output : request->outputs) {
        /* The one who takes it back waits for what was not waited for here */
        output.buffer.release_fence = output.buffer.acquire_fence;
        output.buffer.acquire_fence = -1;
        output.buffer.status = CAMERA3_BUFFER_STATUS_ERROR;
        buffers.push_back(output.buffer);
    }
    sendCaptureResult(request->frame, nullptr, buffers);
}

void QCamera3HardwareInterface::sendCaptureResult(
        uint32_t frame, const camera_metadata_t* result,
        const std::vector<camera3_stream_buffer_t>& buffers) {
    camera3_capture_result_t capture = {};

    capture.frame_number = frame;
    capture.result = result;
    capture.num_output_buffers = buffers.size();
    capture.output_buffers = buffers.data();
    capture.partial_result = result ? 1 : 0;
    mCallbackOps->process_capture_result(mCallbackOps, &capture);
}
