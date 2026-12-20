// SPDX-License-Identifier: GPL-2.0
/*
 * sbpipe.c - character device hoạt động như một pipe.
 *
 *   - buffer tuyến tính 128 byte  ->  ring buffer "capacity" byte (tham số
 *     module, mặc định 4096), cấp phát động cho từng thiết bị;
 *   - mỗi thiết bị có một mutex và hai wait queue (readq, writeq) riêng;
 *   - read() lấy dữ liệu cũ nhất ra và xóa nó (FIFO), ngủ khi rỗng,
 *     trả về 0 (EOF) khi rỗng và không còn tiến trình ghi nào mở thiết bị;
 *   - write() ngủ khi đầy; write() <= 64 byte được ghi nguyên khối (atomic);
 *   - hỗ trợ O_NONBLOCK (-EAGAIN), tín hiệu (-ERESTARTSYS), poll();
 *   - thiết bị là stream: open() gọi stream_open() nên lseek() -> -ESPIPE.
 *
 * Bất biến của ring buffer (luôn đúng khi KHÔNG ai giữ dev->lock):
 *   0 <= head < capacity,  0 <= count <= capacity,
 *   tail = (head + count) % capacity  (vị trí ghi tiếp theo, không lưu riêng),
 *   các byte hợp lệ là buf[head], buf[head+1], ... (count byte, quay vòng).
 *
 * Hai biến thể CỐ Ý SAI dùng để chứng minh bộ test phát hiện được lỗi thật
 * (được biên dịch thành module riêng, xem sbpipe_bug_*.c):
 *   SBPIPE_BUG_NOLOCK       : bỏ hoàn toàn mutex.
 *   SBPIPE_BUG_SLEEP_LOCKED : ngủ trên wait queue trong khi vẫn giữ mutex
 *                             (phía đánh thức cần đúng mutex này -> deadlock).
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/module.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/uaccess.h>
#include <linux/errno.h>
#include <linux/mutex.h>
#include <linux/wait.h>
#include <linux/sched/signal.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <linux/minmax.h>
#include <linux/version.h>

#define DEVICE_NAME		"sbpipe"
#define SBPIPE_NR_DEVS		2
#define SBPIPE_ATOMIC_MAX	64		/* write() <= 64 byte: nguyên khối */
#define SBPIPE_CAP_MIN		SBPIPE_ATOMIC_MAX
#define SBPIPE_CAP_MAX		(1U << 20)	/* 1 MiB */

static unsigned int capacity = 4096;
module_param(capacity, uint, 0444);
MODULE_PARM_DESC(capacity, "Ring buffer size per device in bytes (64..1048576, default 4096)");

struct sbpipe_dev {
	struct cdev cdev;
	dev_t devt;
	char *buf;			/* ring buffer, "capacity" byte	      */
	size_t capacity;		/* hằng sau khi init			      */
	size_t head;			/* chỉ số byte cũ nhất	  [lock]	      */
	size_t count;			/* số byte đang lưu	  [lock]	      */
	unsigned int nreaders;		/* số file mở có FMODE_READ  [lock]	      */
	unsigned int nwriters;		/* số file mở có FMODE_WRITE [lock]	      */
	struct mutex lock;		/* bảo vệ head, count, nreaders, nwriters, buf */
	wait_queue_head_t readq;	/* tiến trình đọc chờ có dữ liệu / EOF	      */
	wait_queue_head_t writeq;	/* tiến trình ghi chờ có chỗ trống	      */
};

static struct sbpipe_dev sbdevs[SBPIPE_NR_DEVS];
static dev_t base_devt;
static struct class *sbclass;


 // Khóa. Bọc lại để biến thể SBPIPE_BUG_NOLOCK có thể "bỏ lock" ở một chỗ.
#ifdef SBPIPE_BUG_NOLOCK
static inline int sb_lock_interruptible(struct sbpipe_dev *dev) { return 0; }
static inline void sb_lock(struct sbpipe_dev *dev) { }
static inline void sb_unlock(struct sbpipe_dev *dev) { }
#else
static inline int sb_lock_interruptible(struct sbpipe_dev *dev)
{
	return mutex_lock_interruptible(&dev->lock);
}

static inline void sb_lock(struct sbpipe_dev *dev)
{
	mutex_lock(&dev->lock);
}

