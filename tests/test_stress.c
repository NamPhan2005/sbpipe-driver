#define _GNU_SOURCE
#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include "test_common.h"

#define MAX_WORKERS    16
#define CHUNK_BYTES    (1U << 20)            // 1 MB mỗi chunk = 4,194,304 gói (2 bit/gói) 
#define PKTS_PER_CHUNK (CHUNK_BYTES * 4ULL)
#define MAX_CHUNKS     256                   // Tối đa > 1 tỷ gói mỗi writer (~256 MB worst-case) 

/*
 * Bảng trạng thái 2 bit cho từng số thứ tự seq của một writer (cấp phát lười theo chunk 1 MB:
 *   00 (0): chưa được đọc (nếu vẫn là 0 khi kết thúc -> mất gói)
 *   01 (1): đã được đọc đúng 1 lần (hợp lệ)
 *   10 (2): bị đọc trùng lặp (>= 2 lần)
 */
struct seq_tracker {
	pthread_mutex_t lock;
	uint8_t *chunks[MAX_CHUNKS];
	uint64_t duplicate_cnt;
	uint64_t out_of_range_cnt;
	uint64_t marked_cnt;
	uint64_t max_seq_seen;
};

static struct seq_tracker g_trackers[MAX_WORKERS];
static _Atomic int g_stop_writers = 0;

static int g_num_writers = 4;
static int g_num_readers = 4;
static int g_duration_sec = 60;
static const char *g_dev_path = DEV0_PATH;

struct writer_ctx {
	int id;
	int fd;
	uint64_t pkts_written;
	uint64_t partial_write_errs;
	uint64_t syscall_errs;
};

struct reader_ctx {
	int id;
	int fd;
	uint64_t pkts_read;
	uint64_t partial_read_errs;
	uint64_t corrupt_errs;
	uint64_t syscall_errs;
};

static void tracker_init(struct seq_tracker *t)
{
	pthread_mutex_init(&t->lock, NULL);
	memset(t->chunks, 0, sizeof(t->chunks));
	t->duplicate_cnt = 0;
	t->out_of_range_cnt = 0;
	t->marked_cnt = 0;
	t->max_seq_seen = 0;
}

static void tracker_destroy(struct seq_tracker *t)
{
	for (int i = 0; i < MAX_CHUNKS; i++) {
		free(t->chunks[i]);
		t->chunks[i] = NULL;
	}
	pthread_mutex_destroy(&t->lock);
}

// Đánh dấu gói tin có số thứ tự `seq` của một writer đã được reader đọc 
static void tracker_mark(struct seq_tracker *t, uint64_t seq)
{
	uint64_t cidx = seq / PKTS_PER_CHUNK;
	uint64_t off  = seq % PKTS_PER_CHUNK;

	pthread_mutex_lock(&t->lock);
	if (cidx >= MAX_CHUNKS) {
		t->out_of_range_cnt++;
		pthread_mutex_unlock(&t->lock);
		return;
	}
	if (!t->chunks[cidx]) {
		t->chunks[cidx] = calloc(1, CHUNK_BYTES);
		if (!t->chunks[cidx]) {
			fprintf(stderr, "FATAL: out of memory in stress tracker\n");
			exit(2);
		}
	}

	size_t byte_idx = (size_t)(off >> 2);
	unsigned int shift = (unsigned int)((off & 3ULL) * 2U);
	uint8_t state = (t->chunks[cidx][byte_idx] >> shift) & 0x3U;

	if (state == 0U) {
		t->chunks[cidx][byte_idx] |= (uint8_t)(1U << shift);
	} else {
		t->chunks[cidx][byte_idx] =
			(uint8_t)((t->chunks[cidx][byte_idx] & ~(0x3U << shift)) | (2U << shift));
		t->duplicate_cnt++;
	}

	if (t->marked_cnt == 0 || seq > t->max_seq_seen)
		t->max_seq_seen = seq;
	t->marked_cnt++;

	pthread_mutex_unlock(&t->lock);
}

// Đọc trạng thái 2 bit của gói tin `seq` (gọi sau khi mọi luồng đã join nên không cần lock)
static uint8_t tracker_get(const struct seq_tracker *t, uint64_t seq)
{
	uint64_t cidx = seq / PKTS_PER_CHUNK;
	uint64_t off  = seq % PKTS_PER_CHUNK;

	if (cidx >= MAX_CHUNKS || !t->chunks[cidx])
		return 0;
	size_t byte_idx = (size_t)(off >> 2);
	unsigned int shift = (unsigned int)((off & 3ULL) * 2U);
	return (t->chunks[cidx][byte_idx] >> shift) & 0x3U;
}

/*
 * Luồng ghi liên tục tạo và ghi các gói 64 byte tự kiểm chứng:
 *   [magic][writer_id][seq][payload 44B][crc32]
 * Do sizeof(struct stress_pkt) == 64 <= 64 byte, đặc tả đảm bảo mỗi lệnh write()
 * phải được lưu toàn bộ một lần và không bao giờ xen kẽ với luồng ghi khác.
 */
