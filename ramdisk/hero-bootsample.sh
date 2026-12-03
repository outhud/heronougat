# hero-bootsample.sh SECONDS : boot-time sampler for development boots (boot-time work, 2026-12-03), started by
# init.hero.rc when ro.hero.bootsample=1 (only images made with BOOTSAMPLE=1 carry this script). Every second: uptime,
# the cpu and procs lines of /proc/stat, the SD and loop lines of /proc/diskstats; every 4 s every process's
# /proc/PID/stat (pid, comm, state, utime, stime: what top reads; never /proc/PID/cmdline). Into /dev (tmpfs), so it
# costs no SD writes; phone/boot-trace.sh pulls /dev/hero-bootsample.log.
n=0; end=${1:-300}; L=/dev/hero-bootsample.log
while [ $n -lt $end ]; do
  {
    read up idle < /proc/uptime; echo "T $up"
    while read k rest; do case "$k" in cpu|procs_running|procs_blocked|ctxt) echo "$k $rest";; esac; done < /proc/stat
    while read maj min dev rest; do case "$dev" in mmcblk0|loop0|loop1|zram0) echo "D $dev $rest";; esac; done < /proc/diskstats
    if [ $((n % 4)) = 0 ]; then
      for f in /proc/[0-9]*/stat; do read s < "$f" 2>/dev/null && echo "P $s"; done
    fi
  } >> $L
  n=$((n + 1)); sleep 1
done
