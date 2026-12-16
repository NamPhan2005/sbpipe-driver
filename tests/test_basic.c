#define _GNU_SOURCE
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/mman.h>
#include "test_common.h"

static size_t g_capacity = 4096;

/*
 * Xả sạch dữ liệu tồn đọng trong thiết bị trước/sau mỗi test case.
 * Dùng O_NONBLOCK để không bao giờ bị chặn nếu buffer đã rỗng.
 */
static void drain_device(const char *path)
{
	int fd = open(path, O_RDONLY | O_NONBLOCK);
	if (fd < 0)
		return;

	char tmp[256];
	while (read(fd, tmp, sizeof(tmp)) > 0) {
		// Đọc bỏ toàn bộ byte còn sót trong ring buffer 
	}
	close(fd);
}

// TC-01: Kiểm tra /dev/sbpipe0 & /dev/sbpipe1 được tạo tự động
static int tc01_device_nodes(void)
{
	struct stat st0, st1;

	CHECK(stat(DEV0_PATH, &st0) == 0, "stat(%s) failed: %s", DEV0_PATH, strerror(errno));
	CHECK(stat(DEV1_PATH, &st1) == 0, "stat(%s) failed: %s", DEV1_PATH, strerror(errno));
	CHECK(S_ISCHR(st0.st_mode), "%s is not a char device", DEV0_PATH);
	CHECK(S_ISCHR(st1.st_mode), "%s is not a char device", DEV1_PATH);
	CHECK(major(st0.st_rdev) == major(st1.st_rdev), "major mismatch");
	CHECK(minor(st0.st_rdev) == 0 && minor(st1.st_rdev) == 1,
	      "unexpected minors: %u, %u", minor(st0.st_rdev), minor(st1.st_rdev));
	return 0;
}

// TC-02: Hai thiết bị độc lập & đúng dung lượng capacity
static int tc02_independence_and_capacity(void)
{
	drain_device(DEV0_PATH);
	drain_device(DEV1_PATH);

	int w0 = open(DEV0_PATH, O_WRONLY | O_NONBLOCK);
	int r0 = open(DEV0_PATH, O_RDONLY | O_NONBLOCK);
	int w1 = open(DEV1_PATH, O_WRONLY | O_NONBLOCK);
	int r1 = open(DEV1_PATH, O_RDONLY | O_NONBLOCK);
	CHECK(w0 >= 0 && r0 >= 0 && w1 >= 0 && r1 >= 0, "open failed");

	uint8_t *fill = malloc(g_capacity);
	uint8_t *out0 = malloc(g_capacity);
	CHECK(fill && out0, "malloc failed");
	memset(fill, 'A', g_capacity);

	// Ghi đầy hoàn toàn sbpipe0 đúng bằng tham số capacity 
	ssize_t nw = write(w0, fill, g_capacity);
	CHECK(nw == (ssize_t)g_capacity, "expected %zu written to dev0, got %zd", g_capacity, nw);

	// sbpipe0 đã đầy -> ghi thêm ở chế độ O_NONBLOCK phải trả EAGAIN 
	errno = 0;
	CHECK(write(w0, "X", 1) == -1 && errno == EAGAIN, "dev0 should be full");

	// sbpipe1 không dùng chung trạng thái -> vẫn rỗng và đọc/ghi độc lập
	char ch = 0;
	errno = 0;
	CHECK(read(r1, &ch, 1) == -1 && errno == EAGAIN, "dev1 should be empty");

	const char *msg1 = "SBPIPE1_INDEPENDENT";
	char buf1[64] = {0};
	CHECK(write(w1, msg1, strlen(msg1)) == (ssize_t)strlen(msg1), "write dev1 failed");
	CHECK(read(r1, buf1, sizeof(buf1)) == (ssize_t)strlen(msg1), "read dev1 failed");
	CHECK(strcmp(buf1, msg1) == 0, "dev1 content mismatch");

	// Đọc lại sbpipe0 để xác nhận dữ liệu không bị ảnh hưởng bởi sbpipe1 
	ssize_t nr = read(r0, out0, g_capacity);
	CHECK(nr == (ssize_t)g_capacity, "read dev0 expected %zu, got %zd", g_capacity, nr);
	CHECK(memcmp(out0, fill, g_capacity) == 0, "dev0 data corrupted");

	free(fill);
	free(out0);
	close(w0);
	close(r0);
	close(w1);
	close(r1);
	return 0;
}

