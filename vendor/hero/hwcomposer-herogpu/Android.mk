LOCAL_PATH := $(call my-dir)
include $(CLEAR_VARS)
LOCAL_MODULE := hwcomposer.herogpu
LOCAL_MODULE_RELATIVE_PATH := hw
LOCAL_SRC_FILES := composer.cpp gpu.cpp
LOCAL_SHARED_LIBRARIES := liblog libcutils libhardware libdl libsync
LOCAL_C_INCLUDES := frameworks/native/opengl/include
LOCAL_CFLAGS := -Wall -Werror -Wno-missing-field-initializers
include $(BUILD_SHARED_LIBRARY)

include $(CLEAR_VARS)
LOCAL_MODULE := herogpu-test
LOCAL_SRC_FILES := gpu_test.cpp gpu.cpp
LOCAL_SHARED_LIBRARIES := liblog libdl
LOCAL_C_INCLUDES := frameworks/native/opengl/include
LOCAL_CFLAGS := -Wall -Werror
include $(BUILD_EXECUTABLE)

include $(CLEAR_VARS)
LOCAL_MODULE := herogpu-surface-test
LOCAL_SRC_FILES := surface_test.cpp
LOCAL_SHARED_LIBRARIES := libgui libui libutils libbinder
LOCAL_CFLAGS := -Wall -Werror
include $(BUILD_EXECUTABLE)
