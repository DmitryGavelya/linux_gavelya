obj-m += telegram_fs.o

all:
	make -C /lib/modules/$(shell uname -r)/build M=$(PWD) modules
	gcc telegram_server.c -o telegram_server

clean:
	make -C /lib/modules/$(shell uname -r)/build M=$(PWD) clean
	rm -f telegram_server