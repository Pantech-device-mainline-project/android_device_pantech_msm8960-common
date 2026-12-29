/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <hardware/camera3.h>
#include <linux/media-bus-format.h>

#include "cam_types.h"

const std::vector<cam_capability_t>& cam_sensors() {
    static const std::vector<cam_capability_t> list = {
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
