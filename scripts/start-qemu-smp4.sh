#!/bin/bash
#   -smp 4    : đề cấm kiểm thử trên 1 CPU; 4 vCPU cho 4 writer + 4 reader
#               chạy song song thật sự -> race lộ ra nhiều hơn
#   -m 2048   : KASAN/kmemleak cần thêm bộ nhớ
#   -enable-kvm -cpu host : chạy nhanh hơn TCG rất nhiều (nếu máy có /dev/kvm)
KVM=""
[ -w /dev/kvm ] && KVM="-enable-kvm -cpu host"
qemu-system-x86_64 $KVM \
  -m 2048 -smp 4 \
  -kernel ~/linux-5.15.163/arch/x86/boot/bzImage \
  -drive file=~/rootfs.img,format=raw,if=virtio \
  -append "root=/dev/vda rw console=ttyS0" \
  -device virtio-net,netdev=n1 \
  -netdev user,id=n1,hostfwd=tcp::2222-:22 \
  -nographic "$@"
