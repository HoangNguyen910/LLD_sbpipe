// SPDX-License-Identifier: GPL-2.0
/*
 * sbtest.c - bộ test chức năng cho driver sbpipe.
 *
 * Mỗi test case chạy trong một tiến trình con riêng (fork) có giới hạn thời
 * gian: nếu driver bị deadlock / mất wakeup thì tiến trình con bị SIGKILL và
 * test được tính là KHÔNG ĐẠT, thay vì treo cả bộ test.
 *
 *   ./sbtest -l                       liệt kê test case
 *   ./sbtest [-c CAP] [-0 DEV0] [-1 DEV1] [all | T03 T04 ...]
 *
 * Mã thoát: 0 nếu mọi test được chọn đều đạt, 1 nếu có test không đạt.
 * Lưu ý: chương trình phải là tiến trình DUY NHẤT đang mở /dev/sbpipe*.
 */
#include "common.h"

#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>

static const char *g_dev0 = "/dev/sbpipe0";
static const char *g_dev1 = "/dev/sbpipe1";
static size_t g_cap = 4096;

#define CHECK(cond, ...)                                                    \
	do {                                                                \
		if (!(cond)) {                                              \
			printf("    CHECK FAILED (%s:%d): %s\n      -> ",       \
			       __func__, __LINE__, #cond);                   \
			printf(__VA_ARGS__);                                \
			printf("  [errno=%d %s]\n", errno, strerror(errno)); \
			return 1;                                           \
		}                                                           \
	} while (0)

#define INFO(...) do { printf("    "); printf(__VA_ARGS__); printf("\n"); } while (0)

static int xopen(const char *path, int flags)
{
	int fd = open(path, flags);

	if (fd < 0)
		printf("    open(%s, 0x%x) failed: %s\n", path, flags, strerror(errno));
	return fd;
}

#define OPEN(var, path, flags)                                   \
	int var = xopen(path, flags);                            \
	CHECK(var >= 0, "cannot open %s", path)

static void set_nonblock(int fd, int on)
{
	int fl = fcntl(fd, F_GETFL);

	fcntl(fd, F_SETFL, on ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK));
}


static long drain(const char *path)
{
	char tmp[4096];
	long total = 0;
	ssize_t n;
	int fd = open(path, O_RDONLY | O_NONBLOCK);

	if (fd < 0)
		return -1;
	while ((n = read(fd, tmp, sizeof(tmp))) > 0)
		total += n;
	close(fd);
	return total;
}


static void pattern(unsigned char *buf, size_t n, unsigned seed)
{
	for (size_t i = 0; i < n; i++)
		buf[i] = (unsigned char)(seed * 131 + i * 31 + (i >> 8));
}


enum { OP_READ, OP_WRITE, OP_POLL };

struct bg {
	int op, fd;
	void *buf;
	size_t len;
	short events, revents;
	int timeout_ms;
	ssize_t ret;
	int err;
	atomic_int done;
	pthread_t th;
};

static void *bg_main(void *arg)
{
	struct bg *b = arg;
	struct pollfd p;

	errno = 0;
	switch (b->op) {
	case OP_READ:
		b->ret = read(b->fd, b->buf, b->len);
		break;
	case OP_WRITE:
		b->ret = write(b->fd, b->buf, b->len);
		break;
	case OP_POLL:
		p.fd = b->fd;
		p.events = b->events;
		p.revents = 0;
		b->ret = poll(&p, 1, b->timeout_ms);
		b->revents = p.revents;
		break;
	}
	b->err = errno;
	atomic_store(&b->done, 1);
	return NULL;
}

static int bg_start(struct bg *b, int op, int fd, void *buf, size_t len)
{
	b->op = op;
	b->fd = fd;
	b->buf = buf;
	b->len = len;
	b->ret = -2;
	b->err = 0;
	atomic_store(&b->done, 0);
	return pthread_create(&b->th, NULL, bg_main, b) == 0;
}

static int bg_poll_start(struct bg *b, int fd, short events, int timeout_ms)
{
	b->events = events;
	b->timeout_ms = timeout_ms;
	return bg_start(b, OP_POLL, fd, NULL, 0);
}

static int bg_wait(struct bg *b, int ms)
{
	double end = now_s() + ms / 1000.0;

	while (!atomic_load(&b->done)) {
		if (now_s() > end)
			return 0;
		sleep_ms(2);
	}
	pthread_join(b->th, NULL);
	return 1;
}

static short poll_now(int fd, short events)
{
	struct pollfd p = { .fd = fd, .events = events };

	if (poll(&p, 1, 0) < 0)
		return -1;
	return p.revents;
}

static ssize_t raw_read(int fd, void *p, size_t n)
{
	return syscall(SYS_read, fd, p, n);
}

static ssize_t raw_write(int fd, const void *p, size_t n)
{
	return syscall(SYS_write, fd, p, n);
}

static atomic_int g_sigcount;

static void on_sig(int sig)
{
	(void)sig;
	atomic_fetch_add(&g_sigcount, 1);
}

static void set_sig(int restart)
{
	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_sig;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = restart ? SA_RESTART : 0;
	sigaction(SIGUSR1, &sa, NULL);
	atomic_store(&g_sigcount, 0);
}

#define BLOCK_MS 300	/* thời gian quan sát để kết luận "đang bị chặn" */
#define WAKE_MS  3000	/* thời gian tối đa cho phép để được đánh thức  */

