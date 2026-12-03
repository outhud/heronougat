# vdectest: the stock Qualcomm OMX video decoders driven directly (hero-art VIDEO-DEC.md); not in the product.
LOCAL_PATH := $(call my-dir)
include $(CLEAR_VARS)
LOCAL_MODULE := vdectest
LOCAL_MODULE_TAGS := optional
LOCAL_SRC_FILES := vdectest.cpp
LOCAL_C_INCLUDES := frameworks/native/include/media/openmax
LOCAL_SHARED_LIBRARIES := libdl
LOCAL_CFLAGS := -Wall -Wno-unused-parameter
include $(BUILD_EXECUTABLE)

# vdecplay: AOSP's MediaCodec test tool (frameworks/av/cmds/stagefright/codec.cpp) + VDEC_CODEC=<name>
include $(CLEAR_VARS)
LOCAL_MODULE := vdecplay
LOCAL_MODULE_TAGS := optional
LOCAL_SRC_FILES := vdecplay.cpp
LOCAL_SHARED_LIBRARIES := libstagefright liblog libutils libbinder libstagefright_foundation libmedia libgui libcutils libui
LOCAL_C_INCLUDES := frameworks/av/media/libstagefright frameworks/native/include/media/openmax
LOCAL_CFLAGS := -Wno-multichar -Wall
include $(BUILD_EXECUTABLE)

# vdecmp: a video file through android::MediaPlayer onto a full-screen Surface (the app path)
include $(CLEAR_VARS)
LOCAL_MODULE := vdecmp
LOCAL_MODULE_TAGS := optional
LOCAL_SRC_FILES := vdecmp.cpp
LOCAL_SHARED_LIBRARIES := libmedia libgui libui libbinder libutils liblog libcutils
LOCAL_CFLAGS := -Wall -Wno-unused-parameter
include $(BUILD_EXECUTABLE)
