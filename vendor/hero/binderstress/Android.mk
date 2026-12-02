# binderstress: binder data-integrity stress loop (hero-art stage6/tools/binderstress, copied to vendor/hero)
LOCAL_PATH := $(call my-dir)
include $(CLEAR_VARS)
LOCAL_MODULE := binderstress
LOCAL_MODULE_TAGS := optional
LOCAL_SRC_FILES := binderstress.cpp
LOCAL_SHARED_LIBRARIES := libbinder libutils liblog
LOCAL_CFLAGS := -Wall -Werror
include $(BUILD_EXECUTABLE)
