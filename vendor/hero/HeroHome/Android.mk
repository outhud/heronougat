# HeroHome: the HTC Hero ROM 2 home screen (stage 5). A small software-drawn launcher for a 320x480 panel
# with no GPU: clock, live system facts and the list of launchable apps.
LOCAL_PATH := $(call my-dir)
include $(CLEAR_VARS)
LOCAL_MODULE_TAGS := optional
LOCAL_SRC_FILES := $(call all-java-files-under, src)
LOCAL_PACKAGE_NAME := HeroHome
LOCAL_CERTIFICATE := platform
LOCAL_OVERRIDES_PACKAGES := Home Launcher2 Launcher3
LOCAL_DEX_PREOPT := false
# no res/ directory: aapt writes no keep rules, and ProGuard shrank the activity away (boot 12)
LOCAL_PROGUARD_ENABLED := disabled
include $(BUILD_PACKAGE)