// TC-03: stream_open() -> lseek() trả về -ESPIPE
static int tc03_lseek_espipe(void)
{
	int fd0 = open(DEV0_PATH, O_RDWR);
	int fd1 = open(DEV1_PATH, O_RDWR);
	CHECK(fd0 >= 0 && fd1 >= 0, "open failed");

	errno = 0;
	CHECK(lseek(fd0, 0, SEEK_SET) == (off_t)-1 && errno == ESPIPE,
	      "lseek(dev0) expected ESPIPE, got errno=%d", errno);

	errno = 0;
	CHECK(lseek(fd1, 10, SEEK_CUR) == (off_t)-1 && errno == ESPIPE,
	      "lseek(dev1) expected ESPIPE, got errno=%d", errno);

	close(fd0);
	close(fd1);
	return 0;
}

// TC-04: read() có dữ liệu (FIFO, tối đa yêu cầu, xóa & quay vòng)
static int tc04_read_fifo_and_consume(void)
{
	drain_device(DEV0_PATH);

	int fd = open(DEV0_PATH, O_RDWR | O_NONBLOCK);
	CHECK(fd >= 0, "open failed");

	const char *s1 = "0123456789";
	const char *s2 = "ABCDEF";
	CHECK(write(fd, s1, 10) == 10, "write s1 failed");
	CHECK(write(fd, s2, 6) == 6, "write s2 failed");

	// Đọc từng phần theo đúng thứ tự byte cũ nhất trước 
	char buf[32] = {0};
	CHECK(read(fd, buf, 4) == 4, "partial read 1 failed");
	CHECK(memcmp(buf, "0123", 4) == 0, "FIFO order mismatch 1");

	memset(buf, 0, sizeof(buf));
	CHECK(read(fd, buf, 8) == 8, "partial read 2 failed");
	CHECK(memcmp(buf, "456789AB", 8) == 0, "FIFO order mismatch 2");

	// Yêu cầu nhiều hơn số byte còn lại (chỉ còn 4 byte "CDEF") 
	memset(buf, 0, sizeof(buf));
	CHECK(read(fd, buf, 20) == 4, "tail read failed");
	CHECK(memcmp(buf, "CDEF", 4) == 0, "FIFO order mismatch 3");

	// Các byte đã đọc phải bị xóa khỏi buffer -> buffer rỗng (EAGAIN) 
	errno = 0;
	CHECK(read(fd, buf, 1) == -1 && errno == EAGAIN, "buffer should be empty after read");

	// Kiểm tra tính đúng đắn khi con trỏ head/tail quay vòng qua chỉ số 0 
	uint8_t *chunk = malloc(g_capacity);
	uint8_t *rbuf = malloc(g_capacity);
	CHECK(chunk && rbuf, "malloc failed");
	for (size_t i = 0; i < g_capacity; i++)
		chunk[i] = (uint8_t)((i * 7 + 13) & 0xFF);

	size_t half = g_capacity / 2;
	CHECK(write(fd, chunk, half) == (ssize_t)half, "wrap setup write 1");
	CHECK(read(fd, rbuf, half) == (ssize_t)half, "wrap setup read 1");
	// Hiện tại head = tail = capacity/2 -> ghi đầy capacity byte sẽ chia 2 đoạn quay vòng
	CHECK(write(fd, chunk, g_capacity) == (ssize_t)g_capacity, "wrap write full");
	CHECK(read(fd, rbuf, g_capacity) == (ssize_t)g_capacity, "wrap read full");
	CHECK(memcmp(chunk, rbuf, g_capacity) == 0, "wrap-around data mismatch");

	free(chunk);
	free(rbuf);
	close(fd);
	return 0;
}

// TC-05: read() ngủ khi rỗng & còn writer, thức dậy khi có dữ liệu
struct delayed_writer_arg {
	int wfd;
	const char *msg;
	int delay_ms;
};

static void *delayed_writer_fn(void *arg)
{
	struct delayed_writer_arg *a = (struct delayed_writer_arg *)arg;
	usleep((useconds_t)a->delay_ms * 1000U);
	ssize_t n = write(a->wfd, a->msg, strlen(a->msg));
	(void)n;
	return NULL;
}

static int tc05_blocking_read(void)
{
	drain_device(DEV0_PATH);

	int rfd = open(DEV0_PATH, O_RDONLY);
	int wfd = open(DEV0_PATH, O_WRONLY);
	CHECK(rfd >= 0 && wfd >= 0, "open failed");

	struct delayed_writer_arg arg = {
		.wfd = wfd,
		.msg = "WAKE_UP_READER",
		.delay_ms = 200
	};
	pthread_t th;
	CHECK(pthread_create(&th, NULL, delayed_writer_fn, &arg) == 0, "pthread_create");

	double t0 = now_sec();
	char buf[64] = {0};
	ssize_t n = read(rfd, buf, sizeof(buf));
	double dt = now_sec() - t0;

	// Luôn join luồng và đóng fd trước khi kiểm tra để tránh rò rỉ tài nguyên
	pthread_join(th, NULL);
	close(wfd);
	close(rfd);

	CHECK(n == (ssize_t)strlen(arg.msg), "expected %zu bytes, got %zd", strlen(arg.msg), n);
	CHECK(strcmp(buf, arg.msg) == 0, "message mismatch");
	CHECK(dt >= 0.15, "read did not sleep (dt=%.3fs)", dt);
	return 0;
}

