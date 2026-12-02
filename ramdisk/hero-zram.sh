# hero-zram.sh MB COMP LRU_GEN PAGE_CLUSTER : zram swap and reclaim settings at post-fs-data (init.hero.rc passes
# ro.hero.zram_mb, ro.hero.zram_comp, ro.hero.lru_gen, ro.hero.page_cluster; defaults since stage 7b, D85:
# 128 MB, lz4, Multi-Gen LRU, page-cluster 0; stage 6 had 64 MB, lzo-rle, classic LRU, 3). The kernel needs
# stage6/kernel/mem.fragment. One line in the kernel log says what was set.
B=/sbin/busybox; mb=$1 comp=$2 lru=$3 pc=$4; z=/sys/block/zram0; k=/dev/kmsg
# The algorithm can only be changed before disksize is set.
echo "$comp" > $z/comp_algorithm 2>/dev/null || echo "hero: zram: comp_algorithm $comp refused" > $k
echo $((mb * 1048576)) > $z/disksize
$B mkswap /dev/block/zram0 >/dev/null && $B swapon /dev/block/zram0
[ "$lru" = 1 ] && { echo y > /sys/kernel/mm/lru_gen/enabled 2>/dev/null || echo "hero: lru_gen refused" > $k; }
echo "$pc" > /proc/sys/vm/page-cluster
lg=$($B cat /sys/kernel/mm/lru_gen/enabled 2>/dev/null || echo none)
echo "hero: zram $(($($B cat $z/disksize) / 1048576)) MB [$($B sed 's/.*\[\(.*\)\].*/\1/' $z/comp_algorithm)], lru_gen $lg, page-cluster $($B cat /proc/sys/vm/page-cluster)" > $k
