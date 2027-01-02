/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "vendor.lineage.touch@1.0-service.msm8960"

#include <android-base/logging.h>
#include <hidl/HidlTransportSupport.h>

#include "GloveMode.h"

using android::OK;
using android::sp;
using android::hardware::configureRpcThreadpool;
using android::hardware::joinRpcThreadpool;

using ::vendor::lineage::touch::msm8960::GloveMode;

int main() {
    sp<GloveMode> gloveMode = new GloveMode();

    configureRpcThreadpool(1, true /*callerWillJoin*/);

    if (gloveMode->registerAsService() != OK) {
        LOG(ERROR) << "Cannot register the glove mode";
        return 1;
    }

    joinRpcThreadpool();

    return 1;  // should never get here
}
