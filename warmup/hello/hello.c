// SPDX-License-Identifier: GPL-2.0
/*
 * hello.c - M0 smoke test: prove the VM can build and load an out-of-tree module.
 *
 *   make && sudo insmod hello.ko who=pilot && sudo dmesg | tail -2 && sudo rmmod hello
 */
#include <linux/init.h>
#include <linux/module.h>
#include <linux/printk.h>

static char *who = "world";
module_param(who, charp, 0444);
MODULE_PARM_DESC(who, "Who to greet");

/* Context: process (insmod's finit_module syscall), may sleep. */
static int __init hello_init(void)
{
	pr_info("hello: hello, %s\n", who);
	return 0;	/* non-zero would make insmod fail and skip exit */
}

/* Context: process (rmmod's delete_module syscall), may sleep. */
static void __exit hello_exit(void)
{
	pr_info("hello: goodbye, %s\n", who);
}

module_init(hello_init);
module_exit(hello_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("TelLink M0 hello-world module");
