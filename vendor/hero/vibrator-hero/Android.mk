# vibrator.hero: the HTC Hero's PMIC vibrator (input FF device "hero-vibrator") for Android 7.1 (hero-art D88)
LOCAL_PATH := $(call my-dir)
include $(CLEAR_VARS)
LOCAL_MODULE := vibrator.hero
LOCAL_MODULE_RELATIVE_PATH := hw
LOCAL_SRC_FILES := vibrator.c
LOCAL_SHARED_LIBRARIES := liblog
LOCAL_C_INCLUDES := hardware/libhardware/include
LOCAL_MODULE_TAGS := optional
include $(BUILD_SHARED_LIBRARY)
