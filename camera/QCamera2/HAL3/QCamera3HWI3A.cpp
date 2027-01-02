/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The exposure, the white balance, the focus and the lamp. Elsewhere that is of
 * the camera daemon, here the chip of the sensor does most of it.
 */

#define LOG_TAG "QCamera3HWI3A"

#include <hardware/camera3.h>
#include <log/log.h>
#include <math.h>
#include <string.h>

#include <algorithm>

#include "QCamera3HALHeader.h"
#include "QCamera3HWI.h"

void QCamera3HardwareInterface::setFrameParameters(const CameraMetadata& settings) {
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
    if (changed(V4L2_CID_BRIGHTNESS, brightness))
        mCameraHandle.setParm(V4L2_CID_BRIGHTNESS, brightness);

    if (mCapability.flash) applyLamp(settings);
    if (mCapability.balance) applyWhiteBalance(settings);
    if (mCapability.processor) {
        applyFocus(settings);
    } else {
        /* That one can keep the rate on its own */
        camera_metadata_ro_entry range = settings.find(ANDROID_CONTROL_AE_TARGET_FPS_RANGE);
        int32_t variable = range.count != 2 || range.data.i32[0] < 30;

        if (changed(V4L2_CID_EXPOSURE_AUTO_PRIORITY, variable))
            mCameraHandle.setParm(V4L2_CID_EXPOSURE_AUTO_PRIORITY, variable);
    }

    if (mCapability.manual) applyExposure(settings);

    int32_t locks = 0;
    if (value<uint8_t>(settings, ANDROID_CONTROL_AE_LOCK, 0)) locks |= V4L2_LOCK_EXPOSURE;
    if (mCapability.balance && value<uint8_t>(settings, ANDROID_CONTROL_AWB_LOCK, 0))
        locks |= V4L2_LOCK_WHITE_BALANCE;
    if (changed(V4L2_CID_3A_LOCK, locks)) mCameraHandle.setParm(V4L2_CID_3A_LOCK, locks);
}

void QCamera3HardwareInterface::applyLamp(const CameraMetadata& settings) {
    uint8_t ae = value<uint8_t>(settings, ANDROID_CONTROL_AE_MODE, ANDROID_CONTROL_AE_MODE_ON);
    bool own = ae == ANDROID_CONTROL_AE_MODE_ON || exposureIsOff(settings);
    bool on = own && value<uint8_t>(settings, ANDROID_FLASH_MODE, 0) == ANDROID_FLASH_MODE_TORCH;
    std::vector<v4l2_ext_control> controls = {control(
            V4L2_CID_FLASH_LED_MODE, on ? V4L2_FLASH_LED_MODE_TORCH : V4L2_FLASH_LED_MODE_NONE)};

    mLamp = on;

    if (replace(&mApplied, controls)) mCameraHandle.setParm(controls);
}

static bool areSame(const CameraMetadata& settings, const CameraMetadata& before,
                    std::initializer_list<uint32_t> tags) {
    return std::all_of(tags.begin(), tags.end(), [&](uint32_t tag) {
        camera_metadata_ro_entry a = settings.find(tag), b = before.find(tag);

        return a.count == b.count &&
               (!a.count ||
                !memcmp(a.data.u8, b.data.u8, a.count * camera_metadata_type_size[a.type]));
    });
}

static bool isSameLight(const CameraMetadata& settings, const CameraMetadata& before) {
    return areSame(
            settings, before,
            {ANDROID_CONTROL_MODE, ANDROID_CONTROL_AE_MODE, ANDROID_CONTROL_AE_LOCK,
             ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION, ANDROID_CONTROL_AE_REGIONS,
             ANDROID_CONTROL_AWB_MODE, ANDROID_CONTROL_AWB_LOCK, ANDROID_COLOR_CORRECTION_GAINS,
             ANDROID_FLASH_MODE, ANDROID_SENSOR_EXPOSURE_TIME, ANDROID_SENSOR_SENSITIVITY});
}

/* Whether there is nothing to do for the settings after the ones of before */
static bool isSame3A(const CameraMetadata& settings, const CameraMetadata& before) {
    return !value<uint8_t>(settings, ANDROID_CONTROL_AF_TRIGGER, 0) &&
           isSameLight(settings, before) &&
           areSame(settings, before,
                   {ANDROID_CONTROL_AF_MODE, ANDROID_CONTROL_AF_REGIONS,
                    ANDROID_LENS_FOCUS_DISTANCE, ANDROID_SCALER_CROP_REGION});
}

/*
 * While the chip sends one large picture after the other it takes the settings
 * as in the preview. It starts with the exposure and the colours that were there
 * before. When it looks for them again it is off for more than a second, so that
 * is only for another scene or other settings.
 */
