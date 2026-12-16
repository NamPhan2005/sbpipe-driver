#ifndef _SBPIPE_H_
#define _SBPIPE_H_

#include <linux/cdev.h>
#include <linux/mutex.h>
#include <linux/wait.h>
#include <linux/types.h>

#define SBPIPE_NAME        "sbpipe"
#define SBPIPE_NUM_DEVS    2
#define SBPIPE_DEFAULT_CAP 4096U
#define SBPIPE_ATOMIC_SIZE 64U

/*
 * Bất biến của ring buffer khi đang giữ dev->lock:
 *   1. 0 <= count <= capacity
 *   2. 0 <= head < capacity, 0 <= tail < capacity
 *   3. head == (tail + count) % capacity
 *   4. free_space == capacity - count
 */
struct sbpipe_dev {
	unsigned char *buf;          // Vùng nhớ ring buffer
	size_t capacity;             // Dung lượng tối đa (byte)
	size_t head;                 // Vị trí ghi tiếp theo
	size_t tail;                 // Vị trí đọc tiếp theo
	size_t count;                // Số byte dữ liệu hiện có trong buffer
	unsigned int readers;        // Số fd đang mở đọc 
	unsigned int writers;        // Số fd đang mở ghi 
	struct mutex lock;           // Mutex bảo vệ trạng thái riêng của thiết bị 
	wait_queue_head_t read_wq;   // Wait queue cho reader & poll(POLLIN) 
	wait_queue_head_t write_wq;  // Wait queue cho writer & poll(POLLOUT) 
	struct cdev cdev;            // Character device 
	int minor;                   // Minor number (0 hoặc 1) 
};

#endif /* _SBPIPE_H_ */