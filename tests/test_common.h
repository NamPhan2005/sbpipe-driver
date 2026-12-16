#ifndef _TEST_COMMON_H_
#define _TEST_COMMON_H_

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <time.h>

#define DEV0_PATH "/dev/sbpipe0"
#define DEV1_PATH "/dev/sbpipe1"

#define STRESS_MAGIC   0x53425050U // SBPP
#define STRESS_PKT_SZ  64U

struct stress_pkt {
	uint32_t magic;
	uint32_t writer_id;
	uint64_t seq;
	uint8_t  payload[44];
	uint32_t crc32;
};

_Static_assert(sizeof(struct stress_pkt) == STRESS_PKT_SZ,
	       "stress_pkt must be exactly 64 bytes");

static inline uint32_t crc32_compute(const void *data, size_t len)
{
	const uint8_t *p = (const uint8_t *)data;
	uint32_t crc = 0xFFFFFFFFU;

	for (size_t i = 0; i < len; i++) {
		crc ^= p[i];
		for (int b = 0; b < 8; b++) {
			if (crc & 1U)
				crc = (crc >> 1) ^ 0xEDB88320U;
			else
				crc >>= 1;
		}
	}
	return ~crc;
}

static inline double now_sec(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

#define CHECK(cond, fmt, ...)                                                  \
	do {                                                                   \
		if (!(cond)) {                                                 \
			fprintf(stderr, "    [FAIL] %s:%d: " fmt "\n",         \
				__FILE__, __LINE__, ##__VA_ARGS__);            \
			return -1;                                             \
		}                                                              \
	} while (0)

#endif // _TEST_COMMON_H_ 
