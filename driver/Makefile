# Kbuild makefile cho sbpipe.
#   make                  -> build sbpipe.ko + 2 biến thể lỗi cố ý
#   make KDIR=/path/to/kernel   (mặc định: ~/linux-5.15.163 như các bài lab)
#   make W=1              -> bật thêm cảnh báo của kbuild

obj-m := sbpipe.o sbpipe_bug_nolock.o sbpipe_bug_sleeplock.o
ccflags-y := -Werror

ifeq ($(KERNELRELEASE),)
KDIR ?= $(HOME)/linux-5.15.163
PWD  := $(shell pwd)

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean

.PHONY: all clean
endif
