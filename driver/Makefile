obj-m += sbpipe.o
ccflags-y := -Wall

ifeq ($(BUG_NOLOCK),1)
ccflags-y += -DSBPIPE_BUG_NOLOCK
endif

KDIR ?= /lib/modules/$(shell uname -r)/build
PWD  := $(shell pwd)

.PHONY: all buggy clean

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

buggy:
	$(MAKE) -C $(KDIR) M=$(PWD) BUG_NOLOCK=1 modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean