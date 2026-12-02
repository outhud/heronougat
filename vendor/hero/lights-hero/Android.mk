# lights.hero (hero-art stage 13, D94): screen backlight (hero_mddi's lcd-backlight), button/trackball backlights and
# the green/amber notification LED (microP). Copied to aosp/vendor/hero/lights-hero.
LOCAL_PATH := $(call my-dir)
include $(CLEAR_VARS)
LOCAL_MODULE := lights.hero
LOCAL_MODULE_RELATIVE_PATH := hw
LOCAL_MODULE_TAGS := optional
LOCAL_SRC_FILES := lights.c
LOCAL_SHARED_LIBRARIES := liblog
LOCAL_CFLAGS := -Wall -Werror -Wno-unused-parameter
include $(BUILD_SHARED_LIBRARY)
