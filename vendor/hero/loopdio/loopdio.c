// loopdio LOOPDEV [0|1] : turn direct I/O on (default) or off for a loop device (LOOP_SET_DIRECT_IO).
// HTC Hero ROM 2, stage 6: /system and /data are ext4 images in files on the SD card's vfat partition.
// Without direct I/O every page is cached twice (ext4 over the loop device, and vfat's cache of the
// image file), which halves the useful page cache of a 192 MB phone. busybox losetup has no option for it.
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <linux/loop.h>
#ifndef LOOP_SET_DIRECT_IO
#define LOOP_SET_DIRECT_IO 0x4C08
#endif
int main(int argc, char** argv) {
    if (argc < 2) { fprintf(stderr, "usage: loopdio LOOPDEV [0|1]\n"); return 2; }
    unsigned long on = argc > 2 ? strtoul(argv[2], NULL, 0) : 1;
    int fd = open(argv[1], O_RDONLY | O_CLOEXEC);
    if (fd < 0) { perror(argv[1]); return 1; }
    if (ioctl(fd, LOOP_SET_DIRECT_IO, on) != 0) { perror("LOOP_SET_DIRECT_IO"); return 1; }
    struct loop_info64 li;
    if (ioctl(fd, LOOP_GET_STATUS64, &li) == 0)
        printf("%s: direct I/O %s\n", argv[1], (li.lo_flags & LO_FLAGS_DIRECT_IO) ? "on" : "off");
    close(fd);
    return 0;
}
