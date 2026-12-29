/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "Camera.Properties"

#include "Properties.h"

#include <hardware/camera3.h>
#include <linux/media-bus-format.h>
#include <linux/videodev2.h>
#include <system/graphics.h>

#include <algorithm>
#include <set>
#include <utility>

struct Size {
    int width, height;
};

static const Size kSizes[] = {
        {1920, 1080}, {1280, 960}, {1280, 720}, {1024, 768}, {800, 600}, {720, 480},
        {640, 480},   {640, 360},  {352, 288},  {320, 240},  {176, 144},
};
/* Only from the mode for photos */
static const Size kStillSizes[] = {
        {4160, 3120}, {4160, 2340}, {3264, 2448}, {2592, 1944}, {2048, 1536},
};
static const int kFormats[] = {
        HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED,
        HAL_PIXEL_FORMAT_YCBCR_420_888,
        HAL_PIXEL_FORMAT_BLOB,
};

const std::vector<Sensor>& sensors() {
    static const std::vector<Sensor> list = {
            /* EF52: 13 megapixels behind a CE1502 */
            {
                    .name = "ce1502",
                    .port = 0,
                    .facing = CAMERA_FACING_BACK,
                    .orientation = 90,
                    .width = 4208,
                    .height = 3124,
                    .physicalWidth = 4.71f,
                    .physicalHeight = 3.50f,
                    .focalLength = 3.97f,
                    .aperture = 2.4f,
                    .modes = {{1280, 960, {24, 2, 4160, 3120}},
                              {1920, 1088, {24, 383, 4160, 2358}}},
                    .still = {4160, 3120, {24, 2, 4160, 3120}},
                    /*
                     * Fitted to pictures that the chip finished itself, of the
                     * light of the LED. The corners are as bright as the middle.
                     */
                    .raw = {.mode = {4208, 3124, {0, 0, 4208, 3124}},
                            .code = MEDIA_BUS_FMT_SRGGB10_1X10,
                            .format = V4L2_PIX_FMT_SRGGB10P,
                            .arrangement = ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT_RGGB,
                            .shaded = true,
                            .fromXyz = {12141, -3574, -1829, -3006, 11637, 1120, -240, 1436, 3804},
                            .toXyz = {5595, 2781, 1266, 1534, 9550, -1084, -171, -2472, 10895},
                            .shot = {10.7e-4, 6.0e-4, 9.6e-4},
                            .read = 2e-6},
                    .manual = true,
                    .processor = true,
                    .flash = true,
            },
            /* EF52: 2 megapixels */
            {
                    .name = "as0260",
                    .port = 1,
                    .facing = CAMERA_FACING_FRONT,
                    .orientation = 270,
                    .width = 1920,
                    .height = 1088,
                    .physicalWidth = 2.69f,
                    .physicalHeight = 1.52f,
                    .focalLength = 2.5f,
                    .aperture = 2.4f,
                    .modes = {{1280, 720, {0, 4, 1920, 1080}}, {1920, 1088, {0, 0, 1920, 1088}}},
                    .still = {},
                    /* From the matrix that the vendor gives to the chip for 6500 K */
                    .raw = {.mode = {1920, 1088, {0, 0, 1920, 1088}},
                            .code = MEDIA_BUS_FMT_SBGGR10_2X8_PADLO_LE,
                            .format = V4L2_PIX_FMT_SBGGR16,
                            .arrangement = ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT_BGGR,
                            .shaded = false,
                            .fromXyz = {12739, -3309, -1927, -1392, 10014, 1202, 2241, -444, 3770},
                            .toXyz = {5510, 3029, 1103, 1247, 10382, -1629, -2216, -131, 10596},
                            .shot = {3.2e-4, 3.2e-4, 3.2e-4},
                            .read = 1.5e-6},
                    .manual = true,
                    .processor = false,
                    .flash = false,
            },
    };

    return list;
}

static std::vector<Size> sizes(const Sensor& sensor) {
    std::vector<Size> list(std::begin(kSizes), std::end(kSizes));

    if (sensor.still.width)
        list.insert(list.begin(), std::begin(kStillSizes), std::end(kStillSizes));

    return list;
}

