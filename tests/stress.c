// SPDX-License-Identifier: GPL-2.0
/*
 * stress.c - stress test nhiều luồng cho sbpipe với dữ liệu tự kiểm chứng.
 *
 *   ./stress [-d /dev/sbpipe0] [-w 4] [-r 4] [-t 60] [-s seed]
 *
 * Mỗi writer gửi các BẢN GHI 16 byte:
 *     magic(16) | writer(8) | nrec(8) | seq(32) | salt(32) | csum(32)
 * csum = hàm trộn của (magic, writer, seq, salt). Mỗi lần write() gửi 1..4
 * bản ghi liên tiếp (16..64 byte => phải được lưu nguyên khối).
 *
 * Reader đọc k*16 byte (k ngẫu nhiên 1..16); một nửa số reader dùng
 * O_NONBLOCK + poll(). Vì mọi write là bội 16 và nguyên khối, mọi read cũng
 * phải trả về bội 16. Reader kiểm tra:
 *   - độ dài đọc là bội 16                -> phát hiện ghi bị xé / mất byte
 *   - magic + checksum đúng               -> phát hiện byte bị trộn lẫn / hỏng
 *   - seq của cùng một writer tăng dần    -> phát hiện sai thứ tự FIFO
 *   - bitmap "đã thấy" (atomic test&set)  -> phát hiện byte bị đọc HAI lần
 * Kết thúc: mọi seq 0..sent-1 của mọi writer phải có trong bitmap
 *                                        -> phát hiện byte bị MẤT
 * và tổng byte đọc == tổng byte ghi. Watchdog phát hiện deadlock.
 * Mã thoát 0 = đạt.
 */
#include "common.h"

#define REC_SIZE	16
#define REC_MAGIC	0x5B9Eu
#define MAX_WRITERS	64
#define MAX_READERS	64
#define MAX_SEQ		(1u << 27)	/* bitmap 16 MiB/writer, cấp lazily */

struct rec {
	uint16_t magic;
	uint8_t writer;
	uint8_t nrec;
	uint32_t seq;
	uint32_t salt;
	uint32_t csum;
};
_Static_assert(sizeof(struct rec) == REC_SIZE, "record must be 16 bytes");

static const char *g_dev = "/dev/sbpipe0";
static int g_nw = 4, g_nr = 4, g_secs = 60;
static uint32_t g_seed;

static atomic_int g_stop;
static atomic_long g_errors;
static atomic_long g_bytes_w, g_bytes_r, g_short_reads, g_eagain;
static uint32_t g_sent[MAX_WRITERS];		/* số bản ghi writer i đã gửi */
static _Atomic uint8_t *g_seen[MAX_WRITERS];	/* bitmap bản ghi đã nhận    */
static int g_wfd[MAX_WRITERS], g_rfd[MAX_READERS];
static atomic_int g_wdone, g_rdone;

#define ERR(...)                                                          \
	do {                                                              \
		if (atomic_fetch_add(&g_errors, 1) < 20) {                \
			flockfile(stdout);                                \
			printf("  ERROR: ");                              \
			printf(__VA_ARGS__);                              \
			printf("\n");                                     \
			funlockfile(stdout);                              \
		}                                                         \
	} while (0)

static uint32_t rec_csum(const struct rec *r)
{
	return mix32(mix32(((uint32_t)r->magic << 16 | r->writer) ^ 0xA5A5A5A5u) ^
		     mix32(r->seq) ^ r->salt * 0x9E3779B1u);
}

static void *writer_main(void *arg)
{
	long id = (long)arg;
	int fd = g_wfd[id];
	uint32_t seed = g_seed ^ (uint32_t)(id * 0x1000193 + 1);
	struct rec recs[4];
	uint32_t seq = 0;

	while (!atomic_load(&g_stop) && seq + 4 < MAX_SEQ) {
		int k = 1 + xrand(&seed) % 4;
		size_t len = k * REC_SIZE;	/* 16..64 byte */
		ssize_t n;

		for (int i = 0; i < k; i++) {
			recs[i].magic = REC_MAGIC;
			recs[i].writer = (uint8_t)id;
			recs[i].nrec = (uint8_t)k;
			recs[i].seq = seq + i;
			recs[i].salt = xrand(&seed);
			recs[i].csum = rec_csum(&recs[i]);
		}
		n = write(fd, recs, len);
		if (n != (ssize_t)len) {
			ERR("writer %ld: write(%zu) returned %zd (%s) - write<=64 must be whole",
			    id, len, n, n < 0 ? strerror(errno) : "short");
			break;
		}
		seq += k;
		atomic_fetch_add(&g_bytes_w, len);
	}
	g_sent[id] = seq;
	close(fd);	/* writer cuối cùng đóng -> reader nhận EOF */
	atomic_fetch_add(&g_wdone, 1);
	return NULL;
}

