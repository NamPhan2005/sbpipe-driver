#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/mm.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <linux/poll.h>
#include <linux/mutex.h>
#include <linux/version.h>
#include "sbpipe.h"

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Phan Dinh Phuong Nam");
MODULE_DESCRIPTION("sbpipe: thread-safe pipe-like character device driver");
MODULE_VERSION("1.0");

/* Tham số module: dung lượng ring buffer (byte) cho mỗi thiết bị độc lập */
static unsigned int capacity = SBPIPE_DEFAULT_CAP;
module_param(capacity, uint, 0444);
MODULE_PARM_DESC(capacity, "Ring buffer capacity in bytes (default: 4096, min: 64)");

static dev_t sbpipe_devt;
static struct class *sbpipe_class;
static struct sbpipe_dev sbpipe_devs[SBPIPE_NUM_DEVS];

/*
 * Chế độ biên dịch cố ý bỏ lock (-DSBPIPE_BUG_NOLOCK) phục vụ kiểm thử:
 * chỉ bỏ mutex trên đường dữ liệu read()/write() để tái hiện race condition
 * và vẫn giữ khóa ở open()/release() để không làm treo hệ thống khi demo.
 */
#ifdef SBPIPE_BUG_NOLOCK
static inline int sbpipe_io_lock_interruptible(struct sbpipe_dev *dev)
{
	(void)dev;
	return 0;
}

static inline void sbpipe_io_unlock(struct sbpipe_dev *dev)
{
	(void)dev;
}
#else
static inline int sbpipe_io_lock_interruptible(struct sbpipe_dev *dev)
{
	return mutex_lock_interruptible(&dev->lock);
}

static inline void sbpipe_io_unlock(struct sbpipe_dev *dev)
{
	mutex_unlock(&dev->lock);
}
#endif

/*
 * Tính số byte còn trống trong ring buffer an toàn trước unsigned underflow.
 * Có thể gọi ngoài lock trong biểu thức điều kiện của wait_event_interruptible().
 */
static inline size_t sbpipe_free_space(const struct sbpipe_dev *dev)
{
	size_t count = READ_ONCE(dev->count);

	return (count < dev->capacity) ? (dev->capacity - count) : 0;
}

// Cấp quyền 0666 cho /dev/sbpipe0 và /dev/sbpipe1 khi udev/mdev tạo node 
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 2, 0)
static char *sbpipe_devnode(const struct device *dev, umode_t *mode)
#else
static char *sbpipe_devnode(struct device *dev, umode_t *mode)
#endif
{
	(void)dev;
	if (mode)
		*mode = 0666;
	return NULL;
}

static int sbpipe_open(struct inode *inode, struct file *filp)
{
	struct sbpipe_dev *dev;
	int ret;

	/*
	 * Gọi stream_open() trước khi tăng bộ đếm để tránh rò rỉ readers/writers
	 * nếu open thất bại. stream_open() xóa cờ FMODE_LSEEK nên lseek() tự trả -ESPIPE
	 */
	ret = stream_open(inode, filp);
	if (ret)
		return ret;

	dev = container_of(inode->i_cdev, struct sbpipe_dev, cdev);
	filp->private_data = dev;

	mutex_lock(&dev->lock);
	if (filp->f_mode & FMODE_READ)
		dev->readers++;
	if (filp->f_mode & FMODE_WRITE)
		WRITE_ONCE(dev->writers, dev->writers + 1);
	mutex_unlock(&dev->lock);

	return 0;
}

static int sbpipe_release(struct inode *inode, struct file *filp)
{
	struct sbpipe_dev *dev = filp->private_data;
	bool wake_readers = false;

	(void)inode;

	mutex_lock(&dev->lock);
	if (filp->f_mode & FMODE_READ) {
		if (dev->readers > 0)
			dev->readers--;
	}
	if (filp->f_mode & FMODE_WRITE) {
		if (dev->writers > 0)
			WRITE_ONCE(dev->writers, dev->writers - 1);
		// Writer cuối cùng đã đóng -> đánh thức reader đang ngủ để nhận EOF
		if (dev->writers == 0)
			wake_readers = true;
	}
	mutex_unlock(&dev->lock);

	if (wake_readers) {
		smp_mb(); // Đảm bảo cập nhật writers=0 nhìn thấy trước khi wake_up
		wake_up_interruptible(&dev->read_wq);
	}

	return 0;
}