void QCamera3HardwareInterface::applyBurst(const CameraMetadata& settings) {
    const bool same = isSame3A(settings, mBurstSettings);

    if (mBurstHeld && !exposureIsOff(settings) &&
        (mBurstFrames < kBurstHeld || value<uint8_t>(settings, ANDROID_CONTROL_AE_LOCK, 0) ||
         (mBurstChanged < kBurstChanged && isSameLight(settings, mBurstSettings)))) {
        if (!same) applyFocus(settings);
        /* What is not for the light. The rest of it is still to be done */
        if (isSameLight(settings, mBurstSettings)) mBurstSettings = settings;
        return;
    }

    if (mBurstHeld || !same) {
        mHeld = false;
        setFrameParameters(settings);
    }
    mBurstHeld = false;
    mBurstSettings = settings;
}

void QCamera3HardwareInterface::updateBurst(int brightness) {
    if (mBurstFrames <= 1) {
        mBurstBrightness = brightness;
        mBurstChanged = 0;
    } else if (mBurstChanged < kBurstChanged) {
        bool changed = abs(brightness - mBurstBrightness) * 8 > std::max(mBurstBrightness, 20);
        mBurstChanged = changed ? mBurstChanged + 1 : 0;
    }
}

/* The fine part is only there with the chip that has a processor */
std::vector<v4l2_ext_control> QCamera3HardwareInterface::exposureOf(int32_t time, int32_t iso,
                                                                    int32_t fine) const {
    std::vector<v4l2_ext_control> controls = {
            control(V4L2_CID_EXPOSURE_AUTO, V4L2_EXPOSURE_MANUAL),
            control(V4L2_CID_EXPOSURE_ABSOLUTE, time), control(V4L2_CID_ISO_SENSITIVITY, iso)};

    if (mCapability.processor) controls.push_back(control(V4L2_CID_CE1502_ISO_FINE, fine));

    return controls;
}

/* The brightness of the picture has a curve, that is for the middle of it */
static constexpr float kStopsPerDoubling = 1.5f;

void QCamera3HardwareInterface::applyExposure(const CameraMetadata& settings, bool burst) {
    bool manual = exposureIsOff(settings);
    const cam_rect_t meter = toPicture(region(settings, ANDROID_CONTROL_AE_REGIONS));
    const int steps = value<int32_t>(settings, ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION, 0);

    if (steps != mHeldSteps || memcmp(&meter, &mMeter, sizeof(meter))) mHeldQuick = true;
    mMeter = meter;
    mHeldSteps = steps;

    /*
     * The chip sends 30 pictures in a second at any exposure, but the same one
     * again when that is longer. It has no limit for it, so there is one here.
     */
    camera_metadata_ro_entry range = settings.find(ANDROID_CONTROL_AE_TARGET_FPS_RANGE);
    int32_t rate = range.count == 2 ? std::max(range.data.i32[0], 1) : 30;
    mSteadyLimit = std::clamp(10000 / rate, kExposureSteady, kExposureLongest);
    mSteady = mCapability.processor && !manual;
    mSteadyLocked = value<uint8_t>(settings, ANDROID_CONTROL_AE_LOCK, 0);
    if (!mSteady) mHeld = false;
    if (mHeld) return;

    if (!manual) {
        std::vector<v4l2_ext_control> controls = {
                control(V4L2_CID_EXPOSURE_AUTO, V4L2_EXPOSURE_AUTO)};
        if (replace(&mApplied, controls)) {
            mCameraHandle.setParm(controls);
            /* For some pictures there still is the one from before */
            mCalm = -2 * static_cast<int>(kExposureLatency);
        }
        return;
    }

    int64_t time = value<int64_t>(settings, ANDROID_SENSOR_EXPOSURE_TIME, kFrameDuration);
    int32_t iso = value<int32_t>(settings, ANDROID_SENSOR_SENSITIVITY, 100);
    /* What it does not have is to be less, not more: GCam drops what is brighter than asked for */
    auto below = std::upper_bound(std::begin(kIsos) + 1, std::end(kIsos), iso) - 1;
    int32_t exposure = std::clamp<int64_t>(time / 100000, kExposureMin, kExposureMax);
    std::vector<v4l2_ext_control> controls =
            exposureOf(exposure, below - std::begin(kIsos), 0);
    std::vector<std::pair<uint32_t, int32_t>> applied = mApplied;
    bool changed = replace(&applied, controls);
    if (changed && isFocusing() && (mBurst || !isSingle(mRunning))) {
        /* The chip ignores it while it focuses. What the app asked for has to end first */
        if (mFocusState != ANDROID_CONTROL_AF_STATE_PASSIVE_SCAN || mFocusLockWanted) return;
        mCameraHandle.setParm(V4L2_CID_AUTO_FOCUS_STOP, 0);
        mFocusState = ANDROID_CONTROL_AF_STATE_INACTIVE;
        mFocusBrightness = -1;
    }
    mApplied = std::move(applied);
    mFocusRenew |= changed;
    /* Both at once, or the chip takes one more single picture in between */
    if (burst) controls.push_back(control(V4L2_CID_CE1502_BURST, 1));
    if (changed || burst) mCameraHandle.setParm(controls);
    if (changed) {
        /* With a long one the same picture comes more than once */
        waitFor(kExposureLatency + std::max(exposure, mSet) / kExposureSteady);
        mSet = exposure;
        mExposure = 0;
        /* With single pictures this was in between two of them */
        mShot = monotonic();
    }
}

