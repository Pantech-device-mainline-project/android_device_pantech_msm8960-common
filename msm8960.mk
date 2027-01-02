#
# Copyright (C) 2014 The CyanogenMod Project
#           (C) 2017-2026 The LineageOS Project
#
# SPDX-License-Identifier: Apache-2.0
#
# The Pantech MSM8960 and APQ8064 devices on the mainline kernel: common product configuration.
#
LOCAL_PATH := device/pantech/msm8960-common

$(call inherit-product, $(SRC_TARGET_DIR)/product/emulated_storage.mk)
$(call inherit-product, frameworks/native/build/phone-xhdpi-2048-dalvik-heap.mk)

# The modules of this tree, not seen by the builds of other devices
PRODUCT_SOONG_NAMESPACES += \
    $(LOCAL_PATH)

# Overlay
DEVICE_PACKAGE_OVERLAYS += \
    $(LOCAL_PATH)/overlay

# Debugfs: the legacy QCOM sepolicy still reads debugfs, which the
# restrictions neverallow
PRODUCT_SET_DEBUGFS_RESTRICTIONS := false

# Permissions
PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.touchscreen.multitouch.jazzhand.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.touchscreen.multitouch.jazzhand.xml \
    frameworks/native/data/etc/android.hardware.usb.accessory.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.usb.accessory.xml \
    frameworks/native/data/etc/android.hardware.usb.host.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.usb.host.xml \
    frameworks/native/data/etc/android.hardware.bluetooth.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.bluetooth.xml \
    frameworks/native/data/etc/android.hardware.bluetooth_le.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.bluetooth_le.xml \
    frameworks/native/data/etc/android.hardware.vulkan.level-0.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.vulkan.level-0.xml \
    $(LOCAL_PATH)/configs/android.hardware.vulkan.version-1_2.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.vulkan.version-1_2.xml \
    frameworks/native/data/etc/android.software.vulkan.deqp.level-2020-03-01.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.software.vulkan.deqp.level.xml \
    frameworks/native/data/etc/android.hardware.wifi.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.wifi.xml \
    frameworks/native/data/etc/android.hardware.wifi.direct.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.wifi.direct.xml \
    frameworks/native/data/etc/android.hardware.wifi.passpoint.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.wifi.passpoint.xml

# APEX
OVERRIDE_TARGET_FLATTEN_APEX := true
OVERRIDE_PRODUCT_COMPRESSED_APEX := false

# Features the device cannot back yet
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/msm8960-unavailable-features.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/msm8960-unavailable-features.xml

# Camera: our own HAL on the V4L2 drivers of the mainline kernel
PRODUCT_PACKAGES += \
    android.hardware.camera.provider@2.4-impl \
    android.hardware.camera.provider@2.4-service \
    camera.device@3.2-impl \
    camera.msm8960

PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.camera.flash-autofocus.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.camera.flash-autofocus.xml \
    frameworks/native/data/etc/android.hardware.camera.front.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.camera.front.xml \
    frameworks/native/data/etc/android.hardware.camera.full.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.camera.full.xml \
    frameworks/native/data/etc/android.hardware.camera.manual_postprocessing.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.camera.manual_postprocessing.xml \
    frameworks/native/data/etc/android.hardware.camera.manual_sensor.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.camera.manual_sensor.xml \
    frameworks/native/data/etc/android.hardware.camera.raw.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.camera.raw.xml \
    $(LOCAL_PATH)/configs/media_profiles_V1_0.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_profiles_V1_0.xml

# Camera2 with an HDR button that works, in place of the one of packages/apps
PRODUCT_PACKAGES += \
    Camera2_msm8960

# Video: the H.264 encoder of the video core through the V4L2 Codec2 HAL
PRODUCT_SOONG_NAMESPACES += \
    external/v4l2_codec2

PRODUCT_PACKAGES += \
    android.hardware.media.c2@1.2-service-v4l2 \
    libavservices_minijail.vendor \
    libc2plugin_store

PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/media_codecs_c2_mfc.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_codecs_c2.xml \
    $(LOCAL_PATH)/configs/seccomp/android.hardware.media.c2-extended-seccomp_policy:$(TARGET_COPY_OUT_VENDOR)/etc/seccomp_policy/android.hardware.media.c2-extended-seccomp_policy

# Audio: TinyHAL plays through the Q6 front end MultiMedia1 of the ADSP into
# the WCD9310 on SLIMbus; audio.msm8960.xml holds its mixer paths. The software
# effects of AOSP
PRODUCT_SOONG_NAMESPACES += \
    external/tinyhal