/* T01: hai thiết bị được tạo tự động, major động, minor 0/1            */
static int t01_nodes(void)
{
	struct stat s0, s1;
	char line[128], name[64];
	unsigned maj = 0, mi = 0;
	int found = 0, m;
	FILE *f;

	CHECK(stat(g_dev0, &s0) == 0, "stat %s", g_dev0);
	CHECK(stat(g_dev1, &s1) == 0, "stat %s", g_dev1);
	CHECK(S_ISCHR(s0.st_mode) && S_ISCHR(s1.st_mode), "not character devices");
	CHECK(major(s0.st_rdev) == major(s1.st_rdev), "different majors %u/%u",
	      major(s0.st_rdev), major(s1.st_rdev));
	CHECK(minor(s0.st_rdev) == 0 && minor(s1.st_rdev) == 1, "minors are %u/%u",
	      minor(s0.st_rdev), minor(s1.st_rdev));
	INFO("%s = %u:%u, %s = %u:%u", g_dev0, major(s0.st_rdev), minor(s0.st_rdev),
	     g_dev1, major(s1.st_rdev), minor(s1.st_rdev));

	f = fopen("/sys/class/sbpipe/sbpipe0/dev", "r");
	CHECK(f != NULL, "/sys/class/sbpipe/sbpipe0/dev missing (class/device not created)");
	CHECK(fscanf(f, "%u:%u", &maj, &mi) == 2, "bad sysfs dev format");
	fclose(f);
	CHECK(maj == major(s0.st_rdev) && mi == 0, "sysfs says %u:%u", maj, mi);
	CHECK(access("/sys/class/sbpipe/sbpipe1", F_OK) == 0, "sysfs sbpipe1 missing");

	f = fopen("/proc/devices", "r");
	CHECK(f != NULL, "/proc/devices");
	while (fgets(line, sizeof(line), f))
		if (sscanf(line, "%d %63s", &m, name) == 2 && !strcmp(name, "sbpipe") &&
		    (unsigned)m == maj)
			found = 1;
	fclose(f);
	CHECK(found, "major %u 'sbpipe' not in /proc/devices", maj);
	INFO("/sys/class/sbpipe/sbpipe{0,1} and /proc/devices entry OK");
	return 0;
}

/* T02: stream -> lseek()/pread()/pwrite() trả về ESPIPE                */
static int t02_lseek(void)
{
	char c = 'x';

	OPEN(fd, g_dev0, O_RDWR);
	errno = 0;
	CHECK(lseek(fd, 0, SEEK_SET) == -1 && errno == ESPIPE, "lseek SEEK_SET");
	errno = 0;
	CHECK(lseek(fd, 10, SEEK_CUR) == -1 && errno == ESPIPE, "lseek SEEK_CUR");
	errno = 0;
	CHECK(lseek(fd, 0, SEEK_END) == -1 && errno == ESPIPE, "lseek SEEK_END");
	errno = 0;
	CHECK(pread(fd, &c, 1, 0) == -1 && errno == ESPIPE, "pread");
	errno = 0;
	CHECK(pwrite(fd, &c, 1, 0) == -1 && errno == ESPIPE, "pwrite");
	INFO("lseek(SET/CUR/END), pread, pwrite -> -1/ESPIPE");
	close(fd);
	return 0;
}

/* T03: read() khi có dữ liệu: tối đa len byte, cũ nhất trước, bị xóa   */
static int t03_read_fifo(void)
{
	char buf[128];
	size_t a = g_cap - 100, k;
	unsigned char *p = malloc(g_cap), *q = malloc(g_cap);
	ssize_t n;

	drain(g_dev0);
	OPEN(w, g_dev0, O_WRONLY);
	OPEN(r, g_dev0, O_RDONLY);

	CHECK(write(w, "ABCDEFGHIJ", 10) == 10, "write 10");
	n = read(r, buf, 4);
	CHECK(n == 4 && !memcmp(buf, "ABCD", 4), "first read returned %zd", n);
	n = read(r, buf, 100);
	CHECK(n == 6 && !memcmp(buf, "EFGHIJ", 6), "second read returned %zd (asked 100)", n);
	set_nonblock(r, 1);
	errno = 0;
	n = read(r, buf, 1);
	CHECK(n == -1 && errno == EAGAIN, "bytes were not removed: read returned %zd", n);
	INFO("read(4)=\"ABCD\", read(100)=6 \"EFGHIJ\", then empty -> data removed, FIFO order");

	/* Quay vòng: đẩy head tới gần cuối mảng rồi ghi/đọc qua ranh giới */
	pattern(p, a, 1);
	CHECK(write(w, p, a) == (ssize_t)a, "write %zu", a);
	n = read(r, q, a);
	CHECK(n == (ssize_t)a && !memcmp(p, q, a), "read %zu got %zd", a, n);
	/* head đang ở cap-100: ghi k > 100 byte chắc chắn vượt ranh giới mảng */
	k = g_cap < 300 ? g_cap : 300;
	pattern(p, k, 2);
	CHECK(write(w, p, k) == (ssize_t)k, "write %zu across wrap", k);
	n = read(r, q, k / 2);
	CHECK(n == (ssize_t)(k / 2), "read %zu got %zd", k / 2, n);
	n = read(r, q + k / 2, k - k / 2);
	CHECK(n == (ssize_t)(k - k / 2) && !memcmp(p, q, k), "data corrupted across wrap-around");
	INFO("%zu bytes written/read across ring wrap-around boundary intact", k);
	close(w);
	close(r);
	free(p);
	free(q);
	return 0;
}

/* T04: read() buffer rỗng + còn writer -> ngủ tới khi có dữ liệu       */
static int t04_read_blocks(void)
{
	char buf[16] = { 0 };
	struct bg b;

	drain(g_dev0);
	OPEN(w, g_dev0, O_WRONLY);
	OPEN(r, g_dev0, O_RDONLY);
	CHECK(bg_start(&b, OP_READ, r, buf, sizeof(buf)), "pthread_create");
	sleep_ms(BLOCK_MS);
	CHECK(!atomic_load(&b.done), "read returned %zd instead of blocking", b.ret);
	INFO("reader blocked for %d ms on empty buffer (writer open)", BLOCK_MS);
	CHECK(write(w, "xyz", 3) == 3, "write");
	CHECK(bg_wait(&b, WAKE_MS), "reader NOT woken up %d ms after write (lost wakeup/deadlock)", WAKE_MS);
	CHECK(b.ret == 3 && !memcmp(buf, "xyz", 3), "reader got %zd bytes", b.ret);
	INFO("reader woken by write, got \"xyz\"");
	close(w);
	close(r);
	return 0;
}

