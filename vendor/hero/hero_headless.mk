#
# HeroNougat: Android 7.1 for the GSM HTC Hero (MSM7200A, ARM1136JF-S: ARMv6, no VFP) on the generic_armv6 board.
# core_minimal (init, the native daemons, the framework) plus the apps and the Hero's HALs below. The HALs, tools and
# overlays are in vendor/hero; HTC's own files are never built or shipped (hero-vendor makes them at boot from the
# user's stock ROM).
#
$(call inherit-product, $(SRC_TARGET_DIR)/product/core_minimal.mk)

PRODUCT_NAME := hero_headless
PRODUCT_DEVICE := generic_armv6
PRODUCT_BRAND := generic_armv6
PRODUCT_MODEL := Hero headless (ARMv6)

# The Hero has 193 MB of RAM: a small Java heap (ART's default is 256 MB) and the low-RAM device settings.
PRODUCT_PROPERTY_OVERRIDES += \
    dalvik.vm.heapsize=64m \
    dalvik.vm.heapgrowthlimit=48m \
    dalvik.vm.heapstartsize=4m \
    ro.config.low_ram=true

# SurfaceFlinger needs an EGL implementation: the software renderer (make-images.sh also installs it as
# libGLES_hero.so, because the 7.1 loader skips libGLES_android.so outside the emulator). The GPU composer below uses
# HTC's GLES library directly. Stub power HAL; audio.primary.default stays as the fallback.
PRODUCT_PACKAGES += \
    libGLES_android \
    audio.primary.default \
    power.default

# Fonts (zygote's preload needs /system/etc/fonts.xml): the base set and Roboto. Noto is left out for space.
$(call inherit-product-if-exists, frameworks/base/data/fonts/fonts.mk)
$(call inherit-product-if-exists, external/roboto-fonts/fonts.mk)

# core_minimal has no setup wizard: Provision marks the first user set up (otherwise HOME is ignored).
PRODUCT_PACKAGES += Provision

# core_minimal also has no DefaultContainerService (com.android.defcontainer; core.mk and core_tiny.mk do).
# PackageManagerService binds it to copy and parse every APK it installs; without it each install fails with
# "Failed to bind to media container service" -> INSTALL_FAILED_INTERNAL_ERROR (pm install, adb install, the
# PackageInstaller app, F-Droid), and app size measurement fails too.
PRODUCT_PACKAGES += DefaultContainerService
PRODUCT_COPY_FILES += \
    frameworks/base/data/keyboards/Generic.kl:system/usr/keylayout/Generic.kl \
    frameworks/base/data/keyboards/Generic.kcm:system/usr/keychars/Generic.kcm \
    frameworks/base/data/keyboards/Virtual.kcm:system/usr/keychars/Virtual.kcm

PRODUCT_PACKAGES += \
    Calculator
# Development tools and test programs (benchmarks, GPU and binder tests, touch injection, the earlier DRM framebuffer
# HAL and GPU composer), listed in dev-packages.txt: only with HERO_DEV=true. Release images never carry them
# (make-images.sh RELEASE=1 removes any that an earlier development build installed).
HERO_DEV_PACKAGES := $(strip $(shell cat vendor/hero/dev-packages.txt))
ifeq ($(HERO_DEV),true)
PRODUCT_PACKAGES += $(HERO_DEV_PACKAGES)
endif
# No OpenGL ES 2.0 for apps: they draw in software (DisplayListCanvas unavailable; frameworks/base).
PRODUCT_PROPERTY_OVERRIDES += \
    ro.hero.nohwui=1

# Apps. Launcher3 is the home app (it honours ro.config.low_ram). Gallery2 is left out (its JNI filters do not link
# with this clang), Music too (it opens its preferences MODE_WORLD_READABLE, a SecurityException on 7.x).
PRODUCT_PACKAGES += \
    Launcher3 \
    Settings \
    LatinIME \
    DeskClock \
    Contacts \
    ContactsProvider \
    Calendar \
    CalendarProvider \
    BlockedNumberProvider \
    UserDictionaryProvider \
    DocumentsUI \
    ExternalStorageProvider
PRODUCT_PACKAGES += \
    messaging \
    Email \
    SoundRecorder \
    Gallery \
    QuickSearchBox