// TC-06: read() trả về 0 (EOF) khi rỗng & không còn writer 
static void *delayed_close_fn(void *arg)
{
	int wfd = *(int *)arg;
	usleep(150000);
	close(wfd);
	return NULL;
}

static int tc06_read_eof(void)
{
	drain_device(DEV0_PATH);

	// TH1: Mở chỉ đọc khi không có tiến trình ghi nào -> trả về 0 (EOF) ngay lập tức
	int rfd = open(DEV0_PATH, O_RDONLY);
	CHECK(rfd >= 0, "open O_RDONLY failed");
	char buf[16];
	ssize_t n1 = read(rfd, buf, sizeof(buf));
	close(rfd);
	CHECK(n1 == 0, "expected immediate EOF (0), got %zd", n1);

	// TH2: Reader đang ngủ, writer cuối cùng đóng -> thức dậy và trả về 0 (EOF) 
	rfd = open(DEV0_PATH, O_RDONLY);
	int wfd = open(DEV0_PATH, O_WRONLY);
	CHECK(rfd >= 0 && wfd >= 0, "open failed");

	pthread_t th;
	CHECK(pthread_create(&th, NULL, delayed_close_fn, &wfd) == 0, "pthread_create");

	double t0 = now_sec();
	ssize_t n2 = read(rfd, buf, sizeof(buf));
	double dt = now_sec() - t0;

	pthread_join(th, NULL);
	close(rfd);

	CHECK(n2 == 0, "expected EOF (0) after writer closed, got %zd", n2);
	CHECK(dt >= 0.10, "read returned too early (dt=%.3fs)", dt);
	return 0;
}

// TC-07: write() khi còn chỗ trống lưu nhiều nhất có thể 
static int tc07_write_partial_available(void)
{
	drain_device(DEV0_PATH);

	int fd = open(DEV0_PATH, O_RDWR | O_NONBLOCK);
	CHECK(fd >= 0, "open failed");

	size_t big_sz = g_capacity + 500;
	uint8_t *big = malloc(big_sz);
	CHECK(big != NULL, "malloc failed");
	memset(big, 'Z', big_sz);

	// Ghi vượt capacity khi buffer rỗng -> lưu đúng capacity byte
	ssize_t n = write(fd, big, big_sz);
	CHECK(n == (ssize_t)g_capacity, "expected %zu bytes stored, got %zd", g_capacity, n);

	// Đọc bớt `partial` byte (tương thích mọi capacity >= 64), sau đó ghi vượt mức còn trống
	size_t partial = (g_capacity >= 100) ? 100 : (g_capacity / 2);
	uint8_t tmp[100];
	CHECK(read(fd, tmp, partial) == (ssize_t)partial, "read %zu failed", partial);

	size_t req = partial + 150;
	n = write(fd, big, req);
	CHECK(n == (ssize_t)partial,
	      "expected %zu bytes stored into %zu free slots, got %zd", partial, partial, n);

	free(big);
	close(fd);
	drain_device(DEV0_PATH);
	return 0;
}

// TC-08: write() ngủ khi buffer đầy, thức dậy khi reader đọc 
struct delayed_reader_arg {
	int rfd;
	size_t bytes_to_read;
	int delay_ms;
};

static void *delayed_reader_fn(void *arg)
{
	struct delayed_reader_arg *a = (struct delayed_reader_arg *)arg;
	usleep((useconds_t)a->delay_ms * 1000U);
	uint8_t *tmp = malloc(a->bytes_to_read);
	if (tmp) {
		ssize_t n = read(a->rfd, tmp, a->bytes_to_read);
		(void)n;
		free(tmp);
	}
	return NULL;
}

