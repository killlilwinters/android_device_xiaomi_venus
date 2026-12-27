#
# SPDX-FileCopyrightText: The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#

TARGET_HAS_UDFPS := true
TARGET_HAS_POWERSHARE := true

# Inherit from sm8350-common
$(call inherit-product, device/xiaomi/sm8350-common/common.mk)

# Camera
PRODUCT_PACKAGES += \
    camera.venus

# Display config
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/displayconfig/display_id_4630946736638489730.xml:$(TARGET_COPY_OUT_VENDOR)/etc/displayconfig/display_id_4630946736638489730.xml

# Media
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/media/media_profiles_lahaina.xml:$(TARGET_COPY_OUT_ODM)/etc/media_profiles_lahaina.xml

# Haptics
# The vibrator service may not read the firmware folder, so it gets its own copy of the waveforms.
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/rootdir/etc/init.venus.haptics.rc:$(TARGET_COPY_OUT_VENDOR)/etc/init/init.venus.haptics.rc \
    vendor/xiaomi/venus/proprietary/vendor/firmware/aw8697_haptic.bin:$(TARGET_COPY_OUT_VENDOR)/etc/aw8697_haptic.bin

# Overlays
PRODUCT_PACKAGES += \
    ApertureOverlayVenus

PRODUCT_PACKAGES += \
    FrameworkOverlayVenus \
    SettingsOverlayVenus \
    SettingsProviderOverlayVenus \
    SystemUIOverlayVenus \
    WifiOverlayVenus

# Soong namespaces
PRODUCT_SOONG_NAMESPACES += \
    $(LOCAL_PATH)

# Sku properties
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/sku/build_CN.prop:$(TARGET_COPY_OUT_ODM)/etc/build_CN.prop

# Call the proprietary setup
$(call inherit-product, vendor/xiaomi/venus/venus-vendor.mk)
