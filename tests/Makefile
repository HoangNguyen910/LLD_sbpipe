# Biên dịch chương trình test trên máy HOST (VM không có gcc).
# Liên kết tĩnh để chạy được trên rootfs của VM bất kể phiên bản glibc.
#   make                    (x86-64, như máy ảo QEMU của các bài lab)
#   make CC=aarch64-linux-gnu-gcc   (nếu dùng QEMU ARM64)
CC      ?= gcc
CFLAGS  := -O2 -g -Wall -Wextra -Werror -std=gnu11 -pthread
LDFLAGS := -static -pthread

PROGS := sbtest stress

all: $(PROGS)

%: %.c common.h
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

clean:
	rm -f $(PROGS)

.PHONY: all clean
