/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "Camera"

#include "Camera.h"

#include <errno.h>
#include <linux/media-bus-format.h>
#include <linux/v4l2-controls.h>
#include <log/log.h>
#include <math.h>
#include <string.h>
#include <sync/sync.h>
#include <system/graphics.h>
#include <unistd.h>

#include <algorithm>

static constexpr size_t kMaxRequests = 4;
/* The first start loads the firmware, and an exposure can be 0.25 s */
static constexpr int kFrameTimeoutMs = 2500;
/* From a setting to the first picture that has all of it */
static constexpr uint32_t kExposureLatency = 6;
static constexpr uint32_t kWhiteBalanceLatency = 6;
static constexpr uint32_t kLensLatency = 3;
/* A picture that was sent before a change can still be on its way */
static constexpr int64_t kStillMargin = 20000000;
/* After a raw picture by hand, how long the next one can take to come */
static constexpr int64_t kRawHold = 400000000;
/*
 * The chip goes on taking single pictures, each for longer than 250 ms. What
 * is set in between these two times is for the one after.
 */
static constexpr int64_t kShotBegun = 50000000;
static constexpr int64_t kShotLate = 120000000;
static constexpr int32_t kGainOne = 1024;
#ifndef V4L2_CID_CE1502_FOCUS_AREA
#define V4L2_CID_CE1502_FOCUS_AREA (V4L2_CID_USER_BASE + 0x1260)
#endif
/* The one of the driver for no area to focus on */
static constexpr uint32_t kAreaAll = 1920;
/* How bright an area is made that the exposure is for */
static constexpr float kAreaBrightness = 110;
/* The longest one that still gives 30 different pictures in a second */
static constexpr int32_t kExposureSteady = 333;
/* For a photo it can be twice that, what the chip has as the longest one too */
static constexpr int kStillSteps = 3;
/* The chip makes the exposure shorter instead of going below 100 */
static constexpr int kIsoLowest = 3;
static_assert(kIsos[kIsoLowest] == 100);
/* For HDR, in thirds of a stop. More light has to come from the gain in the end */
static constexpr int kHdrDarker = -6, kHdrBrighter = 6;
static constexpr int kIsoHighest = 15;
static_assert(kIsos[kIsoHighest] == 1600);

const camera3_device_ops_t Camera::kOps = {
        .initialize =
                [](const camera3_device* device, const camera3_callback_ops_t* callbacks) {
                    from(device)->mCallbacks = callbacks;
                    return 0;
                },
        .configure_streams =
                [](const camera3_device* device, camera3_stream_configuration_t* configuration) {
                    return from(device)->configure(configuration);
                },
        .register_stream_buffers = nullptr,
        .construct_default_request_settings =
                [](const camera3_device* device, int type) { return from(device)->defaults(type); },
        .process_capture_request =
                [](const camera3_device* device, camera3_capture_request_t* request) {
                    return from(device)->request(request);
                },
        .get_metadata_vendor_tag_ops = nullptr,
        .dump = [](const camera3_device*, int) {},
        .flush = [](const camera3_device* device) { return from(device)->flush(); },
        .reserved = {},
};

template <typename T>
static T value(const CameraMetadata& metadata, uint32_t tag, T fallback) {
    camera_metadata_ro_entry entry = metadata.find(tag);

    return entry.count ? *reinterpret_cast<const T*>(entry.data.u8) : fallback;
}

template <typename T>
static void put(CameraMetadata* metadata, uint32_t tag, T data) {
    metadata->update(tag, &data, 1);
}

static bool modeIsOff(const CameraMetadata& settings) {
    return value<uint8_t>(settings, ANDROID_CONTROL_MODE, ANDROID_CONTROL_MODE_AUTO) ==
           ANDROID_CONTROL_MODE_OFF;
}

static v4l2_ext_control control(uint32_t id, int32_t data) {
    v4l2_ext_control result = {};

    result.id = id;
    result.value = data;

    return result;
}

static bool exposureIsOff(const CameraMetadata& settings) {
    return modeIsOff(settings) ||
           value<uint8_t>(settings, ANDROID_CONTROL_AE_MODE, ANDROID_CONTROL_AE_MODE_ON) ==
                   ANDROID_CONTROL_AE_MODE_OFF;
}

static int64_t monotonic() {
    timespec now;

    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec * 1000000000LL + now.tv_nsec;
}

static bool isPhoto(const CameraMetadata& settings) {
    return value<uint8_t>(settings, ANDROID_CONTROL_CAPTURE_INTENT, 0) ==
           ANDROID_CONTROL_CAPTURE_INTENT_STILL_CAPTURE;
}

static uint8_t whiteBalanceMode(const CameraMetadata& settings) {
    if (modeIsOff(settings)) return ANDROID_CONTROL_AWB_MODE_OFF;
    return value<uint8_t>(settings, ANDROID_CONTROL_AWB_MODE, ANDROID_CONTROL_AWB_MODE_AUTO);
}

static uint8_t focusMode(const CameraMetadata& settings) {
    if (modeIsOff(settings)) return ANDROID_CONTROL_AF_MODE_OFF;
    return value<uint8_t>(settings, ANDROID_CONTROL_AF_MODE, ANDROID_CONTROL_AF_MODE_OFF);
}

/* Whether the values are not the ones of the last time, they are after it */
static bool replace(std::vector<std::pair<uint32_t, int32_t>>* applied,
                    const std::vector<v4l2_ext_control>& controls) {
    bool changed = false;

    for (const auto& control : controls) {
        auto known = std::find_if(applied->begin(), applied->end(),
                                  [&](const auto& pair) { return pair.first == control.id; });
        if (known == applied->end()) {
            applied->push_back({control.id, control.value});
            changed = true;
        } else if (known->second != control.value) {
            known->second = control.value;
            changed = true;
        }
    }

    return changed;
}

Camera::Camera(const Sensor& sensor, std::function<void()> closed)
    : mSensor(sensor), mClosed(std::move(closed)), mPipeline(sensor.name, sensor.port) {}

Camera::~Camera() {
    {
        std::lock_guard lock(mLock);
        mExit = true;
    }
    mChanged.notify_all();
    if (mThread.joinable()) mThread.join();
    if (mEncoder.joinable()) mEncoder.join();
}

bool Camera::open(const hw_module_t* module, hw_device_t** device) {
    if (!mPipeline.open()) return false;

    mDevice.common.tag = HARDWARE_DEVICE_TAG;
    mDevice.common.version = CAMERA_DEVICE_API_VERSION_3_4;
    mDevice.common.module = const_cast<hw_module_t*>(module);
    mDevice.common.close = closeDevice;
    mDevice.ops = const_cast<camera3_device_ops_t*>(&kOps);
    mDevice.priv = this;
    *device = &mDevice.common;

    mThread = std::thread(&Camera::run, this);
    mEncoder = std::thread(&Camera::encode, this);

    return true;
}

int Camera::closeDevice(hw_device_t* device) {
    Camera* camera = from(reinterpret_cast<camera3_device*>(device));

    camera->flush();
    auto closed = camera->mClosed;
    delete camera;
    closed();

    return 0;
}

const camera_metadata_t* Camera::defaults(int type) {
    if (type <= 0 || type >= CAMERA3_TEMPLATE_COUNT) return nullptr;
    if (mDefaults[type].isEmpty()) mDefaults[type] = defaultSettings(mSensor, type);
    if (mDefaults[type].isEmpty()) return nullptr;

    /* It stays where it is as long as the camera is open */
    const camera_metadata_t* metadata = mDefaults[type].getAndLock();
    mDefaults[type].unlock(metadata);

    return metadata;
}

