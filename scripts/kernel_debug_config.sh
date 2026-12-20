#!/bin/bash
# Bật các tùy chọn debug kernel mà đề yêu cầu khi dùng QEMU ("bao gồm cả các
# cảnh báo từ kernel debug"), rồi build lại kernel.
#
#   ./kernel_debug_config.sh [đường_dẫn_kernel]   (mặc định ~/linux-5.15.163)
#
# Sau khi chạy xong:
#   1. Khởi động lại VM bằng scripts/start-qemu-smp4.sh (bzImage mới)
#   2. Build lại sbpipe.ko (cd driver && make): module PHẢI build lại vì
#      lockdep làm thay đổi kích thước struct mutex.
set -e
KSRC=${1:-$HOME/linux-5.15.163}
cd "$KSRC"
[ -f .config ] || { echo "Không thấy $KSRC/.config"; exit 1; }
cp -n .config .config.before-sbpipe-debug || true

./scripts/config \
	-e DEBUG_KERNEL \
	-e PROVE_LOCKING -e DEBUG_LOCK_ALLOC -e DEBUG_MUTEXES -e DEBUG_SPINLOCK \
	-e DEBUG_ATOMIC_SLEEP \
	-e DETECT_HUNG_TASK --set-val DEFAULT_HUNG_TASK_TIMEOUT 30 \
	-e SOFTLOCKUP_DETECTOR \
	-e KASAN -e KASAN_GENERIC -e KASAN_INLINE \
	-e DEBUG_FS -e DEBUG_KMEMLEAK --set-val DEBUG_KMEMLEAK_MEM_POOL_SIZE 16000 \
	-e DEBUG_LIST \
	-e IKCONFIG -e IKCONFIG_PROC
make olddefconfig

echo "== Các tùy chọn sau khi cấu hình:"
grep -E '^CONFIG_(PROVE_LOCKING|DEBUG_ATOMIC_SLEEP|DEBUG_SPINLOCK|DEBUG_MUTEXES|DETECT_HUNG_TASK|KASAN|DEBUG_KMEMLEAK|DEBUG_LIST|IKCONFIG_PROC)=' .config

make -j"$(nproc)"
echo "== Xong. bzImage: $KSRC/arch/x86/boot/bzImage"
echo "== Nhớ build lại driver: cd driver && make clean && make"
