# sensors.hero for Android 7.1 (hero-art D90): BMA150 (input), AK8973 (IIO), microP light (IIO); orientation and
# the compass calibration in hero_sensors_policy.c (from htc-hero's GB HAL, M13)
LOCAL_PATH := $(call my-dir)
include $(CLEAR_VARS)
LOCAL_MODULE := sensors.hero
LOCAL_MODULE_RELATIVE_PATH := hw
LOCAL_SRC_FILES := sensors.c hero_sensors_policy.c
LOCAL_SHARED_LIBRARIES := liblog libcutils
LOCAL_CFLAGS := -Wall -Wno-unused-parameter -Wno-unused-result
LOCAL_MODULE_TAGS := optional
include $(BUILD_SHARED_LIBRARY)
