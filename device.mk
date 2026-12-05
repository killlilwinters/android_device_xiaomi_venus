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