static inline void sb_unlock(struct sbpipe_dev *dev)
{
	mutex_unlock(&dev->lock);
}
#endif

static bool sb_can_read(struct sbpipe_dev *dev)
{
	return READ_ONCE(dev->count) > 0 || READ_ONCE(dev->nwriters) == 0;
}

static bool sb_can_write(struct sbpipe_dev *dev, size_t need)
{
	return dev->capacity - READ_ONCE(dev->count) >= need;
}

static int sbpipe_open(struct inode *inode, struct file *filp)
{
	struct sbpipe_dev *dev = container_of(inode->i_cdev, struct sbpipe_dev, cdev);
	int ret;

	filp->private_data = dev;

	/* Thiết bị là luồng tuần tự: bỏ FMODE_LSEEK/PREAD/PWRITE -> -ESPIPE */
	ret = stream_open(inode, filp);
	if (ret)
		return ret;

	if (sb_lock_interruptible(dev))
		return -ERESTARTSYS;
	if (filp->f_mode & FMODE_READ)
		WRITE_ONCE(dev->nreaders, dev->nreaders + 1);
	if (filp->f_mode & FMODE_WRITE)
		WRITE_ONCE(dev->nwriters, dev->nwriters + 1);
	sb_unlock(dev);

	pr_debug("open minor=%u mode=%s%s\n", iminor(inode),
		 (filp->f_mode & FMODE_READ) ? "r" : "",
		 (filp->f_mode & FMODE_WRITE) ? "w" : "");
	return 0;
}

static int sbpipe_release(struct inode *inode, struct file *filp)
{
	struct sbpipe_dev *dev = filp->private_data;
	bool last_writer = false;

	/* release() không được thất bại nên dùng mutex_lock (không interruptible) */
	sb_lock(dev);
	if (filp->f_mode & FMODE_READ)
		WRITE_ONCE(dev->nreaders, dev->nreaders - 1);
	if (filp->f_mode & FMODE_WRITE) {
		WRITE_ONCE(dev->nwriters, dev->nwriters - 1);
		last_writer = (dev->nwriters == 0);
	}
	sb_unlock(dev);

	/* Tiến trình ghi cuối cùng đóng: đánh thức reader để chúng thấy EOF */
	if (last_writer)
		wake_up_interruptible(&dev->readq);

	pr_debug("release minor=%u\n", iminor(inode));
	return 0;
}

// read
static ssize_t sbpipe_read(struct file *filp, char __user *ubuf,
			   size_t len, loff_t *ppos)
{
	struct sbpipe_dev *dev = filp->private_data;
	size_t head, cnt, n, first;

	if (len == 0)
		return 0;

	if (sb_lock_interruptible(dev))
		return -ERESTARTSYS;

	while (dev->count == 0) {			/* (R1) kiểm tra dưới lock */
		if (dev->nwriters == 0) {		/* rỗng + không còn writer */
			sb_unlock(dev);
			return 0;			/* EOF */
		}
		if (filp->f_flags & O_NONBLOCK) {
			sb_unlock(dev);
			return -EAGAIN;
		}
#ifdef SBPIPE_BUG_SLEEP_LOCKED
		/* LỖI CỐ Ý: ngủ khi vẫn giữ lock. Writer cần lock để thêm dữ liệu
		 * và đánh thức ta -> không ai tiến được (deadlock). */
		if (wait_event_interruptible(dev->readq, sb_can_read(dev))) {
			sb_unlock(dev);
			return -ERESTARTSYS;
		}
#else
		sb_unlock(dev);				/* (R2) nhả lock TRƯỚC khi ngủ */
		if (wait_event_interruptible(dev->readq, sb_can_read(dev)))
			return -ERESTARTSYS;		/* bị tín hiệu: không giữ lock */
		if (sb_lock_interruptible(dev))		/* (R3) lấy lại lock ...      */
			return -ERESTARTSYS;
		/* ... rồi quay lại while kiểm tra lại điều kiện (R1): reader khác có
		 * thể đã lấy hết dữ liệu trước ta. */
#endif
	}

	/* Chụp trạng thái vào biến cục bộ: mọi chỉ số dùng để copy đều nằm
	 * trong [0, capacity], kể cả ở biến thể không lock (an toàn bộ nhớ). */
	head = dev->head;
	cnt = dev->count;
	n = min(len, cnt);
	first = min(n, dev->capacity - head);		/* đoạn tới cuối mảng */

	/* Tất cả hoặc không: chỉ cập nhật head/count khi copy thành công hết,
	 * nên khi -EFAULT buffer không thay đổi. */
	if (copy_to_user(ubuf, dev->buf + head, first) ||
	    copy_to_user(ubuf + first, dev->buf, n - first)) {
		sb_unlock(dev);
		return -EFAULT;
	}

	WRITE_ONCE(dev->head, (head + n) % dev->capacity);
	WRITE_ONCE(dev->count, cnt - n);
	sb_unlock(dev);

	wake_up_interruptible(&dev->writeq);		/* đã có chỗ trống */
	return n;
}

 
 // write
