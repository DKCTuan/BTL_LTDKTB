// SPDX-License-Identifier: GPL-2.0
/*
 * sbpipe: character device hoạt động như pipe, phát triển từ simplebuf (Bài 5).
 *
 * Thay đổi so với simplebuf_bai5.c:
 *   - Bộ đệm phẳng 128 byte  ->  ring buffer "capacity" byte (tham số module).
 *   - Ghi đè toàn bộ        ->  ghi nối vào đuôi; đọc lấy byte cũ nhất và xóa.
 *   - Có llseek             ->  stream_open(), lseek()/pread() trả -ESPIPE.
 *   - Thêm mutex, 2 wait queue (readq, writeq), O_NONBLOCK, poll().
 *   - Đếm số phiên mở để đọc (nreaders) và để ghi (nwriters): read() trả 0
 *     (EOF) khi buffer rỗng và không còn ai mở để ghi.
 *
 * Bất biến của mỗi thiết bị (chỉ đúng khi đang giữ dev->lock hoặc giữa hai
 * lần giữ lock):
 *   0 <= head < size,  0 <= count <= size,  tail = (head + count) % size
 *   Các byte hợp lệ: buf[head], buf[(head+1)%size], ..., count byte.
 *
 * Chế độ lỗi cố ý (chỉ dùng để chứng minh bộ test phát hiện được lỗi):
 *   make BUG=1  : bỏ lock ở đường dữ liệu read()/write().
 *   make BUG=2  : write() ngủ trong khi vẫn giữ mutex mà read() cần để đánh thức.
 *
 * Kiểm thử đường lỗi khi nạp: "insmod sbpipe.ko fail_at=N" (N = 1..8) giả lập lỗi
 * ở bước thứ N của sbpipe_init() để chứng minh mọi tài nguyên đã tạo được dọn sạch.
 */
#include <linux/init.h>
#include <linux/module.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/minmax.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/mutex.h>
#include <linux/wait.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <linux/version.h>

#define NDEVS			2
#define SBPIPE_ATOMIC_MAX	64		/* write() <= 64 byte là nguyên tử */
#define SBPIPE_CAP_MAX		(1U << 20)	/* giới hạn trên của capacity: 1 MiB */

#ifndef SBPIPE_BUG
#define SBPIPE_BUG 0
#endif

static unsigned int capacity = 4096;
module_param(capacity, uint, 0444);
MODULE_PARM_DESC(capacity, "ring buffer size in bytes per device (64..1048576, default 4096)");

/* trace = 1 để ghi nhật ký mỗi callback; trace = 0 để tắt. */
static int trace;
module_param(trace, int, 0444);
MODULE_PARM_DESC(trace, "log each callback: 0 = off, 1 = on");

struct sbpipe_dev {
	char		*buf;		/* vùng nhớ ring buffer, size byte */
	size_t		size;		/* = capacity, không đổi sau init */
	size_t		head;		/* chỉ số byte cũ nhất */
	size_t		count;		/* số byte đang có trong buffer */
	unsigned int	nreaders;	/* số file đang mở có FMODE_READ */
	unsigned int	nwriters;	/* số file đang mở có FMODE_WRITE */
	struct mutex	lock;		/* bảo vệ head, count, buf, nreaders, nwriters */
	wait_queue_head_t readq;	/* tiến trình đọc chờ có dữ liệu / hết writer */
	wait_queue_head_t writeq;	/* tiến trình ghi chờ có chỗ trống */
	struct cdev	cdev;
};

/* 0 = tắt. 1..8 = làm sbpipe_init() thất bại ở bước tương ứng (xem inject()). */
static int fail_at;
module_param(fail_at, int, 0444);
MODULE_PARM_DESC(fail_at, "fault injection: fail module init at step 1..8 (0 = off)");

static struct sbpipe_dev devs[NDEVS];
static dev_t base_dev;
static struct class *sb_class;
/* true chỉ sau khi init xong toàn bộ: open() trước đó bị từ chối, nên nếu init lỗi
 * giữa chừng và dọn dẹp, không file nào còn giữ buffer đã giải phóng. */
static bool sb_ready;

static dev_t sb_devt(int i)
{
	return MKDEV(MAJOR(base_dev), MINOR(base_dev) + i);
}

/*
 * Số byte trống. min() giữ kết quả trong [0, size] ngay cả khi bản BUG=1
 * làm hỏng count, để bản lỗi cố ý không ghi tràn ra ngoài buf.
 */
static size_t sb_space(const struct sbpipe_dev *d)
{
	return d->size - min(READ_ONCE(d->count), d->size);
}

static size_t sb_count(const struct sbpipe_dev *d)
{
	return min(READ_ONCE(d->count), d->size);
}