static ssize_t sbpipe_read(struct file *filp, char __user *ubuf,
			   size_t len, loff_t *ppos)
{
	struct sbpipe_dev *dev = filp->private_data;
	size_t count, to_read, tail;
	size_t first_chunk, second_chunk;

	(void)ppos;

	if (len == 0)
		return 0;

	// Dùng mutex vì copy_to_user() có thể gây page fault
	if (sbpipe_io_lock_interruptible(dev))
		return -ERESTARTSYS;

	/*
	 * Luôn kiểm tra lại điều kiện trong vòng while sau khi thức dậy,
	 * vì nhiều reader có thể cùng thức dậy và reader khác lấy hết dữ liệu trước.
	 */
	while (READ_ONCE(dev->count) == 0) {
		// Kiểm tra EOF trước O_NONBLOCK theo đúng ngữ nghĩa POSIX pipe 
		if (READ_ONCE(dev->writers) == 0) {
			sbpipe_io_unlock(dev);
			return 0; // EOF: buffer rỗng và không còn tiến trình ghi
		}
		if (filp->f_flags & O_NONBLOCK) {
			sbpipe_io_unlock(dev);
			return -EAGAIN;
		}

		// Nhả mutex trước khi ngủ để writer có thể lấy lock, ghi dữ liệu và đánh thức 
		sbpipe_io_unlock(dev);

		if (wait_event_interruptible(dev->read_wq,
					     READ_ONCE(dev->count) > 0 ||
					     READ_ONCE(dev->writers) == 0))
			return -ERESTARTSYS;

		if (sbpipe_io_lock_interruptible(dev))
			return -ERESTARTSYS;
	}

	count = READ_ONCE(dev->count);
#ifdef SBPIPE_BUG_NOLOCK
	if (count > dev->capacity)
		count = dev->capacity;
#endif
	to_read = min(len, count);
	tail = READ_ONCE(dev->tail);
#ifdef SBPIPE_BUG_NOLOCK
	tail %= dev->capacity;
#endif

	// Xử lý quay vòng của ring buffer 
	first_chunk = min(to_read, dev->capacity - tail);
	second_chunk = to_read - first_chunk;

	/*
	 * Chỉ cập nhật tail và count sau khi copy_to_user() thành công hoàn toàn:
	 * nếu con trỏ user không hợp lệ -> trả -EFAULT và trạng thái buffer giữ nguyên.
	 */
	if (copy_to_user(ubuf, dev->buf + tail, first_chunk)) {
		sbpipe_io_unlock(dev);
		return -EFAULT;
	}
	if (second_chunk > 0 &&
	    copy_to_user(ubuf + first_chunk, dev->buf, second_chunk)) {
		sbpipe_io_unlock(dev);
		return -EFAULT;
	}

	WRITE_ONCE(dev->tail, (tail + to_read) % dev->capacity);
#ifdef SBPIPE_BUG_NOLOCK
	{
		size_t cur_count = READ_ONCE(dev->count);

		WRITE_ONCE(dev->count, (cur_count > to_read) ? (cur_count - to_read) : 0);
	}
#else
	WRITE_ONCE(dev->count, dev->count - to_read);
#endif

	sbpipe_io_unlock(dev);

	// Đánh thức writer sau khi đã nhả mutex để tránh tranh chấp lock và lost wakeup 
	smp_mb();
	wake_up_interruptible(&dev->write_wq);

	return (ssize_t)to_read;
}

