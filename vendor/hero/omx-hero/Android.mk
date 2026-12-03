# libstagefrighthw: Android 7.1's vendor OMX plugin for the stock Qualcomm video components of the HTC Hero
# (hero-art VIDEO-ENC.md). The components (libOmxVidEnc, libOmxH264Dec, libOmxMpeg4Dec, libOmxCore, libmm-adspsvc)
# are HTC's files from the user's phone, never built or committed. Copied to aosp/vendor/hero/omx-hero.
LOCAL_PATH := $(call my-dir)
include $(CLEAR_VARS)
LOCAL_MODULE := libstagefrighthw
LOCAL_MODULE_TAGS := optional
LOCAL_SRC_FILES := HeroOMXPlugin.cpp VdecWindow.cpp
LOCAL_C_INCLUDES := frameworks/native/include/media/openmax frameworks/native/include/media/hardware
LOCAL_SHARED_LIBRARIES := liblog libcutils libutils libdl libui
LOCAL_CFLAGS := -Wall -Werror -Wno-unused-parameter -Wno-missing-field-initializers
include $(BUILD_SHARED_LIBRARY)
