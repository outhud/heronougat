# hwcomposer.herohwc (hero-art stage 13h, HWC.md): zero-copy GPU composition on the Adreno 130 with the private
# runtime copy of the 2010 library (never in git). Needs gralloc.herohw3d and a kernel with msm_hw3d.pool_kb.
LOCAL_PATH := $(call my-dir)
include $(CLEAR_VARS)
LOCAL_MODULE := hwcomposer.herohwc
LOCAL_MODULE_RELATIVE_PATH := hw
LOCAL_MODULE_TAGS := optional
LOCAL_SRC_FILES := hwc.cpp gpu3d.cpp
LOCAL_SHARED_LIBRARIES := liblog libcutils libhardware libdl libsync libdrm
LOCAL_C_INCLUDES := frameworks/native/opengl/include external/libdrm external/libdrm/include/drm
LOCAL_CFLAGS := -Wall -Werror -Wno-missing-field-initializers -Wno-unused-parameter
include $(BUILD_SHARED_LIBRARY)
