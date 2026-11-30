#
# SPDX-FileCopyrightText: 2024-2025 The LineageOS Project
# SPDX-FileCopyrightText: 2026 lunar-seal
# SPDX-License-Identifier: Apache-2.0
#

TARGET_IS_TABLET := true

# Inherit from sm8150-common
$(call inherit-product, device/samsung/sm8150-common/common.mk)

# Shipping API level (stock ro.product.first_api_level)
PRODUCT_SHIPPING_API_LEVEL := 28

# AAPT
PRODUCT_AAPT_CONFIG := normal
PRODUCT_AAPT_PREF_CONFIG := xhdpi

# Boot animation
TARGET_SCREEN_HEIGHT := 1600
TARGET_SCREEN_WIDTH := 2560

# Audio: Samsung's Sound Booster for the speakers, loaded by the LineageOS effect wrapper and
# run by the audio HAL wrapper behind the mix. SoundBoosterStage switches it on with the effect
# while media plays on the speakers and tells it the stream volume and the rotation.
PRODUCT_PACKAGES += \
    SoundBoosterStage \
    libsamsungSoundbooster_plus

$(call soong_config_set,samsungAudioVars,soundbooster_dsp_library,//vendor/samsung/gts6l:lib_SoundBooster_ver_Quad_1000)

PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/audio/audio_effects.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio_effects.xml \
    $(LOCAL_PATH)/configs/audio/audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio_policy_configuration.xml

# Display
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/display/display_id_4630947232161729153.xml:$(TARGET_COPY_OUT_VENDOR)/etc/displayconfig/display_id_4630947232161729153.xml

# Default to automatic colour mode (as exynos9820-common): colour managed, so wide-gamut
# and HDR content get their panel calibrations, and other content uses the ENHANCE intent,
# which selects Samsung's OEM_VIVID calibration instead of the plain sRGB mapping
PRODUCT_PRODUCT_PROPERTIES += \
    persist.sys.sf.native_mode=2

# Thermal
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/thermal/thermal_info_config.json:$(TARGET_COPY_OUT_VENDOR)/etc/thermal_info_config.json

# Init
PRODUCT_PACKAGES += \
    init.gts6l.rc

# Input
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/idc/sec_e-pen.idc:$(TARGET_COPY_OUT_VENDOR)/usr/idc/sec_e-pen.idc \
    $(LOCAL_PATH)/configs/idc/sec_touchscreen.idc:$(TARGET_COPY_OUT_VENDOR)/usr/idc/sec_touchscreen.idc

# Overlays
DEVICE_PACKAGE_OVERLAYS += \
    $(LOCAL_PATH)/overlay

# Soong namespaces
PRODUCT_SOONG_NAMESPACES += \
    $(LOCAL_PATH)

# Keymaster: the stock libskeymaster4device of this model (see sm8150-common/common.mk)
$(call soong_config_set,samsungVars,target_keymaster4_library,//vendor/samsung/gts6l:libskeymaster4device)

# Inherit the proprietary files
$(call inherit-product, vendor/samsung/gts6l/gts6l-vendor.mk)
