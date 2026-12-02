# tapper: inject one touch into an evdev node, for touch-to-photon latency (hero-art stage6/tools/tapper)
LOCAL_PATH := $(call my-dir)
include $(CLEAR_VARS)
LOCAL_MODULE := tapper
LOCAL_MODULE_TAGS := optional
LOCAL_SRC_FILES := tapper.c
LOCAL_CFLAGS := -Wall -Werror
include $(BUILD_EXECUTABLE)