# SystemUI: status bar, notifications, lock screen, recents, wallpaper. The overlay replaces the default wallpaper with
# a 583x480 copy (the stock 1243x1024 one decodes to ~5 MB) and sets the home screen's hotseat.
PRODUCT_PACKAGES += \
    SystemUI
PRODUCT_PACKAGE_OVERLAYS += vendor/hero/overlay

# The Hero's HALs (vendor/hero): vibrator (the PMIC vibrator is an input force-feedback device on this kernel),
# lights (backlight, buttons, trackball, notification LED), camera (on HTC's liboemcamera.so) with LegacyCamera.
PRODUCT_PACKAGES += \
    vibrator.hero \
    lights.hero \
    camera.hero \
    LegacyCamera

# The GPU composer: gralloc.herohw3d (KMS framebuffer, buffers from the msm_hw3d pool) and hwcomposer.herohwc (HWC 1.2
# on the Adreno 130 through HTC's libGLES_qcom.so; direct flips otherwise). Selected by the ramdisk's default.prop.
PRODUCT_PACKAGES += \
    gralloc.herohw3d \
    hwcomposer.herohwc

# Wi-Fi: wpa_supplicant 8 (nl80211) for the wl1251; wpa_cli. The init service and config are in the ramdisk and
# system-overlay.
PRODUCT_PACKAGES += \
    wpa_supplicant \
    wpa_cli

# Sensors (BMA150, AK8973, light) and location: gps.hero (the modem's GPS over ONCRPC, with Gingerbread's librpc and
# loc_api-rpc in vendor/hero/gps-hero/gb) and FusedLocation (7.1's LocationManagerService needs a fused
# provider to start).
PRODUCT_PACKAGES += \
    sensors.hero \
    HeroGpsTest \
    gps.hero \
    FusedLocation

# The phone stack: rild and AOSP's AT-command reference-ril on the modem's SMD port (/dev/smd0), telephony, Telecom,
# the providers, carrier config, the dialer and the MMS service. Messaging is the SMS app.
PRODUCT_PACKAGES += \
    rild \
    libreference-ril \
    TeleService \
    Telecom \
    TelephonyProvider \
    CarrierConfig \
    Dialer \
    MmsService

# Sound: audio.primary.hero (tinyalsa on the MSM7K ADSP card), the tinyalsa tools, the Nougat sound set, and Google's
# software audio codecs (core_minimal has none), plus its MPEG-4/H.263 video decoder (1.0-beta4). audio_policy.conf
# and media_codecs.xml are in system-overlay.
PRODUCT_PACKAGES += \
    audio.primary.hero \
    tinyplay \
    tinycap \
    tinymix \
    tinypcminfo \
    HeroSoundTest
$(call inherit-product-if-exists, frameworks/base/data/sounds/AudioPackage13.mk)
PRODUCT_PACKAGES += \
    libstagefright_soft_aacdec \
    libstagefright_soft_aacenc \
    libstagefright_soft_amrdec \
    libstagefright_soft_amrnbenc \
    libstagefright_soft_amrwbenc \
    libstagefright_soft_flacenc \
    libstagefright_soft_g711dec \
    libstagefright_soft_gsmdec \
    libstagefright_soft_mp3dec \
    libstagefright_soft_opusdec \
    libstagefright_soft_rawdec \
    libstagefright_soft_vorbisdec \
    libstagefright_soft_mpeg4dec
PRODUCT_COPY_FILES += \
    frameworks/av/media/libstagefright/data/media_codecs_google_audio.xml:system/etc/media_codecs_google_audio.xml \
    frameworks/av/media/libstagefright/data/media_codecs_google_telephony.xml:system/etc/media_codecs_google_telephony.xml

# 1.0-beta5: the ADSP video codecs (VIDEO-DEC.md, VIDEO-ENC.md). libstagefrighthw (vendor/hero omx-hero) is the
# vendor OMX plugin for HTC's Qualcomm components (H.264/MPEG-4/H.263 decoders, MPEG-4/H.263 encoder), which
# hero-vendor bind-mounts from the user's stock files; media_codecs_hero_{dec,enc}.xml are in system-overlay.
PRODUCT_PACKAGES += \
    libstagefrighthw

# hero-vendor makes HTC's files (Wi-Fi firmware, acoustic table, camera library, the composer's GLES library) at boot
# from the user's stock files, which the installer copies to the SD card.
PRODUCT_PACKAGES += \
    hero-vendor