bool isStill(const Sensor& sensor, int width, int height) {
    const Mode& largest = sensor.modes.back();

    return sensor.still.width && (width > largest.width || height > largest.height);
}

bool supported(const Sensor& sensor, int format, int width, int height) {
    const std::vector<Size> list = sizes(sensor);

    /* The other sensor does not have it packed */
    if (format == HAL_PIXEL_FORMAT_RAW10 && !hasRaw10(sensor)) return false;
    if (isRaw(format))
        return width && width == sensor.raw.mode.width && height == sensor.raw.mode.height;
    if (std::find(std::begin(kFormats), std::end(kFormats), format) == std::end(kFormats))
        return false;

    return std::any_of(list.begin(), list.end(), [&](const Size& size) {
        return size.width == width && size.height == height;
    });
}

template <typename T>
static void put(CameraMetadata* metadata, uint32_t tag, const std::vector<T>& values) {
    metadata->update(tag, values.data(), values.size());
}

CameraMetadata staticProperties(const Sensor& sensor) {
    CameraMetadata m;

    /* Colour */
    put<uint8_t>(&m, ANDROID_COLOR_CORRECTION_AVAILABLE_ABERRATION_MODES,
                 {ANDROID_COLOR_CORRECTION_ABERRATION_MODE_OFF,
                  ANDROID_COLOR_CORRECTION_ABERRATION_MODE_FAST,
                  ANDROID_COLOR_CORRECTION_ABERRATION_MODE_HIGH_QUALITY});

    /* Control */
    put<uint8_t>(&m, ANDROID_CONTROL_AE_AVAILABLE_ANTIBANDING_MODES,
                 {ANDROID_CONTROL_AE_ANTIBANDING_MODE_AUTO});
    std::vector<uint8_t> aeModes = {ANDROID_CONTROL_AE_MODE_ON};
    std::vector<uint8_t> awbModes = {ANDROID_CONTROL_AWB_MODE_AUTO};
    std::vector<uint8_t> afModes = {ANDROID_CONTROL_AF_MODE_OFF};
    std::vector<uint8_t> controlModes = {ANDROID_CONTROL_MODE_AUTO};
    if (sensor.manual) {
        aeModes.push_back(ANDROID_CONTROL_AE_MODE_OFF);
        controlModes.push_back(ANDROID_CONTROL_MODE_OFF);
    }
    if (sensor.processor) {
        awbModes.insert(awbModes.end(),
                        {ANDROID_CONTROL_AWB_MODE_OFF, ANDROID_CONTROL_AWB_MODE_INCANDESCENT,
                         ANDROID_CONTROL_AWB_MODE_FLUORESCENT, ANDROID_CONTROL_AWB_MODE_DAYLIGHT,
                         ANDROID_CONTROL_AWB_MODE_CLOUDY_DAYLIGHT});
        afModes.insert(afModes.end(),
                       {ANDROID_CONTROL_AF_MODE_AUTO, ANDROID_CONTROL_AF_MODE_MACRO,
                        ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE,
                        ANDROID_CONTROL_AF_MODE_CONTINUOUS_VIDEO});
    } else if (sensor.manual) {
        /* Everything is off with the control mode for that, the balance goes on */
        awbModes.push_back(ANDROID_CONTROL_AWB_MODE_OFF);
    }
    if (sensor.flash)
        aeModes.insert(aeModes.end(), {ANDROID_CONTROL_AE_MODE_ON_AUTO_FLASH,
                                       ANDROID_CONTROL_AE_MODE_ON_ALWAYS_FLASH});
    put(&m, ANDROID_CONTROL_AE_AVAILABLE_MODES, aeModes);
    put(&m, ANDROID_CONTROL_AWB_AVAILABLE_MODES, awbModes);
    put(&m, ANDROID_CONTROL_AF_AVAILABLE_MODES, afModes);
    put<int32_t>(&m, ANDROID_CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES, {10, 30, 15, 30, 30, 30});
    /* The steps of the brightness are about a quarter of a stop each */
    put<int32_t>(&m, ANDROID_CONTROL_AE_COMPENSATION_RANGE, {-4, 4});
    camera_metadata_rational step = {1, 4};
    m.update(ANDROID_CONTROL_AE_COMPENSATION_STEP, &step, 1);
    put<uint8_t>(&m, ANDROID_CONTROL_AE_LOCK_AVAILABLE, {ANDROID_CONTROL_AE_LOCK_AVAILABLE_TRUE});
    put<uint8_t>(&m, ANDROID_CONTROL_AWB_LOCK_AVAILABLE,
                 {sensor.processor ? (uint8_t)ANDROID_CONTROL_AWB_LOCK_AVAILABLE_TRUE
                                   : (uint8_t)ANDROID_CONTROL_AWB_LOCK_AVAILABLE_FALSE});
    put<uint8_t>(&m, ANDROID_CONTROL_AVAILABLE_EFFECTS, {ANDROID_CONTROL_EFFECT_MODE_OFF});
    if (hasHdr(sensor)) {
        /* This is also what the apps of the old API have it from */
        put<uint8_t>(&m, ANDROID_CONTROL_AVAILABLE_SCENE_MODES, {ANDROID_CONTROL_SCENE_MODE_HDR});
        put<uint8_t>(&m, ANDROID_CONTROL_SCENE_MODE_OVERRIDES,
                     {ANDROID_CONTROL_AE_MODE_ON, ANDROID_CONTROL_AWB_MODE_AUTO,
                      ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE});
        controlModes.push_back(ANDROID_CONTROL_MODE_USE_SCENE_MODE);
    } else {
        put<uint8_t>(&m, ANDROID_CONTROL_AVAILABLE_SCENE_MODES,
                     {ANDROID_CONTROL_SCENE_MODE_DISABLED});
    }
    put(&m, ANDROID_CONTROL_AVAILABLE_MODES, controlModes);
    put<uint8_t>(&m, ANDROID_CONTROL_AVAILABLE_VIDEO_STABILIZATION_MODES,
                 {ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_OFF});
    /* Exposure, white balance, focus. The chip has one area for the first and the last */
    put<int32_t>(&m, ANDROID_CONTROL_MAX_REGIONS, {sensor.processor, 0, sensor.processor});
    put<int32_t>(&m, ANDROID_CONTROL_POST_RAW_SENSITIVITY_BOOST_RANGE, {100, 100});

    /* What the chip does on its own */
    put<uint8_t>(&m, ANDROID_EDGE_AVAILABLE_EDGE_MODES, {ANDROID_EDGE_MODE_FAST});
    put<uint8_t>(&m, ANDROID_HOT_PIXEL_AVAILABLE_HOT_PIXEL_MODES, {ANDROID_HOT_PIXEL_MODE_FAST});
    put<uint8_t>(&m, ANDROID_NOISE_REDUCTION_AVAILABLE_NOISE_REDUCTION_MODES,
                 {ANDROID_NOISE_REDUCTION_MODE_FAST});
    if (sensor.processor) {
        /* The curve and the matrix of an app are applied here, not in the chip */
        put<uint8_t>(&m, ANDROID_TONEMAP_AVAILABLE_TONE_MAP_MODES,
                     {ANDROID_TONEMAP_MODE_CONTRAST_CURVE, ANDROID_TONEMAP_MODE_FAST});
        put<int32_t>(&m, ANDROID_TONEMAP_MAX_CURVE_POINTS, {kTonePoints});
    } else {
        put<uint8_t>(&m, ANDROID_TONEMAP_AVAILABLE_TONE_MAP_MODES, {ANDROID_TONEMAP_MODE_FAST});
    }
    put<uint8_t>(&m, ANDROID_FLASH_INFO_AVAILABLE, {sensor.flash});

    /* JPEG */
    put<int32_t>(&m, ANDROID_JPEG_AVAILABLE_THUMBNAIL_SIZES,
                 {0, 0, 160, 120, 240, 136, 320, 180, 320, 240});
    put<int32_t>(&m, ANDROID_JPEG_MAX_SIZE, {kJpegMaxSize});

    /* Lens */
    put<uint8_t>(&m, ANDROID_LENS_FACING,
                 {sensor.facing == CAMERA_FACING_BACK ? (uint8_t)ANDROID_LENS_FACING_BACK
                                                      : (uint8_t)ANDROID_LENS_FACING_FRONT});
    put<float>(&m, ANDROID_LENS_INFO_AVAILABLE_APERTURES, {sensor.aperture});
    put<float>(&m, ANDROID_LENS_INFO_AVAILABLE_FILTER_DENSITIES, {0.0f});
    put<float>(&m, ANDROID_LENS_INFO_AVAILABLE_FOCAL_LENGTHS, {sensor.focalLength});
    put<uint8_t>(&m, ANDROID_LENS_INFO_AVAILABLE_OPTICAL_STABILIZATION,
                 {ANDROID_LENS_OPTICAL_STABILIZATION_MODE_OFF});
    put<float>(&m, ANDROID_LENS_INFO_MINIMUM_FOCUS_DISTANCE,
               {sensor.processor ? kDioptersMax : 0.0f});
    if (sensor.processor) put<float>(&m, ANDROID_LENS_INFO_HYPERFOCAL_DISTANCE, {0.3f});
    put<uint8_t>(&m, ANDROID_LENS_INFO_FOCUS_DISTANCE_CALIBRATION,
                 {ANDROID_LENS_INFO_FOCUS_DISTANCE_CALIBRATION_UNCALIBRATED});

    /* Requests */
    std::vector<uint8_t> capabilities = {
            ANDROID_REQUEST_AVAILABLE_CAPABILITIES_BACKWARD_COMPATIBLE};
    if (sensor.manual) {
        capabilities.push_back(ANDROID_REQUEST_AVAILABLE_CAPABILITIES_READ_SENSOR_SETTINGS);
        capabilities.push_back(ANDROID_REQUEST_AVAILABLE_CAPABILITIES_MANUAL_SENSOR);
    }
    if (sensor.processor)
        capabilities.push_back(ANDROID_REQUEST_AVAILABLE_CAPABILITIES_MANUAL_POST_PROCESSING);
    if (sensor.raw.mode.width) capabilities.push_back(ANDROID_REQUEST_AVAILABLE_CAPABILITIES_RAW);
    put(&m, ANDROID_REQUEST_AVAILABLE_CAPABILITIES, capabilities);
    put<int32_t>(&m, ANDROID_REQUEST_MAX_NUM_OUTPUT_STREAMS, {sensor.raw.mode.width != 0, 3, 1});
    put<int32_t>(&m, ANDROID_REQUEST_MAX_NUM_INPUT_STREAMS, {0});
    put<uint8_t>(&m, ANDROID_REQUEST_PIPELINE_MAX_DEPTH, {4});
    put<int32_t>(&m, ANDROID_REQUEST_PARTIAL_RESULT_COUNT, {1});

    /* Streams */
    std::vector<int32_t> configurations;
    std::vector<int64_t> durations, stalls;
    for (int format : kFormats) {
        for (const auto& size : sizes(sensor)) {
            bool still = isStill(sensor, size.width, size.height);

            configurations.insert(configurations.end(),
                                  {format, size.width, size.height,
                                   ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT});
            durations.insert(durations.end(), {format, size.width, size.height, still ? kStillDuration : kFrameDuration});
            stalls.insert(stalls.end(), {format, size.width, size.height,
                                         format != HAL_PIXEL_FORMAT_BLOB ? 0 : still ? 1000000000 : 200000000});
        }
    }
    if (sensor.raw.mode.width) {
        int width = sensor.raw.mode.width, height = sensor.raw.mode.height;

        configurations.insert(configurations.end(),
                              {HAL_PIXEL_FORMAT_RAW16, width, height,
                               ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT});
        durations.insert(durations.end(), {HAL_PIXEL_FORMAT_RAW16, width, height, kStillDuration});
        stalls.insert(stalls.end(), {HAL_PIXEL_FORMAT_RAW16, width, height, 200000000});
        if (hasRaw10(sensor)) {
            configurations.insert(configurations.end(),
                                  {HAL_PIXEL_FORMAT_RAW10, width, height,
                                   ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT});
            durations.insert(durations.end(),
                             {HAL_PIXEL_FORMAT_RAW10, width, height, kStillDuration});
            stalls.insert(stalls.end(), {HAL_PIXEL_FORMAT_RAW10, width, height, 200000000});
        }

        put<uint8_t>(&m, ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT,
                     {sensor.raw.arrangement});
        put<int32_t>(&m, ANDROID_SENSOR_INFO_WHITE_LEVEL, {1023});
        put<int32_t>(&m, ANDROID_SENSOR_BLACK_LEVEL_PATTERN, {0, 0, 0, 0});
        put<uint8_t>(&m, ANDROID_SENSOR_INFO_LENS_SHADING_APPLIED,
                     {sensor.raw.shaded ? (uint8_t)ANDROID_SENSOR_INFO_LENS_SHADING_APPLIED_TRUE
                                        : (uint8_t)ANDROID_SENSOR_INFO_LENS_SHADING_APPLIED_FALSE});
        put<uint8_t>(&m, ANDROID_SENSOR_REFERENCE_ILLUMINANT1,
                     {ANDROID_SENSOR_REFERENCE_ILLUMINANT1_D65});
        camera_metadata_rational from[9], to[9], same[9];
        for (int i = 0; i < 9; i++) {
            from[i] = {sensor.raw.fromXyz[i], 10000};
            to[i] = {sensor.raw.toXyz[i], 10000};
            same[i] = {i % 4 == 0, 1};
        }
        m.update(ANDROID_SENSOR_COLOR_TRANSFORM1, from, 9);
        m.update(ANDROID_SENSOR_FORWARD_MATRIX1, to, 9);
        m.update(ANDROID_SENSOR_CALIBRATION_TRANSFORM1, same, 9);
    }
    put(&m, ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, configurations);
    put(&m, ANDROID_SCALER_AVAILABLE_MIN_FRAME_DURATIONS, durations);
    put(&m, ANDROID_SCALER_AVAILABLE_STALL_DURATIONS, stalls);
    put<float>(&m, ANDROID_SCALER_AVAILABLE_MAX_DIGITAL_ZOOM, {4.0f});
    put<uint8_t>(&m, ANDROID_SCALER_CROPPING_TYPE, {ANDROID_SCALER_CROPPING_TYPE_FREEFORM});

    /* Sensor */
    put<int32_t>(&m, ANDROID_SENSOR_INFO_ACTIVE_ARRAY_SIZE, {0, 0, sensor.width, sensor.height});
    put<int32_t>(&m, ANDROID_SENSOR_INFO_PRE_CORRECTION_ACTIVE_ARRAY_SIZE,
                 {0, 0, sensor.width, sensor.height});
    put<int32_t>(&m, ANDROID_SENSOR_INFO_PIXEL_ARRAY_SIZE, {sensor.width, sensor.height});
    put<float>(&m, ANDROID_SENSOR_INFO_PHYSICAL_SIZE,
               {sensor.physicalWidth, sensor.physicalHeight});
    put<int64_t>(&m, ANDROID_SENSOR_INFO_MAX_FRAME_DURATION, {kFrameDurationMax});
    put<uint8_t>(&m, ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE,
                 {ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE_UNKNOWN});
    put<int32_t>(&m, ANDROID_SENSOR_ORIENTATION, {sensor.orientation});
    put<int32_t>(&m, ANDROID_SENSOR_AVAILABLE_TEST_PATTERN_MODES,
                 {ANDROID_SENSOR_TEST_PATTERN_MODE_OFF});
    if (sensor.manual) {
        put<int64_t>(&m, ANDROID_SENSOR_INFO_EXPOSURE_TIME_RANGE,
                     {kExposureMin * 100000LL, kExposureMax * 100000LL});
        put<int32_t>(&m, ANDROID_SENSOR_INFO_SENSITIVITY_RANGE,
                     {kIsos[0], *(std::end(kIsos) - 1)});
        put<int32_t>(&m, ANDROID_SENSOR_MAX_ANALOG_SENSITIVITY, {kIsoAnalogMax});
    }

    put<uint8_t>(&m, ANDROID_SHADING_AVAILABLE_MODES, {ANDROID_SHADING_MODE_FAST});
    put<uint8_t>(&m, ANDROID_STATISTICS_INFO_AVAILABLE_FACE_DETECT_MODES,
                 {ANDROID_STATISTICS_FACE_DETECT_MODE_OFF});
    put<int32_t>(&m, ANDROID_STATISTICS_INFO_MAX_FACE_COUNT, {0});
    put<uint8_t>(&m, ANDROID_STATISTICS_INFO_AVAILABLE_HOT_PIXEL_MAP_MODES,
                 {ANDROID_STATISTICS_HOT_PIXEL_MAP_MODE_OFF});
    if (sensor.processor) {
        /* For the raw pictures, that need no correction any more */
        put<uint8_t>(&m, ANDROID_STATISTICS_INFO_AVAILABLE_LENS_SHADING_MAP_MODES,
                     {ANDROID_STATISTICS_LENS_SHADING_MAP_MODE_OFF,
                      ANDROID_STATISTICS_LENS_SHADING_MAP_MODE_ON});
        put<int32_t>(&m, ANDROID_LENS_INFO_SHADING_MAP_SIZE, {kShadingWidth, kShadingHeight});
    } else {
        put<uint8_t>(&m, ANDROID_STATISTICS_INFO_AVAILABLE_LENS_SHADING_MAP_MODES,
                     {ANDROID_STATISTICS_LENS_SHADING_MAP_MODE_OFF});
    }
    put<int32_t>(&m, ANDROID_SYNC_MAX_LATENCY,
                 {sensor.processor ? ANDROID_SYNC_MAX_LATENCY_PER_FRAME_CONTROL
                                   : ANDROID_SYNC_MAX_LATENCY_UNKNOWN});
    put<uint8_t>(&m, ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL,
                 {sensor.processor ? (uint8_t)ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL_FULL
                                   : (uint8_t)ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL_LIMITED});

    /* The keys, from what is there */
    auto keys = [](const CameraMetadata& metadata) {
        std::vector<int32_t> tags;
        const camera_metadata_t* raw = metadata.getAndLock();
        camera_metadata_ro_entry entry;

        for (size_t i = 0; i < get_camera_metadata_entry_count(raw); i++)
            if (!get_camera_metadata_ro_entry(raw, i, &entry)) tags.push_back(entry.tag);
        metadata.unlock(raw);
        return tags;
    };
    std::vector<int32_t> requestKeys = keys(defaultSettings(sensor, CAMERA3_TEMPLATE_PREVIEW));
    requestKeys.insert(requestKeys.end(),
                       {ANDROID_JPEG_GPS_COORDINATES, ANDROID_JPEG_GPS_PROCESSING_METHOD,
                        ANDROID_JPEG_GPS_TIMESTAMP});
    std::vector<int32_t> resultKeys = requestKeys;
    resultKeys.insert(resultKeys.end(),
                      {ANDROID_CONTROL_AE_STATE, ANDROID_CONTROL_AF_STATE, ANDROID_CONTROL_AWB_STATE,
                       ANDROID_FLASH_STATE, ANDROID_LENS_STATE, ANDROID_REQUEST_PIPELINE_DEPTH,
                       ANDROID_SENSOR_TIMESTAMP, ANDROID_SENSOR_ROLLING_SHUTTER_SKEW,
                       ANDROID_STATISTICS_SCENE_FLICKER});
    if (sensor.processor) resultKeys.push_back(ANDROID_STATISTICS_LENS_SHADING_MAP);
    if (!sensor.manual)
        resultKeys.push_back(ANDROID_SENSOR_FRAME_DURATION);
    if (sensor.raw.mode.width)
        resultKeys.insert(resultKeys.end(),
                          {ANDROID_SENSOR_NEUTRAL_COLOR_POINT, ANDROID_SENSOR_NOISE_PROFILE,
                           ANDROID_SENSOR_GREEN_SPLIT});
    put(&m, ANDROID_REQUEST_AVAILABLE_REQUEST_KEYS, requestKeys);
    put(&m, ANDROID_REQUEST_AVAILABLE_RESULT_KEYS, resultKeys);
    std::vector<int32_t> characteristics = keys(m);
    characteristics.push_back(ANDROID_REQUEST_AVAILABLE_CHARACTERISTICS_KEYS);
    put(&m, ANDROID_REQUEST_AVAILABLE_CHARACTERISTICS_KEYS, characteristics);

    return m;
}

