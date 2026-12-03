# venc-test: MediaCodec video encoder test without the camera (hero-art VIDEO-ENC.md). Copied to aosp/vendor/hero/venc-test.
LOCAL_PATH := $(call my-dir)
include $(CLEAR_VARS)
LOCAL_MODULE := venc-test
LOCAL_MODULE_TAGS := optional
LOCAL_SRC_FILES := venc_test.cpp
LOCAL_SHARED_LIBRARIES := libmediandk libbinder libutils
LOCAL_CFLAGS := -Wall -Werror -Wno-unused-parameter
include $(BUILD_EXECUTABLE)

# venc-rec: camera recording through MediaRecorder from a native process (the camera app's path, no app needed).
include $(CLEAR_VARS)
LOCAL_MODULE := venc-rec
LOCAL_MODULE_TAGS := optional
LOCAL_SRC_FILES := venc_rec.cpp
LOCAL_SHARED_LIBRARIES := libmedia libcamera_client libbinder libutils libgui libui
LOCAL_CFLAGS := -Wall -Werror -Wno-unused-parameter
include $(BUILD_EXECUTABLE)
