#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
#
# run_tests.sh - chạy TOÀN BỘ bộ test của sbpipe, theo dõi dmesg, ghi log.
# Mã thoát 0 khi và chỉ khi mọi test case đều ĐẠT.
#
# Chạy TRONG máy ảo, bằng root:
#   sudo ./run_tests.sh                                   # driver đúng
#   sudo ./run_tests.sh -k ../driver/sbpipe_bug_nolock.ko -t 20
#   sudo ./run_tests.sh -k ../driver/sbpipe_bug_sleeplock.ko -t 20
#
# Tùy chọn:
#   -k FILE   module cần kiểm thử (mặc định ../driver/sbpipe.ko)
#   -t SECS   thời gian stress test (mặc định 60, đặc tả yêu cầu >= 60)
#   -w N/-r N số luồng ghi / đọc của stress test (mặc định 4/4)
#   -o DIR    thư mục log (mặc định ./logs)
#
# Mỗi test được bao bởi một mốc ghi vào /dev/kmsg; sau test, phần dmesg từ
# mốc đó được quét tìm Oops/BUG/WARNING/lockdep/hung task... Có bất kỳ dòng
# nào như vậy thì test đó KHÔNG ĐẠT, kể cả khi chương trình test báo đạt.

set -u

HERE=$(cd "$(dirname "$0")" && pwd)
KO="$HERE/../driver/sbpipe.ko"
SECS=60
NW=4
NR=4
LOGDIR="$HERE/logs"

usage() {
	sed -n '4,18p' "$0"
	exit 2
}

while getopts "k:t:w:r:o:h" opt; do
	case $opt in
	k) KO=$OPTARG ;;
	t) SECS=$OPTARG ;;
	w) NW=$OPTARG ;;
	r) NR=$OPTARG ;;
	o) LOGDIR=$OPTARG ;;
	*) usage ;;
	esac
done

if [ "$(id -u)" -ne 0 ]; then
	echo "Phải chạy bằng root: sudo $0 $*"
	exit 2
fi
if [ ! -f "$KO" ]; then
	echo "Không tìm thấy module: $KO"
	exit 2
fi
KO=$(cd "$(dirname "$KO")" && pwd)/$(basename "$KO")
MOD=$(basename "$KO" .ko)
SBTEST="$HERE/sbtest"
STRESS="$HERE/stress"
for b in "$SBTEST" "$STRESS"; do
	[ -x "$b" ] || { echo "Thiếu chương trình test: $b (chạy 'make' trong tests/ trên host)"; exit 2; }
done

mkdir -p "$LOGDIR"
TS=$(date +%Y%m%d_%H%M%S)
LOG="$LOGDIR/run_${MOD}_${TS}.log"
DLOG="$LOGDIR/dmesg_${MOD}_${TS}.log"
RES="$LOGDIR/.results_$$"
STATUS="$LOGDIR/.status_$$"
TMP="$LOGDIR/.tmp_$$"
: > "$RES"

# Các mẫu trong dmesg bị coi là lỗi
BAD='Oops|BUG:|kernel BUG|WARNING:|general protection fault|INFO: task .* blocked|INFO: possible|INFO: inconsistent|INFO: rcu|possible recursive locking|circular locking dependency|inconsistent lock state|sleeping function called from invalid context|scheduling while atomic|KASAN|UBSAN|suspected memory leak|soft lockup|hard LOCKUP|Call Trace'

mark() { echo "SBPIPE-MARK $TS $1" > /dev/kmsg; }
since() { dmesg | awk -v m="SBPIPE-MARK $TS $1" 'f { print } index($0, m) { f = 1 }'; }
dmesg_bad() { since "$1" | grep -E "$BAD" | grep -v 'SBPIPE-MARK'; }

# record ID "yêu cầu" PASS|FAIL "ghi chú"
record() {
	printf '%s|%s|%s|%s\n' "$1" "$2" "$3" "$4" >> "$RES"
	printf '>>> [%s] %s  (%s) %s\n\n' "$3" "$1" "$2" "$4"
}

# finish ID "yêu cầu" rc "ghi chú": kết hợp mã thoát của test với dmesg
finish() {
	id=$1; req=$2; rc=$3; note=$4
	bad=$(dmesg_bad "$id")
	if [ -n "$bad" ]; then
		echo "    dmesg trong lúc chạy $id có dòng lỗi:"
		echo "$bad" | sed 's/^/      | /'
		record "$id" "$req" FAIL "$note; dmesg báo lỗi"
	elif [ "$rc" -eq 0 ]; then
		record "$id" "$req" PASS "$note"
	else
		record "$id" "$req" FAIL "$note"
	fi
}

wait_nodes() {
	i=0
	while [ ! -c /dev/sbpipe0 ] || [ ! -c /dev/sbpipe1 ]; do
		i=$((i + 1))
		[ $i -gt 50 ] && return 1
		sleep 0.1
	done
	return 0
}