static void *writer_thread(void *arg)
{
	struct writer_ctx *ctx = (struct writer_ctx *)arg;
	struct stress_pkt pkt;
	uint64_t seq = 0;

	memset(&pkt, 0, sizeof(pkt));

	while (!atomic_load_explicit(&g_stop_writers, memory_order_acquire)) {
		pkt.magic = STRESS_MAGIC;
		pkt.writer_id = (uint32_t)ctx->id;
		pkt.seq = seq;
		for (size_t i = 0; i < sizeof(pkt.payload); i++)
			pkt.payload[i] = (uint8_t)((ctx->id * 31ULL + seq + i) & 0xFFU);
		pkt.crc32 = crc32_compute(&pkt, offsetof(struct stress_pkt, crc32));

		ssize_t n;
		do {
			n = write(ctx->fd, &pkt, sizeof(pkt));
		} while (n == -1 && errno == EINTR);

		if (n < 0) {
			ctx->syscall_errs++;
			break;
		}
		if ((size_t)n != sizeof(pkt)) {
			ctx->partial_write_errs++;
			break;
		}

		seq++;
		ctx->pkts_written = seq;
	}

	close(ctx->fd);
	return NULL;
}

/*
 * Luồng đọc liên tục lấy từng khối 64 byte cho đến khi gặp EOF (0).
 * Vì buffer ban đầu rỗng, mọi lần ghi đúng 64 byte và mọi lần đọc yêu cầu đúng 64 byte,
 * số byte trong ring buffer luôn là bội của 64; mọi lần đọc thiếu (< 64 byte) đều là lỗi.
 */
static void *reader_thread(void *arg)
{
	struct reader_ctx *ctx = (struct reader_ctx *)arg;
	struct stress_pkt pkt;

	for (;;) {
		ssize_t n;
		do {
			n = read(ctx->fd, &pkt, sizeof(pkt));
		} while (n == -1 && errno == EINTR);

		if (n == 0)
			break; // EOF: tất cả luồng ghi đã đóng và buffer đã xả sạch 

		if (n < 0) {
			ctx->syscall_errs++;
			break;
		}
		if ((size_t)n != sizeof(pkt)) {
			ctx->partial_read_errs++;
			continue;
		}

		ctx->pkts_read++;

		// Kiểm tra toàn vẹn gói tin: magic, writer_id, CRC32 và từng byte payload 
		if (pkt.magic != STRESS_MAGIC || pkt.writer_id >= (uint32_t)g_num_writers) {
			ctx->corrupt_errs++;
			continue;
		}
		uint32_t expected_crc = crc32_compute(&pkt, offsetof(struct stress_pkt, crc32));
		if (pkt.crc32 != expected_crc) {
			ctx->corrupt_errs++;
			continue;
		}

		int payload_bad = 0;
		for (size_t i = 0; i < sizeof(pkt.payload); i++) {
			uint8_t exp = (uint8_t)((pkt.writer_id * 31ULL + pkt.seq + i) & 0xFFU);
			if (pkt.payload[i] != exp) {
				payload_bad = 1;
				break;
			}
		}
		if (payload_bad) {
			ctx->corrupt_errs++;
			continue;
		}

		tracker_mark(&g_trackers[pkt.writer_id], pkt.seq);
	}

	close(ctx->fd);
	return NULL;
}

