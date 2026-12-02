# audio.primary.hero (hero-art stage 12, D92): Android 7.1 audio HAL on the MSM7K ADSP ALSA card (tinyalsa).
# hero_audio_policy.[ch] / hero_audio_mixer.[ch]: htc-hero M12's plain-C routing rules and mixer (gb/device/htc/hero/
# libaudio), headphones moved to the "Headset" endpoint (A2). Copied to aosp/vendor/hero/audio-hero.
LOCAL_PATH := $(call my-dir)
include $(CLEAR_VARS)
LOCAL_MODULE := audio.primary.hero
LOCAL_MODULE_RELATIVE_PATH := hw
LOCAL_MODULE_TAGS := optional
LOCAL_SRC_FILES := audio_hw.c hero_audio_policy.c hero_audio_mixer.c
LOCAL_C_INCLUDES += external/tinyalsa/include $(call include-path-for, audio-utils)
LOCAL_SHARED_LIBRARIES := liblog libcutils libtinyalsa
LOCAL_CFLAGS := -Wall -Werror -Wno-unused-parameter
include $(BUILD_SHARED_LIBRARY)