static float stopsOf(float ratio) {
    return 100 * log2f(ratio);
}

/*
 * The chip changes its exposure in one go, by half a stop and more, which looks
 * like a flicker. So this is done here, with a small change for every picture.
 */
void QCamera3HardwareInterface::updateExposure(int brightness) {
    if (!mSteady || mSteadyLocked) return;

    if (!mHeld) {
        /* When the chip is done with the start */
        const bool calm = abs(brightness - mLastBrightness) * 25 <= std::max(brightness, 25);

        mCalm = calm || mCalm < 0 ? mCalm + 1 : 0;
        mLastBrightness = brightness;
        if (mFrames < 10 || mCalm < 0 || (mCalm < 8 && mFrames < 40) || isFocusing()) return;
        readState();
        if (!mExposure) return;

        mHeldTotal = stopsOf(float(mExposure) / kExposureSteady) +
                     stopsOf(kIsos[std::clamp<int>(mIso, 0, std::size(kIsos) - 1)] / 100.0f) +
                     mIsoFine;
        mHeldStart = mHeldTotal;
        mHeldBrightness = std::clamp(
                brightness / exp2f(mHeldSteps * 0.25f / kStopsPerDoubling), 75.0f, 125.0f);
        mHeldTime = mExposure;
        mHeldMoving = false;
        mHeldRenew = false;
        mFocusLight = mHeldTotal - mHeldSteps * 25;
        mHeld = true;
        std::fill(std::begin(mHeldPast), std::end(mHeldPast), mHeldTotal);
        splitExposure();
        holdExposure(0);
        return;
    }

    const unsigned int kPast = std::size(mHeldPast);
    const float seen = mHeldPast[(mFrames - kHeldLatency) % kPast];

    mHeldPast[mFrames % kPast] = mHeldTotal;

    /* The chip has an own idea of some scenes. That is not for another one */
    const float own = (mHeldBrightness - kSceneBrightness) *
                      exp2f(-fabsf(mHeldTotal - mHeldStart) / 100);
    float wanted = mMeter.width ? kAreaBrightness : kSceneBrightness + own;
    wanted = std::min(wanted * exp2f(mHeldSteps * 0.25f / kStopsPerDoubling), 200.0f);

    float off = kStopsPerDoubling * stopsOf(wanted / std::max(brightness, 1));
    /* There is more of it than what the picture can show */
    if (brightness > 220) off -= 100;
    /* Where it is that dark the curve of the picture is another one */
    off = std::min(off, 300.0f);

    const float darkest = stopsOf(float(kExposureMin) / kExposureSteady);
    const float brightest = stopsOf(float(mSteadyLimit) / kExposureSteady) + 400;
    const float missing = std::clamp(seen + off, darkest, brightest) - mHeldTotal;

    /* The chip ignores it while it focuses */
    if (isFocusing()) {
        mHeldRenew = true;
        return;
    }

    /* Not for every little thing that moves, but then all the way */
    mHeldMoving = fabsf(missing) > (mHeldMoving || mHeldQuick ? 4 : 12);
    if (!mHeldMoving) mHeldQuick = false;
    if (mHeldMoving) {
        const float most = mHeldQuick ? 45 : fabsf(missing) > 200 ? 20 : 10;
        float step = std::clamp(missing / (mHeldQuick ? 3 : 5), -most, most);

        if (fabsf(step) < 1) step = copysignf(1, missing);
        mHeldTotal += step;
        mHeldPast[mFrames % kPast] = mHeldTotal;
    }

    const int32_t time = mHeldTime;
    splitExposure();
    if (time != mHeldTime) {
        /* Too early the time is there one picture before the sensitivity */
        int64_t age = monotonic() - mFrameTime;
        if (age < kHeldEarliest) usleep((kHeldEarliest - age) / 1000);
    }
    if (mHeldRenew) {
        mHeldRenew = false;
        mApplied.erase(std::remove_if(mApplied.begin(), mApplied.end(),
                                      [](const auto& pair) {
                                          return pair.first == V4L2_CID_CE1502_ISO_FINE;
                                      }),
                       mApplied.end());
    }
    holdExposure(0);
}

