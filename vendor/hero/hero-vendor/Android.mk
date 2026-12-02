# hero-vendor (hero-art RELEASE.md, phase V): makes HTC's vendor files at boot from the user's own stock files.
# Copied to aosp/vendor/hero/hero-vendor.
LOCAL_PATH := $(call my-dir)
include $(CLEAR_VARS)
LOCAL_MODULE := hero-vendor
LOCAL_MODULE_TAGS := optional
LOCAL_SRC_FILES := hero_vendor.c
LOCAL_SHARED_LIBRARIES := libcutils
LOCAL_CFLAGS := -Wall -Wextra -Werror
include $(BUILD_EXECUTABLE)
