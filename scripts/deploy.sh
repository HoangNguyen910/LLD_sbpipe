#!/bin/bash
# Build driver + test trên HOST rồi copy sang VM QEMU (chỉ nhập mật khẩu 1 lần).
#   ./scripts/deploy.sh                 (mặc định student@localhost cổng 2222)
#   VM=user@host PORT=22 ./scripts/deploy.sh
# Trên VM, mọi thứ nằm ở ~/sbpipe/{driver,tests}
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
VM=${VM:-student@localhost}
PORT=${PORT:-2222}
make -C "$ROOT/driver"
make -C "$ROOT/tests"
cd "$ROOT"
tar -czf - driver/*.ko tests/sbtest tests/stress tests/run_tests.sh |
	ssh -p "$PORT" "$VM" 'rm -rf ~/sbpipe && mkdir -p ~/sbpipe && tar -xzf - -C ~/sbpipe && find ~/sbpipe -type f'
echo "Đã copy. Trên VM chạy:  cd ~/sbpipe/tests && sudo ./run_tests.sh"
