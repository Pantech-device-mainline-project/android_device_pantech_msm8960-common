/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "pn544"

#include <errno.h>
#include <hardware/hardware.h>
#include <hardware/nfc.h>
#include <log/log.h>
#include <string.h>

#include "nci.h"

struct Device {
    nfc_nci_device_t base;  // first, the framework casts it
    pn544::Nci nci;
    nfc_stack_callback_t* event;
};

static Device* toDevice(const nfc_nci_device* dev) {
    return reinterpret_cast<Device*>(const_cast<nfc_nci_device*>(dev));
}

static int halOpen(const nfc_nci_device* dev, nfc_stack_callback_t* event,
                   nfc_stack_data_callback_t* data) {
    Device* device = toDevice(dev);
    device->event = event;
    bool ok = device->nci.start(event, [data](pn544::Bytes& packet) {
        data(packet.size(), packet.data());
    });
    return ok ? 0 : -EIO;
}

static int halWrite(const nfc_nci_device* dev, uint16_t len, const uint8_t* data) {
    toDevice(dev)->nci.write(data, len);
    return len;
}

static int halCoreInitialized(const nfc_nci_device* dev, uint8_t*) {
    toDevice(dev)->event(HAL_NFC_POST_INIT_CPLT_EVT, HAL_NFC_STATUS_OK);
    return 0;
}

static int halPreDiscover(const nfc_nci_device*) {
    return 0;
}

static int halClose(const nfc_nci_device* dev) {
    Device* device = toDevice(dev);
    device->nci.stop();
    if (device->event) device->event(HAL_NFC_CLOSE_CPLT_EVT, HAL_NFC_STATUS_OK);
    device->event = nullptr;
    return 0;
}

static int halControlGranted(const nfc_nci_device*) {
    return 0;
}

static int halPowerCycle(const nfc_nci_device* dev) {
    toDevice(dev)->nci.powerCycle();
    return 0;
}

static int deviceClose(hw_device_t* dev) {
    delete reinterpret_cast<Device*>(dev);
    return 0;
}

static int moduleOpen(const hw_module_t* module, const char* name, hw_device_t** out) {
    if (strcmp(name, NFC_NCI_CONTROLLER)) return -EINVAL;

    Device* device = new Device();
    device->base.common.tag = HARDWARE_DEVICE_TAG;
    device->base.common.module = const_cast<hw_module_t*>(module);
    device->base.common.close = deviceClose;
    device->base.open = halOpen;
    device->base.write = halWrite;
    device->base.core_initialized = halCoreInitialized;
    device->base.pre_discover = halPreDiscover;
    device->base.close = halClose;
    device->base.control_granted = halControlGranted;
    device->base.power_cycle = halPowerCycle;
    *out = &device->base.common;
    return 0;
}

static hw_module_methods_t sMethods = {
    .open = moduleOpen,
};

__attribute__((visibility("default"))) nfc_nci_module_t HAL_MODULE_INFO_SYM = {
    .common = {
        .tag = HARDWARE_MODULE_TAG,
        .module_api_version = 0x0100,
        .hal_api_version = 0,
        .id = NFC_NCI_HARDWARE_MODULE_ID,
        .name = "PN544 NCI HAL",
        .author = "The LineageOS Project",
        .methods = &sMethods,
    },
};
