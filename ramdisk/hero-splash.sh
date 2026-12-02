#!/sbin/busybox sh
# hero-splash.sh (init.hero.rc, post-fs-data): HeroNougat's boot logo (/system/etc/hero-splash.rgb565, made by
# release/splash.py: 320x480 RGB565) onto the display's fbdev until SurfaceFlinger takes the screen over.
B=/sbin/busybox; F=/system/etc/hero-splash.rgb565
[ -f "$F" ] || exit 0
i=0; while [ ! -e /dev/graphics/fb0 ] && [ $i -lt 20 ]; do $B sleep 0.1; i=$((i + 1)); done
$B cat "$F" > /dev/graphics/fb0 2>/dev/null && echo "hero-splash: logo shown" > /dev/kmsg
exit 0