/* T05: read() buffer rỗng + không còn writer -> 0 (EOF)                */
static int t05_read_eof(void)
{
	char buf[16];
	struct bg b;
	ssize_t n;

	drain(g_dev0);
	{	/* (a) không có writer nào từ đầu */
		OPEN(r, g_dev0, O_RDONLY);
		CHECK(bg_start(&b, OP_READ, r, buf, sizeof(buf)), "pthread_create");
		CHECK(bg_wait(&b, 1000), "read blocked although no writer has the device open");
		CHECK(b.ret == 0, "read returned %zd, expected 0", b.ret);
		INFO("(a) no writer: read() = 0 immediately");
		close(r);
	}
	{	/* (b) reader đang ngủ, writer cuối cùng đóng -> reader nhận EOF */
		OPEN(w, g_dev0, O_WRONLY);
		OPEN(r, g_dev0, O_RDONLY);
		CHECK(bg_start(&b, OP_READ, r, buf, sizeof(buf)), "pthread_create");
		sleep_ms(BLOCK_MS);
		CHECK(!atomic_load(&b.done), "read did not block while writer open");
		close(w);
		CHECK(bg_wait(&b, WAKE_MS), "blocked reader not woken when last writer closed");
		CHECK(b.ret == 0, "read returned %zd, expected 0 (EOF)", b.ret);
		INFO("(b) blocked reader gets 0 when the last writer closes");
		close(r);
	}
	{	/* (c) còn dữ liệu thì đọc hết dữ liệu trước, sau đó mới EOF */
		OPEN(w, g_dev0, O_WRONLY);
		OPEN(r, g_dev0, O_RDONLY);
		CHECK(write(w, "abc", 3) == 3, "write");
		close(w);
		n = read(r, buf, sizeof(buf));
		CHECK(n == 3, "read returned %zd, expected remaining 3 bytes", n);
		n = read(r, buf, sizeof(buf));
		CHECK(n == 0, "read returned %zd, expected EOF", n);
		INFO("(c) remaining data returned first, then EOF");
		close(r);
	}
	return 0;
}

/* T06: write() còn chỗ -> lưu nhiều nhất có thể, trả về số byte đã lưu */
static int t06_write_space(void)
{
	unsigned char *p = malloc(g_cap), *q = malloc(g_cap), *out = malloc(g_cap);
	ssize_t n;

	drain(g_dev0);
	OPEN(w, g_dev0, O_WRONLY);
	OPEN(wn, g_dev0, O_WRONLY | O_NONBLOCK);
	OPEN(r, g_dev0, O_RDONLY | O_NONBLOCK);
	pattern(p, 100, 3);
	pattern(q, g_cap, 4);
	CHECK(write(w, p, 100) == 100, "write 100 into empty buffer");
	n = write(w, q, g_cap);
	CHECK(n == (ssize_t)(g_cap - 100), "write(%zu) with %zu free returned %zd",
	      g_cap, g_cap - 100, n);
	INFO("write(100)=100, then write(%zu) with %zu free = %zd (partial)", g_cap, g_cap - 100, n);
	errno = 0;
	CHECK(write(wn, "z", 1) == -1 && errno == EAGAIN, "buffer should be exactly full");
	n = read(r, out, g_cap);
	CHECK(n == (ssize_t)g_cap, "read back %zd", n);
	CHECK(!memcmp(out, p, 100) && !memcmp(out + 100, q, g_cap - 100), "content mismatch");
	INFO("content read back matches exactly");
	close(w);
	close(wn);
	close(r);
	free(p);
	free(q);
	free(out);
	return 0;
}

/* T07: write() buffer đầy -> ngủ tới khi reader giải phóng chỗ         */
static int t07_write_blocks(void)
{
	unsigned char *p = malloc(g_cap), *out = malloc(g_cap), *exp = malloc(g_cap);
	unsigned char x[10], y[90], z[1000];
	struct bg b;
	ssize_t n;

	drain(g_dev0);
	OPEN(w, g_dev0, O_WRONLY);
	OPEN(r, g_dev0, O_RDONLY);
	pattern(p, g_cap, 5);
	pattern(x, sizeof(x), 6);
	pattern(y, sizeof(y), 7);
	pattern(z, sizeof(z), 8);
	CHECK(write(w, p, g_cap) == (ssize_t)g_cap, "fill");

	/* (a) write nhỏ khi đầy */
	CHECK(bg_start(&b, OP_WRITE, w, x, sizeof(x)), "pthread_create");
	sleep_ms(BLOCK_MS);
	CHECK(!atomic_load(&b.done), "write returned %zd on a full buffer instead of blocking", b.ret);
	n = read(r, out, 100);
	CHECK(n == 100 && !memcmp(out, p, 100), "read 100 got %zd", n);
	CHECK(bg_wait(&b, WAKE_MS), "writer not woken after reader freed space");
	CHECK(b.ret == 10, "writer stored %zd bytes, expected 10", b.ret);
	INFO("(a) write(10) blocked on full buffer, completed (=10) after read(100)");

	/* (b) write lớn (>64) khi đầy: chỉ cần 1 byte trống, ghi được bao nhiêu trả về bấy nhiêu */
	CHECK(write(w, y, 90) == 90, "refill");
	CHECK(bg_start(&b, OP_WRITE, w, z, sizeof(z)), "pthread_create");
	sleep_ms(BLOCK_MS);
	CHECK(!atomic_load(&b.done), "large write did not block on full buffer");
	n = read(r, out, 5);
	CHECK(n == 5, "read 5 got %zd", n);
	CHECK(bg_wait(&b, WAKE_MS), "large writer not woken");
	CHECK(b.ret == 5, "large write stored %zd, expected 5 (all free space)", b.ret);
	INFO("(b) write(1000) blocked on full buffer, returned 5 after read(5)");

	/* Kiểm tra toàn bộ nội dung còn lại */
	memcpy(exp, p + 105, g_cap - 105);
	memcpy(exp + g_cap - 105, x, 10);
	memcpy(exp + g_cap - 95, y, 90);
	memcpy(exp + g_cap - 5, z, 5);
	n = read(r, out, g_cap);
	CHECK(n == (ssize_t)g_cap && !memcmp(out, exp, g_cap), "final content mismatch (n=%zd)", n);
	INFO("final buffer content exactly as expected");
	close(w);
	close(r);
	free(p);
	free(out);
	free(exp);
	return 0;
}

