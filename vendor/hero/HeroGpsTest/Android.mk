# HeroGpsTest (hero-art D90): GPS fix/satellite counts for the gps.hero test, no coordinates (copied to vendor/hero).
# ProGuard off as in HeroBench (s10-z2: the default shrink left an empty classes.dex).
LOCAL_PATH := $(call my-dir)
include $(CLEAR_VARS)
LOCAL_MODULE_TAGS := optional
LOCAL_SRC_FILES := $(call all-java-files-under, src)
LOCAL_PACKAGE_NAME := HeroGpsTest
LOCAL_CERTIFICATE := platform
LOCAL_PROGUARD_ENABLED := disabled
include $(BUILD_PACKAGE)