CameraMetadata defaultSettings(const Sensor& sensor, int type) {
    CameraMetadata m;
    uint8_t intent = ANDROID_CONTROL_CAPTURE_INTENT_PREVIEW;
    uint8_t focus = ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE;
    bool manual = type == CAMERA3_TEMPLATE_MANUAL && sensor.manual;

    switch (type) {
        case CAMERA3_TEMPLATE_PREVIEW:
            break;
        case CAMERA3_TEMPLATE_STILL_CAPTURE:
            intent = ANDROID_CONTROL_CAPTURE_INTENT_STILL_CAPTURE;
            break;
        case CAMERA3_TEMPLATE_VIDEO_RECORD:
            intent = ANDROID_CONTROL_CAPTURE_INTENT_VIDEO_RECORD;
            focus = ANDROID_CONTROL_AF_MODE_CONTINUOUS_VIDEO;
            break;
        case CAMERA3_TEMPLATE_VIDEO_SNAPSHOT:
            intent = ANDROID_CONTROL_CAPTURE_INTENT_VIDEO_SNAPSHOT;
            focus = ANDROID_CONTROL_AF_MODE_CONTINUOUS_VIDEO;
            break;
        case CAMERA3_TEMPLATE_MANUAL:
            if (!manual) return m;
            intent = ANDROID_CONTROL_CAPTURE_INTENT_MANUAL;
            break;
        default:
            /* There is no reprocessing for the one of zero shutter lag */
            return m;
    }
    if (!sensor.processor || manual) focus = ANDROID_CONTROL_AF_MODE_OFF;

    put<uint8_t>(&m, ANDROID_CONTROL_CAPTURE_INTENT, {intent});
    put<uint8_t>(&m, ANDROID_CONTROL_MODE,
                 {manual ? (uint8_t)ANDROID_CONTROL_MODE_OFF : (uint8_t)ANDROID_CONTROL_MODE_AUTO});
    put<uint8_t>(&m, ANDROID_CONTROL_AE_MODE, {manual ? (uint8_t)ANDROID_CONTROL_AE_MODE_OFF
                                                     : (uint8_t)ANDROID_CONTROL_AE_MODE_ON});
    put<uint8_t>(&m, ANDROID_CONTROL_AE_ANTIBANDING_MODE,
                 {ANDROID_CONTROL_AE_ANTIBANDING_MODE_AUTO});
    put<int32_t>(&m, ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION, {0});
    put<uint8_t>(&m, ANDROID_CONTROL_AE_LOCK, {ANDROID_CONTROL_AE_LOCK_OFF});
    put<uint8_t>(&m, ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER,
                 {ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_IDLE});
    put<int32_t>(&m, ANDROID_CONTROL_AE_TARGET_FPS_RANGE, {30, 30});
    put<uint8_t>(&m, ANDROID_CONTROL_AWB_MODE, {manual ? (uint8_t)ANDROID_CONTROL_AWB_MODE_OFF
                                                      : (uint8_t)ANDROID_CONTROL_AWB_MODE_AUTO});
    put<uint8_t>(&m, ANDROID_CONTROL_AWB_LOCK, {ANDROID_CONTROL_AWB_LOCK_OFF});
    put<uint8_t>(&m, ANDROID_CONTROL_AF_MODE, {focus});
    put<uint8_t>(&m, ANDROID_CONTROL_AF_TRIGGER, {ANDROID_CONTROL_AF_TRIGGER_IDLE});
    put<uint8_t>(&m, ANDROID_CONTROL_EFFECT_MODE, {ANDROID_CONTROL_EFFECT_MODE_OFF});
    put<uint8_t>(&m, ANDROID_CONTROL_SCENE_MODE, {ANDROID_CONTROL_SCENE_MODE_DISABLED});
    put<uint8_t>(&m, ANDROID_CONTROL_VIDEO_STABILIZATION_MODE,
                 {ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_OFF});
    put<int32_t>(&m, ANDROID_CONTROL_POST_RAW_SENSITIVITY_BOOST, {100});

    put<uint8_t>(&m, ANDROID_COLOR_CORRECTION_ABERRATION_MODE,
                 {ANDROID_COLOR_CORRECTION_ABERRATION_MODE_FAST});
    put<uint8_t>(&m, ANDROID_EDGE_MODE, {ANDROID_EDGE_MODE_FAST});
    put<uint8_t>(&m, ANDROID_HOT_PIXEL_MODE, {ANDROID_HOT_PIXEL_MODE_FAST});
    put<uint8_t>(&m, ANDROID_NOISE_REDUCTION_MODE, {ANDROID_NOISE_REDUCTION_MODE_FAST});
    put<uint8_t>(&m, ANDROID_TONEMAP_MODE, {ANDROID_TONEMAP_MODE_FAST});
    put<uint8_t>(&m, ANDROID_SHADING_MODE, {ANDROID_SHADING_MODE_FAST});
    put<uint8_t>(&m, ANDROID_FLASH_MODE, {ANDROID_FLASH_MODE_OFF});

    put<int32_t>(&m, ANDROID_JPEG_ORIENTATION, {0});
    put<uint8_t>(&m, ANDROID_JPEG_QUALITY, {95});
    put<uint8_t>(&m, ANDROID_JPEG_THUMBNAIL_QUALITY, {85});
    put<int32_t>(&m, ANDROID_JPEG_THUMBNAIL_SIZE, {320, 240});

    put<float>(&m, ANDROID_LENS_APERTURE, {sensor.aperture});
    put<float>(&m, ANDROID_LENS_FOCAL_LENGTH, {sensor.focalLength});
    put<float>(&m, ANDROID_LENS_FILTER_DENSITY, {0.0f});
    put<float>(&m, ANDROID_LENS_FOCUS_DISTANCE, {0.0f});
    put<uint8_t>(&m, ANDROID_LENS_OPTICAL_STABILIZATION_MODE,
                 {ANDROID_LENS_OPTICAL_STABILIZATION_MODE_OFF});

    put<int32_t>(&m, ANDROID_SCALER_CROP_REGION, {0, 0, sensor.width, sensor.height});
    put<int32_t>(&m, ANDROID_SENSOR_TEST_PATTERN_MODE, {ANDROID_SENSOR_TEST_PATTERN_MODE_OFF});
    put<uint8_t>(&m, ANDROID_STATISTICS_FACE_DETECT_MODE,
                 {ANDROID_STATISTICS_FACE_DETECT_MODE_OFF});
    put<uint8_t>(&m, ANDROID_STATISTICS_HOT_PIXEL_MAP_MODE,
                 {ANDROID_STATISTICS_HOT_PIXEL_MAP_MODE_OFF});
    put<uint8_t>(&m, ANDROID_STATISTICS_LENS_SHADING_MAP_MODE,
                 {ANDROID_STATISTICS_LENS_SHADING_MAP_MODE_OFF});
    if (sensor.manual) {
        put<int64_t>(&m, ANDROID_SENSOR_EXPOSURE_TIME, {kFrameDuration});
        put<int64_t>(&m, ANDROID_SENSOR_FRAME_DURATION, {kFrameDuration});
        put<int32_t>(&m, ANDROID_SENSOR_SENSITIVITY, {100});
    }
    if (sensor.processor) {
        /* All of it, and with no weight, which is for none */
        for (uint32_t tag : {ANDROID_CONTROL_AE_REGIONS, ANDROID_CONTROL_AF_REGIONS})
            put<int32_t>(&m, tag, {0, 0, sensor.width, sensor.height, 0});
        put<uint8_t>(&m, ANDROID_COLOR_CORRECTION_MODE, {ANDROID_COLOR_CORRECTION_MODE_FAST});
        put<float>(&m, ANDROID_COLOR_CORRECTION_GAINS, {1.8f, 1.0f, 1.0f, 1.6f});
        camera_metadata_rational identity[9] = {{1, 1}, {0, 1}, {0, 1}, {0, 1}, {1, 1},
                                                {0, 1}, {0, 1}, {0, 1}, {1, 1}};
        m.update(ANDROID_COLOR_CORRECTION_TRANSFORM, identity, 9);
    }
    if (sensor.processor) {
        for (uint32_t tag :
             {ANDROID_TONEMAP_CURVE_RED, ANDROID_TONEMAP_CURVE_GREEN, ANDROID_TONEMAP_CURVE_BLUE})
            m.update(tag, kTone[0], std::size(kTone) * 2);
    }

    return m;
}
