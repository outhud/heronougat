# gltri: minimal OpenGL ES 1.1 pbuffer test for a GLES library loaded with dlopen (hero-art stage6/tools/gltri)
LOCAL_PATH := $(call my-dir)
include $(CLEAR_VARS)
LOCAL_MODULE := gltri
LOCAL_MODULE_TAGS := optional
LOCAL_SRC_FILES := gltri.c
LOCAL_SHARED_LIBRARIES := libdl
LOCAL_C_INCLUDES := frameworks/native/opengl/include
LOCAL_CFLAGS := -Wall -Werror -Wno-unused-parameter
include $(BUILD_EXECUTABLE)
