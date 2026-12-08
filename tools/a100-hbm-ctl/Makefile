obj-m += a100_hbm_ctl.o

KVER ?= $(shell uname -r)
KDIR ?= /lib/modules/$(KVER)/build

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean

install: all
	install -d /lib/modules/$(KVER)/updates/cmpunlocker
	install -m 644 a100_hbm_ctl.ko /lib/modules/$(KVER)/updates/cmpunlocker/a100_hbm_ctl.ko
	depmod -a $(KVER)