/* T08: write() <= 64 byte: nguyên khối, không bao giờ ghi một phần     */
static int t08_atomic(void)
{
	size_t a = g_cap - 10;
	unsigned char *p = malloc(g_cap), *out = malloc(2 * g_cap), *exp = malloc(2 * g_cap);
	unsigned char q[65], zz[64];
	struct bg b;
	ssize_t n;
	size_t elen;

	drain(g_dev0);
	OPEN(w, g_dev0, O_WRONLY);
	OPEN(wn, g_dev0, O_WRONLY | O_NONBLOCK);
	OPEN(r, g_dev0, O_RDONLY | O_NONBLOCK);
	pattern(p, a, 9);
	pattern(q, sizeof(q), 10);
	memset(zz, 'Z', sizeof(zz));
	CHECK(write(w, p, a) == (ssize_t)a, "prefill");

	errno = 0;
	n = write(wn, q, 64);
	CHECK(n == -1 && errno == EAGAIN, "write(64) with only 10 free returned %zd (must not be partial)", n);
	INFO("O_NONBLOCK write(64) with 10 free -> EAGAIN, nothing stored");
	n = write(wn, q, 65);
	CHECK(n == 10, "write(65) with 10 free returned %zd (expected partial 10)", n);
	INFO("contrast: write(65) (>64) with 10 free -> partial 10");

	/* write(64) chặn đang chờ; reader giải phóng 30 (<64) -> vẫn phải chặn */
	CHECK(bg_start(&b, OP_WRITE, w, zz, sizeof(zz)), "pthread_create");
	sleep_ms(BLOCK_MS);
	CHECK(!atomic_load(&b.done), "write(64) on full buffer did not block");
	CHECK(read(r, out, 30) == 30, "read 30");
	sleep_ms(BLOCK_MS);
	CHECK(!atomic_load(&b.done), "write(64) returned %zd with only 30 bytes free (not atomic!)", b.ret);
	INFO("write(64) still blocked with 30 free (no partial write)");
	CHECK(read(r, out, 40) == 40, "read 40");
	CHECK(bg_wait(&b, WAKE_MS), "write(64) not woken with 70 free");
	CHECK(b.ret == 64, "write(64) returned %zd", b.ret);
	INFO("write(64) completed as a whole once 70 bytes were free");

	elen = 0;
	memcpy(exp, p + 70, a - 70);
	elen += a - 70;
	memcpy(exp + elen, q, 10);
	elen += 10;
	memcpy(exp + elen, zz, 64);
	elen += 64;
	n = read(r, out, 2 * g_cap);
	CHECK(n == (ssize_t)elen && !memcmp(out, exp, elen), "content mismatch n=%zd expected %zu", n, elen);
	INFO("final content: 64 'Z' bytes contiguous at the end");
	close(w);
	close(wn);
	close(r);
	free(p);
	free(out);
	free(exp);
	return 0;
}

/* T09: O_NONBLOCK và lẽ ra phải ngủ -> -EAGAIN                          */
static int t09_nonblock(void)
{
	unsigned char *p = malloc(g_cap);
	char c;
	double t;
	ssize_t n;

	drain(g_dev0);
	OPEN(w, g_dev0, O_WRONLY);
	OPEN(r, g_dev0, O_RDONLY | O_NONBLOCK);
	t = now_s();
	errno = 0;
	n = read(r, &c, 1);
	CHECK(n == -1 && errno == EAGAIN, "read on empty returned %zd", n);
	CHECK(now_s() - t < 0.2, "non-blocking read took %.3fs", now_s() - t);
	INFO("read(O_NONBLOCK) on empty, writer open -> EAGAIN in %.1f ms", (now_s() - t) * 1e3);

	pattern(p, g_cap, 11);
	CHECK(write(w, p, g_cap) == (ssize_t)g_cap, "fill");
	set_nonblock(w, 1);	/* bật O_NONBLOCK bằng fcntl trên fd đang mở */
	t = now_s();
	errno = 0;
	CHECK(write(w, "a", 1) == -1 && errno == EAGAIN, "write(1) on full");
	errno = 0;
	CHECK(write(w, p, 100) == -1 && errno == EAGAIN, "write(100) on full");
	CHECK(now_s() - t < 0.2, "non-blocking writes took too long");
	INFO("write(O_NONBLOCK) 1 and 100 bytes on full buffer -> EAGAIN");

	CHECK(read(r, p, g_cap) == (ssize_t)g_cap, "full buffer must still contain capacity bytes");
	INFO("EAGAIN calls did not change the buffer");
	close(w);
	close(r);
	free(p);
	return 0;
}

