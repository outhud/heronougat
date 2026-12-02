# gps.hero (hero-art D90): the HTC Hero's modem GPS (AMSS LOC_API over ONCRPC) for Android 7.1. gps_hero.c +
# GB's librpc and loc_api-rpc ("3200" IDL) built in statically (fetch-gb.sh puts them in gb/), with the flags of
# htc-hero's gpsloc (userland/gpsloc/Makefile).
LOCAL_PATH := $(call my-dir)
include $(CLEAR_VARS)
LOCAL_MODULE := gps.hero
LOCAL_MODULE_RELATIVE_PATH := hw
LR := gb/librpc
LA := gb/loc_api-rpc
LOCAL_SRC_FILES := gps_hero.c \
	$(LR)/clnt.c $(LR)/ops.c $(LR)/rpc.c $(LR)/svc.c $(LR)/svc_clnt_common.c $(LR)/xdr.c \
	$(LA)/gen-3200/loc_api_clnt.c $(LA)/gen-3200/loc_api_cb_xdr.c $(LA)/gen-3200/loc_api_common_xdr.c \
	$(LA)/gen-3200/loc_api_cb_svc.c $(LA)/gen-3200/loc_api_xdr.c $(LA)/gen-3200/loc_api_fixup.c \
	$(LA)/gen-3200/loc_api_rpc_glue.c $(LA)/src/loc_apicb_appinit.c
LOCAL_C_INCLUDES := $(LOCAL_PATH)/shim $(LOCAL_PATH)/$(LR) $(LOCAL_PATH)/$(LA)/inc $(LOCAL_PATH)/$(LA)/inc-3200 \
	hardware/libhardware/include hardware/libhardware_legacy/include
LOCAL_CFLAGS := -fno-short-enums -DRPC_OFFSET=0 -DADD_XDR_FLOAT -DADD_XDR_BOOL -include $(LOCAL_PATH)/shim/compat.h \
	-include $(LOCAL_PATH)/$(LA)/inc-3200/loc_api_common.h -w
LOCAL_SHARED_LIBRARIES := liblog libcutils libhardware_legacy
LOCAL_MODULE_TAGS := optional
include $(BUILD_SHARED_LIBRARY)