load() {
	insmod "$KO" "$@" || return 1
	wait_nodes
}

unload_all() {
	for m in $(lsmod | awk '$1 ~ /^sbpipe/ { print $1 }'); do
		rmmod "$m" 2>/dev/null
	done
}

capacity() { cat "/sys/module/$MOD/parameters/capacity"; }

# ---------------------------------------------------------------------------
t00_env() {
	id=T00; req="Nền tảng: nhiều CPU"
	mark $id
	echo "=== $id [$req] môi trường kiểm thử"
	echo "    uname -r : $(uname -r)"
	echo "    uname -m : $(uname -m)"
	echo "    CPUs     : $(nproc)"
	echo "    module   : $KO"
	if [ -r /proc/config.gz ]; then
		echo "    kernel debug options (/proc/config.gz):"
		zcat /proc/config.gz | grep -E '^(# )?CONFIG_(PROVE_LOCKING|DEBUG_ATOMIC_SLEEP|DEBUG_SPINLOCK|DEBUG_MUTEXES|DETECT_HUNG_TASK|KASAN|DEBUG_KMEMLEAK|DEBUG_LIST)[ =]' |
			sed 's/^/      /'
	fi
	rc=0
	if [ "$(nproc)" -lt 2 ]; then
		echo "    LỖI: chỉ có 1 CPU - đặc tả cấm kiểm thử trên máy ảo một CPU"
		rc=1
	fi
	finish $id "$req" $rc "$(nproc) CPU"
}

t_sbtest() {	# chạy một test case C
	id=$1; req=$2
	mark "$id"
	timeout 400 "$SBTEST" -c "$CAP" "$id"
	finish "$id" "$req" $? "sbtest $id"
}

t15_capacity() {
	id=T15; req="Cấu trúc 3: tham số capacity"
	mark $id
	echo "=== $id [$req] tham số module capacity"
	rc=0
	unload_all
	if load capacity=128 && [ "$(capacity)" = 128 ]; then
		echo "    insmod capacity=128 -> OK, /sys/module/$MOD/parameters/capacity = $(capacity)"
		timeout 120 "$SBTEST" -c 128 T03 T06 T07 T08 || rc=1
	else
		echo "    LỖI: không nạp được với capacity=128"
		rc=1
	fi
	unload_all
	for bad in 10 63 2000000; do
		if insmod "$KO" capacity=$bad 2>"$TMP"; then
			echo "    LỖI: insmod capacity=$bad lẽ ra phải bị từ chối"
			rc=1
			unload_all
		else
			echo "    insmod capacity=$bad bị từ chối: $(cat "$TMP")"
		fi
	done
	if load && [ "$(capacity)" = 4096 ]; then
		echo "    nạp lại mặc định: capacity = $(capacity)"
	else
		echo "    LỖI: không nạp lại được với mặc định 4096"
		rc=1
	fi
	finish $id "$req" $rc "capacity=128 hoạt động, 10/63/2000000 bị từ chối, mặc định 4096"
}

t16_stress() {
	id=T16; req="ĐĐ1: stress ${NW}W/${NR}R ${SECS}s"
	mark $id
	echo "=== $id [$req] stress đồng thời trên CẢ HAI thiết bị"
	tmo=$((SECS + 120))
	timeout $tmo "$STRESS" -d /dev/sbpipe0 -w "$NW" -r "$NR" -t "$SECS" > "$TMP.0" 2>&1 &
	p0=$!
	timeout $tmo "$STRESS" -d /dev/sbpipe1 -w "$NW" -r "$NR" -t "$SECS" > "$TMP.1" 2>&1 &
	p1=$!
	wait $p0; r0=$?
	wait $p1; r1=$?
	sed 's/^/    [sbpipe0] /' "$TMP.0"
	sed 's/^/    [sbpipe1] /' "$TMP.1"
	rc=0
	[ $r0 -eq 0 ] && [ $r1 -eq 0 ] || rc=1
	[ $SECS -lt 60 ] && echo "    CHÚ Ý: stress chạy $SECS s < 60 s (chỉ dùng cho bản lỗi cố ý)"
	finish $id "$req" $rc "exit sbpipe0=$r0 sbpipe1=$r1"
}