static ssize_t sbpipe_write(struct file *filp, const char __user *ubuf,
			    size_t len, loff_t *ppos)
{
	struct sbpipe_dev *dev = filp->private_data;
	size_t head, cnt, tail, n, first;
	/* <= 64 byte: phải có đủ chỗ cho TOÀN BỘ mới ghi (không xen kẽ).
	 * >  64 byte: chỉ cần còn 1 byte trống, ghi được bao nhiêu thì ghi. */
	size_t need = (len <= SBPIPE_ATOMIC_MAX) ? len : 1;

	if (len == 0)
		return 0;

	if (sb_lock_interruptible(dev))
		return -ERESTARTSYS;

	while (dev->capacity - dev->count < need) {	/* (W1) kiểm tra dưới lock */
		if (filp->f_flags & O_NONBLOCK) {
			sb_unlock(dev);
			return -EAGAIN;
		}
#ifdef SBPIPE_BUG_SLEEP_LOCKED
		/* LỖI CỐ Ý: ngủ khi vẫn giữ lock mà reader cần để giải phóng chỗ. */
		if (wait_event_interruptible(dev->writeq, sb_can_write(dev, need))) {
			sb_unlock(dev);
			return -ERESTARTSYS;
		}
#else
		sb_unlock(dev);				/* (W2) nhả lock trước khi ngủ */
		if (wait_event_interruptible(dev->writeq, sb_can_write(dev, need)))
			return -ERESTARTSYS;
		if (sb_lock_interruptible(dev))		/* (W3) lấy lại lock, kiểm tra lại */
			return -ERESTARTSYS;
#endif
	}

	head = dev->head;
	cnt = dev->count;
	n = min(len, dev->capacity - cnt);		/* >= need */
	tail = (head + cnt) % dev->capacity;
	first = min(n, dev->capacity - tail);

	/* Copy vào vùng TRỐNG; chỉ "công bố" dữ liệu bằng cách tăng count sau
	 * khi copy thành công hết -> -EFAULT thì buffer không đổi. */
	if (copy_from_user(dev->buf + tail, ubuf, first) ||
	    copy_from_user(dev->buf, ubuf + first, n - first)) {
		sb_unlock(dev);
		return -EFAULT;
	}

	WRITE_ONCE(dev->count, cnt + n);
	sb_unlock(dev);

	wake_up_interruptible(&dev->readq);		/* đã có dữ liệu */
	return n;
}


// poll
static __poll_t sbpipe_poll(struct file *filp, poll_table *wait)
{
	struct sbpipe_dev *dev = filp->private_data;
	__poll_t mask = 0;
	size_t cnt;

	/* Đăng ký vào cả hai hàng đợi TRƯỚC khi đọc trạng thái, nên một
	 * wake_up() xảy ra ngay sau lần đọc dưới đây không bị mất. */
	poll_wait(filp, &dev->readq, wait);
	poll_wait(filp, &dev->writeq, wait);

	cnt = READ_ONCE(dev->count);
	if (cnt > 0)
		mask |= EPOLLIN | EPOLLRDNORM;		/* đọc được */
	else if (READ_ONCE(dev->nwriters) == 0)
		mask |= EPOLLHUP;			/* rỗng và hết writer: EOF */
	if (cnt < dev->capacity)
		mask |= EPOLLOUT | EPOLLWRNORM;		/* ghi được */

	return mask;
}