PRODUCT_PACKAGES += \
    android.hardware.audio@7.0-impl \
    android.hardware.audio.effect@7.0-impl \
    android.hardware.audio.service \
    audio.primary.tinyhal \
    audio.r_submix.default \
    audio.usb.default \
    libaudioroute \
    libcsdvoice \
    libaudio-resampler

PRODUCT_COPY_FILES += \
    frameworks/av/media/libeffects/data/audio_effects.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio_effects.xml \
    $(LOCAL_PATH)/audio/audio.msm8960.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio.msm8960.xml \
    $(LOCAL_PATH)/audio/audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio_policy_configuration.xml \
    $(LOCAL_PATH)/audio/primary_audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/primary_audio_policy_configuration.xml \
    frameworks/av/services/audiopolicy/config/r_submix_audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/r_submix_audio_policy_configuration.xml \
    frameworks/av/services/audiopolicy/config/usb_audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/usb_audio_policy_configuration.xml \
    frameworks/av/services/audiopolicy/config/audio_policy_volumes.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio_policy_volumes.xml \
    frameworks/av/services/audiopolicy/config/default_volume_tables.xml:$(TARGET_COPY_OUT_VENDOR)/etc/default_volume_tables.xml

# Bluetooth: the AOSP Linux HAL drives the WCN3660 through the btqcomsmd
# hci0, whose public address bdaddr sets from the serial number
PRODUCT_PACKAGES += \
    android.hardware.bluetooth@1.1-service.btlinux \
    bdaddr.msm8960

# Display (mainline: DRM/KMS through drm_hwcomposer, buffers from minigbm,
# GPU through Mesa freedreno)
PRODUCT_PACKAGES += \
    android.hardware.graphics.composer@2.4-service \
    hwcomposer.drm \
    android.hardware.graphics.allocator@4.0-service.minigbm_msm \
    android.hardware.graphics.mapper@4.0-impl.minigbm_msm \
    gralloc.minigbm_msm \
    mesa3d \
    vulkan.doraji \
    android.frameworks.displayservice@1.0.vendor

# T-DMB: the TV/radio app, its JNI library and the VisualOn audio decoders,
# which are in vendor/pantech/msm8974-common
PRODUCT_PACKAGES += \
    Dmb

# Gatekeeper
PRODUCT_PACKAGES += \
    android.hardware.gatekeeper@1.0-service.software

# Health
PRODUCT_PACKAGES += \
    android.hardware.health@2.1-impl \
    android.hardware.health@2.1-impl.recovery \
    android.hardware.health@2.1-service

# HIDL
PRODUCT_PACKAGES += \
    android.hidl.base@1.0 \
    android.hidl.base@1.0.vendor \
    android.hidl.manager@1.0 \
    libhidltransport \
    libhidltransport.vendor \
    libhwbinder \
    libhwbinder.vendor

# Init
PRODUCT_PACKAGES += \
    init.msm8960.wlan_mac.sh \
    init.qcom.rc.msm8960 \
    init.qcom.usb.rc.msm8960 \
    init.recovery.qcom.rc \
    ueventd.qcom.rc.msm8960 \
    fstab.qcom.msm8960 \
    fstab.qcom_ramdisk \
    fstab.zram.2.msm8960 \
    fstab.zram.4.msm8960 \
    fstab.zram.6.msm8960 \
    fstab.zram.8.msm8960

# Lights
PRODUCT_PACKAGES += \
    android.hardware.lights-service.msm8960

# KeyMint (software, mainline has no QSEECom)
PRODUCT_PACKAGES += \
    android.hardware.security.keymint-service

# NFC: the PN544 speaks no NCI, its HAL does for it
PRODUCT_PACKAGES += \
    android.hardware.nfc@1.0-impl \
    android.hardware.nfc@1.0-service \
    com.android.nfc_extras \
    nfc_nci.pn544.msm8960 \
    NfcNci \
    Tag

PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/libnfc-nci.conf:$(TARGET_COPY_OUT_VENDOR)/etc/libnfc-nci.conf \
    frameworks/native/data/etc/android.hardware.nfc.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.nfc.xml \
    frameworks/native/data/etc/android.hardware.nfc.hce.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.nfc.hce.xml \
    frameworks/native/data/etc/com.android.nfc_extras.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/com.android.nfc_extras.xml \
    frameworks/native/data/etc/com.nxp.mifare.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/com.nxp.mifare.xml

