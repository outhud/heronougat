# hero-sensors.sh (busybox sh, run by init "on boot"; hero-art D90): the sysfs knobs the sensors HAL writes from
# system_server (uid system): the compass offset DAC, the light sensor enable, the accelerometer poll
# interval. IIO and input numbering is not fixed: match by name (as htc-hero's GB hero-boot.sh did).
B=/sbin/busybox
for d in /sys/bus/iio/devices/iio:device*; do
  case "$($B cat $d/name 2>/dev/null)" in
    ak8973) $B chown 1000:1000 $d/in_magn_x_calibbias $d/in_magn_y_calibbias $d/in_magn_z_calibbias ;;
    hero-microp-als) $B chown 1000:1000 $d/enable ;;
  esac
done
for i in /sys/class/input/input*; do
  [ "$($B cat $i/name 2>/dev/null)" = bma150 ] && $B chown 1000:1000 $i/poll
done
echo "hero-sensors: sysfs owners set" > /dev/kmsg