static ssize_t sbpipe_write(struct file *filp, const char __user *ubuf,
			    size_t len, loff_t *ppos)
{
	struct sbpipe_dev *dev = filp->private_data;
	size_t need, free_space, to_write, head;
	size_t first_chunk, second_chunk;

	(void)ppos;

	if (len == 0)
		return 0;

	/*
	 * Ghi <= 64 byte phải lưu toàn bộ một lần nên yêu cầu đủ chỗ trống cho toàn bộ len byte.
	 * Ghi > 64 byte chỉ cần ít nhất 1 byte trống để lưu nhiều nhất có thể.
	 */
	need = (len <= SBPIPE_ATOMIC_SIZE) ? len : 1;

	if (sbpipe_io_lock_interruptible(dev))
		return -ERESTARTSYS;

	while (sbpipe_free_space(dev) < need) {
		if (filp->f_flags & O_NONBLOCK) {
			sbpipe_io_unlock(dev);
			return -EAGAIN;
		}

		// Nhả mutex trước khi ngủ để reader có thể đọc giải phóng chỗ trống
		sbpipe_io_unlock(dev);

		if (wait_event_interruptible(dev->write_wq,
					     sbpipe_free_space(dev) >= need))
			return -ERESTARTSYS;

		if (sbpipe_io_lock_interruptible(dev))
			return -ERESTARTSYS;
	}

	free_space = sbpipe_free_space(dev);
	to_write = min(len, free_space);
#ifdef SBPIPE_BUG_NOLOCK
	if (to_write == 0) {
		sbpipe_io_unlock(dev);
		return -EAGAIN;
	}
#endif
	head = READ_ONCE(dev->head);
#ifdef SBPIPE_BUG_NOLOCK
	head %= dev->capacity;
#endif

	first_chunk = min(to_write, dev->capacity - head);
	second_chunk = to_write - first_chunk;

	/*
	 * Ghi vào vùng trống bắt đầu từ head; chỉ cập nhật head/count sau khi
	 * copy_from_user() thành công toàn bộ để đảm bảo -EFAULT không làm thay đổi buffer.
	 */
	if (copy_from_user(dev->buf + head, ubuf, first_chunk)) {
		sbpipe_io_unlock(dev);
		return -EFAULT;
	}
	if (second_chunk > 0 &&
	    copy_from_user(dev->buf, ubuf + first_chunk, second_chunk)) {
		sbpipe_io_unlock(dev);
		return -EFAULT;
	}

	WRITE_ONCE(dev->head, (head + to_write) % dev->capacity);
#ifdef SBPIPE_BUG_NOLOCK
	{
		size_t next_count = READ_ONCE(dev->count) + to_write;

		WRITE_ONCE(dev->count, min(next_count, dev->capacity));
	}
#else
	WRITE_ONCE(dev->count, dev->count + to_write);
#endif

	sbpipe_io_unlock(dev);

	smp_mb();
	wake_up_interruptible(&dev->read_wq);

	return (ssize_t)to_write;
}

static __poll_t sbpipe_poll(struct file *filp, poll_table *wait)
{
	struct sbpipe_dev *dev = filp->private_data;
	__poll_t mask = 0;

	/*
	 * Đăng ký vào cả hai wait queue TRƯỚC khi lấy mutex và đọc trạng thái:
	 * vừa tránh lồng khóa với tầng poll/epoll, vừa tránh bỏ sót sự kiện đánh thức.
	 */
	poll_wait(filp, &dev->read_wq, wait);
	poll_wait(filp, &dev->write_wq, wait);

	mutex_lock(&dev->lock);
	if (dev->count > 0)
		mask |= EPOLLIN | EPOLLRDNORM;
	if (dev->writers == 0)
		mask |= EPOLLHUP;
	if (dev->count < dev->capacity)
		mask |= EPOLLOUT | EPOLLWRNORM;
	mutex_unlock(&dev->lock);

	return mask;
}

static const struct file_operations sbpipe_fops = {
	.owner   = THIS_MODULE,
	.open    = sbpipe_open,
	.release = sbpipe_release,
	.read    = sbpipe_read,
	.write   = sbpipe_write,
	.poll    = sbpipe_poll,
};

