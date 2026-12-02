# gralloc.herohw3d (hero-art stage 13h, HWC.md): gralloc.herodrm (KMS framebuffer) plus buffers from the
# msm_hw3d gralloc pool for the GPU composer hwcomposer.herohwc. Selected with ro.hardware.gralloc=herohw3d.
LOCAL_PATH := $(call my-dir)
include $(CLEAR_VARS)
LOCAL_MODULE_RELATIVE_PATH := hw
LOCAL_SHARED_LIBRARIES := liblog libcutils libdrm
LOCAL_SRC_FILES := gralloc.cpp framebuffer.cpp mapper.cpp
LOCAL_MODULE := gralloc.herohw3d
LOCAL_MODULE_TAGS := optional
LOCAL_C_INCLUDES := external/libdrm external/libdrm/include/drm
LOCAL_CFLAGS := -DLOG_TAG=\"gralloc\" -Wno-missing-field-initializers
include $(BUILD_SHARED_LIBRARY)