/*
 * Only times in which the lights flicker as often as in any other picture, as
 * long as it is not too bright for that. The longest one that there is enough
 * sensitivity left for, and above 1/30 s not before it gets noisy.
 */
void QCamera3HardwareInterface::splitExposure() {
    static constexpr int32_t kTimes[] = {kExposureLongest, 500, kExposureSteady, 250, 167, 83};

    for (int32_t time : kTimes) {
        float gain = mHeldTotal - stopsOf(float(time) / kExposureSteady);
        float least = time == kExposureLongest ? 70 : 0;

        if (time > mSteadyLimit) continue;
        /* Or it goes back and forth */
        if (time > mHeldTime) least += 15;
        if (gain < least) continue;
        mHeldTime = time;
        mHeldGain = std::clamp<int>(lroundf(gain), 0, 400);
        return;
    }
    mHeldTime = std::clamp<int32_t>(kExposureSteady * exp2f(mHeldTotal / 100), kExposureMin, 83);
    mHeldGain = std::clamp<int>(
            lroundf(mHeldTotal - stopsOf(float(mHeldTime) / kExposureSteady)), 0, 400);
}

/* With a longer exposure instead of that many hundredths of a stop of the sensitivity */
void QCamera3HardwareInterface::holdExposure(int longer) {
    const int gain = mHeldGain - longer;
    const auto* iso = std::min_element(
            std::begin(kIsos) + kIsoLowest, std::end(kIsos), [&](int a, int b) {
                return fabsf(stopsOf(a / 100.0f) - gain) < fabsf(stopsOf(b / 100.0f) - gain);
            });
    std::vector<v4l2_ext_control> controls =
            exposureOf(lroundf(mHeldTime * exp2f(longer / 100.0f)), iso - std::begin(kIsos),
                       gain - lroundf(stopsOf(*iso / 100.0f)));

    if (replace(&mApplied, controls)) mCameraHandle.setParm(controls);
}

/* With that many thirds of a stop more light */
std::vector<v4l2_ext_control> QCamera3HardwareInterface::exposureFrom(int exposure, int iso,
                                                                      int fine, int steps) const {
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

    return exposureOf(std::clamp<int32_t>(lroundf(time), kExposureMin, kExposureMax), iso, fine);
}

/*
 * The chip would start over with everything that is automatic. This is before
 * the start, so that the first picture has it already.
 */
void QCamera3HardwareInterface::holdForStill(const CameraMetadata& settings) {
    if (!mCapability.manual) return;

    /* With the flash the chip measures again, with a flash before the one of the picture */
    if (mFlash) {
        if (!exposureIsOff(settings))
            mCameraHandle.setParm(V4L2_CID_EXPOSURE_AUTO, V4L2_EXPOSURE_AUTO);
        return;
    }

    if (mExposure && !exposureIsOff(settings)) {
        /* The rate does not matter for a photo, the noise does */
        float room = 3 * log2f(kExposureSteady * exp2f(kStillSteps / 3.0f) / mExposure);
        int steps =
                std::clamp<int>(std::min<int>(lroundf(room), mIso - kIsoLowest), 0, kStillSteps);

        mCameraHandle.setParm(
                exposureOf(std::clamp<int32_t>(lroundf(mExposure * exp2f(steps / 3.0f)),
                                               kExposureMin, kExposureMax),
                           mIso - steps, mIsoFine));
    }
    if (mCapability.balance && mRed && mBlue &&
        whiteBalanceMode(settings) == ANDROID_CONTROL_AWB_MODE_AUTO) {
        mCameraHandle.setParm(
                {control(V4L2_CID_AUTO_N_PRESET_WHITE_BALANCE, V4L2_WHITE_BALANCE_MANUAL),
                 control(V4L2_CID_RED_BALANCE, std::clamp<int32_t>(mRed, 256, 8192)),
                 control(V4L2_CID_BLUE_BALANCE, std::clamp<int32_t>(mBlue, 256, 8192))});
    }
}

void QCamera3HardwareInterface::applyWhiteBalance(const CameraMetadata& settings) {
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
                mCameraHandle.setParm(controls);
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
    if (replace(&mApplied, controls)) mCameraHandle.setParm(controls);
}

bool QCamera3HardwareInterface::isFocusing() const {
    return isScanning(mFocusState) && mScan == Scan::kNone;
}

