ifneq ($(KERNELRELEASE),)
obj-m := ringdev.o
else
KDIR ?= /lib/modules/$(shell uname -r)/build
all: ringdev_ctl
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules
ringdev_ctl: ringdev_ctl.c ringdev.h
	$(CC) -O2 -Wall -Wextra -o $@ ringdev_ctl.c
clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
	rm -f ringdev_ctl
.PHONY: all clean
endif
