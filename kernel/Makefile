# Out-of-tree build of tellink.ko.
#
# When you run "make" here, KERNELRELEASE is empty, so the "else" branch runs
# and calls the kernel's own build system with M=<this dir>. Kbuild then reads
# this same Makefile again with KERNELRELEASE set and uses the obj-m lines.

ifneq ($(KERNELRELEASE),)

obj-m      := tellink.o
tellink-y  := tellink_main.o tl_frame_kern.o
ccflags-y  := -I$(src)/../common

else

KDIR ?= /lib/modules/$(shell uname -r)/build

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean

checkpatch:
	$(KDIR)/scripts/checkpatch.pl --no-tree -f tellink_main.c ../common/tl_frame.c ../common/tl_frame.h

.PHONY: all clean checkpatch

endif
