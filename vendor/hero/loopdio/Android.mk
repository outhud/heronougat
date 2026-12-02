# loopdio: set direct I/O on a loop device (hero-art stage6/tools/loopdio, copied to vendor/hero); static, for the ramdisk
LOCAL_PATH := $(call my-dir)
include $(CLEAR_VARS)
LOCAL_MODULE := loopdio
LOCAL_MODULE_TAGS := optional
LOCAL_SRC_FILES := loopdio.c
LOCAL_FORCE_STATIC_EXECUTABLE := true
LOCAL_STATIC_LIBRARIES := libc
LOCAL_MODULE_PATH := $(TARGET_OUT_OPTIONAL_EXECUTABLES)
LOCAL_CFLAGS := -Wall -Werror
include $(BUILD_EXECUTABLE)
