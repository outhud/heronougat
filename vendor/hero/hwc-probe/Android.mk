# hwcprobe: zero-copy feasibility probe for the Adreno 130 blob (hero-art stage6/tests/hwc-probe, HWC.md)
LOCAL_PATH := $(call my-dir)
include $(CLEAR_VARS)
LOCAL_MODULE := hwcprobe
LOCAL_MODULE_TAGS := optional
LOCAL_SRC_FILES := hwcprobe.cpp
LOCAL_SHARED_LIBRARIES := libdl
LOCAL_C_INCLUDES := frameworks/native/opengl/include
LOCAL_CFLAGS := -Wall -Werror -Wno-unused-parameter
include $(BUILD_EXECUTABLE)

include $(CLEAR_VARS)
LOCAL_MODULE := hwcswipe
LOCAL_MODULE_TAGS := optional
LOCAL_SRC_FILES := hwcswipe.c
LOCAL_CFLAGS := -Wall -Werror
include $(BUILD_EXECUTABLE)

include $(CLEAR_VARS)
LOCAL_MODULE := hwcscene
LOCAL_MODULE_TAGS := optional
LOCAL_SRC_FILES := hwcscene.cpp
LOCAL_SHARED_LIBRARIES := libgui libui libutils libbinder
LOCAL_CFLAGS := -Wall -Werror
include $(BUILD_EXECUTABLE)

include $(CLEAR_VARS)
LOCAL_MODULE := heroui
LOCAL_MODULE_TAGS := optional
LOCAL_SRC_FILES := heroui.c
LOCAL_CFLAGS := -Wall -Werror
include $(BUILD_EXECUTABLE)
