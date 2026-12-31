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

/* The brightness of the picture has a curve, that is for the middle of it */
static constexpr float kStopsPerDoubling = 1.5f;

void QCamera3HardwareInterface::applyExposure(const CameraMetadata& settings, bool burst) {
    bool manual = exposureIsOff(settings);

    mMeter = toPicture(region(settings, ANDROID_CONTROL_AE_REGIONS));

    /*
     * The chip sends 30 pictures in a second at any exposure, but the same one
     * again when that is longer. It has no limit for it, so there is one here.
     */
    camera_metadata_ro_entry range = settings.find(ANDROID_CONTROL_AE_TARGET_FPS_RANGE);
    mSteady = mCapability.processor && !manual && range.count == 2 && range.data.i32[0] >= 30;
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
        if (replace(&mApplied, controls)) mCameraHandle.setParm(controls);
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
    std::vector<std::pair<uint32_t, int32_t>> applied = mApplied;
    bool changed = replace(&applied, controls);
    if (changed && isScanning(mFocusState) && (mBurst || !isSingle(mRunning))) {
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

/* The exposure stays at the limit, and the sensitivity does the rest */
void QCamera3HardwareInterface::updateExposure(int brightness) {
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
void QCamera3HardwareInterface::holdExposure(int steps) {
    std::vector<v4l2_ext_control> controls = {
            control(V4L2_CID_EXPOSURE_AUTO, V4L2_EXPOSURE_MANUAL),
            control(V4L2_CID_EXPOSURE_ABSOLUTE, lroundf(kExposureSteady * exp2f(steps / 3.0f))),
            control(V4L2_CID_ISO_SENSITIVITY, mHeldIso - steps)};

    if (replace(&mApplied, controls)) mCameraHandle.setParm(controls);
    mHeldFrames = mFrames + kExposureLatency + 1;
}

/* With that many thirds of a stop more light */
std::vector<v4l2_ext_control> QCamera3HardwareInterface::exposureFrom(int exposure, int iso,
                                                                      int steps) const {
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

        mCameraHandle.setParm({control(V4L2_CID_EXPOSURE_AUTO, V4L2_EXPOSURE_MANUAL),
                               control(V4L2_CID_EXPOSURE_ABSOLUTE,
                                       std::clamp<int32_t>(lroundf(mExposure * exp2f(steps / 3.0f)),
                                                           kExposureMin, kExposureMax)),
                               control(V4L2_CID_ISO_SENSITIVITY, mIso - steps)});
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

void QCamera3HardwareInterface::startFocus(uint8_t state) {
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
            if (isScanning(mFocusState)) mCameraHandle.setParm(V4L2_CID_AUTO_FOCUS_STOP, 0);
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
        if (isScanning(mFocusState)) mCameraHandle.setParm(V4L2_CID_AUTO_FOCUS_STOP, 0);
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
void QCamera3HardwareInterface::updateFocus(int brightness) {
    mFocusFrames++;
    if (mFocusRenew && mFocusBrightness >= 0) {
        mFocusBrightness = brightness;
        mFocusChanged = 0;
    }
    mFocusRenew = false;

    if (isScanning(mFocusState)) {
        int32_t status = V4L2_AUTO_FOCUS_STATUS_IDLE;

        mCameraHandle.getParm(V4L2_CID_AUTO_FOCUS_STATUS, &status);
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

void QCamera3HardwareInterface::readState() {
    std::vector<v4l2_ext_control> controls = {
            control(V4L2_CID_EXPOSURE_ABSOLUTE, 0), control(V4L2_CID_ISO_SENSITIVITY, 0),
            control(V4L2_CID_RED_BALANCE, 0), control(V4L2_CID_BLUE_BALANCE, 0)};

    if (mCapability.processor) controls.push_back(control(V4L2_CID_FOCUS_ABSOLUTE, 0));
    if (!mCameraHandle.getParm(&controls)) return;
    mExposure = controls[0].value;
    mIso = controls[1].value;
    if (mTakenExposure) {
        mExposure = mTakenExposure;
        mIso = mTakenIso;
        mTakenExposure = 0;
    }
    mRed = controls[2].value;
    mBlue = controls[3].value;
    if (mCapability.processor) mLens = controls[4].value;
    if (!isSingle(mRunning)) mDark = isDark();
}

bool QCamera3HardwareInterface::isDark() const {
    return mExposure >= kExposureSteady - 5 &&
           kIsos[std::clamp<int>(mIso, 0, std::size(kIsos) - 1)] >= 640;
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
