# membw: memory bandwidth (hero-art stage6/tools/membw), pushed to /data/local/tmp when needed
LOCAL_PATH := $(call my-dir)
include $(CLEAR_VARS)
LOCAL_MODULE := membw
LOCAL_MODULE_TAGS := optional
LOCAL_SRC_FILES := membw.c
LOCAL_CFLAGS := -Wall -Werror -O2
include $(BUILD_EXECUTABLE)
