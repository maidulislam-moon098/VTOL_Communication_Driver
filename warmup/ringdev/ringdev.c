// SPDX-License-Identifier: GPL-2.0
/*
 * ringdev.c - M1 warm-up: /dev/ringdev, a misc char device with a ring buffer.
 *
 *   write()  stores bytes; blocks while the ring is full (unless O_NONBLOCK)
 *   read()   consumes bytes; blocks while the ring is empty (unless O_NONBLOCK)
 *   poll()   EPOLLIN when data is stored, EPOLLOUT when there is space
 *   ioctl()  RINGDEV_IOC_GET_FILL, RINGDEV_IOC_CLEAR, RINGDEV_IOC_CRASH
 *
 * Try:  echo hello > /dev/ringdev ; cat /dev/ringdev
 *       cat /dev/ringdev &   (blocks)   then   echo wake > /dev/ringdev
 * Oops exercise: insmod ringdev.ko allow_crash=1 ; ./ringdev_ctl crash
 */
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#include "ringdev.h"

static bool allow_crash;
module_param(allow_crash, bool, 0444);
MODULE_PARM_DESC(allow_crash, "Enable RINGDEV_IOC_CRASH (deliberate NULL dereference)");

/*
 * One global ring shared by every opener.
 * lock (a mutex, because copy_to/from_user can fault and sleep while we
 * hold it, which a spinlock forbids) protects buf/head/tail/fill.
 * readq: readers waiting for data. writeq: writers waiting for space.
 */
static struct {
	struct mutex lock;
	wait_queue_head_t readq;
	wait_queue_head_t writeq;
	size_t head;	/* next write position */
	size_t tail;	/* next read position */
	size_t fill;	/* bytes stored */
	u8 buf[RINGDEV_SIZE];
} ring;

/*
 * Context for every file op below: process (the calling task's syscall),
 * may sleep.
 */
static ssize_t ringdev_read(struct file *file, char __user *ubuf,
			    size_t count, loff_t *ppos)
{
	size_t n, first;
	ssize_t ret;

	if (!count)
		return 0;
	if (mutex_lock_interruptible(&ring.lock))
		return -ERESTARTSYS;

	/*
	 * Never sleep while holding the mutex: a writer needs it to add the
	 * data we are waiting for. Drop it, wait, take it again, re-check
	 * (another reader may have taken the data first).
	 */
	while (ring.fill == 0) {
		mutex_unlock(&ring.lock);
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		if (wait_event_interruptible(ring.readq, READ_ONCE(ring.fill) > 0))
			return -ERESTARTSYS;	/* signal: let the syscall restart */
		if (mutex_lock_interruptible(&ring.lock))
			return -ERESTARTSYS;
	}

	n = min(count, ring.fill);
	first = min(n, RINGDEV_SIZE - ring.tail);	/* up to the wrap point */

	/* copy_to_user returns the number of bytes NOT copied. */
	if (copy_to_user(ubuf, ring.buf + ring.tail, first) ||
	    copy_to_user(ubuf + first, ring.buf, n - first)) {
		ret = -EFAULT;	/* ring unchanged: nothing consumed */
		goto out;
	}

	ring.tail = (ring.tail + n) % RINGDEV_SIZE;
	ring.fill -= n;
	ret = n;
	wake_up_interruptible(&ring.writeq);
out:
	mutex_unlock(&ring.lock);
	return ret;
}

static ssize_t ringdev_write(struct file *file, const char __user *ubuf,
			     size_t count, loff_t *ppos)
{
	size_t n, first, space;
	ssize_t ret;

	if (!count)
		return 0;
	if (mutex_lock_interruptible(&ring.lock))
		return -ERESTARTSYS;

	while (ring.fill == RINGDEV_SIZE) {
		mutex_unlock(&ring.lock);
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		if (wait_event_interruptible(ring.writeq,
					     READ_ONCE(ring.fill) < RINGDEV_SIZE))
			return -ERESTARTSYS;
		if (mutex_lock_interruptible(&ring.lock))
			return -ERESTARTSYS;
	}

	/* Short write if not everything fits; userspace retries the rest. */
	space = RINGDEV_SIZE - ring.fill;
	n = min(count, space);
	first = min(n, RINGDEV_SIZE - ring.head);

	if (copy_from_user(ring.buf + ring.head, ubuf, first) ||
	    copy_from_user(ring.buf, ubuf + first, n - first)) {
		ret = -EFAULT;
		goto out;
	}

	ring.head = (ring.head + n) % RINGDEV_SIZE;
	ring.fill += n;
	ret = n;
	wake_up_interruptible(&ring.readq);
out:
	mutex_unlock(&ring.lock);
	return ret;
}

static __poll_t ringdev_poll(struct file *file, poll_table *wait)
{
	__poll_t mask = 0;

	/* Register on both queues; poll() sleeps until one of them is woken. */
	poll_wait(file, &ring.readq, wait);
	poll_wait(file, &ring.writeq, wait);

	mutex_lock(&ring.lock);
	if (ring.fill > 0)
		mask |= EPOLLIN | EPOLLRDNORM;
	if (ring.fill < RINGDEV_SIZE)
		mask |= EPOLLOUT | EPOLLWRNORM;
	mutex_unlock(&ring.lock);
	return mask;
}

static long ringdev_ioctl(struct file *file, unsigned int cmd,
			  unsigned long arg)
{
	int fill;

	switch (cmd) {
	case RINGDEV_IOC_GET_FILL:
		mutex_lock(&ring.lock);
		fill = ring.fill;
		mutex_unlock(&ring.lock);
		return put_user(fill, (int __user *)arg);

	case RINGDEV_IOC_CLEAR:
		mutex_lock(&ring.lock);
		ring.head = 0;
		ring.tail = 0;
		ring.fill = 0;
		mutex_unlock(&ring.lock);
		wake_up_interruptible(&ring.writeq);
		return 0;

	case RINGDEV_IOC_CRASH:
		if (!allow_crash)
			return -EPERM;
		{
			/*
			 * Deliberate bug for the oops-reading exercise.
			 * volatile so the compiler can't drop the access.
			 */
			int *volatile p = NULL;

			pr_warn("ringdev: dereferencing NULL on purpose\n");
			return *p;
		}

	default:
		return -ENOTTY;
	}
}

static const struct file_operations ringdev_fops = {
	.owner		= THIS_MODULE,
	.read		= ringdev_read,
	.write		= ringdev_write,
	.poll		= ringdev_poll,
	.unlocked_ioctl	= ringdev_ioctl,
	.llseek		= noop_llseek,	/* a stream: offsets mean nothing */
};

static struct miscdevice ringdev_misc = {
	.minor	= MISC_DYNAMIC_MINOR,
	.name	= "ringdev",
	.fops	= &ringdev_fops,
	.mode	= 0666,
};

static int __init ringdev_init(void)
{
	/* Initialize everything before misc_register: open can happen at once. */
	mutex_init(&ring.lock);
	init_waitqueue_head(&ring.readq);
	init_waitqueue_head(&ring.writeq);
	return misc_register(&ringdev_misc);
}

static void __exit ringdev_exit(void)
{
	/* .owner pins the module while a file is open, so no reader is asleep here. */
	misc_deregister(&ringdev_misc);
}

module_init(ringdev_init);
module_exit(ringdev_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("TelLink M1 warm-up: ring buffer char device");