int Camera::configure(camera3_stream_configuration_t* configuration) {
    const Mode& small = mSensor.modes.front();
    bool large = false;

    if (!configuration || !configuration->num_streams || !configuration->streams) return -EINVAL;
    if (configuration->operation_mode != CAMERA3_STREAM_CONFIGURATION_NORMAL_MODE) return -EINVAL;

    for (uint32_t i = 0; i < configuration->num_streams; i++) {
        camera3_stream_t* stream = configuration->streams[i];

        if (stream->stream_type != CAMERA3_STREAM_OUTPUT ||
            stream->rotation != CAMERA3_STREAM_ROTATION_0 ||
            !supported(mSensor, stream->format, stream->width, stream->height)) {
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
        if (isStill(mSensor, stream->width, stream->height)) continue;
        large |= stream->width > static_cast<uint32_t>(small.width) ||
                 stream->height > static_cast<uint32_t>(small.height);
    }

    std::unique_lock lock(mLock);
    mChanged.wait(lock, [&] {
        return mRequests.empty() && !mBusy && mStills.empty() && !mEncoding;
    });
    mMode = large ? &mSensor.modes.back() : &small;
    mLastSettings.clear();
    mMemory.buffers.clear();

    return 0;
}

int Camera::request(camera3_capture_request_t* request) {
    Request next;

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

        next.outputs.push_back({buffer, static_cast<int>(buffer.stream->width),
                                static_cast<int>(buffer.stream->height), buffer.stream->format});
    }

    std::unique_lock lock(mLock);
    mChanged.wait(lock, [&] { return mRequests.size() < kMaxRequests - 1; });
    mRequests.push_back(std::move(next));
    mChanged.notify_all();

    return 0;
}

int Camera::flush() {
    std::deque<Request> requests;
    std::unique_lock lock(mLock);

    requests.swap(mRequests);
    mChanged.notify_all();
    lock.unlock();
    for (auto& request : requests) fail(&request);
    lock.lock();
    mChanged.wait(lock, [&] {
        return mRequests.empty() && !mBusy && mStills.empty() && !mEncoding;
    });

    return 0;
}

void Camera::run() {
    std::unique_lock lock(mLock);

    while (true) {
        mChanged.wait(lock, [&] { return mExit || !mRequests.empty(); });
        if (mExit) break;

        Request request = std::move(mRequests.front());
        mRequests.pop_front();
        mBusy = true;
        mChanged.notify_all();
        lock.unlock();
        process(&request);
        lock.lock();
        mBusy = false;
        mChanged.notify_all();
    }
    lock.unlock();
    if (mSensor.flash) mPipeline.set(V4L2_CID_FLASH_LED_MODE, V4L2_FLASH_LED_MODE_NONE);
    mPipeline.close();
}

void Camera::encode() {
    std::unique_lock lock(mLock);

    while (true) {
        mChanged.wait(lock, [&] {
            return (mExit && mStills.empty()) || (!mStills.empty() && !mStills.front().waiting);
        });
        if (mStills.empty()) break;

        Still still = std::move(mStills.front());
        mStills.pop_front();
        mEncoding = true;
        lock.unlock();

        Output& output = still.output;
        if (still.others.size() == 2)
            mergeHdr(&still.i420, std::move(still.others[0]), std::move(still.others[1]),
                     output.width, output.height);
        bool ok = writeJpeg(still.i420, output.width, output.height, still.settings,
                            *output.buffer.buffer);
        output.buffer.status = ok ? CAMERA3_BUFFER_STATUS_OK : CAMERA3_BUFFER_STATUS_ERROR;
        if (!ok) notifyError(still.frame, output.buffer.stream, CAMERA3_MSG_ERROR_BUFFER);
        finish(still.frame, nullptr, {output.buffer});

        lock.lock();
        mEncoding = false;
        mChanged.notify_all();
    }
}

bool Camera::ensureStarted(const Mode* mode) {
    bool still = isSingle(mode), raw = mode == &mSensor.raw.mode;

    if (mRunning == mode && mPipeline.streaming()) return true;

    /* What is set while the chip takes single pictures waits for one each time */
    if (mSensor.processor) mPipeline.stop();
    mApplied.clear();
    mSequence = 0;
    mUsable = 0;
    mFrames = 0;
    if (!still && !mResume) {
        mHeld = false;
        mFocusState = ANDROID_CONTROL_AF_STATE_INACTIVE;
        mFocusMode = ANDROID_CONTROL_AF_MODE_OFF;
    } else if (!still && mHeld) {
        holdExposure(0);
    } else if (!still && mSensor.manual) {
        /* The one of the photo is for that only */
        mPipeline.set(V4L2_CID_EXPOSURE_AUTO, V4L2_EXPOSURE_AUTO);
    }
    mResume = still;
    mRunning = nullptr;
    if (!mPipeline.start(mode->width, mode->height,
                         raw ? mSensor.raw.code : MEDIA_BUS_FMT_UYVY8_1X16,
                         raw ? mSensor.raw.format : V4L2_PIX_FMT_UYVY,
                         still && mSensor.processor))
        return false;
    mRunning = mode;
    mShot = monotonic();
    /* A sensor sends the first ones with the exposure from before */
    if (still && !mSensor.processor) waitFor(kExposureLatency);

    return true;
}

/* The next one that has what was set */
bool Camera::nextFrame(Pipeline::Frame* frame) {
    while (mPipeline.dequeue(frame, kFrameTimeoutMs)) {
        mSequence = frame->sequence;
        mFrames++;
        if (static_cast<int32_t>(mSequence - mUsable) >= 0) return true;
        mPipeline.queue(*frame);
    }
    ALOGE("No picture of %s", mSensor.name.c_str());

    return false;
}

void Camera::waitFor(uint32_t frames) {
    if (static_cast<int32_t>(mSequence + frames - mUsable) > 0) mUsable = mSequence + frames;
}

void Camera::process(Request* request) {
    Pipeline::Frame frame;

    for (auto& output : request->outputs) {
        int fence = output.buffer.acquire_fence;

        if (fence < 0) continue;
        if (sync_wait(fence, 3000)) ALOGW("A buffer is still in use");
        ::close(fence);
        output.buffer.acquire_fence = -1;
    }

    bool still = std::any_of(request->outputs.begin(), request->outputs.end(), [&](const auto& output) {
        return isRaw(output.format) ||
               isStill(mSensor, output.width, output.height);
    });
    /* The flash is only for those too */
    if (still || wantsFlash(request->settings) || wantsHdr(request->settings)) {
        processStill(request);
        return;
    }

    if (skip(request)) return;

    if (!ensureStarted(mMode)) {
        fail(request);
        return;
    }
    apply(request->settings);

    /* The rate does not matter for a photo, the noise does */
    int longer = 0;
    if (mHeld && isPhoto(request->settings)) {
        longer = std::clamp(mHeldIso - kIsoLowest, 0, kStillSteps);
        if (longer) {
            holdExposure(longer);
            waitFor(kExposureLatency);
        }
    }
    if (!nextFrame(&frame)) {
        /* Start it again for the next one */
        mPipeline.stop();
        fail(request);
        return;
    }

    /* The time is the one of the end of the picture */
    int64_t timestamp = frame.timestamp - kFrameDuration;
    notifyShutter(request->frame, timestamp);

    Image image(frame.data, mPipeline.stride(), mRunning->width, mRunning->height,
                &mMemory);
    image.setGrade(gradeOf(request->settings));
    if (mSensor.manual) {
        int brightness = image.brightness(
                mMeter.width ? mMeter : Rect{0, 0, mRunning->width, mRunning->height});

        if (mSensor.processor) updateFocus(brightness);
        if (mFrames < 3 || mFrames % 4 == 0 || longer) readState();
        if (longer)
            holdExposure(0);
        else
            updateExposure(brightness);
    }
    deliver(request, frame, &image, result(*request, timestamp));
}