static int tc08_blocking_write(void)
{
	drain_device(DEV0_PATH);

	int rfd = open(DEV0_PATH, O_RDONLY);
	int wfd = open(DEV0_PATH, O_WRONLY);
	CHECK(rfd >= 0 && wfd >= 0, "open failed");

	uint8_t *fill = malloc(g_capacity);
	CHECK(fill != NULL, "malloc failed");
	memset(fill, 0x55, g_capacity);
	CHECK(write(wfd, fill, g_capacity) == (ssize_t)g_capacity, "fill buffer failed");
	free(fill);

	struct delayed_reader_arg arg = {
		.rfd = rfd,
		.bytes_to_read = 64,
		.delay_ms = 200
	};
	pthread_t th;
	CHECK(pthread_create(&th, NULL, delayed_reader_fn, &arg) == 0, "pthread_create");

	double t0 = now_sec();
	char msg[32];
	memset(msg, 'W', sizeof(msg));
	ssize_t n = write(wfd, msg, sizeof(msg));
	double dt = now_sec() - t0;

	pthread_join(th, NULL);
	close(wfd);
	close(rfd);
	drain_device(DEV0_PATH);

	CHECK(n == (ssize_t)sizeof(msg), "blocking write expected %zu, got %zd", sizeof(msg), n);
	CHECK(dt >= 0.15, "write did not sleep when full (dt=%.3fs)", dt);
	return 0;
}

// TC-09: write() <= 64 byte nguyên tử, không bao giờ xen kẽ 
#define ATOMIC_WRITERS         4
#define ATOMIC_MSGS_PER_WRITER 500

struct atomic_writer_arg {
	int id;
	int wfd;
	int err;
	_Atomic int *stop;
};

static void *atomic_writer_fn(void *arg)
{
	struct atomic_writer_arg *a = (struct atomic_writer_arg *)arg;
	static const size_t lens[4] = {16, 32, 48, 64};

	uint8_t frame[64];
	for (int s = 0; s < ATOMIC_MSGS_PER_WRITER; s++) {
		if (atomic_load_explicit(a->stop, memory_order_relaxed))
			break;

		// Khung tự kiểm chứng: [0xA5][writer_id][len][seq][payload...][xor_checksum] 
		size_t flen = lens[(s + a->id) & 3];
		frame[0] = 0xA5;
		frame[1] = (uint8_t)a->id;
		frame[2] = (uint8_t)flen;
		frame[3] = (uint8_t)(s & 0xFF);
		uint8_t xsum = frame[0] ^ frame[1] ^ frame[2] ^ frame[3];
		for (size_t i = 4; i < flen - 1; i++) {
			frame[i] = (uint8_t)((a->id * 17 + s + i) & 0xFF);
			xsum ^= frame[i];
		}
		frame[flen - 1] = xsum;

		ssize_t n = write(a->wfd, frame, flen);
		if (n != (ssize_t)flen) {
			a->err = 2;
			break;
		}
	}

	close(a->wfd);
	return NULL;
}

