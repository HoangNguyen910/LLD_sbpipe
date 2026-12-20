#!/bin/bash
# Lấy log test từ VM về host (thư mục results/), dùng cho phụ lục báo cáo.
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
VM=${VM:-student@localhost}
PORT=${PORT:-2222}
mkdir -p "$ROOT/results"
scp -P "$PORT" "$VM:~/sbpipe/tests/logs/*.log" "$ROOT/results/"
ls -l "$ROOT/results"
