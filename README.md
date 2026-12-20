# sbpipe: character device hoạt động như pipe

## Cấu trúc thư mục

```
driver/
  sbpipe.c                 driver (module sbpipe.ko)
  sbpipe_bug_nolock.c      biến thể CỐ Ý SAI: bỏ lock          -> sbpipe_bug_nolock.ko
  sbpipe_bug_sleeplock.c   biến thể CỐ Ý SAI: ngủ khi giữ lock -> sbpipe_bug_sleeplock.ko
  Makefile                 Kbuild, KDIR mặc định ~/linux-5.15.163
tests/
  sbtest.c                 test chức năng T01–T13, T17, T18 (C + pthreads)
  stress.c                 stress test T16 (4 writer + 4 reader, 60 s, dữ liệu tự kiểm chứng)
  common.h
  run_tests.sh             SCRIPT DUY NHẤT chạy toàn bộ bộ test, mã thoát 0 = tất cả đạt
  Makefile                 build tĩnh (-static) trên host vì VM không có gcc
scripts/
  deploy.sh                build + copy sang VM qua ssh (cổng 2222)
  fetch_logs.sh            lấy log từ VM về results/
  start-qemu-smp4.sh       khởi động VM với 4 vCPU (+KVM nếu có)
  kernel_debug_config.sh   bật lockdep/KASAN/kmemleak/... cho kernel rồi build lại
results/                   log của lần chạy test cuối (dùng cho phụ lục)
```

## Nền tảng

QEMU `qemu-system-x86_64`, kernel tự build
`~/linux-5.15.163`, rootfs `~/rootfs.img`, ssh vào VM qua `localhost:2222`.
Driver cũng biên dịch không cảnh báo với header Linux 7.0 (lệnh
`class_create()` được chọn theo `LINUX_VERSION_CODE`).

> `-smp 2`. Hãy khởi động VM bằng `scripts/start-qemu-smp4.sh` (4 vCPU, 2 GB RAM,
> KVM nếu có).

### Bật các tùy chọn debug của kernel

 yêu cầu: trên QEMU, dmesg phải sạch, *kể cả các cảnh báo từ kernel debug*.

```bash
./scripts/kernel_debug_config.sh ~/linux-5.15.163   # bật PROVE_LOCKING, DEBUG_ATOMIC_SLEEP,
                                                    # KASAN, DEBUG_KMEMLEAK, DETECT_HUNG_TASK...
                                                    # rồi build lại kernel
make -C driver clean all                            # BẮT BUỘC build lại module sau đó
```

Script lưu cấu hình cũ vào `.config.before-sbpipe-debug`.

## Biên dịch (trên host)

```bash
make                 # driver/*.ko + tests/sbtest + tests/stress
# hoặc từng phần:
make -C driver       # KDIR=~/linux-5.15.163 mặc định; dùng -Werror nên có cảnh báo là build thất bại
make -C tests        # gcc -static -pthread
```

## Copy sang VM và nạp module thủ công

```bash
./scripts/deploy.sh                       # nhập mật khẩu của student một lần
# --- trong VM ---
cd ~/sbpipe
sudo insmod driver/sbpipe.ko              # hoặc: sudo insmod driver/sbpipe.ko capacity=8192
ls -l /dev/sbpipe*; dmesg | tail -2
printf 'hello' > /dev/sbpipe0 &           # writer
cat /dev/sbpipe0                          # reader: in "hello", EOF khi writer đóng
sudo rmmod sbpipe
```

## Chạy bộ test (trong VM, cần root)

```bash
cd ~/sbpipe/tests
sudo ./run_tests.sh                       # driver đúng, stress 60 s: mong đợi "TẤT CẢ ĐẠT", exit 0
echo $?
```

Script tự `insmod`/`rmmod` module, chạy T00–T19, theo dõi dmesg (có Oops,
BUG, WARNING, lockdep, hung task... là test không đạt), rồi in bảng kết quả.
Log nằm ở `tests/logs/run_<module>_<thời gian>.log` và `dmesg_<module>_<thời gian>.log`.
Lấy log về host bằng `./scripts/fetch_logs.sh`.

Chứng minh bộ test bắt được lỗi thật:

```bash
sudo ./run_tests.sh -k ../driver/sbpipe_bug_nolock.ko    -t 20   # T16, T17, T18 FAIL
sudo ./run_tests.sh -k ../driver/sbpipe_bug_sleeplock.ko -t 20   # T04, T05, T07, T08, T10, ... FAIL (timeout/deadlock)
```

Các tùy chọn khác: `-t giây` (thời gian stress), `-w N -r N` (số luồng),
`-o thư_mục_log`. Chạy riêng từng phần:

```bash
sudo ./sbtest -l                          # liệt kê test case
sudo ./sbtest T04 T10                     # chạy vài test (module phải đang được nạp)
sudo ./stress -d /dev/sbpipe0 -w 8 -r 8 -t 120
```

## Hành vi của driver

| Lời gọi | Tình huống | Kết quả |
|---|---|---|
| `read` | có dữ liệu | trả về `min(len, count)` byte cũ nhất, xóa khỏi buffer |
| `read` | rỗng, còn writer mở | ngủ trên `readq` |
| `read` | rỗng, không còn writer | `0` (EOF) |
| `write` | len > 64, còn chỗ | ghi `min(len, free)` byte, trả về số byte đó |
| `write` | len ≤ 64 | chờ tới khi `free ≥ len` rồi ghi nguyên khối |
| `write` | đầy | ngủ trên `writeq` |
| cả hai | `O_NONBLOCK`, lẽ ra phải ngủ | `-EAGAIN` |
| cả hai | bị tín hiệu khi đang ngủ | `-ERESTARTSYS` |
| cả hai | con trỏ user sai | `-EFAULT`, buffer không đổi (tất cả hoặc không) |
| `poll` | | `POLLIN` khi count > 0, `POLLOUT` khi count < capacity, `POLLHUP` khi rỗng và không còn writer |
| `lseek`/`pread`/`pwrite` | | `-ESPIPE` (`stream_open`) |
| `rmmod` | còn file mở | bị từ chối (`fops.owner = THIS_MODULE` giữ refcount) |

Tham số module: `capacity` (64..1048576, mặc định 4096). Giá trị ngoài khoảng
làm `insmod` trả về `-EINVAL`.