static int tc09_atomic_write_64(void)
{
	drain_device(DEV0_PATH);

	// Kiểm tra ranh giới — chỉ còn 32 byte trống, ghi 64 byte phải ngủ chờ đủ 64 byte
	int rfd = open(DEV0_PATH, O_RDONLY);
	int wfd = open(DEV0_PATH, O_WRONLY);
	CHECK(rfd >= 0 && wfd >= 0, "open failed");

	size_t pre = g_capacity - 32;
	uint8_t *pad = malloc(pre);
	CHECK(pad != NULL, "malloc failed");
	memset(pad, 'P', pre);
	CHECK(write(wfd, pad, pre) == (ssize_t)pre, "pre-fill failed");
	free(pad);

	struct delayed_reader_arg rarg = { .rfd = rfd, .bytes_to_read = 64, .delay_ms = 150 };
	pthread_t rth;
	CHECK(pthread_create(&rth, NULL, delayed_reader_fn, &rarg) == 0, "pthread_create");

	uint8_t block64[64];
	memset(block64, 'Q', 64);
	double t0 = now_sec();
	ssize_t nw = write(wfd, block64, 64);
	double dt = now_sec() - t0;

	pthread_join(rth, NULL);
	close(wfd);
	close(rfd);
	drain_device(DEV0_PATH);

	CHECK(nw == 64, "atomic 64B write must write all 64B at once, got %zd", nw);
	CHECK(dt >= 0.10, "atomic 64B write should block when only 32B free");

	/*
	 * 4 writer ghi đồng thời các khung kích thước 16/32/48/64 byte.
	 * Mở sẵn toàn bộ wfd trước khi tạo luồng để reader không gặp EOF sớm trước khi writer chạy.
	 */
	rfd = open(DEV0_PATH, O_RDONLY);
	CHECK(rfd >= 0, "open rfd failed");

	_Atomic int stop_flag = 0;
	pthread_t wths[ATOMIC_WRITERS];
	struct atomic_writer_arg wargs[ATOMIC_WRITERS];
	int created = 0;

	for (int i = 0; i < ATOMIC_WRITERS; i++) {
		wargs[i].id = i;
		wargs[i].wfd = open(DEV0_PATH, O_WRONLY);
		wargs[i].err = 0;
		wargs[i].stop = &stop_flag;
		if (wargs[i].wfd < 0) {
			for (int j = 0; j < i; j++)
				close(wargs[j].wfd);
			close(rfd);
			CHECK(0, "open wfd %d failed", i);
		}
	}

	for (int i = 0; i < ATOMIC_WRITERS; i++) {
		if (pthread_create(&wths[i], NULL, atomic_writer_fn, &wargs[i]) != 0) {
			atomic_store(&stop_flag, 1);
			for (int j = i; j < ATOMIC_WRITERS; j++)
				close(wargs[j].wfd);
			break;
		}
		created++;
	}

	int fail = (created != ATOMIC_WRITERS);
	uint8_t stream[256];
	size_t have = 0;
	int total_ok = 0;
	int expected_total = ATOMIC_WRITERS * ATOMIC_MSGS_PER_WRITER;

	while (!fail && total_ok < expected_total) {
		if (have < 4) {
			ssize_t nr = read(rfd, stream + have, sizeof(stream) - have);
			if (nr <= 0) {
				fprintf(stderr, "    [FAIL] unexpected EOF/error at frame %d (nr=%zd)\n",
					total_ok, nr);
				fail = 1;
				break;
			}
			have += (size_t)nr;
			continue;
		}

		if (stream[0] != 0xA5) {
			fprintf(stderr, "    [FAIL] interleaving: bad magic 0x%02x at frame %d\n",
				stream[0], total_ok);
			fail = 1;
			break;
		}

		uint8_t wid = stream[1];
		size_t flen = stream[2];
		if (wid >= ATOMIC_WRITERS ||
		    (flen != 16 && flen != 32 && flen != 48 && flen != 64)) {
			fprintf(stderr, "    [FAIL] interleaving: bad header wid=%u flen=%zu\n",
				wid, flen);
			fail = 1;
			break;
		}

		while (have < flen) {
			ssize_t nr = read(rfd, stream + have, sizeof(stream) - have);
			if (nr <= 0) {
				fprintf(stderr, "    [FAIL] truncated stream at frame %d\n", total_ok);
				fail = 1;
				break;
			}
			have += (size_t)nr;
		}
		if (fail)
			break;

		uint8_t xsum = 0;
		for (size_t i = 0; i < flen - 1; i++)
			xsum ^= stream[i];
		if (xsum != stream[flen - 1]) {
			fprintf(stderr, "    [FAIL] checksum mismatch (interleaving) at frame %d\n",
				total_ok);
			fail = 1;
			break;
		}

		memmove(stream, stream + flen, have - flen);
		have -= flen;
		total_ok++;
	}

	// Nếu lỗi sớm, bật cờ dừng và xả pipe đến EOF để các luồng ghi đang chặn thoát an toàn
	if (fail) {
		atomic_store(&stop_flag, 1);
		while (read(rfd, stream, sizeof(stream)) > 0) {
		}
	}

	for (int i = 0; i < created; i++) {
		pthread_join(wths[i], NULL);
		if (wargs[i].err != 0) {
			fprintf(stderr, "    [FAIL] writer %d failed (err=%d)\n", i, wargs[i].err);
			fail = 1;
		}
	}
	close(rfd);
	drain_device(DEV0_PATH);

	return fail ? -1 : 0;
}

// TC-10: O_NONBLOCK trả về -EAGAIN khi lẽ ra phải ngủ
static int tc10_nonblock_eagain(void)
{
	drain_device(DEV0_PATH);

	int rfd = open(DEV0_PATH, O_RDONLY | O_NONBLOCK);
	int wfd = open(DEV0_PATH, O_WRONLY | O_NONBLOCK);
	CHECK(rfd >= 0 && wfd >= 0, "open O_NONBLOCK failed");

	// Buffer rỗng và vẫn còn writer -> read() không ngủ mà trả EAGAIN 
	char buf[64];
	errno = 0;
	CHECK(read(rfd, buf, 16) == -1 && errno == EAGAIN, "nonblock read expected EAGAIN");

	// Điền đến khi chỉ còn 32 byte trống -> write() 64 byte nguyên tử phải trả EAGAIN 
	uint8_t *fill = malloc(g_capacity);
	CHECK(fill != NULL, "malloc failed");
	memset(fill, 'N', g_capacity);
	CHECK(write(wfd, fill, g_capacity - 32) == (ssize_t)(g_capacity - 32), "prefill failed");

	errno = 0;
	CHECK(write(wfd, fill, 64) == -1 && errno == EAGAIN,
	      "nonblock atomic 64B write with 32B free expected EAGAIN");

	// Điền nốt 32 byte cho đầy hẳn -> write() 1 byte phải trả EAGAIN 
	CHECK(write(wfd, fill, 32) == 32, "fill last 32B failed");
	errno = 0;
	CHECK(write(wfd, fill, 1) == -1 && errno == EAGAIN,
	      "nonblock write on full buffer expected EAGAIN");

	free(fill);
	close(wfd);
	close(rfd);
	drain_device(DEV0_PATH);
	return 0;
}