/*
 * HDR+ measures with a few raw pictures, and takes the ones for the photo right
 * after. Going back to the preview for the requests in between takes two
 * seconds, so these get no picture.
 */
bool Camera::skip(Request* request) {
    auto isRawRequest = [](const Request& other) {
        return std::any_of(other.outputs.begin(), other.outputs.end(),
                           [](const auto& output) { return isRaw(output.format); });
    };

    if (mRunning != &mSensor.raw.mode || monotonic() > mHoldUntil) return false;
    /* These have to do something */
    if (value<uint8_t>(request->settings, ANDROID_CONTROL_AF_TRIGGER, 0) ||
        value<uint8_t>(request->settings, ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER, 0)) {
        mHoldUntil = 0;
        return false;
    }

    {
        std::unique_lock lock(mLock);
        mChanged.wait_for(lock, std::chrono::nanoseconds(kFrameDuration), [&] {
            return mExit || std::any_of(mRequests.begin(), mRequests.end(), isRawRequest);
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
    CameraMetadata metadata = result(*request, timestamp);
    const camera_metadata_t* settings = metadata.getAndLock();
    finish(request->frame, settings, buffers);
    metadata.unlock(settings);

    return true;
}

/*
 * Sets the exposure of the next raw picture while the chip still takes this one,
 * or it would take one more with the exposure of this one.
 */
void Camera::prepareNext() {
    CameraMetadata settings;

    {
        std::lock_guard lock(mLock);
        if (mRequests.empty()) return;
        const Request& next = mRequests.front();
        if (!exposureIsOff(next.settings) ||
            std::none_of(next.outputs.begin(), next.outputs.end(),
                         [](const auto& output) { return isRaw(output.format); }))
            return;
        settings = next.settings;
    }

    if (monotonic() - mShot <= kShotLate) setNext([&] { applyExposure(settings); });
    mUsable = mSequence;
}

/* It has to have begun with this one */
void Camera::setNext(const std::function<void()>& set) {
    int64_t age = monotonic() - mShot;

    if (age < kShotBegun) {
        usleep((kShotBegun - age) / 1000);
        /* There is only a rest of the preview yet, and the picture needs a buffer */
        mPipeline.drop();
    }
    /* From then on it reads as the one of the next */
    readState();
    int32_t exposure = mExposure, iso = mIso;
    set();
    mTakenExposure = exposure;
    mTakenIso = iso;
}

/* Of a size that the chip only sends as single pictures */
void Camera::processStill(Request* request) {
    std::vector<camera3_stream_buffer_t> done;
    Pipeline::Frame frame;
    CameraMetadata metadata;

    if (!isSingle(mRunning)) {
        /* The preview is what finds the exposure, the colours and the focus */
        if (!ensureStarted(mMode)) {
            fail(request);
            return;
        }
        apply(request->settings);
        /* The start sets it again, there is nothing to wait for */
        if (mSensor.processor && exposureIsOff(request->settings)) mUsable = mSequence;
        waitFor(mFrames < 15 ? 15 - mFrames : 1);
        if (!nextFrame(&frame)) {
            mPipeline.stop();
            fail(request);
            return;
        }
        mPipeline.queue(frame);
        readState();
        mFlash = wantsFlash(request->settings);
        mPipeline.stop();
        holdForStill(request->settings);
    } else {
        mFlash = wantsFlash(request->settings);
        /* What is automatic stays as it is for a series */
        if (exposureIsOff(request->settings)) applyExposure(request->settings);
        if (mSensor.processor &&
            whiteBalanceMode(request->settings) == ANDROID_CONTROL_AWB_MODE_OFF)
            applyWhiteBalance(request->settings);
        if (mSensor.processor && focusMode(request->settings) == ANDROID_CONTROL_AF_MODE_OFF)
            applyFocus(request->settings);
        /* A chip that takes single pictures has it with the next one */
        if (mSensor.processor) mUsable = mSequence;
    }

    /* Both are not from the same moment, but the chip has no other way */
    auto raw = std::find_if(request->outputs.begin(), request->outputs.end(), [](const auto& output) {
        return isRaw(output.format);
    });
    if (raw != request->outputs.end()) {
        if (!takeStill(&mSensor.raw.mode, exposureIsOff(request->settings), &frame)) {
            fail(request);
            return;
        }
        int64_t timestamp = frame.timestamp - kFrameDuration;
        notifyShutter(request->frame, timestamp);
        readState();
        metadata = result(*request, timestamp);
        bool ok = raw->format == HAL_PIXEL_FORMAT_RAW10
                          ? copyRaw(frame.data, mPipeline.stride(), raw->width, raw->height,
                                    *raw->buffer.buffer)
                          : unpackRaw(frame.data, mPipeline.stride(),
                                      mSensor.raw.format == V4L2_PIX_FMT_SRGGB10P, raw->width,
                                      raw->height, *raw->buffer.buffer);
        mPipeline.queue(frame);
        raw->buffer.release_fence = -1;
        raw->buffer.status = ok ? CAMERA3_BUFFER_STATUS_OK : CAMERA3_BUFFER_STATUS_ERROR;
        if (!ok) notifyError(request->frame, raw->buffer.stream, CAMERA3_MSG_ERROR_BUFFER);
        done.push_back(raw->buffer);
        request->outputs.erase(raw);
        if (request->outputs.empty()) {
            const camera_metadata_t* settings = metadata.getAndLock();
            finish(request->frame, settings, done);
            metadata.unlock(settings);
            mFlash = false;
            if (mSensor.processor && exposureIsOff(request->settings))
                mHoldUntil = monotonic() + kRawHold;
            return;
        }
    }

    /* What the first of the three has is known, a flash is only for one */
    bool hdr = !mFlash && done.empty() && mExposure && wantsHdr(request->settings);
    std::vector<v4l2_ext_control> darker, brighter;
    if (hdr) {
        int32_t exposure = 0, iso = 0;
        hdr = mPipeline.get(V4L2_CID_EXPOSURE_ABSOLUTE, &exposure) &&
              mPipeline.get(V4L2_CID_ISO_SENSITIVITY, &iso) && exposure;
        darker = exposureFrom(exposure, iso, kHdrDarker);
        brighter = exposureFrom(exposure, iso, kHdrBrighter);
    }

    if (!takeStill(mSensor.still.width ? &mSensor.still : mMode,
                   exposureIsOff(request->settings), &frame, darker)) {
        mFlash = false;
        if (done.empty()) {
            fail(request);
            return;
        }
        for (auto& output : request->outputs) {
            output.buffer.release_fence = -1;
            output.buffer.status = CAMERA3_BUFFER_STATUS_ERROR;
            notifyError(request->frame, output.buffer.stream, CAMERA3_MSG_ERROR_BUFFER);
            done.push_back(output.buffer);
        }
        const camera_metadata_t* settings = metadata.getAndLock();
        finish(request->frame, settings, done);
        metadata.unlock(settings);
        return;
    }
    if (done.empty()) {
        int64_t timestamp = frame.timestamp - kFrameDuration;
        notifyShutter(request->frame, timestamp);
        readState();
        metadata = result(*request, timestamp);
    }
    Image image(frame.data, mPipeline.stride(), mRunning->width, mRunning->height, &mMemory);
    image.setGrade(gradeOf(request->settings));
    deliver(request, frame, &image, metadata, std::move(done), hdr);
    mFlash = false;
    if (!hdr) return;

    /* The preview goes on when these are taken, and the rest is for the other thread */
    std::vector<std::vector<uint8_t>> others;
    Rect part = {};
    int width = 0, height = 0;
    for (const auto& output : request->outputs) {
        if (output.format != HAL_PIXEL_FORMAT_BLOB) continue;
        width = output.width;
        height = output.height;
        part = partOf(request->settings, width, height);
    }
    for (const auto& next : {brighter, {}}) {
        if (!width || !takeStill(&mSensor.still, false, &frame, next)) break;
        mTakenExposure = 0;
        Image other(frame.data, mPipeline.stride(), mRunning->width, mRunning->height, &mMemory);
        other.setGrade(gradeOf(request->settings));
        others.push_back(other.toI420(part, width, height));
        mPipeline.queue(frame);
    }

    std::lock_guard lock(mLock);
    for (auto& still : mStills)
        if (still.frame == request->frame) {
            still.others = std::move(others);
            still.waiting = false;
        }
    mChanged.notify_all();
}

/* With that many thirds of a stop more light */
std::vector<v4l2_ext_control> Camera::exposureFrom(int exposure, int iso, int steps) const {
    float time = exposure;

    if (steps < 0) {
        /* A short one shows the flicker of the lights */
        int gain = std::clamp(iso - kIsoLowest, 0, -steps);
        iso -= gain;
        time *= exp2f((steps + gain) / 3.0f);
    } else {
        float room = 3 * log2f(kExposureSteady * exp2f(kStillSteps / 3.0f) / time);
        int longer = std::clamp<int>(lroundf(room), 0, steps);
        time *= exp2f(longer / 3.0f);
        iso = std::max(iso, std::min(iso + steps - longer, kIsoHighest));
    }

    return {control(V4L2_CID_EXPOSURE_AUTO, V4L2_EXPOSURE_MANUAL),
            control(V4L2_CID_EXPOSURE_ABSOLUTE,
                    std::clamp<int32_t>(lroundf(time), kExposureMin, kExposureMax)),
            control(V4L2_CID_ISO_SENSITIVITY, iso)};
}

bool Camera::wantsHdr(const CameraMetadata& settings) const {
    return hasHdr(mSensor) && isPhoto(settings) && !exposureIsOff(settings) &&
           value<uint8_t>(settings, ANDROID_CONTROL_MODE, 0) == ANDROID_CONTROL_MODE_USE_SCENE_MODE &&
           value<uint8_t>(settings, ANDROID_CONTROL_SCENE_MODE, 0) == ANDROID_CONTROL_SCENE_MODE_HDR;
}

bool Camera::takeStill(const Mode* mode, bool byHand, Pipeline::Frame* frame,
                       const std::vector<v4l2_ext_control>& next) {
    if (mFlash) {
        mPipeline.set(V4L2_CID_FLASH_LED_MODE, V4L2_FLASH_LED_MODE_FLASH);
        mPipeline.set(V4L2_CID_FLASH_STROBE, 0);
    }

    /* What was set is for the pictures that are taken from here on */
    const int64_t start = monotonic();
    bool found = ensureStarted(mode);
    mTakenExposure = 0;
    if (found && mSensor.processor && byHand && mode == &mSensor.raw.mode) prepareNext();
    if (found && !next.empty()) setNext([&] { mPipeline.set(next); });
    while (found) {
        found = nextFrame(frame);
        if (!found || frame->timestamp > start + kStillMargin) break;
        mPipeline.queue(*frame);
    }
    if (mFlash) mPipeline.set(V4L2_CID_FLASH_LED_MODE, V4L2_FLASH_LED_MODE_NONE);
    if (!found) mPipeline.stop();
    /* The chip goes on with the next one right away */
    if (found) mShot = std::max(mShot, frame->timestamp);

    return found;
}

/*
 * The chip would start over with everything that is automatic. This is before
 * the start, so that the first picture has it already.
 */
void Camera::holdForStill(const CameraMetadata& settings) {
    if (!mSensor.manual) return;

    /* With the flash the chip measures again, with a flash before the one of the picture */
    if (mFlash) {
        if (!exposureIsOff(settings)) mPipeline.set(V4L2_CID_EXPOSURE_AUTO, V4L2_EXPOSURE_AUTO);
        return;
    }

    if (mExposure && !exposureIsOff(settings)) {
        /* The rate does not matter for a photo, the noise does */
        float room = 3 * log2f(kExposureSteady * exp2f(kStillSteps / 3.0f) / mExposure);
        int steps = std::clamp<int>(std::min<int>(lroundf(room), mIso - kIsoLowest), 0, kStillSteps);

        mPipeline.set({control(V4L2_CID_EXPOSURE_AUTO, V4L2_EXPOSURE_MANUAL),
                       control(V4L2_CID_EXPOSURE_ABSOLUTE,
                               std::clamp<int32_t>(lroundf(mExposure * exp2f(steps / 3.0f)),
                                                   kExposureMin, kExposureMax)),
                       control(V4L2_CID_ISO_SENSITIVITY, mIso - steps)});
    }
    if (mSensor.processor && mRed && mBlue && whiteBalanceMode(settings) == ANDROID_CONTROL_AWB_MODE_AUTO) {
        mPipeline.set({control(V4L2_CID_AUTO_N_PRESET_WHITE_BALANCE, V4L2_WHITE_BALANCE_MANUAL),
                       control(V4L2_CID_RED_BALANCE, std::clamp<int32_t>(mRed, 256, 8192)),
                       control(V4L2_CID_BLUE_BALANCE, std::clamp<int32_t>(mBlue, 256, 8192))});
    }
}

bool Camera::isDark() const {
    return mExposure >= kExposureSteady - 5 && kIsos[std::clamp<int>(mIso, 0, std::size(kIsos) - 1)] >= 640;
}

bool Camera::wantsFlash(const CameraMetadata& settings) const {
    if (!mSensor.flash || !isPhoto(settings)) return false;
    if (value<uint8_t>(settings, ANDROID_FLASH_MODE, 0) == ANDROID_FLASH_MODE_SINGLE &&
        (exposureIsOff(settings) || value<uint8_t>(settings, ANDROID_CONTROL_AE_MODE, 1) ==
                                            ANDROID_CONTROL_AE_MODE_ON))
        return true;
    if (exposureIsOff(settings)) return false;
    switch (value<uint8_t>(settings, ANDROID_CONTROL_AE_MODE, ANDROID_CONTROL_AE_MODE_ON)) {
        case ANDROID_CONTROL_AE_MODE_ON_ALWAYS_FLASH:
            return true;
        case ANDROID_CONTROL_AE_MODE_ON_AUTO_FLASH:
            return mDark;
        default:
            return false;
    }
}

/* Linear in between the points, that are pairs of the input and the output */
static float curveAt(const float* points, size_t count, float in) {
    size_t i = 1;

    while (i + 1 < count && points[i * 2] < in) i++;
    const float* from = points + (i - 1) * 2;
    const float* to = points + i * 2;
    float part = to[0] > from[0] ? std::clamp((in - from[0]) / (to[0] - from[0]), 0.0f, 1.0f) : 1;

    return from[1] + (to[1] - from[1]) * part;
}

const Grade* Camera::gradeOf(const CameraMetadata& settings) {
    if (!mSensor.processor) return nullptr;

    bool curves = value<uint8_t>(settings, ANDROID_TONEMAP_MODE, ANDROID_TONEMAP_MODE_FAST) ==
                  ANDROID_TONEMAP_MODE_CONTRAST_CURVE;
    bool colours = whiteBalanceMode(settings) == ANDROID_CONTROL_AWB_MODE_OFF &&
                   value<uint8_t>(settings, ANDROID_COLOR_CORRECTION_MODE,
                                  ANDROID_COLOR_CORRECTION_MODE_FAST) ==
                           ANDROID_COLOR_CORRECTION_MODE_TRANSFORM_MATRIX;
    if (!curves && !colours) return nullptr;

    static constexpr size_t kTones = std::size(kTone);
    static constexpr uint32_t kTags[3] = {ANDROID_TONEMAP_CURVE_RED, ANDROID_TONEMAP_CURVE_GREEN,
                                          ANDROID_TONEMAP_CURVE_BLUE};
    std::vector<float> channels[3], key;
    float wanted[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};

    for (int i = 0; i < 3; i++) {
        camera_metadata_ro_entry entry = settings.find(kTags[i]);

        if (curves && entry.count >= 4)
            channels[i].assign(entry.data.f, entry.data.f + entry.count);
        else
            channels[i].assign(kTone[0], kTone[0] + kTones * 2);
        key.push_back(channels[i].size());
        key.insert(key.end(), channels[i].begin(), channels[i].end());
    }
    if (colours) {
        camera_metadata_ro_entry entry = settings.find(ANDROID_COLOR_CORRECTION_TRANSFORM);

        if (entry.count == 9)
            for (int i = 0; i < 9; i++)
                wanted[i] = float(entry.data.r[i].numerator) /
                            (entry.data.r[i].denominator ? entry.data.r[i].denominator : 1);
        key.insert(key.end(), wanted, wanted + 9);
    }
    if (key == mGradeKey) return &mGrade;
    mGradeKey = key;

    /* The other way round */
    float inverse[kTones * 2];
    for (size_t i = 0; i < kTones; i++) {
        inverse[i * 2] = kTone[i][1];
        inverse[i * 2 + 1] = kTone[i][0];
    }
    for (int i = 0; i < 256; i++)
        mGrade.linear[i] = lroundf(curveAt(inverse, kTones, i / 255.0f) * 4095);
    for (int i = 0; i < 3; i++)
        for (int k = 0; k < 4096; k++)
            mGrade.curve[i][k] = lroundf(
                    std::clamp(curveAt(channels[i].data(), channels[i].size() / 2, k / 4095.0f),
                               0.0f, 1.0f) *
                    255);

    if (colours) {
        const float* c = kColours;
        float cofactors[9] = {c[4] * c[8] - c[5] * c[7], c[2] * c[7] - c[1] * c[8],
                              c[1] * c[5] - c[2] * c[4], c[5] * c[6] - c[3] * c[8],
                              c[0] * c[8] - c[2] * c[6], c[2] * c[3] - c[0] * c[5],
                              c[3] * c[7] - c[4] * c[6], c[1] * c[6] - c[0] * c[7],
                              c[0] * c[4] - c[1] * c[3]};
        float whole = c[0] * cofactors[0] + c[1] * cofactors[3] + c[2] * cofactors[6];

        for (int row = 0; row < 3; row++)
            for (int column = 0; column < 3; column++) {
                float sum = 0;
                for (int i = 0; i < 3; i++)
                    sum += wanted[row * 3 + i] * cofactors[i * 3 + column] / whole;
                mGrade.matrix[row * 3 + column] = lroundf(std::clamp(sum, -16.0f, 16.0f) * 1024);
            }
    } else {
        for (int i = 0; i < 9; i++) mGrade.matrix[i] = i % 4 ? 0 : 1024;
    }

    return &mGrade;
}

void Camera::applyLamp(const CameraMetadata& settings) {
    uint8_t ae = value<uint8_t>(settings, ANDROID_CONTROL_AE_MODE, ANDROID_CONTROL_AE_MODE_ON);
    bool own = ae == ANDROID_CONTROL_AE_MODE_ON || exposureIsOff(settings);
    bool on = own && value<uint8_t>(settings, ANDROID_FLASH_MODE, 0) == ANDROID_FLASH_MODE_TORCH;
    std::vector<v4l2_ext_control> controls = {
            control(V4L2_CID_FLASH_LED_MODE,
                    on ? V4L2_FLASH_LED_MODE_TORCH : V4L2_FLASH_LED_MODE_NONE)};

    if (replace(&mApplied, controls)) mPipeline.set(controls);
}

void Camera::deliver(Request* request, const Pipeline::Frame& frame, Image* image,
                     const CameraMetadata& metadata,
                     std::vector<camera3_stream_buffer_t> done, bool hdr) {
    for (auto& output : request->outputs) {
        Rect part = partOf(request->settings, output.width, output.height);

        output.buffer.release_fence = -1;
        if (output.format == HAL_PIXEL_FORMAT_BLOB) {
            Still still;

            still.frame = request->frame;
            still.settings = metadata;
            still.output = output;
            still.i420 = image->toI420(part, output.width, output.height);
            still.waiting = hdr;
            std::lock_guard lock(mLock);
            mStills.push_back(std::move(still));
            mChanged.notify_all();
            continue;
        }
        bool ok = image->toBuffer(*output.buffer.buffer, part, output.width, output.height,
                                 output.format == HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED);
        output.buffer.status = ok ? CAMERA3_BUFFER_STATUS_OK : CAMERA3_BUFFER_STATUS_ERROR;
        if (!ok) notifyError(request->frame, output.buffer.stream, CAMERA3_MSG_ERROR_BUFFER);
        done.push_back(output.buffer);
    }
    mPipeline.queue(frame);

    const camera_metadata_t* raw = metadata.getAndLock();
    finish(request->frame, raw, done);
    metadata.unlock(raw);
}

/* The part of the picture of the sensor that a stream of that size shows */
Rect Camera::partOf(const CameraMetadata& settings, int width, int height) const {
    Rect crop = {0, 0, mSensor.width, mSensor.height};
    camera_metadata_ro_entry entry = settings.find(ANDROID_SCALER_CROP_REGION);

    if (entry.count == 4 && entry.data.i32[2] > 0 && entry.data.i32[3] > 0)
        crop = {entry.data.i32[0], entry.data.i32[1], entry.data.i32[2], entry.data.i32[3]};

    Rect part = toPicture(crop);
    if (!part.width) part = {0, 0, mRunning->width, mRunning->height};

    return cropTo(part, width, height);
}

Rect Camera::toPicture(const Rect& rect) const {
    const Rect& area = mRunning->area;
    int left = std::max(rect.left, area.left), top = std::max(rect.top, area.top);
    int right = std::min(rect.left + rect.width, area.left + area.width);
    int bottom = std::min(rect.top + rect.height, area.top + area.height);

    if (right <= left || bottom <= top) return {};

    Rect part = {(left - area.left) * mRunning->width / area.width,
                 (top - area.top) * mRunning->height / area.height,
                 (right - left) * mRunning->width / area.width,
                 (bottom - top) * mRunning->height / area.height};
    part.width = std::max(part.width, 32);
    part.height = std::max(part.height, 32);
    part.left = std::min(part.left, mRunning->width - part.width);
    part.top = std::min(part.top, mRunning->height - part.height);

    return part;
}

/* The first one, if it has a weight */
Rect Camera::region(const CameraMetadata& settings, uint32_t tag) const {
    camera_metadata_ro_entry entry = settings.find(tag);

    if (entry.count < 5 || entry.data.i32[4] <= 0) return {};

    return {entry.data.i32[0], entry.data.i32[1], entry.data.i32[2] - entry.data.i32[0],
            entry.data.i32[3] - entry.data.i32[1]};
}

void Camera::apply(const CameraMetadata& settings) {
    auto changed = [this](uint32_t id, int32_t data) {
        for (auto& [known, last] : mApplied) {
            if (known != id) continue;
            if (last == data) return false;
            last = data;
            return true;
        }
        mApplied.push_back({id, data});
        return true;
    };

    int32_t brightness = value<int32_t>(settings, ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION, 0);
    if (changed(V4L2_CID_BRIGHTNESS, brightness)) mPipeline.set(V4L2_CID_BRIGHTNESS, brightness);

    if (mSensor.flash) applyLamp(settings);
    if (mSensor.processor) {
        applyWhiteBalance(settings);
        applyFocus(settings);
    } else {
        /* That one can keep the rate on its own */
        camera_metadata_ro_entry range = settings.find(ANDROID_CONTROL_AE_TARGET_FPS_RANGE);
        int32_t variable = range.count != 2 || range.data.i32[0] < 30;

        if (changed(V4L2_CID_EXPOSURE_AUTO_PRIORITY, variable))
            mPipeline.set(V4L2_CID_EXPOSURE_AUTO_PRIORITY, variable);
    }

    if (mSensor.manual) applyExposure(settings);

    int32_t locks = 0;
    if (value<uint8_t>(settings, ANDROID_CONTROL_AE_LOCK, 0)) locks |= V4L2_LOCK_EXPOSURE;
    if (mSensor.processor && value<uint8_t>(settings, ANDROID_CONTROL_AWB_LOCK, 0))
        locks |= V4L2_LOCK_WHITE_BALANCE;
    if (changed(V4L2_CID_3A_LOCK, locks)) mPipeline.set(V4L2_CID_3A_LOCK, locks);
}

/* The brightness of the picture has a curve, that is for the middle of it */
static constexpr float kStopsPerDoubling = 1.5f;

void Camera::applyExposure(const CameraMetadata& settings) {
    bool manual = exposureIsOff(settings);

    mMeter = toPicture(region(settings, ANDROID_CONTROL_AE_REGIONS));

    /*
     * The chip sends 30 pictures in a second at any exposure, but the same one
     * again when that is longer. It has no limit for it, so there is one here.
     */
    camera_metadata_ro_entry range = settings.find(ANDROID_CONTROL_AE_TARGET_FPS_RANGE);
    mSteady = mSensor.processor && !manual && range.count == 2 && range.data.i32[0] >= 30;
    mSteadyLocked = value<uint8_t>(settings, ANDROID_CONTROL_AE_LOCK, 0);
    if (!mSteady) mHeld = false;
    if (mHeld) {
        int32_t steps = value<int32_t>(settings, ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION, 0);
        mHeldBrightness *= exp2f((steps - mHeldSteps) * 0.25f / kStopsPerDoubling);
        mHeldSteps = steps;
        return;
    }
    mHeldSteps = value<int32_t>(settings, ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION, 0);

    if (!manual) {
        std::vector<v4l2_ext_control> controls = {
                control(V4L2_CID_EXPOSURE_AUTO, V4L2_EXPOSURE_AUTO)};
        if (replace(&mApplied, controls)) mPipeline.set(controls);
        return;
    }

    int64_t time = value<int64_t>(settings, ANDROID_SENSOR_EXPOSURE_TIME, kFrameDuration);
    int32_t iso = value<int32_t>(settings, ANDROID_SENSOR_SENSITIVITY, 100);
    /* What it does not have is to be less, not more: GCam drops what is brighter than asked for */
    auto below = std::upper_bound(std::begin(kIsos) + 1, std::end(kIsos), iso) - 1;
    int32_t exposure = std::clamp<int64_t>(time / 100000, kExposureMin, kExposureMax);
    std::vector<v4l2_ext_control> controls = {
            control(V4L2_CID_EXPOSURE_AUTO, V4L2_EXPOSURE_MANUAL),
            control(V4L2_CID_EXPOSURE_ABSOLUTE, exposure),
            control(V4L2_CID_ISO_SENSITIVITY, below - std::begin(kIsos))};
    if (replace(&mApplied, controls)) {
        mPipeline.set(controls);
        /* With a long one the same picture comes more than once */
        waitFor(kExposureLatency + std::max(exposure, mSet) / kExposureSteady);
        mSet = exposure;
        mExposure = 0;
        /* With single pictures this was in between two of them */
        mShot = monotonic();
    }
}

/* The exposure stays at the limit, and the sensitivity does the rest */
void Camera::updateExposure(int brightness) {
    int iso;

    if (!mSteady || mSteadyLocked || static_cast<int32_t>(mFrames - mHeldFrames) < 0) return;

    if (!mHeld) {
        if (mFrames < 10 || mExposure <= kExposureSteady + 5) return;
        iso = mIso + lroundf(3 * log2f(float(mExposure) / kExposureSteady));
        mHeldBrightness = std::clamp(brightness, 60, 130);
    } else {
        float wanted = mMeter.width
                               ? kAreaBrightness * exp2f(mHeldSteps * 0.25f / kStopsPerDoubling)
                               : mHeldBrightness;
        float stops = kStopsPerDoubling * log2f(wanted / std::max(brightness, 1));
        int steps = std::clamp<int>(lroundf(stops * 3), -6, 6);

        /* More than half a step off, or it goes back and forth */
        if (!steps || fabsf(stops * 3) < 0.8f) return;
        iso = mHeldIso + steps;
        if (iso < kIsoLowest) {
            /* Bright enough for the chip to stay below the limit */
            mHeld = false;
            mHeldFrames = mFrames + 20;
            return;
        }
    }
    iso = std::clamp<int>(iso, kIsoLowest, std::size(kIsos) - 1);
    if (mHeld && iso == mHeldIso) return;

    mHeld = true;
    mHeldIso = iso;
    holdExposure(0);
}

/* With a longer exposure instead of that many steps of the sensitivity */
void Camera::holdExposure(int steps) {
    std::vector<v4l2_ext_control> controls = {
            control(V4L2_CID_EXPOSURE_AUTO, V4L2_EXPOSURE_MANUAL),
            control(V4L2_CID_EXPOSURE_ABSOLUTE, lroundf(kExposureSteady * exp2f(steps / 3.0f))),
            control(V4L2_CID_ISO_SENSITIVITY, mHeldIso - steps)};

    if (replace(&mApplied, controls)) mPipeline.set(controls);
    mHeldFrames = mFrames + kExposureLatency + 1;
}

void Camera::applyWhiteBalance(const CameraMetadata& settings) {
    int32_t preset = V4L2_WHITE_BALANCE_AUTO;

    switch (whiteBalanceMode(settings)) {
        case ANDROID_CONTROL_AWB_MODE_OFF: {
            camera_metadata_ro_entry gains = settings.find(ANDROID_COLOR_CORRECTION_GAINS);
            float red = 1.8f, blue = 1.6f;

            if (gains.count == 4 && gains.data.f[1] > 0) {
                red = gains.data.f[0] / gains.data.f[1];
                blue = gains.data.f[3] / gains.data.f[1];
            }
            std::vector<v4l2_ext_control> controls = {
                    control(V4L2_CID_AUTO_N_PRESET_WHITE_BALANCE, V4L2_WHITE_BALANCE_MANUAL),
                    control(V4L2_CID_RED_BALANCE,
                            std::clamp<int32_t>(lroundf(red * kGainOne), 256, 8192)),
                    control(V4L2_CID_BLUE_BALANCE,
                            std::clamp<int32_t>(lroundf(blue * kGainOne), 256, 8192))};
            if (replace(&mApplied, controls)) {
                mPipeline.set(controls);
                waitFor(kWhiteBalanceLatency);
                mExposure = 0;
            }
            return;
        }
        case ANDROID_CONTROL_AWB_MODE_INCANDESCENT:
            preset = V4L2_WHITE_BALANCE_INCANDESCENT;
            break;
        case ANDROID_CONTROL_AWB_MODE_FLUORESCENT:
            preset = V4L2_WHITE_BALANCE_FLUORESCENT;
            break;
        case ANDROID_CONTROL_AWB_MODE_DAYLIGHT:
            preset = V4L2_WHITE_BALANCE_DAYLIGHT;
            break;
        case ANDROID_CONTROL_AWB_MODE_CLOUDY_DAYLIGHT:
            preset = V4L2_WHITE_BALANCE_CLOUDY;
            break;
        default:
            break;
    }
    std::vector<v4l2_ext_control> controls = {
            control(V4L2_CID_AUTO_N_PRESET_WHITE_BALANCE, preset)};
    if (replace(&mApplied, controls)) mPipeline.set(controls);
}

static bool isContinuous(uint8_t mode) {
    return mode == ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE ||
           mode == ANDROID_CONTROL_AF_MODE_CONTINUOUS_VIDEO;
}

static bool isScanning(uint8_t state) {
    return state == ANDROID_CONTROL_AF_STATE_PASSIVE_SCAN ||
           state == ANDROID_CONTROL_AF_STATE_ACTIVE_SCAN;
}

void Camera::startFocus(uint8_t state) {
    int32_t range = mFocusMode == ANDROID_CONTROL_AF_MODE_MACRO ? V4L2_AUTO_FOCUS_RANGE_MACRO
                                                                : V4L2_AUTO_FOCUS_RANGE_NORMAL;

    mPipeline.set(V4L2_CID_AUTO_FOCUS_RANGE, range);
    /* The position that was set by hand is gone after that */
    mApplied.erase(std::remove_if(mApplied.begin(), mApplied.end(),
                                  [](const auto& pair) {
                                      return pair.first == V4L2_CID_FOCUS_ABSOLUTE;
                                  }),
                   mApplied.end());
    if (mPipeline.set(V4L2_CID_AUTO_FOCUS_START, 0)) {
        mFocusState = state;
        mFocusFrames = 0;
    }
}

void Camera::applyFocus(const CameraMetadata& settings) {
    uint8_t mode = focusMode(settings);
    uint8_t trigger =
            value<uint8_t>(settings, ANDROID_CONTROL_AF_TRIGGER, ANDROID_CONTROL_AF_TRIGGER_IDLE);

    /* It is for the next focus, only the end of it is for now */
    Rect area = toPicture(region(settings, ANDROID_CONTROL_AF_REGIONS));
    v4l2_rect chosen = {0, 0, kAreaAll, kAreaAll};
    if (area.width)
        chosen = {area.left, area.top, static_cast<uint32_t>(area.width),
                  static_cast<uint32_t>(area.height)};
    if (memcmp(&chosen, &mFocusArea, sizeof(chosen))) {
        mFocusArea = chosen;
        mPipeline.set(V4L2_CID_CE1502_FOCUS_AREA, chosen);
    }

    if (mode != mFocusMode) {
        /* There is no difference in between the two continuous ones */
        if (!isContinuous(mode) || !isContinuous(mFocusMode)) {
            if (isScanning(mFocusState)) mPipeline.set(V4L2_CID_AUTO_FOCUS_STOP, 0);
            mFocusState = ANDROID_CONTROL_AF_STATE_INACTIVE;
            mFocusLockWanted = false;
            mFocusBrightness = -1;
        }
        mFocusMode = mode;
    }

    if (mode == ANDROID_CONTROL_AF_MODE_OFF) {
        float diopters = value<float>(settings, ANDROID_LENS_FOCUS_DISTANCE, 0.0f);
        int32_t position = kLensFar + lroundf(std::clamp(diopters, 0.0f, kDioptersMax) /
                                              kDioptersMax * (kLensNear - kLensFar));
        std::vector<v4l2_ext_control> controls = {control(V4L2_CID_FOCUS_ABSOLUTE, position)};
        if (replace(&mApplied, controls)) {
            mPipeline.set(controls);
            waitFor(kLensLatency);
            mLens = position;
        }
        return;
    }

    if (trigger == ANDROID_CONTROL_AF_TRIGGER_CANCEL) {
        if (isScanning(mFocusState)) mPipeline.set(V4L2_CID_AUTO_FOCUS_STOP, 0);
        mFocusState = ANDROID_CONTROL_AF_STATE_INACTIVE;
        mFocusLockWanted = false;
        mFocusBrightness = -1;
    } else if (trigger == ANDROID_CONTROL_AF_TRIGGER_START) {
        if (!isContinuous(mode)) {
            startFocus(ANDROID_CONTROL_AF_STATE_ACTIVE_SCAN);
        } else if (mFocusState == ANDROID_CONTROL_AF_STATE_PASSIVE_FOCUSED) {
            mFocusState = ANDROID_CONTROL_AF_STATE_FOCUSED_LOCKED;
        } else if (mFocusState == ANDROID_CONTROL_AF_STATE_PASSIVE_SCAN) {
            mFocusLockWanted = true;
        } else if (mFocusState == ANDROID_CONTROL_AF_STATE_INACTIVE ||
                   mFocusState == ANDROID_CONTROL_AF_STATE_PASSIVE_UNFOCUSED) {
            mFocusLockWanted = true;
            startFocus(ANDROID_CONTROL_AF_STATE_PASSIVE_SCAN);
        }
    }
}

/* The chip focuses once, the continuous modes are made of that */
void Camera::updateFocus(int brightness) {
    mFocusFrames++;

    if (isScanning(mFocusState)) {
        int32_t status = V4L2_AUTO_FOCUS_STATUS_IDLE;

        mPipeline.get(V4L2_CID_AUTO_FOCUS_STATUS, &status);
        /* It is not busy yet right after the start */
        if (status == V4L2_AUTO_FOCUS_STATUS_BUSY || mFocusFrames < 3) return;

        bool focused = status == V4L2_AUTO_FOCUS_STATUS_REACHED;
        bool lock = mFocusState == ANDROID_CONTROL_AF_STATE_ACTIVE_SCAN || mFocusLockWanted;
        if (lock)
            mFocusState = focused ? ANDROID_CONTROL_AF_STATE_FOCUSED_LOCKED
                                  : ANDROID_CONTROL_AF_STATE_NOT_FOCUSED_LOCKED;
        else
            mFocusState = focused ? ANDROID_CONTROL_AF_STATE_PASSIVE_FOCUSED
                                  : ANDROID_CONTROL_AF_STATE_PASSIVE_UNFOCUSED;
        mFocusLockWanted = false;
        mFocusBrightness = brightness;
        mFocusChanged = 0;
        mFocusFrames = 0;
        return;
    }

    if (!isContinuous(mFocusMode) || mFocusState == ANDROID_CONTROL_AF_STATE_FOCUSED_LOCKED ||
        mFocusState == ANDROID_CONTROL_AF_STATE_NOT_FOCUSED_LOCKED)
        return;

    /* The exposure comes first, it takes some pictures at the start */
    if (mFocusBrightness < 0) {
        if (mFrames > 15) startFocus(ANDROID_CONTROL_AF_STATE_PASSIVE_SCAN);
        return;
    }
    /* Another scene, and that for some time */
    if (abs(brightness - mFocusBrightness) * 5 > std::max(mFocusBrightness, 20))
        mFocusChanged++;
    else
        mFocusChanged = 0;
    if (mFocusChanged > 15 && mFocusFrames > 45) startFocus(ANDROID_CONTROL_AF_STATE_PASSIVE_SCAN);
}

void Camera::readState() {
    std::vector<v4l2_ext_control> controls = {
            control(V4L2_CID_EXPOSURE_ABSOLUTE, 0), control(V4L2_CID_ISO_SENSITIVITY, 0),
            control(V4L2_CID_RED_BALANCE, 0), control(V4L2_CID_BLUE_BALANCE, 0)};

    if (mSensor.processor) controls.push_back(control(V4L2_CID_FOCUS_ABSOLUTE, 0));
    if (!mPipeline.get(&controls)) return;
    mExposure = controls[0].value;
    mIso = controls[1].value;
    if (mTakenExposure) {
        mExposure = mTakenExposure;
        mIso = mTakenIso;
        mTakenExposure = 0;
    }
    mRed = controls[2].value;
    mBlue = controls[3].value;
    if (mSensor.processor) mLens = controls[4].value;
    if (!isSingle(mRunning)) mDark = isDark();
}

CameraMetadata Camera::result(const Request& request, int64_t timestamp) {
    CameraMetadata m(request.settings);
    bool off = modeIsOff(m);
    bool aeOff = off || value<uint8_t>(m, ANDROID_CONTROL_AE_MODE, 1) == ANDROID_CONTROL_AE_MODE_OFF;
    bool awbOff =
            off || value<uint8_t>(m, ANDROID_CONTROL_AWB_MODE, 1) == ANDROID_CONTROL_AWB_MODE_OFF;
    uint8_t aeState = ANDROID_CONTROL_AE_STATE_CONVERGED;
    uint8_t awbState = ANDROID_CONTROL_AWB_STATE_CONVERGED;

    if (aeOff || !mSensor.manual)
        aeState = aeOff ? ANDROID_CONTROL_AE_STATE_INACTIVE : ANDROID_CONTROL_AE_STATE_CONVERGED;
    else if (mFrames < 10 && !mHeld && !isSingle(mRunning))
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
    if (mSensor.flash)
        flashState = mFlash || value<uint8_t>(m, ANDROID_FLASH_MODE, 0) == ANDROID_FLASH_MODE_TORCH
                             ? ANDROID_FLASH_STATE_FIRED
                             : ANDROID_FLASH_STATE_READY;
    put(&m, ANDROID_FLASH_STATE, flashState);
    put<uint8_t>(&m, ANDROID_LENS_STATE, isScanning(mFocusState) ? ANDROID_LENS_STATE_MOVING
                                                                 : ANDROID_LENS_STATE_STATIONARY);
    put<uint8_t>(&m, ANDROID_REQUEST_PIPELINE_DEPTH, kMaxRequests);
    put<int64_t>(&m, ANDROID_SENSOR_TIMESTAMP, timestamp);
    put<int64_t>(&m, ANDROID_SENSOR_ROLLING_SHUTTER_SKEW, kFrameDuration);
    put<uint8_t>(&m, ANDROID_STATISTICS_SCENE_FLICKER, ANDROID_STATISTICS_SCENE_FLICKER_NONE);
    put<int64_t>(&m, ANDROID_SENSOR_FRAME_DURATION, kFrameDuration);

    if (!mSensor.manual) return m;

    if (mExposure) {
        const float gains[4] = {float(mRed) / kGainOne, 1.0f, 1.0f, float(mBlue) / kGainOne};

        put<int64_t>(&m, ANDROID_SENSOR_EXPOSURE_TIME, mExposure * 100000LL);
        put<int64_t>(&m, ANDROID_SENSOR_FRAME_DURATION,
                     std::max(kFrameDuration, static_cast<int64_t>(mExposure) * 100000LL));
        put<int32_t>(&m, ANDROID_SENSOR_SENSITIVITY,
                     kIsos[std::clamp<int>(mIso, 0, std::size(kIsos) - 1)]);
        m.update(ANDROID_COLOR_CORRECTION_GAINS, gains, 4);
        if (mSensor.raw.mode.width && mRed && mBlue) {
            const double iso = kIsos[std::clamp<int>(mIso, 0, std::size(kIsos) - 1)] / 100.0;
            const camera_metadata_rational neutral[3] = {{kGainOne, mRed}, {1, 1}, {kGainOne, mBlue}};
            double noise[8];

            for (int i = 0; i < 4; i++) {
                noise[i * 2] = mSensor.raw.shot[(i + 1) / 2] * iso;
                noise[i * 2 + 1] = mSensor.raw.read * iso * iso;
            }
            m.update(ANDROID_SENSOR_NEUTRAL_COLOR_POINT, neutral, 3);
            m.update(ANDROID_SENSOR_NOISE_PROFILE, noise, 8);
            put<float>(&m, ANDROID_SENSOR_GREEN_SPLIT, 1.0f);
        }
    }
    if (!mSensor.processor) return m;

    /* What the chip uses, where the app leaves it to that */
    if (value<uint8_t>(m, ANDROID_TONEMAP_MODE, ANDROID_TONEMAP_MODE_FAST) !=
        ANDROID_TONEMAP_MODE_CONTRAST_CURVE)
        for (uint32_t tag :
             {ANDROID_TONEMAP_CURVE_RED, ANDROID_TONEMAP_CURVE_GREEN, ANDROID_TONEMAP_CURVE_BLUE})
            m.update(tag, kTone[0], std::size(kTone) * 2);
    if (!awbOff || value<uint8_t>(m, ANDROID_COLOR_CORRECTION_MODE,
                                  ANDROID_COLOR_CORRECTION_MODE_FAST) !=
                           ANDROID_COLOR_CORRECTION_MODE_TRANSFORM_MATRIX) {
        camera_metadata_rational colours[9];
        for (int i = 0; i < 9; i++)
            colours[i] = {static_cast<int32_t>(lroundf(kColours[i] * 1000)), 1000};
        m.update(ANDROID_COLOR_CORRECTION_TRANSFORM, colours, 9);
    }
    if (value<uint8_t>(m, ANDROID_STATISTICS_LENS_SHADING_MAP_MODE,
                       ANDROID_STATISTICS_LENS_SHADING_MAP_MODE_OFF) ==
        ANDROID_STATISTICS_LENS_SHADING_MAP_MODE_ON) {
        const std::vector<float> map(kShadingWidth * kShadingHeight * 4, 1.0f);
        m.update(ANDROID_STATISTICS_LENS_SHADING_MAP, map.data(), map.size());
    }
    put<float>(&m, ANDROID_LENS_FOCUS_DISTANCE,
               std::clamp(float(mLens - kLensFar) / (kLensNear - kLensFar), 0.0f, 1.0f) *
                       kDioptersMax);

    return m;
}

void Camera::notifyShutter(uint32_t frame, int64_t timestamp) {
    camera3_notify_msg_t message = {};

    message.type = CAMERA3_MSG_SHUTTER;
    message.message.shutter.frame_number = frame;
    message.message.shutter.timestamp = timestamp;
    mCallbacks->notify(mCallbacks, &message);
}

void Camera::notifyError(uint32_t frame, camera3_stream_t* stream, int error) {
    camera3_notify_msg_t message = {};

    message.type = CAMERA3_MSG_ERROR;
    message.message.error.frame_number = frame;
    message.message.error.error_stream = stream;
    message.message.error.error_code = error;
    mCallbacks->notify(mCallbacks, &message);
}

void Camera::fail(Request* request) {
    std::vector<camera3_stream_buffer_t> buffers;

    notifyError(request->frame, nullptr, CAMERA3_MSG_ERROR_REQUEST);
    for (auto& output : request->outputs) {
        /* The one who takes it back waits for what was not waited for here */
        output.buffer.release_fence = output.buffer.acquire_fence;
        output.buffer.acquire_fence = -1;
        output.buffer.status = CAMERA3_BUFFER_STATUS_ERROR;
        buffers.push_back(output.buffer);
    }
    finish(request->frame, nullptr, buffers);
}

void Camera::finish(uint32_t frame, const camera_metadata_t* result,
                    const std::vector<camera3_stream_buffer_t>& buffers) {
    camera3_capture_result_t capture = {};

    capture.frame_number = frame;
    capture.result = result;
    capture.num_output_buffers = buffers.size();
    capture.output_buffers = buffers.data();
    capture.partial_result = result ? 1 : 0;
    mCallbacks->process_capture_result(mCallbacks, &capture);
}