/* Lock cho đường dữ liệu read()/write(). BUG=1 biến nó thành no-op. */
static int sb_lock(struct sbpipe_dev *d)
{
#if SBPIPE_BUG == 1
	return 0;
#else
	return mutex_lock_interruptible(&d->lock);
#endif
}

static void sb_unlock(struct sbpipe_dev *d)
{
#if SBPIPE_BUG != 1
	mutex_unlock(&d->lock);
#endif
}

static int sbpipe_open(struct inode *inode, struct file *file)
{
	struct sbpipe_dev *dev = container_of(inode->i_cdev, struct sbpipe_dev, cdev);

	if (!smp_load_acquire(&sb_ready))
		return -ENODEV;
	file->private_data = dev;
	/* Luồng tuần tự: xóa FMODE_LSEEK/PREAD/PWRITE, lseek() trả -ESPIPE. */
	stream_open(inode, file);

	mutex_lock(&dev->lock);
	if (file->f_mode & FMODE_READ)
		dev->nreaders++;
	if (file->f_mode & FMODE_WRITE)
		WRITE_ONCE(dev->nwriters, dev->nwriters + 1);
	if (trace)
		pr_info("sbpipe%td: open (r=%u w=%u)\n", dev - devs,
			dev->nreaders, dev->nwriters);
	mutex_unlock(&dev->lock);
	return 0;
}

static int sbpipe_release(struct inode *inode, struct file *file)
{
	struct sbpipe_dev *dev = file->private_data;
	bool last_writer = false;

	mutex_lock(&dev->lock);
	if (file->f_mode & FMODE_READ)
		dev->nreaders--;
	if (file->f_mode & FMODE_WRITE) {
		WRITE_ONCE(dev->nwriters, dev->nwriters - 1);
		last_writer = (dev->nwriters == 0);
	}
	mutex_unlock(&dev->lock);

	/* Writer cuối cùng đóng: đánh thức reader đang ngủ để chúng trả 0 (EOF). */
	if (last_writer)
		wake_up_interruptible(&dev->readq);

	if (trace)
		pr_info("sbpipe%td: release\n", dev - devs);
	return 0;
}

static ssize_t sbpipe_read(struct file *file, char __user *ubuf,
			   size_t len, loff_t *ppos)
{
	struct sbpipe_dev *d = file->private_data;
	size_t n, head, first;

	if (len == 0)
		return 0;

	if (sb_lock(d))
		return -ERESTARTSYS;

	while (d->count == 0) {
		/* Rỗng và không còn writer: hết file. */
		if (d->nwriters == 0) {
			sb_unlock(d);
			return 0;
		}
		/* (R1) Nhả lock TRƯỚC khi ngủ, để writer lấy được lock và ghi. */
		sb_unlock(d);
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		/* (R2) Ngủ; wait_event kiểm tra điều kiện trước và sau khi xếp vào hàng đợi
		 * nên không mất lần đánh thức xảy ra giữa (R1) và (R2). */
		if (wait_event_interruptible(d->readq,
					     READ_ONCE(d->count) > 0 ||
					     READ_ONCE(d->nwriters) == 0))
			return -ERESTARTSYS;
		/* (R3) Lấy lại lock rồi quay lên đầu vòng lặp kiểm tra lại điều kiện:
		 * reader khác có thể đã lấy hết dữ liệu trước. */
		if (sb_lock(d))
			return -ERESTARTSYS;
	}

	/* Đang giữ lock và count > 0. */
	n = min(len, sb_count(d));
	head = READ_ONCE(d->head);	/* một bản chụp: bản BUG=1 cũng không đọc tràn buf */
	first = min(n, d->size - head);
	if (copy_to_user(ubuf, d->buf + head, first) ||
	    copy_to_user(ubuf + first, d->buf, n - first)) {
		/* head/count chưa đổi: dữ liệu vẫn còn nguyên trong buffer. */
		sb_unlock(d);
		return -EFAULT;
	}
	d->head = (head + n) % d->size;
	/* WRITE_ONCE: điều kiện wait_event đọc count mà không giữ lock. */
	WRITE_ONCE(d->count, d->count - n);
	sb_unlock(d);

	/* Đã giải phóng n byte: đánh thức writer đang chờ chỗ trống. */
	wake_up_interruptible(&d->writeq);
	if (trace)
		pr_info("sbpipe%td: read %zu\n", d - devs, n);
	return n;
}