// TC-11: Nhận signal khi đang ngủ -> trả -ERESTARTSYS (EINTR) 
static volatile sig_atomic_t g_got_sig = 0;

static void sigusr1_handler(int sig)
{
	(void)sig;
	g_got_sig = 1;
}

struct killer_arg {
	pthread_t target;
	int delay_ms;
};

static void *killer_fn(void *arg)
{
	struct killer_arg *a = (struct killer_arg *)arg;
	usleep((useconds_t)a->delay_ms * 1000U);
	pthread_kill(a->target, SIGUSR1);
	return NULL;
}

static int tc11_signal_interrupt(void)
{
	int ret = -1;
	int rfd = -1, wfd = -1;
	int sig_installed = 0;
	struct sigaction sa, old_sa;

	drain_device(DEV0_PATH);

	/*
	 * Trong nhân Linux, khi driver trả về -ERESTARTSYS:
	 *   - Nếu handler KHÔNG đặt SA_RESTART (sa_flags = 0), nhân chuyển thành -EINTR ở user-space.
	 *   - Nếu có SA_RESTART, nhân tự khởi động lại syscall.
	 * Do đó kiểm tra errno == EINTR với sa_flags = 0 chứng minh driver đã trả -ERESTARTSYS.
	 */
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = sigusr1_handler;
	sa.sa_flags = 0;
	if (sigaction(SIGUSR1, &sa, &old_sa) != 0) {
		fprintf(stderr, "    [FAIL] sigaction failed\n");
		goto cleanup;
	}
	sig_installed = 1;

	rfd = open(DEV0_PATH, O_RDONLY);
	wfd = open(DEV0_PATH, O_WRONLY);
	if (rfd < 0 || wfd < 0) {
		fprintf(stderr, "    [FAIL] open failed\n");
		goto cleanup;
	}

	// 1. Ngắt read() đang ngủ vì buffer rỗng 
	g_got_sig = 0;
	struct killer_arg karg = { .target = pthread_self(), .delay_ms = 150 };
	pthread_t kth;
	if (pthread_create(&kth, NULL, killer_fn, &karg) != 0) {
		fprintf(stderr, "    [FAIL] pthread_create failed\n");
		goto cleanup;
	}

	char buf[16];
	errno = 0;
	ssize_t n = read(rfd, buf, sizeof(buf));
	pthread_join(kth, NULL);
	if (!(n == -1 && errno == EINTR && g_got_sig == 1)) {
		fprintf(stderr, "    [FAIL] read() signal expected EINTR, got n=%zd errno=%d sig=%d\n",
			n, errno, (int)g_got_sig);
		goto cleanup;
	}

	// 2. Ngắt write() đang ngủ vì buffer đầy 
	uint8_t *fill = malloc(g_capacity);
	if (!fill) {
		fprintf(stderr, "    [FAIL] malloc failed\n");
		goto cleanup;
	}
	memset(fill, 'S', g_capacity);
	ssize_t fw = write(wfd, fill, g_capacity);
	free(fill);
	if (fw != (ssize_t)g_capacity) {
		fprintf(stderr, "    [FAIL] fill buffer failed (fw=%zd)\n", fw);
		goto cleanup;
	}

	g_got_sig = 0;
	if (pthread_create(&kth, NULL, killer_fn, &karg) != 0) {
		fprintf(stderr, "    [FAIL] pthread_create failed\n");
		goto cleanup;
	}
	errno = 0;
	n = write(wfd, "HELLO", 5);
	pthread_join(kth, NULL);
	if (!(n == -1 && errno == EINTR && g_got_sig == 1)) {
		fprintf(stderr, "    [FAIL] write() signal expected EINTR, got n=%zd errno=%d sig=%d\n",
			n, errno, (int)g_got_sig);
		goto cleanup;
	}

	ret = 0;

cleanup:
	if (sig_installed)
		sigaction(SIGUSR1, &old_sa, NULL);
	if (wfd >= 0)
		close(wfd);
	if (rfd >= 0)
		close(rfd);
	drain_device(DEV0_PATH);
	return ret;
}

