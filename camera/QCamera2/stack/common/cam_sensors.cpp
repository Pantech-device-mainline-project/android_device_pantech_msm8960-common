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
                            .balanced = false,
                            .fromXyz = {12141, -3574, -1829, -3006, 11637, 1120, -240, 1436, 3804},
                            .toXyz = {5595, 2781, 1266, 1534, 9550, -1084, -171, -2472, 10895},
                            .shot = {10.7e-4, 6.0e-4, 9.6e-4},
                            .read = 2e-6},
                    .manual = true,
                    .balance = true,
                    /* Measured with a series of exposures of one scene */
                    .colour = {.tone = {0.0f,    0.0f,    0.0045f, 0.0157f, 0.0080f, 0.0235f,
                                        0.0135f, 0.0353f, 0.0180f, 0.0510f, 0.0245f, 0.0706f,
                                        0.0320f, 0.0980f, 0.0430f, 0.1373f, 0.0600f, 0.1961f,
                                        0.0860f, 0.2745f, 0.1245f, 0.3725f, 0.1680f, 0.4706f,
                                        0.2225f, 0.5686f, 0.3030f, 0.6667f, 0.4150f, 0.7647f,
                                        0.5435f, 0.8431f, 0.6980f, 0.9098f, 0.8600f, 0.9569f,
                                        1.0f,    1.0f},
                               .matrix = {1.514f, -0.551f, 0.037f, -0.254f, 1.549f, -0.295f,
                                          -0.019f, -0.546f, 1.565f}},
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
                    /*
                     * From the matrix that the vendor gives to the chip for 6500 K,
                     * after its white balance
                     */
                    .raw = {.mode = {1920, 1088, {0, 0, 1920, 1088}},
                            .code = MEDIA_BUS_FMT_SBGGR10_2X8_PADLO_LE,
                            .format = V4L2_PIX_FMT_SBGGR16,
                            .arrangement = ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT_BGGR,
                            .shaded = false,
                            .balanced = true,
                            .fromXyz = {19009, -4938, -2875, -1392, 10014, 1202, 3869, -767, 6509},
                            .toXyz = {5510, 3029, 1103, 1247, 10382, -1629, -2216, -131, 10596},
                            /*
                             * Measured where the sensor leaves it. What is dark
                             * and even has less, with that gone into the pixels
                             * next to it.
                             */
                            .shot = {1.45e-4, 1.2e-4, 1.45e-4},
                            .read = 5e-8},
                    .manual = true,
                    .balance = true,
                    /*
                     * The same for every sensitivity, and the matrix that the
                     * vendor gives to the chip for 6500 K
                     */
                    .colour = {.tone = {0.0f,   0.0f,   0.004f, 0.020f, 0.008f, 0.037f,
                                        0.016f, 0.068f, 0.030f, 0.117f, 0.050f, 0.179f,
                                        0.080f, 0.259f, 0.120f, 0.356f, 0.180f, 0.466f,
                                        0.260f, 0.568f, 0.380f, 0.678f, 0.520f, 0.777f,
                                        0.700f, 0.881f, 0.860f, 0.938f, 1.0f,   1.0f},
                               .matrix = {1.634f, -0.723f, 0.089f, -0.308f, 1.692f, -0.384f,
                                          -0.300f, -0.235f, 1.535f}},
                    .processor = false,
                    .flash = false,
            },
    };

    return list;
}