static const struct file_operations sbpipe_fops = {
	.owner		= THIS_MODULE,	/* giữ refcount module khi file đang mở */
	.open		= sbpipe_open,
	.release	= sbpipe_release,
	.read		= sbpipe_read,
	.write		= sbpipe_write,
	.poll		= sbpipe_poll,
	/* không có .llseek: stream_open() đã xóa FMODE_LSEEK -> -ESPIPE */
};


 // init / exit
static int sbpipe_setup_dev(struct sbpipe_dev *dev, int minor)
{
	struct device *d;
	int ret;

	dev->devt = MKDEV(MAJOR(base_devt), minor);
	dev->capacity = capacity;
	dev->head = 0;
	dev->count = 0;
	dev->nreaders = 0;
	dev->nwriters = 0;
	dev->buf = kvzalloc(dev->capacity, GFP_KERNEL);
	if (!dev->buf)
		return -ENOMEM;
	mutex_init(&dev->lock);
	init_waitqueue_head(&dev->readq);
	init_waitqueue_head(&dev->writeq);

	/* Mọi trạng thái phải sẵn sàng TRƯỚC cdev_add(): ngay sau lệnh này
	 * user space đã có thể open() thiết bị. */
	cdev_init(&dev->cdev, &sbpipe_fops);
	dev->cdev.owner = THIS_MODULE;
	ret = cdev_add(&dev->cdev, dev->devt, 1);
	if (ret)
		goto err_free;

	d = device_create(sbclass, NULL, dev->devt, NULL, DEVICE_NAME "%d", minor);
	if (IS_ERR(d)) {
		ret = PTR_ERR(d);
		goto err_cdev;
	}
	return 0;

err_cdev:
	cdev_del(&dev->cdev);
err_free:
	mutex_destroy(&dev->lock);
	kvfree(dev->buf);
	dev->buf = NULL;
	return ret;
}

static void sbpipe_teardown_dev(struct sbpipe_dev *dev)
{
	device_destroy(sbclass, dev->devt);
	cdev_del(&dev->cdev);
	mutex_destroy(&dev->lock);
	kvfree(dev->buf);
	dev->buf = NULL;
}

static int __init sbpipe_init(void)
{
	int i, ret;

	if (capacity < SBPIPE_CAP_MIN || capacity > SBPIPE_CAP_MAX) {
		pr_err("invalid capacity=%u (allowed %u..%u)\n",
		       capacity, SBPIPE_CAP_MIN, SBPIPE_CAP_MAX);
		return -EINVAL;
	}

	ret = alloc_chrdev_region(&base_devt, 0, SBPIPE_NR_DEVS, DEVICE_NAME);
	if (ret < 0)
		return ret;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
	sbclass = class_create(DEVICE_NAME);
#else
	sbclass = class_create(THIS_MODULE, DEVICE_NAME);
#endif
	if (IS_ERR(sbclass)) {
		ret = PTR_ERR(sbclass);
		goto err_region;
	}

	for (i = 0; i < SBPIPE_NR_DEVS; i++) {
		ret = sbpipe_setup_dev(&sbdevs[i], i);
		if (ret)
			goto err_devs;
	}

	pr_info("registered %s0..%s%d (major=%u, capacity=%u)%s\n",
		DEVICE_NAME, DEVICE_NAME, SBPIPE_NR_DEVS - 1,
		MAJOR(base_devt), capacity,
#if defined(SBPIPE_BUG_NOLOCK)
		" [BUGGY BUILD: no lock]"
#elif defined(SBPIPE_BUG_SLEEP_LOCKED)
		" [BUGGY BUILD: sleeps holding lock]"
#else
		""
#endif
		);
	return 0;

err_devs:
	while (--i >= 0)
		sbpipe_teardown_dev(&sbdevs[i]);
	class_destroy(sbclass);
err_region:
	unregister_chrdev_region(base_devt, SBPIPE_NR_DEVS);
	return ret;
}

static void __exit sbpipe_exit(void)
{
	int i;

	for (i = 0; i < SBPIPE_NR_DEVS; i++)
		sbpipe_teardown_dev(&sbdevs[i]);
	class_destroy(sbclass);
	unregister_chrdev_region(base_devt, SBPIPE_NR_DEVS);
	pr_info("unregistered\n");
}

module_init(sbpipe_init);
module_exit(sbpipe_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Nguyen Viet Hoang");
MODULE_DESCRIPTION("sbpipe: pipe-like character device (developed from simplebuf)");