static void *reader_main(void *arg)
{
	long id = (long)arg;
	int fd = g_rfd[id];
	int nonblock = id & 1;		/* reader lẻ: O_NONBLOCK + poll() */
	uint32_t seed = g_seed ^ (uint32_t)(id * 0x2545F491 + 7);
	int64_t last[MAX_WRITERS];
	struct rec buf[16];

	for (int i = 0; i < MAX_WRITERS; i++)
		last[i] = -1;
	if (nonblock)
		fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);

	for (;;) {
		size_t want = (1 + xrand(&seed) % 16) * REC_SIZE;
		ssize_t n = read(fd, buf, want);

		if (n < 0 && errno == EAGAIN && nonblock) {
			struct pollfd p = { .fd = fd, .events = POLLIN };

			atomic_fetch_add(&g_eagain, 1);
			if (poll(&p, 1, 5000) == 0)
				ERR("reader %ld: poll(POLLIN) timed out 5 s although data/EOF expected", id);
			continue;
		}
		if (n < 0) {
			ERR("reader %ld: read failed: %s", id, strerror(errno));
			break;
		}
		if (n == 0)
			break;		/* EOF: mọi writer đã đóng và buffer rỗng */
		if (n % REC_SIZE) {
			ERR("reader %ld: read returned %zd bytes, not a multiple of %d (torn/lost bytes)",
			    id, n, REC_SIZE);
			break;
		}
		if ((size_t)n < want)
			atomic_fetch_add(&g_short_reads, 1);
		atomic_fetch_add(&g_bytes_r, n);

		for (int i = 0; i < n / REC_SIZE; i++) {
			struct rec *r = &buf[i];
			uint8_t bit;

			if (r->magic != REC_MAGIC || r->writer >= g_nw || r->csum != rec_csum(r)) {
				ERR("reader %ld: corrupt/mixed record (magic=%04x writer=%u seq=%u)",
				    id, r->magic, r->writer, r->seq);
				continue;
			}
			if ((int64_t)r->seq <= last[r->writer])
				ERR("reader %ld: writer %u seq %u after %lld (FIFO order violated)",
				    id, r->writer, r->seq, (long long)last[r->writer]);
			last[r->writer] = r->seq;
			if (r->seq >= MAX_SEQ) {
				ERR("reader %ld: seq out of range", id);
				continue;
			}
			bit = (uint8_t)(1u << (r->seq & 7));
			if (atomic_fetch_or(&g_seen[r->writer][r->seq >> 3], bit) & bit)
				ERR("reader %ld: writer %u seq %u received TWICE", id, r->writer, r->seq);
		}
	}
	close(fd);
	atomic_fetch_add(&g_rdone, 1);
	return NULL;
}

/* Chờ cho tới khi *ctr == target hoặc hết hạn. 1 = đạt */
static int wait_count(atomic_int *ctr, int target, double timeout)
{
	double end = now_s() + timeout;

	while (atomic_load(ctr) < target) {
		if (now_s() > end)
			return 0;
		sleep_ms(20);
	}
	return 1;
}

