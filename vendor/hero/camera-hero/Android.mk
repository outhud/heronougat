# camera.hero: HAL1 camera for the HTC Hero on top of HTC's liboemcamera.so (hero-art stage 15 Cam4, CAMERA.md).
# The blob itself (an un-prelinked copy, stage6/tools/unprelink.py) is installed separately, never built or committed.
# Copied to aosp/vendor/hero/camera-hero.
LOCAL_PATH := $(call my-dir)
include $(CLEAR_VARS)
LOCAL_MODULE := camera.hero
LOCAL_MODULE_RELATIVE_PATH := hw
LOCAL_MODULE_TAGS := optional
LOCAL_SRC_FILES := CameraHal.cpp
LOCAL_C_INCLUDES := $(LOCAL_PATH)
LOCAL_SHARED_LIBRARIES := liblog libcutils libutils libcamera_client libhardware libdl libjpeg
LOCAL_C_INCLUDES += external/libjpeg-turbo
LOCAL_CFLAGS := -Wall -Werror -Wno-unused-parameter -Wno-missing-field-initializers
include $(BUILD_SHARED_LIBRARY)