static int __init sbpipe_init(void)
{
	int ret, i;
	struct device *dev_node;

	/*
	 * Bắt buộc capacity >= 64 byte vì đặc tả yêu cầu write() tối đa 64 byte
	 * phải ghi toàn bộ một lần; nếu nhỏ hơn 64 byte, write(64) sẽ chờ vô hạn.
	 */
	if (capacity < SBPIPE_ATOMIC_SIZE) {
		pr_err("%s: invalid capacity %u (must be >= %u)\n",
		       SBPIPE_NAME, capacity, SBPIPE_ATOMIC_SIZE);
		return -EINVAL;
	}

	ret = alloc_chrdev_region(&sbpipe_devt, 0, SBPIPE_NUM_DEVS, SBPIPE_NAME);
	if (ret < 0) {
		pr_err("%s: alloc_chrdev_region failed (%d)\n", SBPIPE_NAME, ret);
		return ret;
	}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
	sbpipe_class = class_create(SBPIPE_NAME);
#else
	sbpipe_class = class_create(THIS_MODULE, SBPIPE_NAME);
#endif
	if (IS_ERR(sbpipe_class)) {
		ret = PTR_ERR(sbpipe_class);
		pr_err("%s: class_create failed (%d)\n", SBPIPE_NAME, ret);
		goto err_chrdev;
	}
	sbpipe_class->devnode = sbpipe_devnode;

	for (i = 0; i < SBPIPE_NUM_DEVS; i++) {
		struct sbpipe_dev *dev = &sbpipe_devs[i];
		dev_t curr_devt = MKDEV(MAJOR(sbpipe_devt), i);

		memset(dev, 0, sizeof(*dev));
		dev->capacity = capacity;
		dev->minor = i;

		// Dùng kvmalloc để cấp phát ổn định cả khi capacity lớn hơn nhiều page 
		dev->buf = kvmalloc(capacity, GFP_KERNEL);
		if (!dev->buf) {
			ret = -ENOMEM;
			goto err_devs;
		}

		mutex_init(&dev->lock);
		init_waitqueue_head(&dev->read_wq);
		init_waitqueue_head(&dev->write_wq);

		// Khởi tạo toàn bộ dữ liệu thiết bị xong mới gọi cdev_add() để công khai thiết bị
		cdev_init(&dev->cdev, &sbpipe_fops);
		dev->cdev.owner = THIS_MODULE;

		ret = cdev_add(&dev->cdev, curr_devt, 1);
		if (ret < 0) {
			mutex_destroy(&dev->lock);
			kvfree(dev->buf);
			goto err_devs;
		}

		dev_node = device_create(sbpipe_class, NULL, curr_devt, NULL,
					 "%s%d", SBPIPE_NAME, i);
		if (IS_ERR(dev_node)) {
			ret = PTR_ERR(dev_node);
			cdev_del(&dev->cdev);
			mutex_destroy(&dev->lock);
			kvfree(dev->buf);
			goto err_devs;
		}
	}

#ifdef SBPIPE_BUG_NOLOCK
	pr_info("%s: loaded in INTENTIONAL BUG MODE (SBPIPE_BUG_NOLOCK), major=%d, capacity=%u\n",
		SBPIPE_NAME, MAJOR(sbpipe_devt), capacity);
#else
	pr_info("%s: loaded successfully, major=%d, devices=%d, capacity=%u\n",
		SBPIPE_NAME, MAJOR(sbpipe_devt), SBPIPE_NUM_DEVS, capacity);
#endif
	return 0;

err_devs:
	while (--i >= 0) {
		device_destroy(sbpipe_class, MKDEV(MAJOR(sbpipe_devt), i));
		cdev_del(&sbpipe_devs[i].cdev);
		mutex_destroy(&sbpipe_devs[i].lock);
		kvfree(sbpipe_devs[i].buf);
	}
	class_destroy(sbpipe_class);
err_chrdev:
	unregister_chrdev_region(sbpipe_devt, SBPIPE_NUM_DEVS);
	return ret;
}

static void __exit sbpipe_exit(void)
{
	int i;

	/*
	 * Vì .owner = THIS_MODULE, kernel chỉ cho phép sbpipe_exit() chạy khi mọi fd
	 * đã đóng hết; gỡ thiết bị theo thứ tự ngược lại với lúc khởi tạo.
	 */
	for (i = 0; i < SBPIPE_NUM_DEVS; i++) {
		device_destroy(sbpipe_class, MKDEV(MAJOR(sbpipe_devt), i));
		cdev_del(&sbpipe_devs[i].cdev);
		mutex_destroy(&sbpipe_devs[i].lock);
		kvfree(sbpipe_devs[i].buf);
	}
	class_destroy(sbpipe_class);
	unregister_chrdev_region(sbpipe_devt, SBPIPE_NUM_DEVS);

	pr_info("%s: unloaded cleanly\n", SBPIPE_NAME);
}

module_init(sbpipe_init);
module_exit(sbpipe_exit);