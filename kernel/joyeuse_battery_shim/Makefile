obj-m += joyeuse_battery_shim.o

KDIR ?= $(HOME)/linux

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) ARCH=arm64 modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean

install: all
	sudo install -D -m644 joyeuse_battery_shim.ko \
		/lib/modules/$$(uname -r)/extra/joyeuse_battery_shim.ko
	sudo depmod -a
