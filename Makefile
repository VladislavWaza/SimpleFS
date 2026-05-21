obj-m += simplefs.o

KERNEL_DIR ?= /lib/modules/$(shell uname -r)/build
PWD := $(shell pwd)

all: modules test_simplefs

modules:
	$(MAKE) -C $(KERNEL_DIR) M=$(PWD) modules

test_simplefs: test_simplefs.c
	gcc -Wall -Wextra -o test_simplefs test_simplefs.c

clean:
	$(MAKE) -C $(KERNEL_DIR) M=$(PWD) clean
	rm -f test_simplefs