static ssize_t sbpipe_write(struct file *file, const char __user *ubuf,
			    size_t len, loff_t *ppos)
{
	struct sbpipe_dev *d = file->private_data;
	/* <= 64 byte: phải chờ đủ chỗ cho cả khối. > 64 byte: chỉ cần 1 byte trống. */
	size_t need = (len <= SBPIPE_ATOMIC_MAX) ? len : 1;
	size_t n, tail, first;

	if (len == 0)
		return 0;

	if (sb_lock(d))
		return -ERESTARTSYS;

	while (sb_space(d) < need) {
		if (file->f_flags & O_NONBLOCK) {
			sb_unlock(d);
			return -EAGAIN;
		}
#if SBPIPE_BUG == 2
		/* LỖI CỐ Ý: ngủ khi vẫn giữ mutex. Reader cần chính mutex này để lấy
		 * dữ liệu và đánh thức writer -> hai bên chờ nhau mãi mãi. */
		if (wait_event_interruptible(d->writeq, sb_space(d) >= need)) {
			sb_unlock(d);
			return -ERESTARTSYS;
		}
#else
		/* (W1) Nhả lock trước khi ngủ. */
		sb_unlock(d);
		/* (W2) Ngủ cho đến khi đủ chỗ (hoặc có tín hiệu). */
		if (wait_event_interruptible(d->writeq, sb_space(d) >= need))
			return -ERESTARTSYS;
		/* (W3) Lấy lại lock, vòng while kiểm tra lại: writer khác có thể đã
		 * lấp chỗ trống trước. */
		if (sb_lock(d))
			return -ERESTARTSYS;
#endif
	}

	/* Đang giữ lock và space >= need. Ghi nhiều nhất có thể trong một lần. */
	n = min(len, sb_space(d));
	tail = (d->head + sb_count(d)) % d->size;
	first = min(n, d->size - tail);
	if (copy_from_user(d->buf + tail, ubuf, first) ||
	    copy_from_user(d->buf, ubuf + first, n - first)) {
		/* count chưa tăng: các byte vừa chép một phần nằm trong vùng trống,
		 * không được tính là dữ liệu -> buffer không thay đổi. */
		sb_unlock(d);
		return -EFAULT;
	}
	WRITE_ONCE(d->count, d->count + n);
	sb_unlock(d);

	/* Có dữ liệu mới: đánh thức reader. */
	wake_up_interruptible(&d->readq);
	if (trace)
		pr_info("sbpipe%td: write %zu\n", d - devs, n);
	return n;
}

static __poll_t sbpipe_poll(struct file *file, poll_table *wait)
{
	struct sbpipe_dev *d = file->private_data;
	__poll_t mask = 0;

	/* Đăng ký cả hai hàng đợi: read()/write()/release() đánh thức poll(). */
	poll_wait(file, &d->readq, wait);
	poll_wait(file, &d->writeq, wait);

	mutex_lock(&d->lock);
	if (d->count > 0)
		mask |= EPOLLIN | EPOLLRDNORM;
	else if (d->nwriters == 0)
		mask |= EPOLLHUP;		/* rỗng và không còn writer: read() sẽ trả 0 */
	if (d->count < d->size)
		mask |= EPOLLOUT | EPOLLWRNORM;
	mutex_unlock(&d->lock);
	return mask;
}

/* Không có .llseek: stream_open() đã xóa FMODE_LSEEK nên VFS trả -ESPIPE. */
static const struct file_operations sbpipe_fops = {
	.owner		= THIS_MODULE,
	.open		= sbpipe_open,
	.release	= sbpipe_release,
	.read		= sbpipe_read,
	.write		= sbpipe_write,
	.poll		= sbpipe_poll,
};

static void sb_free_bufs(void)
{
	int i;

	for (i = 0; i < NDEVS; i++) {
		kvfree(devs[i].buf);	/* kvfree(NULL) không làm gì */
		devs[i].buf = NULL;
		mutex_destroy(&devs[i].lock);
	}
}

/* Bước "step" của init sẽ thất bại với mã lỗi err nếu fail_at == step. */
static int inject(int step, int err)
{
	if (fail_at != step)
		return 0;
	pr_info("sbpipe: fail_at=%d: simulating init failure (%d)\n", step, err);
	return err;
}