/* T10: đang ngủ thì nhận tín hiệu -> -ERESTARTSYS                       */
/*  - không SA_RESTART: user space thấy -1/EINTR                         */
/*  - có SA_RESTART  : syscall được kernel tự khởi động lại (chỉ xảy ra   */
/*    khi driver trả về -ERESTARTSYS, không phải -EINTR)                 */
static int t10_signal(void)
{
	unsigned char *p = malloc(g_cap);
	char buf[16];
	struct bg b;

	drain(g_dev0);
	OPEN(w, g_dev0, O_WRONLY);
	OPEN(r, g_dev0, O_RDONLY);
	OPEN(rn, g_dev0, O_RDONLY | O_NONBLOCK);
	pattern(p, g_cap, 12);

	/* (a) read đang ngủ + tín hiệu, không SA_RESTART */
	set_sig(0);
	CHECK(bg_start(&b, OP_READ, r, buf, sizeof(buf)), "pthread_create");
	sleep_ms(BLOCK_MS);
	CHECK(!atomic_load(&b.done), "read did not block");
	pthread_kill(b.th, SIGUSR1);
	CHECK(bg_wait(&b, WAKE_MS), "blocked read not interrupted by signal");
	CHECK(b.ret == -1 && b.err == EINTR, "read returned %zd errno=%d", b.ret, b.err);
	INFO("(a) blocked read + SIGUSR1 (no SA_RESTART) -> -1/EINTR");

	/* (b) write đang ngủ + tín hiệu */
	CHECK(write(w, p, g_cap) == (ssize_t)g_cap, "fill");
	CHECK(bg_start(&b, OP_WRITE, w, buf, 10), "pthread_create");
	sleep_ms(BLOCK_MS);
	CHECK(!atomic_load(&b.done), "write did not block");
	pthread_kill(b.th, SIGUSR1);
	CHECK(bg_wait(&b, WAKE_MS), "blocked write not interrupted by signal");
	CHECK(b.ret == -1 && b.err == EINTR, "write returned %zd errno=%d", b.ret, b.err);
	CHECK(read(rn, p, g_cap) == (ssize_t)g_cap && read(rn, buf, 1) == -1,
	      "buffer changed by interrupted write");
	INFO("(b) blocked write + SIGUSR1 -> -1/EINTR, buffer unchanged");

	/* (c) SA_RESTART: read phải được khởi động lại, tiếp tục chặn */
	set_sig(1);
	CHECK(bg_start(&b, OP_READ, r, buf, sizeof(buf)), "pthread_create");
	sleep_ms(BLOCK_MS);
	pthread_kill(b.th, SIGUSR1);
	sleep_ms(BLOCK_MS);
	CHECK(atomic_load(&g_sigcount) == 1, "handler did not run");
	CHECK(!atomic_load(&b.done), "read returned %zd/errno %d: not restarted -> driver did not return -ERESTARTSYS",
	      b.ret, b.err);
	CHECK(write(w, "k", 1) == 1, "write");
	CHECK(bg_wait(&b, WAKE_MS), "restarted read not woken");
	CHECK(b.ret == 1 && buf[0] == 'k', "restarted read returned %zd", b.ret);
	INFO("(c) SA_RESTART: read transparently restarted (=> -ERESTARTSYS), later got data");

	/* (d) SA_RESTART với write */
	CHECK(write(w, p, g_cap) == (ssize_t)g_cap, "fill");
	atomic_store(&g_sigcount, 0);
	CHECK(bg_start(&b, OP_WRITE, w, buf, 10), "pthread_create");
	sleep_ms(BLOCK_MS);
	pthread_kill(b.th, SIGUSR1);
	sleep_ms(BLOCK_MS);
	CHECK(atomic_load(&g_sigcount) == 1, "handler did not run");
	CHECK(!atomic_load(&b.done), "write not restarted (ret %zd errno %d)", b.ret, b.err);
	CHECK(read(rn, p, 10) == 10, "read 10");
	CHECK(bg_wait(&b, WAKE_MS), "restarted write not woken");
	CHECK(b.ret == 10, "restarted write returned %zd", b.ret);
	INFO("(d) SA_RESTART: write transparently restarted, completed after read");
	close(w);
	close(r);
	close(rn);
	free(p);
	return 0;
}

