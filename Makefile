obj-m := targetdm.o
KDIR ?= /lib/modules/$(shell uname -r)/build

ifneq ($(KERNELRELEASE),)
ifneq ($(shell grep -lw tb_ring_tx_more "$(srctree)/include/linux/thunderbolt.h"),)
ccflags-y += -DTDM_HAS_RING_BATCHING
endif
endif

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
