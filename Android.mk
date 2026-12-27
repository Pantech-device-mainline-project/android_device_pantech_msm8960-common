#
# Copyright (C) 2014-2026 The LineageOS Project
#
# SPDX-License-Identifier: Apache-2.0
#

LOCAL_PATH := $(call my-dir)

ifneq ($(filter ef52,$(TARGET_DEVICE)),)
# The makefiles that are included set LOCAL_PATH to their own directory
MSM8960_COMMON_PATH := $(LOCAL_PATH)
include $(MSM8960_COMMON_PATH)/rootdir/Android.mk
include $(MSM8960_COMMON_PATH)/wifi/Android.mk

FIRMWARE_MOUNT_POINT := $(TARGET_OUT_VENDOR)/firmware_mnt
$(FIRMWARE_MOUNT_POINT):
	@echo "Creating $(FIRMWARE_MOUNT_POINT)"
	@mkdir -p $(FIRMWARE_MOUNT_POINT)

ALL_DEFAULT_INSTALLED_MODULES += $(FIRMWARE_MOUNT_POINT)

FIRMWARE_IMAGE_SYMLINK := $(TARGET_OUT_VENDOR)/firmware/image
$(FIRMWARE_IMAGE_SYMLINK):
	@echo "Firmware image link: $@"
	@mkdir -p $(dir $@)
	@rm -rf $@
	$(hide) ln -sf /vendor/firmware_mnt/image $@

ALL_DEFAULT_INSTALLED_MODULES += $(FIRMWARE_IMAGE_SYMLINK)
endif