// TC-12: Con trỏ user không hợp lệ -> -EFAULT, buffer không đổi
static int tc12_efault_unchanged(void)
{
	drain_device(DEV0_PATH);

	int fd = open(DEV0_PATH, O_RDWR | O_NONBLOCK);
	CHECK(fd >= 0, "open failed");

	const char *safe_msg = "UNCHANGED_BUFFER";
	size_t slen = strlen(safe_msg);
	CHECK(write(fd, safe_msg, slen) == (ssize_t)slen, "initial write failed");

	// Tạo 2 dạng con trỏ lỗi: vùng ánh xạ PROT_NONE và địa chỉ chưa ánh xạ 0x1 
	void *bad_mmap = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(bad_mmap != MAP_FAILED, "mmap PROT_NONE failed");
	// Dùng volatile để GCC -O2 -Werror không chặn hằng số địa chỉ 0x1 lúc biên dịch 
	volatile uintptr_t bad_addr = 0x1;
	void *bad_low = (void *)bad_addr;

	// write() với con trỏ lỗi -> -EFAULT 
	errno = 0;
	CHECK(write(fd, bad_low, 16) == -1 && errno == EFAULT, "write(0x1) expected EFAULT");
	errno = 0;
	CHECK(write(fd, bad_mmap, 16) == -1 && errno == EFAULT, "write(PROT_NONE) expected EFAULT");

	// read() với con trỏ lỗi -> -EFAULT 
	errno = 0;
	CHECK(read(fd, bad_low, slen) == -1 && errno == EFAULT, "read(0x1) expected EFAULT");
	errno = 0;
	CHECK(read(fd, bad_mmap, slen) == -1 && errno == EFAULT, "read(PROT_NONE) expected EFAULT");

	// Dữ liệu trong buffer phải còn nguyên vẹn hoàn toàn 
	char verify[64] = {0};
	CHECK(read(fd, verify, sizeof(verify)) == (ssize_t)slen, "buffer data was altered!");
	CHECK(memcmp(verify, safe_msg, slen) == 0, "buffer content corrupted after EFAULT");

	errno = 0;
	CHECK(read(fd, verify, 1) == -1 && errno == EAGAIN, "unexpected extra bytes in buffer");

	munmap(bad_mmap, 4096);
	close(fd);
	return 0;
}

// TC-13: poll() báo đúng trạng thái đọc/ghi & đánh thức đúng
static int tc13_poll_behavior(void)
{
	drain_device(DEV0_PATH);

	int rfd = open(DEV0_PATH, O_RDONLY | O_NONBLOCK);
	int wfd = open(DEV0_PATH, O_WRONLY | O_NONBLOCK);
	CHECK(rfd >= 0 && wfd >= 0, "open failed");

	struct pollfd pfds[2];

	// 1. Buffer rỗng: rfd chưa đọc được (!POLLIN), wfd ghi được (POLLOUT)
	pfds[0].fd = rfd;
	pfds[0].events = POLLIN;
	pfds[1].fd = wfd;
	pfds[1].events = POLLOUT;
	CHECK(poll(pfds, 2, 0) == 1, "poll empty expected 1 ready fd");
	CHECK(!(pfds[0].revents & POLLIN) && (pfds[1].revents & POLLOUT),
	      "empty: expected POLLOUT only (r=0x%x w=0x%x)", pfds[0].revents, pfds[1].revents);

	// 2. Buffer có dữ liệu (chưa đầy): cả POLLIN trên rfd và POLLOUT trên wfd 
	CHECK(write(wfd, "DATA", 4) == 4, "write DATA failed");
	CHECK(poll(pfds, 2, 0) == 2, "poll partial expected 2 ready fds");
	CHECK((pfds[0].revents & POLLIN) && (pfds[1].revents & POLLOUT),
	      "partial: expected POLLIN & POLLOUT (r=0x%x w=0x%x)",
	      pfds[0].revents, pfds[1].revents);

	// 3. Buffer đầy: chỉ POLLIN trên rfd, wfd không báo POLLOUT 
	size_t rem = g_capacity - 4;
	uint8_t *fill = malloc(rem);
	CHECK(fill != NULL, "malloc failed");
	memset(fill, 'F', rem);
	CHECK(write(wfd, fill, rem) == (ssize_t)rem, "fill failed");
	free(fill);

	CHECK(poll(pfds, 2, 0) == 1, "poll full expected 1 ready fd");
	CHECK((pfds[0].revents & POLLIN) && !(pfds[1].revents & POLLOUT),
	      "full: expected POLLIN only (r=0x%x w=0x%x)", pfds[0].revents, pfds[1].revents);

	// 4. poll() ngủ chờ POLLOUT khi đầy -> thức dậy khi reader đọc giải phóng chỗ 
	struct delayed_reader_arg rarg = { .rfd = rfd, .bytes_to_read = 16, .delay_ms = 150 };
	pthread_t th;
	CHECK(pthread_create(&th, NULL, delayed_reader_fn, &rarg) == 0, "pthread_create");

	struct pollfd pfd = { .fd = wfd, .events = POLLOUT };
	double t0 = now_sec();
	int pr = poll(&pfd, 1, 2000);
	double dt = now_sec() - t0;
	pthread_join(th, NULL);
	CHECK(pr == 1 && (pfd.revents & POLLOUT) && dt >= 0.10,
	      "blocking poll(POLLOUT) failed (pr=%d revents=0x%x dt=%.3f)", pr, pfd.revents, dt);

	// 5. Xả sạch -> poll() ngủ chờ POLLIN -> thức dậy khi writer ghi dữ liệu 
	drain_device(DEV0_PATH);
	struct delayed_writer_arg warg = { .wfd = wfd, .msg = "PING", .delay_ms = 150 };
	CHECK(pthread_create(&th, NULL, delayed_writer_fn, &warg) == 0, "pthread_create");

	pfd.fd = rfd;
	pfd.events = POLLIN;
	t0 = now_sec();
	pr = poll(&pfd, 1, 2000);
	dt = now_sec() - t0;
	pthread_join(th, NULL);
	CHECK(pr == 1 && (pfd.revents & POLLIN) && dt >= 0.10,
	      "blocking poll(POLLIN) failed (pr=%d revents=0x%x dt=%.3f)", pr, pfd.revents, dt);

	// 6. Đóng writer cuối cùng -> báo POLLHUP 
	drain_device(DEV0_PATH);
	close(wfd);
	pfd.fd = rfd;
	pfd.events = POLLIN;
	CHECK(poll(&pfd, 1, 0) == 1 && (pfd.revents & POLLHUP),
	      "no writers: expected POLLHUP, got 0x%x", pfd.revents);

	close(rfd);
	return 0;
}