/* T11: con trỏ user không hợp lệ -> -EFAULT, buffer không thay đổi      */
static int t11_efault(void)
{
	long pg = sysconf(_SC_PAGESIZE);
	char *map, *edge, buf[128];
	ssize_t n;

	/* edge = đầu một trang KHÔNG được map, ngay sau một trang hợp lệ */
	map = mmap(NULL, 2 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(map != MAP_FAILED, "mmap");
	CHECK(munmap(map + pg, pg) == 0, "munmap");
	edge = map + pg;
	memset(map, 'B', pg);

	drain(g_dev0);
	OPEN(w, g_dev0, O_WRONLY);
	OPEN(r, g_dev0, O_RDONLY | O_NONBLOCK);

	/* read() vào địa chỉ sai */
	CHECK(write(w, "HELLO", 5) == 5, "write");
	errno = 0;
	CHECK(raw_read(r, (void *)1, 5) == -1 && errno == EFAULT, "read to (void*)1");
	errno = 0;
	CHECK(raw_read(r, NULL, 5) == -1 && errno == EFAULT, "read to NULL");
	errno = 0;
	CHECK(raw_read(r, edge - 2, 5) == -1 && errno == EFAULT, "read to half-valid buffer");
	n = read(r, buf, sizeof(buf));
	CHECK(n == 5 && !memcmp(buf, "HELLO", 5), "after bad reads got %zd bytes", n);
	INFO("read(bad ptr / NULL / half-valid) -> EFAULT, \"HELLO\" still there afterwards");

	/* write() từ địa chỉ sai */
	CHECK(write(w, "HELLO", 5) == 5, "write");
	errno = 0;
	CHECK(raw_write(w, (void *)1, 10) == -1 && errno == EFAULT, "write from (void*)1");
	errno = 0;
	CHECK(raw_write(w, NULL, 100) == -1 && errno == EFAULT, "write(100) from NULL");
	errno = 0;
	CHECK(raw_write(w, edge - 8, 16) == -1 && errno == EFAULT, "write from half-valid buffer");
	n = read(r, buf, sizeof(buf));
	CHECK(n == 5 && !memcmp(buf, "HELLO", 5), "after bad writes buffer holds %zd bytes", n);
	errno = 0;
	CHECK(read(r, buf, 1) == -1 && errno == EAGAIN, "garbage left in buffer");
	INFO("write(bad ptr / NULL / half-valid) -> EFAULT, buffer still exactly \"HELLO\"");
	munmap(map, pg);
	close(w);
	close(r);
	return 0;
}

/* T12: poll(): đọc được khi có dữ liệu, ghi được khi còn chỗ           */
static int t12_poll(void)
{
	unsigned char *p = malloc(g_cap);
	struct bg b;
	short ev;
	char c;

	drain(g_dev0);
	OPEN(w, g_dev0, O_WRONLY);
	OPEN(r, g_dev0, O_RDONLY);
	pattern(p, g_cap, 13);

	ev = poll_now(r, POLLIN | POLLOUT);
	CHECK(!(ev & POLLIN) && (ev & POLLOUT), "empty: revents=0x%x", ev);
	INFO("empty      : revents=0x%03x (POLLOUT, no POLLIN)", ev);
	CHECK(write(w, "1", 1) == 1, "write");
	ev = poll_now(r, POLLIN | POLLOUT);
	CHECK((ev & POLLIN) && (ev & POLLOUT), "1 byte: revents=0x%x", ev);
	INFO("1 byte     : revents=0x%03x (POLLIN|POLLOUT)", ev);
	CHECK(write(w, p, g_cap - 1) == (ssize_t)(g_cap - 1), "fill");
	ev = poll_now(w, POLLIN | POLLOUT);
	CHECK((ev & POLLIN) && !(ev & POLLOUT), "full: revents=0x%x", ev);
	INFO("full       : revents=0x%03x (POLLIN, no POLLOUT)", ev);
	CHECK(read(r, p, g_cap) == (ssize_t)g_cap, "drain");

	/* poll đang chờ POLLIN phải được đánh thức khi có dữ liệu */
	CHECK(bg_poll_start(&b, r, POLLIN, 10000), "pthread_create");
	sleep_ms(BLOCK_MS);
	CHECK(!atomic_load(&b.done), "poll(POLLIN) returned on empty buffer");
	CHECK(write(w, "p", 1) == 1, "write");
	CHECK(bg_wait(&b, WAKE_MS), "poll(POLLIN) not woken by write");
	CHECK(b.ret == 1 && (b.revents & POLLIN), "poll ret %zd revents 0x%x", b.ret, b.revents);
	INFO("blocked poll(POLLIN) woken by write");
	CHECK(read(r, &c, 1) == 1, "read");

	/* poll đang chờ POLLOUT phải được đánh thức khi có chỗ */
	CHECK(write(w, p, g_cap) == (ssize_t)g_cap, "fill");
	CHECK(bg_poll_start(&b, w, POLLOUT, 10000), "pthread_create");
	sleep_ms(BLOCK_MS);
	CHECK(!atomic_load(&b.done), "poll(POLLOUT) returned on full buffer");
	CHECK(read(r, &c, 1) == 1, "read");
	CHECK(bg_wait(&b, WAKE_MS), "poll(POLLOUT) not woken by read");
	CHECK(b.ret == 1 && (b.revents & POLLOUT), "poll ret %zd revents 0x%x", b.ret, b.revents);
	INFO("blocked poll(POLLOUT) woken by read");
	CHECK(read(r, p, g_cap) == (ssize_t)(g_cap - 1), "drain");

	close(w);
	ev = poll_now(r, POLLIN);
	CHECK((ev & POLLHUP) && !(ev & POLLIN), "no writer + empty: revents=0x%x", ev);
	INFO("no writer + empty: revents=0x%03x (POLLHUP = EOF)", ev);
	close(r);
	free(p);
	return 0;
}

/* T13: hai thiết bị độc lập (buffer, lock, wait queue riêng)          */
static int t13_independent(void)
{
	unsigned char *p = malloc(g_cap);
	char buf[32] = { 0 };
	struct bg b;
	ssize_t n;

	drain(g_dev0);
	drain(g_dev1);
	OPEN(w0, g_dev0, O_WRONLY);
	OPEN(r0, g_dev0, O_RDONLY | O_NONBLOCK);
	OPEN(w1, g_dev1, O_WRONLY);
	OPEN(r1, g_dev1, O_RDONLY);
	pattern(p, g_cap, 14);

	CHECK(bg_start(&b, OP_READ, r1, buf, sizeof(buf)), "pthread_create");
	CHECK(write(w0, "dev0-data", 9) == 9, "write dev0");
	sleep_ms(BLOCK_MS);
	CHECK(!atomic_load(&b.done), "reader of sbpipe1 woke up because of data written to sbpipe0");
	CHECK(!(poll_now(r1, POLLIN) & POLLIN), "sbpipe1 reports POLLIN");
	INFO("write to sbpipe0 does not wake / feed a reader of sbpipe1");
	CHECK(write(w1, "one", 3) == 3, "write dev1");
	CHECK(bg_wait(&b, WAKE_MS), "sbpipe1 reader not woken");
	CHECK(b.ret == 3 && !memcmp(buf, "one", 3), "sbpipe1 reader got %zd bytes", b.ret);

	CHECK(write(w1, p, g_cap) == (ssize_t)g_cap, "fill sbpipe1");
	CHECK(poll_now(w0, POLLOUT) & POLLOUT, "sbpipe0 not writable while only sbpipe1 is full");
	n = read(r0, buf, sizeof(buf));
	CHECK(n == 9 && !memcmp(buf, "dev0-data", 9), "sbpipe0 content got %zd bytes", n);
	INFO("sbpipe1 full while sbpipe0 still writable; sbpipe0 content intact");
	close(w0);
	close(r0);
	close(w1);
	close(r1);
	drain(g_dev1);
	free(p);
	return 0;
}

/* T17: 1 writer / 1 reader, kích thước ngẫu nhiên, buffer đầy/rỗng liên */
/* tục: phát hiện mất wakeup, deadlock, sai thứ tự hoặc mất byte          */
#define T17_TOTAL (32u << 20)

static int t17_fd_w;
static atomic_int t17_werr;

static unsigned char stream_byte(size_t i)
{
	return (unsigned char)(i * 7 + (i / 251) * 13);
}

static void *t17_writer(void *arg)
{
	unsigned char *buf = malloc(2 * g_cap);
	uint32_t seed = 12345;
	size_t pos = 0;

	(void)arg;
	while (pos < T17_TOTAL) {
		uint32_t rv = xrand(&seed);
		size_t len = (rv % 4 == 0) ? 1 + rv / 4 % 64 : 1 + rv / 4 % (2 * g_cap);
		ssize_t n;

		if (len > T17_TOTAL - pos)
			len = T17_TOTAL - pos;
		for (size_t i = 0; i < len; i++)
			buf[i] = stream_byte(pos + i);
		n = write(t17_fd_w, buf, len);
		if (n <= 0 || (len <= 64 && (size_t)n != len)) {
			printf("    writer: write(%zu) returned %zd (%s)\n", len, n, strerror(errno));
			atomic_store(&t17_werr, 1);
			break;
		}
		pos += n;
	}
	close(t17_fd_w);	/* reader sẽ nhận EOF */
	free(buf);
	return NULL;
}

static int t17_pingpong(void)
{
	unsigned char *buf = malloc(g_cap);
	uint32_t seed = 777;
	size_t pos = 0;
	pthread_t th;
	double t0 = now_s();

	drain(g_dev0);
	OPEN(r, g_dev0, O_RDONLY);
	t17_fd_w = xopen(g_dev0, O_WRONLY);
	CHECK(t17_fd_w >= 0, "open writer");
	CHECK(pthread_create(&th, NULL, t17_writer, NULL) == 0, "pthread_create");
	for (;;) {
		size_t len = 1 + xrand(&seed) % g_cap;
		ssize_t n = read(r, buf, len);

		CHECK(n >= 0, "read failed");
		if (n == 0)
			break;
		for (ssize_t i = 0; i < n; i++)
			CHECK(buf[i] == stream_byte(pos + i), "byte %zu wrong (lost/duplicated/reordered data)",
			      pos + i);
		pos += n;
	}
	pthread_join(th, NULL);
	CHECK(!atomic_load(&t17_werr), "writer reported an error");
	CHECK(pos == T17_TOTAL, "reader got %zu bytes, writer sent %u", pos, T17_TOTAL);
	INFO("%u bytes streamed with random sizes in %.2fs, every byte in order, EOF at end",
	     T17_TOTAL, now_s() - t0);
	close(r);
	free(buf);
	return 0;
}

/* T18: 4 writer cùng ghi khối 64 byte (mỗi writer một ký tự) - mọi khối */
/* đọc ra phải đồng nhất, không bị xen kẽ, đủ số lượng                    */
#define T18_WRITERS 4
#define T18_BLOCKS  50000

static atomic_int t18_err, t18_opened;

static void *t18_writer(void *arg)
{
	long id = (long)arg;
	unsigned char blk[64];
	int fd = open(g_dev0, O_WRONLY);

	atomic_fetch_add(&t18_opened, 1);
	memset(blk, 'A' + id, sizeof(blk));
	for (int i = 0; i < T18_BLOCKS && fd >= 0; i++) {
		ssize_t n = write(fd, blk, sizeof(blk));

		if (n != (ssize_t)sizeof(blk)) {
			printf("    writer %ld: write(64) returned %zd\n", id, n);
			atomic_store(&t18_err, 1);
			break;
		}
	}
	if (fd >= 0)
		close(fd);
	return NULL;
}

static int t18_atomic_concurrent(void)
{
	unsigned char *buf = malloc(g_cap);
	long counts[T18_WRITERS] = { 0 };
	pthread_t th[T18_WRITERS];
	size_t pending = 0;	/* số byte của khối dở dang ở cuối lần đọc trước */
	unsigned char cur = 0;
	uint32_t seed = 4242;
	int fd_hold;

	drain(g_dev0);
	OPEN(r, g_dev0, O_RDONLY);
	/* Giữ một fd ghi cho tới khi mọi writer đã mở, tránh reader thấy EOF sớm */
	fd_hold = xopen(g_dev0, O_WRONLY);
	CHECK(fd_hold >= 0, "open");
	for (long i = 0; i < T18_WRITERS; i++)
		CHECK(pthread_create(&th[i], NULL, t18_writer, (void *)i) == 0, "pthread_create");
	while (atomic_load(&t18_opened) < T18_WRITERS)
		sleep_ms(1);
	close(fd_hold);

	for (;;) {
		/* đọc kích thước ngẫu nhiên, không nhất thiết là bội của 64 */
		ssize_t n = read(r, buf, 1 + xrand(&seed) % g_cap);

		CHECK(n >= 0, "read");
		if (n == 0)
			break;
		for (ssize_t i = 0; i < n; i++) {
			if (pending == 0) {
				cur = buf[i];
				CHECK(cur >= 'A' && cur < 'A' + T18_WRITERS, "garbage byte 0x%02x", cur);
			}
			CHECK(buf[i] == cur, "block of '%c' interleaved with '%c' (write<=64 not atomic)",
			      cur, buf[i]);
			if (++pending == 64) {
				counts[cur - 'A']++;
				pending = 0;
			}
		}
	}
	for (int i = 0; i < T18_WRITERS; i++)
		pthread_join(th[i], NULL);
	CHECK(!atomic_load(&t18_err), "a writer failed");
	CHECK(pending == 0, "trailing partial block of %zu bytes", pending);
	for (int i = 0; i < T18_WRITERS; i++)
		CHECK(counts[i] == T18_BLOCKS, "writer %c: %ld blocks read, %d written", 'A' + i,
		      counts[i], T18_BLOCKS);
	INFO("%d writers x %d blocks of 64 bytes: all blocks homogeneous and complete",
	     T18_WRITERS, T18_BLOCKS);
	close(r);
	free(buf);
	return 0;
}

/* ------------------------------------------------------------------ */
struct testcase {
	const char *id, *req, *desc;
	int (*fn)(void);
	int timeout_s;
};

static const struct testcase tests[] = {
	{ "T01", "Cấu trúc 2",   "two devices auto-created, dynamic major, minors 0/1", t01_nodes, 10 },
	{ "T02", "Cấu trúc 4",   "stream device: lseek/pread/pwrite -> ESPIPE",          t02_lseek, 10 },
	{ "T03", "HV1",          "read with data: <= len bytes, oldest first, removed",  t03_read_fifo, 10 },
	{ "T04", "HV2",          "read on empty with writer open sleeps until data",     t04_read_blocks, 10 },
	{ "T05", "HV3",          "read on empty with no writer returns 0 (EOF)",         t05_read_eof, 10 },
	{ "T06", "HV4",          "write with space stores max possible, returns count",  t06_write_space, 10 },
	{ "T07", "HV5",          "write on full buffer sleeps until reader frees space", t07_write_blocks, 10 },
	{ "T08", "HV6",          "write <= 64 bytes is atomic (never partial)",          t08_atomic, 10 },
	{ "T09", "HV7",          "O_NONBLOCK read/write that would sleep -> EAGAIN",     t09_nonblock, 10 },
	{ "T10", "HV8",          "signal while sleeping -> -ERESTARTSYS",                t10_signal, 15 },
	{ "T11", "HV9",          "invalid user pointer -> EFAULT, buffer unchanged",     t11_efault, 10 },
	{ "T12", "HV10",         "poll readable/writable/wakeups",                       t12_poll, 15 },
	{ "T13", "Cấu trúc 3",   "devices are independent",                              t13_independent, 10 },
	{ "T17", "ĐĐ1, ĐĐ2",     "1W/1R random-size streaming, full/empty transitions",  t17_pingpong, 180 },
	{ "T18", "HV6, ĐĐ1",     "4 concurrent writers of 64-byte blocks never interleave", t18_atomic_concurrent, 180 },
};
#define NTESTS (sizeof(tests) / sizeof(tests[0]))

static int run_one(const struct testcase *t)
{
	double t0 = now_s(), dl = t0 + t->timeout_s;
	int status = 0, rc;
	pid_t pid, w;

	printf("=== %s [%s] %s\n", t->id, t->req, t->desc);
	fflush(stdout);
	pid = fork();
	if (pid == 0) {
		alarm(t->timeout_s + 5);	/* chốt chặn thứ hai */
		rc = t->fn();
		fflush(stdout);
		_exit(rc ? 1 : 0);
	}
	for (;;) {
		w = waitpid(pid, &status, WNOHANG);
		if (w == pid)
			break;
		if (now_s() > dl) {
			kill(pid, SIGKILL);
			waitpid(pid, &status, 0);
			printf("    TIMEOUT after %d s: a call never returned (deadlock / lost wakeup?)\n",
			       t->timeout_s);
			printf("RESULT %s FAIL (timeout)\n", t->id);
			return 1;
		}
		sleep_ms(10);
	}
	if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
		printf("RESULT %s PASS (%.2fs)\n", t->id, now_s() - t0);
		return 0;
	}
	if (WIFSIGNALED(status))
		printf("    child killed by signal %d\n", WTERMSIG(status));
	printf("RESULT %s FAIL\n", t->id);
	return 1;
}