int main(int argc, char **argv)
{
	if (argc >= 2)
		g_duration_sec = atoi(argv[1]);
	if (argc >= 3)
		g_num_writers = atoi(argv[2]);
	if (argc >= 4)
		g_num_readers = atoi(argv[3]);
	if (argc >= 5)
		g_dev_path = argv[4];

	if (g_num_writers < 1 || g_num_writers > MAX_WORKERS ||
	    g_num_readers < 1 || g_num_readers > MAX_WORKERS ||
	    g_duration_sec < 1) {
		fprintf(stderr, "Usage: %s [duration_sec] [writers] [readers] [dev_path]\n",
			argv[0]);
		return 2;
	}

	// Xả sạch dữ liệu còn sót trong thiết bị trước khi bắt đầu stress test 
	int dfd = open(g_dev_path, O_RDONLY | O_NONBLOCK);
	if (dfd >= 0) {
		char tmp[256];
		while (read(dfd, tmp, sizeof(tmp)) > 0) {
		}
		close(dfd);
	}

	printf("\nTC-15 Stress Test: %d writers + %d readers, duration=%ds, dev=%s\n", g_num_writers, g_num_readers, g_duration_sec, g_dev_path);
	printf("\n");
	fflush(stdout);

	struct writer_ctx wctx[MAX_WORKERS];
	struct reader_ctx rctx[MAX_WORKERS];
	pthread_t wth[MAX_WORKERS], rth[MAX_WORKERS];

	memset(wctx, 0, sizeof(wctx));
	memset(rctx, 0, sizeof(rctx));

	/*
	 * Mở toàn bộ writer fd TRƯỚC khi khởi chạy các reader:
	 * đảm bảo bộ đếm dev->writers > 0 ngay từ đầu để reader không bao giờ gặp EOF sớm.
	 */
	for (int i = 0; i < g_num_writers; i++) {
		tracker_init(&g_trackers[i]);
		wctx[i].id = i;
		wctx[i].fd = open(g_dev_path, O_WRONLY);
		if (wctx[i].fd < 0) {
			perror("open writer");
			return 1;
		}
	}
	for (int i = 0; i < g_num_readers; i++) {
		rctx[i].id = i;
		rctx[i].fd = open(g_dev_path, O_RDONLY);
		if (rctx[i].fd < 0) {
			perror("open reader");
			return 1;
		}
	}

	double t_start = now_sec();

	for (int i = 0; i < g_num_readers; i++) {
		if (pthread_create(&rth[i], NULL, reader_thread, &rctx[i]) != 0) {
			perror("pthread_create reader");
			return 1;
		}
	}
	for (int i = 0; i < g_num_writers; i++) {
		if (pthread_create(&wth[i], NULL, writer_thread, &wctx[i]) != 0) {
			perror("pthread_create writer");
			return 1;
		}
	}

	// Đếm đủ thời gian chạy (tự ngủ tiếp nếu bị tín hiệu ngắt) và in tiến độ mỗi 10 giây 
	int elapsed = 0;
	while (elapsed < g_duration_sec) {
		int step = (g_duration_sec - elapsed >= 10) ? 10 : (g_duration_sec - elapsed);
		unsigned int rem = (unsigned int)step;
		while (rem > 0)
			rem = sleep(rem);
		elapsed += step;
		printf("  [INFO] Progress: %d/%ds ...\n", elapsed, g_duration_sec);
		fflush(stdout);
	}

	// Phát tín hiệu dừng cho toàn bộ writer; khi tất cả writer đóng fd, reader sẽ nhận EOF
	atomic_store_explicit(&g_stop_writers, 1, memory_order_release);

	for (int i = 0; i < g_num_writers; i++)
		pthread_join(wth[i], NULL);
	for (int i = 0; i < g_num_readers; i++)
		pthread_join(rth[i], NULL);

	double total_time = now_sec() - t_start;
	if (total_time <= 0.0)
		total_time = 1e-9;

	// Tổng hợp và đối chiếu: kiểm tra từng gói [0 .. pkts_written - 1] của mọi writer 
	uint64_t total_written = 0, total_read = 0;
	uint64_t partial_w = 0, partial_r = 0, corrupt = 0, sys_errs = 0;
	uint64_t lost = 0, dup = 0, oor = 0;
	int all_writers_active = 1;

	for (int i = 0; i < g_num_writers; i++) {
		if (wctx[i].pkts_written == 0)
			all_writers_active = 0;

		total_written += wctx[i].pkts_written;
		partial_w += wctx[i].partial_write_errs;
		sys_errs += wctx[i].syscall_errs;
		dup += g_trackers[i].duplicate_cnt;
		oor += g_trackers[i].out_of_range_cnt;

		// Phát hiện gói có seq vượt quá số gói writer thực sự đã ghi 
		if (g_trackers[i].marked_cnt > 0 &&
		    g_trackers[i].max_seq_seen >= wctx[i].pkts_written)
			oor++;

		for (uint64_t s = 0; s < wctx[i].pkts_written; s++) {
			if (tracker_get(&g_trackers[i], s) == 0)
				lost++;
		}
		tracker_destroy(&g_trackers[i]);
	}

	for (int i = 0; i < g_num_readers; i++) {
		total_read += rctx[i].pkts_read;
		partial_r += rctx[i].partial_read_errs;
		corrupt += rctx[i].corrupt_errs;
		sys_errs += rctx[i].syscall_errs;
	}

	double total_mb = ((double)total_written * STRESS_PKT_SZ) / (1024.0 * 1024.0);
	printf("\n");
	printf("Elapsed time       : %.2f s\n", total_time);
	printf("Packets written    : %llu (%.2f MB, %.2f MB/s)\n", (unsigned long long)total_written, total_mb, total_mb / total_time);
	printf("Packets read       : %llu\n", (unsigned long long)total_read);
	printf("Lost packets       : %llu\n", (unsigned long long)lost);
	printf("Duplicate packets  : %llu\n", (unsigned long long)dup);
	printf("Corrupt/interleave : %llu\n", (unsigned long long)corrupt);
	printf("Partial writes/rds : %llu / %llu\n", (unsigned long long)partial_w, (unsigned long long)partial_r);
	printf("Out-of-range/sysc  : %llu / %llu\n", (unsigned long long)oor, (unsigned long long)sys_errs);
	printf("\n");

	int pass = (all_writers_active &&
		    total_written > 0 &&
		    total_written == total_read &&
		    lost == 0 && dup == 0 && corrupt == 0 &&
		    partial_w == 0 && partial_r == 0 &&
		    oor == 0 && sys_errs == 0);

	if (pass) {
		printf("[PASS] TC-15  : Every single byte was read exactly once!\n");
		return 0;
	} else {
		printf("[FAIL] TC-15  : Concurrency / data integrity violation detected!\n");
		return 1;
	}
}