# MiniFS — Makefile для out-of-tree модуля ядра.

obj-m := minifs.o

# Каталог с исходниками ядра. По умолчанию — заголовки текущего ядра.
KDIR ?= /lib/modules/$(shell uname -r)/build
PWD  := $(shell pwd)

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean

# Удобные цели для проверки.
load: all
	sudo insmod ./minifs.ko
	sudo mkdir -p /mnt/minifs
	sudo mount -t minifs none /mnt/minifs

unload:
	-sudo umount /mnt/minifs
	-sudo rmmod minifs

reload: unload load

.PHONY: all clean load unload reload
