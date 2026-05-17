obj-m += pm6150_chgr_minimal.o

KDIR ?= $(HOME)/linux

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) ARCH=arm64 modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean

install: all
	sudo install -D -m644 pm6150_chgr_minimal.ko \
		/lib/modules/$$(uname -r)/extra/pm6150_chgr_minimal.ko
	sudo depmod -a