void QCamera3HardwareInterface::startFocus(uint8_t state) {
    if (canScan()) {
        mFocusState = state;
        mFocusFrames = 0;
        startScan();
        return;
    }

    int32_t range = mFocusMode == ANDROID_CONTROL_AF_MODE_MACRO ? V4L2_AUTO_FOCUS_RANGE_MACRO
                                                                : V4L2_AUTO_FOCUS_RANGE_NORMAL;

    mCameraHandle.setParm(V4L2_CID_AUTO_FOCUS_RANGE, range);
    /* The position that was set by hand is gone after that */
    mApplied.erase(
            std::remove_if(mApplied.begin(), mApplied.end(),
                           [](const auto& pair) { return pair.first == V4L2_CID_FOCUS_ABSOLUTE; }),
            mApplied.end());
    if (mCameraHandle.setParm(V4L2_CID_AUTO_FOCUS_START, 0)) {
        mFocusState = state;
        mFocusFrames = 0;
    }
}

void QCamera3HardwareInterface::applyFocus(const CameraMetadata& settings) {
    uint8_t mode = focusMode(settings);
    uint8_t trigger =
            value<uint8_t>(settings, ANDROID_CONTROL_AF_TRIGGER, ANDROID_CONTROL_AF_TRIGGER_IDLE);

    /* It is for the next focus, only the end of it is for now */
    cam_rect_t area = toPicture(region(settings, ANDROID_CONTROL_AF_REGIONS));
    v4l2_rect chosen = {0, 0, kAreaAll, kAreaAll};
    if (area.width)
        chosen = {area.left, area.top, static_cast<uint32_t>(area.width),
                  static_cast<uint32_t>(area.height)};
    if (memcmp(&chosen, &mFocusArea, sizeof(chosen))) {
        mFocusArea = chosen;
        mCameraHandle.setParm(V4L2_CID_CE1502_FOCUS_AREA, chosen);
    }

    if (mode != mFocusMode) {
        /* There is no difference in between the two continuous ones */
        if (!isContinuous(mode) || !isContinuous(mFocusMode)) {
            if (isFocusing()) mCameraHandle.setParm(V4L2_CID_AUTO_FOCUS_STOP, 0);
            mScan = Scan::kNone;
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
            mCameraHandle.setParm(controls);
            waitFor(kLensLatency);
            mLens = position;
        }
        return;
    }

    if (trigger == ANDROID_CONTROL_AF_TRIGGER_CANCEL) {
        if (isFocusing()) mCameraHandle.setParm(V4L2_CID_AUTO_FOCUS_STOP, 0);
        mScan = Scan::kNone;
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
/* The middle, when nobody asks for a part of it */
cam_rect_t QCamera3HardwareInterface::focusPart() const {
    const int width = mRunning->width, height = mRunning->height;
    cam_rect_t part = {static_cast<int>(mFocusArea.left), static_cast<int>(mFocusArea.top),
                       static_cast<int>(mFocusArea.width), static_cast<int>(mFocusArea.height)};

    if (!part.width || part.width >= static_cast<int>(kAreaAll))
        return {width / 3, height / 3, width / 3, height / 3};

    /* A small one may have nothing in it */
    const int wider = std::max(width / 10 - part.width, 0);
    const int higher = std::max(height / 10 - part.height, 0);
    part.width = std::min(part.width + wider, width);
    part.height = std::min(part.height + higher, height);
    part.left = std::clamp(part.left - wider / 2, 0, width - part.width);
    part.top = std::clamp(part.top - higher / 2, 0, height - part.height);

    return part;
}

void QCamera3HardwareInterface::moveLens(int32_t position) {
    mCameraHandle.setParm(V4L2_CID_FOCUS_ABSOLUTE, position);
    mLens = position;
}

void QCamera3HardwareInterface::startScan() {
    /* The position that was set by hand is gone after that */
    mApplied.erase(
            std::remove_if(mApplied.begin(), mApplied.end(),
                           [](const auto& pair) { return pair.first == V4L2_CID_FOCUS_ABSOLUTE; }),
            mApplied.end());
    /* From the end that is not that far */
    const bool far = mLens < (kScanFar + kScanNear) / 2;

    mScan = Scan::kCoarse;
    mScanStart = mLens;
    mScanStep = far ? kScanCoarse : -kScanCoarse;
    mScanEnd = far ? kScanNear : kScanFar;
    mScanSeen.clear();
    mScanSkip = 1;
    moveLens(far ? kScanFar : kScanNear);
    mScanSent = {mLens};
}

/*
 * The top of the curve that fits all of them the best, as the pictures differ by
 * some percent with the same position too. It is y = a + b * x + c * x * x.
 */
static float topOf(const std::vector<std::pair<int32_t, float>>& seen, int32_t best) {
    double x1 = 0, x2 = 0, x3 = 0, x4 = 0, y0 = 0, y1 = 0, y2 = 0;
    const double n = seen.size();
    int32_t low = best, high = best;

    for (const auto& [position, sharpness] : seen) {
        const double x = position - best, y = sharpness;

        x1 += x;
        x2 += x * x;
        x3 += x * x * x;
        x4 += x * x * x * x;
        y0 += y;
        y1 += x * y;
        y2 += x * x * y;
        low = std::min(low, position);
        high = std::max(high, position);
    }

    const double det = n * (x2 * x4 - x3 * x3) - x1 * (x1 * x4 - x3 * x2) +
                       x2 * (x1 * x3 - x2 * x2);
    const double b = n * (y1 * x4 - x3 * y2) - y0 * (x1 * x4 - x3 * x2) +
                     x2 * (x1 * y2 - y1 * x2);
    const double c = n * (x2 * y2 - y1 * x3) - x1 * (x1 * y2 - y1 * x2) +
                     y0 * (x1 * x3 - x2 * x2);

    /* Not one with a top */
    if (!(det > 0) || c >= 0) return best;

    return std::clamp<float>(best - b / (2 * c), low, high);
}

/* For every picture, until it is true */
bool QCamera3HardwareInterface::updateScan(float sharpness, bool* focused) {
    if (mScan == Scan::kArrive) {
        mScanSent.push_back(mLens);
        *focused = mScanFound;
        return mScanSent.size() >= kScanLatency;
    }

    int32_t shown = -1;
    if (mScanSent.size() >= kScanLatency + mScanSkip) {
        shown = mScanSent[mScanSent.size() - kScanLatency];
        mScanSeen.emplace_back(shown, sharpness);
    }

    auto less = [](auto& a, auto& b) { return a.second < b.second; };
    auto best = std::max_element(mScanSeen.begin(), mScanSeen.end(), less);
    auto worst = std::min_element(mScanSeen.begin(), mScanSeen.end(), less);
    bool done = shown == mScanEnd;

    /* That was it for sure, and the rest would only be seen in the preview */
    if (mScan == Scan::kCoarse && mScanSeen.size() > 3 && best->second > worst->second * 3 &&
        mScanSeen.back().second < best->second / 2)
        done = true;
    /* It goes on in the same direction */
    if (mScan == Scan::kFine && done && best + 1 == mScanSeen.end() && mScanEnd != kScanFar &&
        mScanEnd != kScanNear) {
        mScanEnd = std::clamp(mScanEnd + 3 * mScanStep, kScanFar, kScanNear);
        done = false;
    }

    if (!done) {
        int32_t next = mScanStep > 0 ? std::min(mLens + mScanStep, mScanEnd)
                                     : std::max(mLens + mScanStep, mScanEnd);
        /* It has to get to the start first */
        if (mScanSent.size() < mScanSkip) next = mLens;
        if (next != mLens) moveLens(next);
        mScanSent.push_back(next);
        return false;
    }

    /* The top of the curve through the best one and the two next to it */
    float top = best->first;
    if (best != mScanSeen.begin() && best + 1 != mScanSeen.end()) {
        const float a = (best - 1)->second, b = best->second, c = (best + 1)->second;
        if (a + c < 2 * b) top += (a - c) / (a - 2 * b + c) / 2 * mScanStep;
    }

    if (mScan == Scan::kCoarse) {
        mScanFound = best->second > worst->second * 1.25f;
        if (mScanFound) {
            /* And back from there, to both sides of it */
            const int32_t from = lroundf(top) + (mScanStep > 0 ? 2 : -2) * kScanFine;
            const int32_t to = lroundf(top) - (mScanStep > 0 ? 2 : -2) * kScanFine;

            mScan = Scan::kFine;
            mScanStep = mScanStep > 0 ? -kScanFine : kScanFine;
            mScanEnd = std::clamp(to, kScanFar, kScanNear);
            mScanSeen.clear();
            mScanSkip = 0;
            moveLens(std::clamp(from, kScanFar, kScanNear));
            mScanSent = {mLens};
            return false;
        }
        moveLens(mScanStart);
    } else {
        const float behind = mScanStep > 0 ? -kScanBehind : kScanBehind;

        moveLens(std::clamp<int32_t>(lroundf(topOf(mScanSeen, best->first) + behind), kScanFar,
                                     kScanNear));
    }
    mScan = Scan::kArrive;
    mScanSent = {mLens};

    return false;
}

void QCamera3HardwareInterface::endFocus(bool focused, int brightness, float sharpness) {
    if (mFocusState == ANDROID_CONTROL_AF_STATE_ACTIVE_SCAN || mFocusLockWanted)
        mFocusState = focused ? ANDROID_CONTROL_AF_STATE_FOCUSED_LOCKED
                              : ANDROID_CONTROL_AF_STATE_NOT_FOCUSED_LOCKED;
    else
        mFocusState = focused ? ANDROID_CONTROL_AF_STATE_PASSIVE_FOCUSED
                              : ANDROID_CONTROL_AF_STATE_PASSIVE_UNFOCUSED;
    mScan = Scan::kNone;
    mFocusLockWanted = false;
    mFocusBrightness = brightness;
    mFocusSharpness = sharpness;
    mFocusLight = mHeldTotal - mHeldSteps * 25;
    mFocusChanged = 0;
    mFocusFrames = 0;
}

void QCamera3HardwareInterface::updateFocus(int brightness, float sharpness) {
    bool focused = false;

    mFocusFrames++;
    if (mFocusRenew && mFocusBrightness >= 0) {
        mFocusBrightness = brightness;
        mFocusSharpness = sharpness;
        mFocusLight = mHeldTotal - mHeldSteps * 25;
        mFocusChanged = 0;
    }
    mFocusRenew = false;

    if (isScanning(mFocusState) && canScan()) {
        /* A photo came in between */
        if (mScan == Scan::kNone)
            startScan();
        else if (updateScan(sharpness, &focused))
            endFocus(focused, brightness, sharpness);
        return;
    }

    if (isScanning(mFocusState)) {
        int32_t status = V4L2_AUTO_FOCUS_STATUS_IDLE;

        mCameraHandle.getParm(V4L2_CID_AUTO_FOCUS_STATUS, &status);
        /* It is not busy yet right after the start */
        if (status == V4L2_AUTO_FOCUS_STATUS_BUSY || mFocusFrames < 3) return;
        endFocus(status == V4L2_AUTO_FOCUS_STATUS_REACHED, brightness, sharpness);
        return;
    }

    if (!isContinuous(mFocusMode) || mFocusState == ANDROID_CONTROL_AF_STATE_FOCUSED_LOCKED ||
        mFocusState == ANDROID_CONTROL_AF_STATE_NOT_FOCUSED_LOCKED)
        return;

    if (mFocusBrightness < 0) {
        if (mFrames > 10) startFocus(ANDROID_CONTROL_AF_STATE_PASSIVE_SCAN);
        return;
    }
    /* Another scene, and that for some time. The exposure soon makes up for it */
    const float light = mHeldTotal - mHeldSteps * 25;
    if (abs(brightness - mFocusBrightness) * 5 > std::max(mFocusBrightness, 20) ||
        (mHeld && fabsf(light - mFocusLight) > 60) || sharpness * 2 < mFocusSharpness ||
        sharpness > mFocusSharpness * 2)
        mFocusChanged++;
    else
        mFocusChanged = 0;
    if (mFocusChanged > 15 && mFocusFrames > 30 && !mHeldMoving)
        startFocus(ANDROID_CONTROL_AF_STATE_PASSIVE_SCAN);
}

void QCamera3HardwareInterface::readState() {
    std::vector<v4l2_ext_control> controls = {
            control(V4L2_CID_EXPOSURE_ABSOLUTE, 0), control(V4L2_CID_ISO_SENSITIVITY, 0),
            control(V4L2_CID_RED_BALANCE, 0), control(V4L2_CID_BLUE_BALANCE, 0)};

    if (mCapability.processor) {
        controls.push_back(control(V4L2_CID_FOCUS_ABSOLUTE, 0));
        controls.push_back(control(V4L2_CID_CE1502_ISO_FINE, 0));
    }
    if (!mCameraHandle.getParm(&controls)) return;
    mExposure = controls[0].value;
    mIso = controls[1].value;
    mIsoFine = mCapability.processor ? controls[5].value : 0;
    if (mTakenExposure) {
        mExposure = mTakenExposure;
        mIso = mTakenIso;
        mIsoFine = mTakenIsoFine;
        mTakenExposure = 0;
    }
    mRed = controls[2].value;
    mBlue = controls[3].value;
    if (mCapability.processor) mLens = controls[4].value;
    if (!isSingle(mRunning)) mDark = isDark();
}

bool QCamera3HardwareInterface::isDark() const {
    /* At a low rate there is a longer time instead of that much sensitivity */
    return mExposure * kIsos[std::clamp<int>(mIso, 0, std::size(kIsos) - 1)] >=
           (kExposureSteady - 5) * 640;
}

bool QCamera3HardwareInterface::wantsFlash(const CameraMetadata& settings) const {
    if (!mCapability.flash || !isPhoto(settings)) return false;
    if (value<uint8_t>(settings, ANDROID_FLASH_MODE, 0) == ANDROID_FLASH_MODE_SINGLE &&
        (exposureIsOff(settings) ||
         value<uint8_t>(settings, ANDROID_CONTROL_AE_MODE, 1) == ANDROID_CONTROL_AE_MODE_ON))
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

const QCameraGrade* QCamera3HardwareInterface::gradeOf(const CameraMetadata& settings) {
    const cam_colour_t& own = mCapability.colour;
    if (own.tone.empty()) return nullptr;

    bool curves = value<uint8_t>(settings, ANDROID_TONEMAP_MODE, ANDROID_TONEMAP_MODE_FAST) ==
                  ANDROID_TONEMAP_MODE_CONTRAST_CURVE;
    bool colours = whiteBalanceMode(settings) == ANDROID_CONTROL_AWB_MODE_OFF &&
                   value<uint8_t>(settings, ANDROID_COLOR_CORRECTION_MODE,
                                  ANDROID_COLOR_CORRECTION_MODE_FAST) ==
                           ANDROID_COLOR_CORRECTION_MODE_TRANSFORM_MATRIX;
    if (!curves && !colours) return nullptr;

    const size_t tones = own.tone.size() / 2;
    static constexpr uint32_t kTags[3] = {ANDROID_TONEMAP_CURVE_RED, ANDROID_TONEMAP_CURVE_GREEN,
                                          ANDROID_TONEMAP_CURVE_BLUE};
    std::vector<float> channels[3], key;
    float wanted[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};

    for (int i = 0; i < 3; i++) {
        camera_metadata_ro_entry entry = settings.find(kTags[i]);

        if (curves && entry.count >= 4)
            channels[i].assign(entry.data.f, entry.data.f + entry.count);
        else
            channels[i] = own.tone;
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
    std::vector<float> inverse(tones * 2);
    for (size_t i = 0; i < tones; i++) {
        inverse[i * 2] = own.tone[i * 2 + 1];
        inverse[i * 2 + 1] = own.tone[i * 2];
    }
    for (int i = 0; i < 256; i++)
        mGradeTables.linear[i] = lroundf(curveAt(inverse.data(), tones, i / 255.0f) * 4095);
    for (int i = 0; i < 3; i++)
        for (int k = 0; k < 4096; k++)
            mGradeTables.curve[i][k] = lroundf(
                    std::clamp(curveAt(channels[i].data(), channels[i].size() / 2, k / 4095.0f),
                               0.0f, 1.0f) *
                    255);

    if (colours) {
        const float* c = own.matrix;
        float cofactors[9] = {
                c[4] * c[8] - c[5] * c[7], c[2] * c[7] - c[1] * c[8], c[1] * c[5] - c[2] * c[4],
                c[5] * c[6] - c[3] * c[8], c[0] * c[8] - c[2] * c[6], c[2] * c[3] - c[0] * c[5],
                c[3] * c[7] - c[4] * c[6], c[1] * c[6] - c[0] * c[7], c[0] * c[4] - c[1] * c[3]};
        float whole = c[0] * cofactors[0] + c[1] * cofactors[3] + c[2] * cofactors[6];

        for (int row = 0; row < 3; row++)
            for (int column = 0; column < 3; column++) {
                float sum = 0;
                for (int i = 0; i < 3; i++)
                    sum += wanted[row * 3 + i] * cofactors[i * 3 + column] / whole;
                mGradeTables.matrix[row * 3 + column] = lroundf(std::clamp(sum, -8.0f, 8.0f) * 1024);
            }
    } else {
        for (int i = 0; i < 9; i++) mGradeTables.matrix[i] = i % 4 ? 0 : 1024;
    }
    mGrade.set(mGradeTables);

    return &mGrade;
}

cam_rect_t QCamera3HardwareInterface::toPicture(const cam_rect_t& rect) const {
    const cam_rect_t& area = mRunning->area;
    int left = std::max(rect.left, area.left), top = std::max(rect.top, area.top);
    int right = std::min(rect.left + rect.width, area.left + area.width);
    int bottom = std::min(rect.top + rect.height, area.top + area.height);

    if (right <= left || bottom <= top) return {};

    cam_rect_t part = {(left - area.left) * mRunning->width / area.width,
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
cam_rect_t QCamera3HardwareInterface::region(const CameraMetadata& settings, uint32_t tag) const {
    camera_metadata_ro_entry entry = settings.find(tag);

    if (entry.count < 5 || entry.data.i32[4] <= 0) return {};

    return {entry.data.i32[0], entry.data.i32[1], entry.data.i32[2] - entry.data.i32[0],
            entry.data.i32[3] - entry.data.i32[1]};
}
