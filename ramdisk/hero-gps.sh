# hero-gps.sh (busybox sh, run by init "on boot"; hero-art D90): Android's ueventd creates the ONCRPC router nodes
# in /dev/oncrpc/ itself (s10-z2: linking them as on the LTS userland replaced the real nodes with dangling links).
# Only adds the major-version alias librpc may ask for (prog:vvvv0000 -> prog:vvvvnnnn), where missing. Waits up to
# 20 s for the modem's LOC_API server (3000008c) to be announced.
B=/sbin/busybox
i=0; while [ $i -lt 40 ] && ! $B ls /dev/oncrpc 2>/dev/null | $B grep -q '^3000008c:'; do $B sleep 0.5; i=$((i + 1)); done
for n in $($B ls /dev/oncrpc 2>/dev/null); do
  v=${n#*:}
  case $v in [0-7]???????) a=${n%%:*}:${v%????}0000; [ -e /dev/oncrpc/$a ] || $B ln -s /dev/oncrpc/$n /dev/oncrpc/$a ;; esac
done
echo "hero-gps: $($B ls /dev/oncrpc | $B wc -l) entries in /dev/oncrpc after $i x 0.5 s; LOC_API: $($B ls -l /dev/oncrpc | $B grep '3000008c:' | $B tr -s ' ' | $B cut -d' ' -f1,3,10 | $B tr '\n' ' ')" > /dev/kmsg
