# herocam: native client of HTC's liboemcamera.so on 7.1 (hero-art stage 15 Cam3, CAMERA.md)
LOCAL_PATH := $(call my-dir)
include $(CLEAR_VARS)
LOCAL_MODULE := herocam
LOCAL_MODULE_TAGS := optional
LOCAL_SRC_FILES := herocam.c
LOCAL_C_INCLUDES := $(LOCAL_PATH)
LOCAL_SHARED_LIBRARIES := libdl
LOCAL_CFLAGS := -Wall -Werror -Wno-unused-parameter
include $(BUILD_EXECUTABLE)
