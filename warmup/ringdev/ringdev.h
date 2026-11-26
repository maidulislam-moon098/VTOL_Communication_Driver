/* SPDX-License-Identifier: GPL-2.0 */
/* ringdev.h - ioctl interface shared by ringdev.c and ringdev_ctl.c */
#ifndef RINGDEV_H
#define RINGDEV_H

#ifdef __KERNEL__
#include <linux/ioctl.h>
#else
#include <sys/ioctl.h>
#endif

#define RINGDEV_SIZE		4096

#define RINGDEV_MAGIC		'r'
#define RINGDEV_IOC_GET_FILL	_IOR(RINGDEV_MAGIC, 1, int)	/* bytes stored */
#define RINGDEV_IOC_CLEAR	_IO(RINGDEV_MAGIC, 2)		/* drop all data */
#define RINGDEV_IOC_CRASH	_IO(RINGDEV_MAGIC, 3)		/* NULL deref (if allow_crash=1) */

#endif /* RINGDEV_H */