t14_rmmod() {
	id=T14; req="HV11: rmmod"
	mark $id
	echo "=== $id [$req] rmmod khi còn file mở bị từ chối; gỡ sạch sau khi đóng"
	rc=0
	exec 3< /dev/sbpipe0			# giữ một file đang mở
	echo "    refcnt khi đang mở 1 file: $(cat /sys/module/$MOD/refcnt)"
	if rmmod "$MOD" 2>"$TMP"; then
		echo "    LỖI: rmmod thành công dù còn file mở"
		rc=1
	else
		echo "    rmmod bị từ chối: $(cat "$TMP")"
	fi
	lsmod | grep -q "^$MOD " || { echo "    LỖI: module không còn trong lsmod"; rc=1; }
	exec 3<&-				# đóng file
	if rmmod "$MOD" 2>"$TMP"; then
		echo "    sau khi đóng file: rmmod thành công"
	else
		echo "    LỖI: rmmod thất bại sau khi đóng file: $(cat "$TMP")"
		rc=1
	fi
	sleep 0.5
	lsmod | grep -q "^$MOD " && { echo "    LỖI: vẫn còn trong lsmod"; rc=1; }
	for p in /dev/sbpipe0 /dev/sbpipe1 /sys/class/sbpipe /sys/module/$MOD; do
		if [ -e "$p" ]; then
			echo "    LỖI: $p vẫn tồn tại"
			rc=1
		fi
	done
	if grep -qw sbpipe /proc/devices; then
		echo "    LỖI: /proc/devices vẫn còn sbpipe"
		rc=1
	fi
	[ $rc -eq 0 ] && echo "    lsmod, /dev/sbpipe{0,1}, /sys/class/sbpipe, /sys/module/$MOD, /proc/devices: sạch"
	if [ -w /sys/kernel/debug/kmemleak ]; then
		echo scan > /sys/kernel/debug/kmemleak
		sleep 5
		echo scan > /sys/kernel/debug/kmemleak
		if grep -q sbpipe /sys/kernel/debug/kmemleak; then
			echo "    LỖI: kmemleak báo rò rỉ bộ nhớ của sbpipe"
			rc=1
		else
			echo "    kmemleak: không có rò rỉ nào liên quan tới sbpipe"
		fi
	fi
	finish $id "$req" $rc "rmmod bị từ chối khi mở, gỡ sạch sau khi đóng"
}

t19_dmesg_all() {
	id=T19; req="ĐĐ3: dmesg sạch cả phiên"
	echo "=== $id [$req] quét dmesg của TOÀN BỘ phiên kiểm thử"
	since START > "$DLOG"
	bad=$(grep -E "$BAD" "$DLOG" | grep -v 'SBPIPE-MARK')
	if [ -n "$bad" ]; then
		echo "$bad" | head -40 | sed 's/^/      | /'
		record $id "$req" FAIL "có Oops/BUG/WARNING trong dmesg ($DLOG)"
	else
		echo "    không có Oops/BUG/WARNING/lockdep/hung-task ($(wc -l < "$DLOG") dòng dmesg, lưu tại $DLOG)"
		record $id "$req" PASS "dmesg sạch"
	fi
}

# ---------------------------------------------------------------------------
main() {
	echo "################################################################"
	echo "# sbpipe test suite - $(date '+%Y-%m-%d %H:%M:%S')"
	echo "# module: $MOD  stress: ${NW}W/${NR}R ${SECS}s"
	echo "# log: $LOG"
	echo "################################################################"
	mark START

	t00_env

	unload_all
	if ! load; then
		echo "KHÔNG NẠP ĐƯỢC MODULE $KO"
		record LOAD "insmod" FAIL "insmod thất bại"
	else
		CAP=$(capacity)
		echo "Đã nạp $MOD, capacity=$CAP"
		dmesg | tail -n 3 | sed 's/^/    dmesg| /'
		echo

		"$SBTEST" -l > "$TMP.list"
		while IFS='	' read -r tid treq tdesc; do
			t_sbtest "$tid" "$treq"
		done < "$TMP.list"

		t15_capacity
		t16_stress
		t14_rmmod
	fi
	t19_dmesg_all
	unload_all

	echo "################################################################"
	echo "# BẢNG KẾT QUẢ"
	echo "################################################################"
	echo "ID    | KQ   | Yêu cầu  ->  ghi chú"
	echo "------+------+---------------------------------------------------------"
	while IFS='|' read -r id req res note; do
		printf '%-5s | %-4s | %s  ->  %s\n' "$id" "$res" "$req" "$note"
	done < "$RES"
	total=$(wc -l < "$RES")
	npass=$(grep -c '|PASS|' "$RES")
	echo "------+------+---------------------------------------------------------"
	echo "TỔNG: $npass/$total test case đạt  (module $MOD)"
	if [ "$npass" -eq "$total" ]; then
		echo "KẾT LUẬN: TẤT CẢ ĐẠT"
		echo 0 > "$STATUS"
	else
		echo "KẾT LUẬN: CÓ TEST KHÔNG ĐẠT"
		echo 1 > "$STATUS"
	fi
	echo "Log đầy đủ: $LOG"
	echo "dmesg     : $DLOG"
}

main 2>&1 | tee "$LOG"
st=$(cat "$STATUS" 2>/dev/null || echo 1)
rm -f "$RES" "$STATUS" "$TMP" "$TMP.0" "$TMP.1" "$TMP.list"
exit "$st"