int main(int argc, char **argv)
{
	pthread_t wt[MAX_WRITERS], rt[MAX_READERS];
	long lost = 0, total_recs = 0;
	double t0, tlast;
	int opt;

	setvbuf(stdout, NULL, _IOLBF, 0);
	g_seed = (uint32_t)time(NULL);
	while ((opt = getopt(argc, argv, "d:w:r:t:s:")) != -1) {
		switch (opt) {
		case 'd': g_dev = optarg; break;
		case 'w': g_nw = atoi(optarg); break;
		case 'r': g_nr = atoi(optarg); break;
		case 't': g_secs = atoi(optarg); break;
		case 's': g_seed = strtoul(optarg, NULL, 0); break;
		default:
			fprintf(stderr, "usage: %s [-d dev] [-w writers] [-r readers] [-t secs] [-s seed]\n",
				argv[0]);
			return 2;
		}
	}
	if (g_nw < 1 || g_nw > MAX_WRITERS || g_nr < 1 || g_nr > MAX_READERS) {
		fprintf(stderr, "bad thread counts\n");
		return 2;
	}
	printf("stress: dev=%s writers=%d readers=%d duration=%ds seed=%u cpus=%ld\n",
	       g_dev, g_nw, g_nr, g_secs, g_seed, sysconf(_SC_NPROCESSORS_ONLN));

	for (int i = 0; i < g_nw; i++) {
		g_seen[i] = calloc(MAX_SEQ / 8, 1);
		if (!g_seen[i]) {
			perror("calloc");
			return 2;
		}
	}
	/* Mở mọi fd GHI trước fd ĐỌC: reader không được thấy EOF giả lúc khởi động */
	for (int i = 0; i < g_nw; i++)
		if ((g_wfd[i] = open(g_dev, O_WRONLY)) < 0) {
			perror("open writer");
			return 2;
		}
	for (int i = 0; i < g_nr; i++)
		if ((g_rfd[i] = open(g_dev, O_RDONLY)) < 0) {
			perror("open reader");
			return 2;
		}

	t0 = tlast = now_s();
	for (long i = 0; i < g_nr; i++)
		pthread_create(&rt[i], NULL, reader_main, (void *)i);
	for (long i = 0; i < g_nw; i++)
		pthread_create(&wt[i], NULL, writer_main, (void *)i);

	while (now_s() - t0 < g_secs && atomic_load(&g_wdone) < g_nw) {
		sleep_ms(200);
		if (now_s() - tlast >= 10) {
			tlast = now_s();
			printf("  t=%3.0fs written=%ld B read=%ld B errors=%ld\n", tlast - t0,
			       atomic_load(&g_bytes_w), atomic_load(&g_bytes_r), atomic_load(&g_errors));
		}
	}
	atomic_store(&g_stop, 1);

	/* Watchdog: writer phải dừng, reader phải nhận EOF trong thời gian hữu hạn */
	if (!wait_count(&g_wdone, g_nw, 30)) {
		printf("  ERROR: %d/%d writers still blocked 30 s after stop (deadlock / lost wakeup)\n",
		       g_nw - atomic_load(&g_wdone), g_nw);
		printf("STRESS RESULT: FAIL\n");
		fflush(stdout);
		_exit(1);
	}
	if (!wait_count(&g_rdone, g_nr, 30)) {
		printf("  ERROR: %d/%d readers never saw EOF 30 s after all writers closed "
		       "(lost wakeup / bytes lost / counter corrupted)\n",
		       g_nr - atomic_load(&g_rdone), g_nr);
		printf("  written=%ld read=%ld\n", atomic_load(&g_bytes_w), atomic_load(&g_bytes_r));
		printf("STRESS RESULT: FAIL\n");
		fflush(stdout);
		_exit(1);
	}
	for (int i = 0; i < g_nw; i++)
		pthread_join(wt[i], NULL);
	for (int i = 0; i < g_nr; i++)
		pthread_join(rt[i], NULL);

	/* Mọi bản ghi đã gửi phải được nhận (đúng một lần - đã kiểm tra ở trên) */
	for (int w = 0; w < g_nw; w++) {
		long lw = 0;

		total_recs += g_sent[w];
		for (uint32_t s = 0; s < g_sent[w]; s++)
			if (!(atomic_load(&g_seen[w][s >> 3]) & (1u << (s & 7)))) {
				if (lw < 3)
					printf("  ERROR: writer %d seq %u was LOST\n", w, s);
				lw++;
			}
		lost += lw;
	}
	if (lost)
		atomic_fetch_add(&g_errors, lost);
	if (atomic_load(&g_bytes_w) != atomic_load(&g_bytes_r)) {
		printf("  ERROR: bytes written %ld != bytes read %ld\n",
		       atomic_load(&g_bytes_w), atomic_load(&g_bytes_r));
		atomic_fetch_add(&g_errors, 1);
	}

	printf("  elapsed=%.1fs records=%ld bytes=%ld (%.2f MB/s) short_reads=%ld eagain=%ld lost=%ld\n",
	       now_s() - t0, total_recs, atomic_load(&g_bytes_w),
	       atomic_load(&g_bytes_w) / (now_s() - t0) / 1e6,
	       atomic_load(&g_short_reads), atomic_load(&g_eagain), lost);
	for (int w = 0; w < g_nw; w++)
		printf("  writer %d sent %u records\n", w, g_sent[w]);
	printf("  total errors: %ld\n", atomic_load(&g_errors));
	printf("STRESS RESULT: %s\n", atomic_load(&g_errors) ? "FAIL" : "PASS");
	return atomic_load(&g_errors) ? 1 : 0;
}