static void usage(const char *prog)
{
	fprintf(stderr, "usage: %s [-c capacity] [-0 dev0] [-1 dev1] [-l] [all | Txx ...]\n", prog);
	exit(2);
}

int main(int argc, char **argv)
{
	int opt, fails = 0, ran = 0;

	setvbuf(stdout, NULL, _IOLBF, 0);
	signal(SIGPIPE, SIG_IGN);
	while ((opt = getopt(argc, argv, "c:0:1:lh")) != -1) {
		switch (opt) {
		case 'c':
			g_cap = strtoul(optarg, NULL, 0);
			break;
		case '0':
			g_dev0 = optarg;
			break;
		case '1':
			g_dev1 = optarg;
			break;
		case 'l':
			for (size_t i = 0; i < NTESTS; i++)
				printf("%s\t%s\t%s\n", tests[i].id, tests[i].req, tests[i].desc);
			return 0;
		default:
			usage(argv[0]);
		}
	}
	if (g_cap < 128) {
		fprintf(stderr, "capacity must be >= 128 for these tests\n");
		return 2;
	}
	for (size_t i = 0; i < NTESTS; i++) {
		int sel = (optind == argc);

		for (int a = optind; a < argc; a++)
			if (!strcmp(argv[a], "all") || !strcasecmp(argv[a], tests[i].id))
				sel = 1;
		if (!sel)
			continue;
		ran++;
		fails += run_one(&tests[i]);
	}
	if (!ran) {
		fprintf(stderr, "no test selected\n");
		return 2;
	}
	printf("SUMMARY: %d/%d passed (capacity=%zu)\n", ran - fails, ran, g_cap);
	return fails ? 1 : 0;
}
