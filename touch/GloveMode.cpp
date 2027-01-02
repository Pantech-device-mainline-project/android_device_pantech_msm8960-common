/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "vendor.lineage.touch@1.0-service.msm8960"

#include "GloveMode.h"

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/properties.h>
#include <glob.h>

namespace vendor::lineage::touch::msm8960 {

using android::base::GetBoolProperty;
using android::base::SetProperty;
using android::base::WriteStringToFile;

namespace {

// 0 the fingers, 1 high sensitivity: the touchscreen drivers number the
// modes alike
constexpr char kModeGlob[] = "/sys/bus/i2c/devices/*/touch_mode";
constexpr char kGloveProp[] = "persist.vendor.touch.glove";

}  // namespace

GloveMode::GloveMode() {
    glob_t g;

    if (!glob(kModeGlob, 0, nullptr, &g) && g.gl_pathc) mModePath = g.gl_pathv[0];
    globfree(&g);

    // As it was before the reboot
    apply(isEnabled());
}

bool GloveMode::apply(bool enabled) {
    if (!WriteStringToFile(enabled ? "1" : "0", mModePath)) {
        PLOG(ERROR) << "Cannot set the touch mode at '" << mModePath << "'";
        return false;
    }

    return true;
}

Return<bool> GloveMode::isEnabled() {
    return GetBoolProperty(kGloveProp, false);
}

Return<bool> GloveMode::setEnabled(bool enabled) {
    return apply(enabled) && SetProperty(kGloveProp, enabled ? "1" : "0");
}

}  // namespace vendor::lineage::touch::msm8960
