// SPDX-License-Identifier: GPL-2.0
/* ringdev_ctl - user-space helper for /dev/ringdev ioctls: fill | clear | crash */
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "ringdev.h"

int main(int argc, char **argv)
{
	int fd, fill;

	if (argc != 2) {
		fprintf(stderr, "usage: %s fill|clear|crash\n", argv[0]);
		return 2;
	}
	fd = open("/dev/ringdev", O_RDWR);
	if (fd < 0) {
		perror("/dev/ringdev");
		return 1;
	}
	if (!strcmp(argv[1], "fill")) {
		if (ioctl(fd, RINGDEV_IOC_GET_FILL, &fill) < 0) {
			perror("GET_FILL");
			return 1;
		}
		printf("%d / %d bytes\n", fill, RINGDEV_SIZE);
	} else if (!strcmp(argv[1], "clear")) {
		if (ioctl(fd, RINGDEV_IOC_CLEAR) < 0) {
			perror("CLEAR");
			return 1;
		}
	} else if (!strcmp(argv[1], "crash")) {
		/* The process gets killed by the oops; read it with dmesg. */
		if (ioctl(fd, RINGDEV_IOC_CRASH) < 0)
			perror("CRASH (load with allow_crash=1)");
	} else {
		fprintf(stderr, "unknown command %s\n", argv[1]);
		return 2;
	}
	close(fd);
	return 0;
}