# Power: the framework matrix requires the HAL, without which the system warns
# of an internal problem at every boot
PRODUCT_PACKAGES += \
    android.hardware.power-service-qti

# GPS: the HAL of the vendor tree reaches the location service of the modem
# through qmuxd
PRODUCT_PACKAGES += \
    android.hardware.gnss@1.0-impl.legacy \
    android.hardware.gnss@1.0-service.legacy

PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.location.gps.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.location.gps.xml \
    $(LOCAL_PATH)/configs/gps.conf:system/etc/gps.conf

# RIL: mdm_helper starts the external modem, the RIL of the vendor and qmuxd
# speak to its QMI ports, and netmgrd sets up its network devices
PRODUCT_PACKAGES += \
    mdm_helper.msm8960

PRODUCT_SOONG_NAMESPACES += \
    $(LOCAL_PATH)/ril

# IMS (VoLTE of the Korean carriers through phh IMS, from the vendor tree),
# with the libril that sets up its data calls
PRODUCT_PACKAGES += \
    ims_reattach_msm8960 \
    msm8960_apns-conf.xml \
    PhhIms \
    PhhImsOverlay \
    privapp-permissions-me.phh.ims.msm8960 \
    qmi_pcscf

PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.telephony.gsm.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.telephony.gsm.xml \
    frameworks/native/data/etc/android.hardware.telephony.ims.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.telephony.ims.xml

# Sensors: the DSPS runs them, the sensor daemon and the HAL of the vendor
# tree speak to it. sensors.dsps brings that HAL up to what the default HIDL
# service takes.
PRODUCT_PACKAGES += \
    android.hardware.sensors@1.0-impl \
    android.hardware.sensors@1.0-service \
    libstdc++.vendor \
    sensors.dsps

PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.sensor.accelerometer.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.accelerometer.xml \
    frameworks/native/data/etc/android.hardware.sensor.compass.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.compass.xml \
    frameworks/native/data/etc/android.hardware.sensor.gyroscope.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.gyroscope.xml \
    frameworks/native/data/etc/android.hardware.sensor.light.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.light.xml \
    frameworks/native/data/etc/android.hardware.sensor.proximity.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.proximity.xml

# USB
PRODUCT_PACKAGES += \
    android.hardware.usb@1.0-service.basic

# Touch: the high sensitivity
PRODUCT_PACKAGES += \
    vendor.lineage.touch@1.0-service.msm8960

# Vibrator: the one of the PM8921, as a force feedback input device
PRODUCT_PACKAGES += \
    android.hardware.vibrator-service.msm8960

# Wi-Fi: wcn36xx over nl80211, with the default Wi-Fi HAL and a vendor HAL
# of our own through which the framework sets the country code
PRODUCT_PACKAGES += \
    android.hardware.wifi@1.0-service \
    hostapd \
    libwpa_client \
    wifi_vendor_hal_msm8960.xml \
    wificond \
    wpa_supplicant

# The driver commands of wpa_supplicant (BOARD_WPA_SUPPLICANT_PRIVATE_LIB),
# built with CFI as wpa_supplicant is, which calls into them
PRODUCT_CFI_INCLUDE_PATHS += \
    device/pantech/msm8960-common/wifi/wpa_supplicant_8_lib

# Its calibration is of the board: the device trees have it
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/wifi/p2p_supplicant_overlay.conf:$(TARGET_COPY_OUT_VENDOR)/etc/wifi/p2p_supplicant_overlay.conf \
    $(LOCAL_PATH)/wifi/wpa_supplicant.conf:$(TARGET_COPY_OUT_VENDOR)/etc/wifi/wpa_supplicant.conf \
    $(LOCAL_PATH)/wifi/wpa_supplicant_overlay.conf:$(TARGET_COPY_OUT_VENDOR)/etc/wifi/wpa_supplicant_overlay.conf

PRODUCT_PACKAGES += \
    WifiOverlay \
    TetheringConfigOverlay

PRODUCT_SOONG_NAMESPACES += \
    $(LOCAL_PATH)/rro_overlays

# zram: its size (persist.sys.zram_size) and use, in Settings > System
PRODUCT_PACKAGES += \
    ZramSettings.msm8960

# Time: the RTC of the PMIC cannot be set from Linux, so TimeKeep keeps the
# offset of the time from it and timekeep puts the time back at boot
PRODUCT_PACKAGES += \
    timekeep \
    TimeKeep

# Call the proprietary setup
$(call inherit-product-if-exists, vendor/pantech/msm8960-common/msm8960-common-vendor.mk)