static int __init sbpipe_init(void)
{
	struct device *d;
	int ret, i;

	if (trace != 0 && trace != 1) {
		pr_err("sbpipe: trace must be 0 or 1, got %d\n", trace);
		return -EINVAL;
	}
	if (fail_at < 0 || fail_at > 8)
		return -EINVAL;
	/* capacity < 64 thì write() 64 byte không bao giờ vừa -> chờ mãi. */
	if (capacity < SBPIPE_ATOMIC_MAX || capacity > SBPIPE_CAP_MAX) {
		pr_err("sbpipe: capacity must be in [%u, %u], got %u\n",
		       SBPIPE_ATOMIC_MAX, SBPIPE_CAP_MAX, capacity);
		return -EINVAL;
	}

	/* Phần không thể lỗi làm trước cho mọi thiết bị, để đường dọn dẹp luôn có
	 * mutex đã khởi tạo để hủy. */
	for (i = 0; i < NDEVS; i++) {
		mutex_init(&devs[i].lock);
		init_waitqueue_head(&devs[i].readq);
		init_waitqueue_head(&devs[i].writeq);
		devs[i].buf = NULL;
		devs[i].size = capacity;
		devs[i].head = 0;
		devs[i].count = 0;
		devs[i].nreaders = 0;
		devs[i].nwriters = 0;
	}

	/* Bước 1, 2: buffer của thiết bị 0, 1. */
	for (i = 0; i < NDEVS; i++) {
		ret = inject(1 + i, -ENOMEM);
		if (!ret) {
			/* BUG=1 có thể đọc nhầm cả vùng trống. Không để lộ dữ liệu cũ
			 * của bộ cấp phát trong bản thí nghiệm thiếu khóa. */
			devs[i].buf = kvmalloc(capacity, GFP_KERNEL |
					      (SBPIPE_BUG == 1 ? __GFP_ZERO : 0));
			if (!devs[i].buf)
				ret = -ENOMEM;
		}
		if (ret)
			goto err_free;
	}

	/* Bước 3: dải số thiết bị, major do kernel chọn. */
	ret = inject(3, -EBUSY) ?: alloc_chrdev_region(&base_dev, 0, NDEVS, "sbpipe");
	if (ret)
		goto err_free;

	/* Bước 4: class, để udev/devtmpfs tạo /dev/sbpipeN. */
	ret = inject(4, -ENOMEM);
	if (!ret) {
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
		sb_class = class_create("sbpipe");
#else	/* kernel cũ (vd. 5.15 trong bài lab) còn tham số owner */
		sb_class = class_create(THIS_MODULE, "sbpipe");
#endif
		if (IS_ERR(sb_class))
			ret = PTR_ERR(sb_class);
	}
	if (ret)
		goto err_unregister;

	/* Bước 5, 7: cdev_add; bước 6, 8: device_create của thiết bị 0, 1. */
	for (i = 0; i < NDEVS; i++) {
		cdev_init(&devs[i].cdev, &sbpipe_fops);
		devs[i].cdev.owner = THIS_MODULE;
		ret = inject(5 + 2 * i, -EBUSY) ?: cdev_add(&devs[i].cdev, sb_devt(i), 1);
		if (ret) {
			/* cdev_init đã lấy reference, nhưng chưa có mapping để xóa. */
			kobject_put(&devs[i].cdev.kobj);
			goto err_devices;
		}

		ret = inject(6 + 2 * i, -ENOMEM);
		if (!ret) {
			d = device_create(sb_class, NULL, sb_devt(i), NULL, "sbpipe%d", i);
			if (IS_ERR(d))
				ret = PTR_ERR(d);
		}
		if (ret)
			goto err_cdev;
	}

	/* Mọi thiết bị đã sẵn sàng: từ đây open() mới thành công. */
	smp_store_release(&sb_ready, true);
#if SBPIPE_BUG != 0
	pr_notice("sbpipe: built with intentional fault mode %d (for test validation only)\n",
		  SBPIPE_BUG);
#endif
	pr_info("sbpipe: loaded, %d devices at %u:%u, capacity=%u\n",
		NDEVS, MAJOR(base_dev), MINOR(base_dev), capacity);
	return 0;

/* Dọn theo thứ tự ngược với lúc tạo. */
err_cdev:
	cdev_del(&devs[i].cdev);	/* thiết bị i: cdev đã thêm, device chưa có */
err_devices:
	while (--i >= 0) {		/* các thiết bị trước i: đã đủ cả hai */
		device_destroy(sb_class, sb_devt(i));
		cdev_del(&devs[i].cdev);
	}
	class_destroy(sb_class);
err_unregister:
	unregister_chrdev_region(base_dev, NDEVS);
err_free:
	sb_free_bufs();
	pr_info("sbpipe: init failed (%d), everything released\n", ret);
	return ret;
}

/* .owner = THIS_MODULE nên rmmod bị từ chối khi còn file mở; tới đây không còn ai dùng. */
static void __exit sbpipe_exit(void)
{
	int i = NDEVS;

	while (--i >= 0) {
		device_destroy(sb_class, sb_devt(i));
		cdev_del(&devs[i].cdev);
	}
	class_destroy(sb_class);
	unregister_chrdev_region(base_dev, NDEVS);
	sb_free_bufs();
	pr_info("sbpipe: unloaded\n");
}

module_init(sbpipe_init);
module_exit(sbpipe_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("sbpipe: pipe-like character device (developed from simplebuf)");