// Main
struct test_entry {
	const char *id;
	const char *desc;
	int (*fn)(void);
};

int main(int argc, char **argv)
{
	if (argc >= 2)
		g_capacity = (size_t)strtoull(argv[1], NULL, 10);

	if (g_capacity < 64) {
		fprintf(stderr, "Error: capacity must be >= 64 (got %zu)\n", g_capacity);
		return 2;
	}

	struct test_entry tests[] = {
		{"TC-01", "Device nodes /dev/sbpipe0 & /dev/sbpipe1", tc01_device_nodes},
		{"TC-02", "Device independence & capacity parameter", tc02_independence_and_capacity},
		{"TC-03", "stream_open() -> lseek() returns ESPIPE", tc03_lseek_espipe},
		{"TC-04", "read() FIFO order, consume & wrap-around", tc04_read_fifo_and_consume},
		{"TC-05", "read() blocks on empty buffer until write", tc05_blocking_read},
		{"TC-06", "read() returns 0 (EOF) when no writers", tc06_read_eof},
		{"TC-07", "write() stores max available bytes", tc07_write_partial_available},
		{"TC-08", "write() blocks on full buffer until read", tc08_blocking_write},
		{"TC-09", "write() <= 64B atomic, never interleaved", tc09_atomic_write_64},
		{"TC-10", "O_NONBLOCK returns EAGAIN instead of sleep", tc10_nonblock_eagain},
		{"TC-11", "Signal interrupts sleeping read()/write()", tc11_signal_interrupt},
		{"TC-12", "Invalid user pointer -> EFAULT, unchanged", tc12_efault_unchanged},
		{"TC-13", "poll() reports POLLIN/POLLOUT/POLLHUP", tc13_poll_behavior},
	};

	size_t ntests = sizeof(tests) / sizeof(tests[0]);
	int failed = 0;

	printf("\nRunning sbpipe functional test suite (capacity=%zu)\n", g_capacity);
	printf("\n");

	for (size_t i = 0; i < ntests; i++) {
		printf("[RUN ] %-6s : %s\n", tests[i].id, tests[i].desc);
		fflush(stdout);
		if (tests[i].fn() == 0) {
			printf("[PASS] %-6s\n", tests[i].id);
		} else {
			printf("[FAIL] %-6s\n", tests[i].id);
			failed++;
		}
	}

	printf("\nSummary: %zu/%zu passed, %d failed\n", ntests - (size_t)failed, ntests, failed);
	return failed == 0 ? 0 : 1;
}