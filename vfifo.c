// SPDX-License-Identifier: GPL-2.0
/*
 * vfifo.c - 虚拟采样 FIFO 字符设备驱动
 *
 * 目标：用一个"虚拟采样传感器"把字符设备驱动的全套骨架跑通，包含
 *   1. 动态主设备号 + cdev 注册（现代写法，不用 register_chrdev）
 *   2. class_create/device_create 让 udev 自动建 /dev/vfifo0
 *   3. file_operations: open/release/read/write/poll/unlocked_ioctl
 *   4. 环形缓冲 + wait_queue 阻塞读 + O_NONBLOCK + watermark 批量唤醒
 *   5. ioctl: 带方向的命令号编码、固定宽度 ABI、无 compat 转换
 *   6. sysfs: DEVICE_ATTR_RW/RO 一组属性，运行时改配置、看统计
 *   7. timer_list 模拟硬件采样中断（软中断上下文，绝不可睡眠）
 *   8. 并发保护：spinlock 保护环形缓冲（timer/进程共用）、mutex 保护配置
 *
 * 编译验证环境：Ubuntu 22.04 / Linux 5.15（同时兼容 5.4 ~ 6.6+）
 */

#define pr_fmt(fmt) "vfifo: " fmt

#include <linux/atomic.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/kstrtox.h>
#include <linux/ktime.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/timer.h>
#include <linux/types.h>
#include <linux/uaccess.h>
#include <linux/version.h>
#include <linux/wait.h>

#ifdef CONFIG_COMPAT
#include <linux/compat.h>
#endif

#include "vfifo_uapi.h"

#define VFIFO_NAME          "vfifo"
#define VFIFO_MAX_CAPACITY  8192u
#define VFIFO_DEF_CAPACITY  64u
#define VFIFO_MAX_PERIOD_MS 60000u
#define VFIFO_DEF_PERIOD_MS 100u

/*
 * 内核版本兼容层：
 *   - sysfs_emit() 在 5.10 才有，老内核用 scnprintf() 补齐
 *   - class_create() 在 6.4 去掉了 owner 参数
 *   - no_llseek 在 6.12 被移除，改用 noop_llseek
 *   - from_timer() / del_timer_sync() 在 6.15 改名为
 *     timer_container_of() / timer_delete_sync()
 */
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 10, 0)
#define sysfs_emit(buf, fmt, ...) scnprintf((buf), PAGE_SIZE, fmt, ##__VA_ARGS__)
#endif

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
#define vfifo_class_create() class_create(VFIFO_NAME)
#else
#define vfifo_class_create() class_create(THIS_MODULE, VFIFO_NAME)
#endif

/* 定时器 API 改名（Linux 6.15） */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 15, 0)
#define vfifo_timer_of(ptr, cb_timer, member) timer_container_of(ptr, cb_timer, member)
#define vfifo_timer_delete_sync(t)            timer_delete_sync(t)
#else
#define vfifo_timer_of(ptr, cb_timer, member) from_timer(ptr, cb_timer, member)
#define vfifo_timer_delete_sync(t)            del_timer_sync(t)
#endif

/* llseek 默认实现改名（Linux 6.12 移除 no_llseek） */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)
#define VFIFO_NO_LLSEEK noop_llseek
#else
#define VFIFO_NO_LLSEEK no_llseek
#endif

/* ------------------------------------------------------------------ */
/* 设备私有数据                                                        */
/* ------------------------------------------------------------------ */
struct vfifo_dev {
	dev_t devno;			/* 设备号 = major << 20 | minor */
	struct cdev cdev;
	struct class *cls;
	struct device *dev;

	/*
	 * 两把锁的分工（面试重点）：
	 *   cfg_lock  : 进程上下文，可能睡眠的操作 —— 扩容 kmalloc、改配置。
	 *   ring_lock : 生产/消费热路径，timer 回调（软中断上下文）也会拿它，
	 *               所以必须用 spin_lock_irqsave，且临界区内绝不可睡眠。
	 */
	struct mutex cfg_lock;
	spinlock_t ring_lock;
	wait_queue_head_t readq;

	/* 环形缓冲：定长记录的环形队列，head 写入、tail 读出、count 计数 */
	struct vfifo_sample *ring;
	unsigned int capacity;
	unsigned int head;
	unsigned int tail;
	unsigned int count;

	u64 samples_in;
	u64 samples_out;
	u64 overflows;

	unsigned int watermark;		/* 就绪水位，1..capacity */
	unsigned int mode;		/* enum vfifo_mode */
	u32 lcg_state;			/* 假数据的伪随机状态 */

	struct timer_list timer;	/* 模拟硬件采样中断 */
	unsigned int period_ms;
	bool timer_on;

	atomic_t open_count;
	bool removing;
};

static struct vfifo_dev *vfifo;

/* ------------------------------------------------------------------ */
/* 模块参数：insmod vfifo.ko capacity=128 auto_start=1                 */
/* ------------------------------------------------------------------ */
static unsigned int capacity = VFIFO_DEF_CAPACITY;
module_param(capacity, uint, 0444);
MODULE_PARM_DESC(capacity, "环形缓冲深度（样本个数，2..8192，默认 64）");

static unsigned int timer_period_ms = VFIFO_DEF_PERIOD_MS;
module_param(timer_period_ms, uint, 0644);
MODULE_PARM_DESC(timer_period_ms, "模拟采样源初始周期，毫秒（默认 100）");

static bool auto_start;
module_param(auto_start, bool, 0644);
MODULE_PARM_DESC(auto_start, "加载时是否自动启动模拟采样源（默认 0）");

/* ------------------------------------------------------------------ */
/* 环形缓冲：只在持有 ring_lock 时调用 *_locked 版本                   */
/* ------------------------------------------------------------------ */
static bool __vfifo_push_locked(struct vfifo_dev *d,
				const struct vfifo_sample *s)
{
	if (d->count >= d->capacity) {
		/* 满：丢新数据并计数。也可以改成覆盖最旧（head 前移），
		 * 这是设计选择，传感器场景通常丢新、计数上报。 */
		d->overflows++;
		return false;
	}

	d->ring[d->head] = *s;
	d->head = (d->head + 1) % d->capacity;
	d->count++;
	d->samples_in++;
	return true;
}

static bool __vfifo_pop_locked(struct vfifo_dev *d, struct vfifo_sample *out)
{
	if (!d->count)
		return false;

	*out = d->ring[d->tail];
	d->tail = (d->tail + 1) % d->capacity;
	d->count--;
	d->samples_out++;
	return true;
}

/*
 * 生产端：可以被进程（write）和软中断（timer）同时调用，不能睡眠。
 * 唤醒放在锁外做，减少临界区长度。
 */
static bool vfifo_push(struct vfifo_dev *d, const struct vfifo_sample *s)
{
	unsigned long flags;
	bool ok, wake;

	spin_lock_irqsave(&d->ring_lock, flags);
	ok = __vfifo_push_locked(d, s);
	wake = ok && d->count >= READ_ONCE(d->watermark);
	spin_unlock_irqrestore(&d->ring_lock, flags);

	if (wake)
		wake_up_interruptible(&d->readq);

	return ok;
}

static bool vfifo_pop(struct vfifo_dev *d, struct vfifo_sample *out)
{
	unsigned long flags;
	bool ok;

	spin_lock_irqsave(&d->ring_lock, flags);
	ok = __vfifo_pop_locked(d, out);
	spin_unlock_irqrestore(&d->ring_lock, flags);

	return ok;
}

static unsigned int vfifo_avail(struct vfifo_dev *d)
{
	unsigned long flags;
	unsigned int n;

	spin_lock_irqsave(&d->ring_lock, flags);
	n = d->count;
	spin_unlock_irqrestore(&d->ring_lock, flags);

	return n;
}

static void vfifo_apply_mode(struct vfifo_dev *d, struct vfifo_sample *s)
{
	switch (READ_ONCE(d->mode)) {
	case VFIFO_MODE_ABS:
		if (s->value < 0)
			s->value = -s->value;
		break;
	case VFIFO_MODE_INVERT:
		s->value = -s->value;
		break;
	default:
		break;
	}
}

/* ------------------------------------------------------------------ */
/* 模拟硬件采样中断：timer_list 回调运行在软中断上下文                 */
/* ------------------------------------------------------------------ */
static void vfifo_timer_fn(struct timer_list *t)
{
	struct vfifo_dev *d = vfifo_timer_of(d, t, timer);
	struct vfifo_sample s;

	/* 线性同余造点假数据，免得引入 get_random_bytes 的开销 */
	d->lcg_state = d->lcg_state * 1103515245u + 12345u;

	s.timestamp_ns = ktime_get_ns();
	s.channel = (__s32)((d->lcg_state >> 16) & 0x3);
	s.value = (__s32)((d->lcg_state >> 8) & 0x3ff) - 512;

	vfifo_apply_mode(d, &s);
	vfifo_push(d, &s);

	/* 自续期：单次定时器，回调里重新挂一次 */
	if (READ_ONCE(d->timer_on))
		mod_timer(&d->timer, jiffies + msecs_to_jiffies(d->period_ms));
}

/* ------------------------------------------------------------------ */
/* 配置项设置（进程上下文，全部走 cfg_lock）                           */
/* ------------------------------------------------------------------ */
static int vfifo_set_capacity(struct vfifo_dev *d, unsigned int new_cap)
{
	struct vfifo_sample *nbuf, *old;
	unsigned long flags;
	int ret = 0;

	if (new_cap < 2 || new_cap > VFIFO_MAX_CAPACITY)
		return -EINVAL;

	mutex_lock(&d->cfg_lock);

	/* 有未读数据时不允许换缓冲，避免语义歧义（ioctl 报 -EBUSY） */
	if (d->count) {
		ret = -EBUSY;
		goto out;
	}
	if (new_cap == d->capacity)
		goto out;

	/* kvcalloc: 小容量走 kmalloc，大容量自动退化到 vmalloc */
	nbuf = kvcalloc(new_cap, sizeof(*nbuf), GFP_KERNEL);
	if (!nbuf) {
		ret = -ENOMEM;
		goto out;
	}

	spin_lock_irqsave(&d->ring_lock, flags);
	old = d->ring;
	d->ring = nbuf;
	d->capacity = new_cap;
	d->head = d->tail = d->count = 0;
	if (d->watermark > new_cap)
		d->watermark = new_cap;
	spin_unlock_irqrestore(&d->ring_lock, flags);

	/* kvfree 可能睡眠（vmalloc 段），必须放在自旋锁外 */
	kvfree(old);

out:
	mutex_unlock(&d->cfg_lock);
	return ret;
}

static int vfifo_set_watermark(struct vfifo_dev *d, unsigned int wm)
{
	int ret = 0;

	mutex_lock(&d->cfg_lock);
	if (wm < 1 || wm > d->capacity) {
		ret = -EINVAL;
	} else {
		WRITE_ONCE(d->watermark, wm);
	}
	mutex_unlock(&d->cfg_lock);

	/* 水位调低后可能已经有足够数据，主动唤醒一次等待者 */
	if (!ret)
		wake_up_interruptible(&d->readq);

	return ret;
}

static int vfifo_set_mode(struct vfifo_dev *d, unsigned int mode)
{
	if (mode > VFIFO_MODE_INVERT)
		return -EINVAL;

	mutex_lock(&d->cfg_lock);
	WRITE_ONCE(d->mode, mode);
	mutex_unlock(&d->cfg_lock);

	return 0;
}

static int vfifo_set_timer(struct vfifo_dev *d, unsigned int period_ms, bool on)
{
	mutex_lock(&d->cfg_lock);
	if (period_ms)
		d->period_ms = clamp(period_ms, 1u, VFIFO_MAX_PERIOD_MS);
	WRITE_ONCE(d->timer_on, on);
	mutex_unlock(&d->cfg_lock);

	if (on)
		mod_timer(&d->timer, jiffies + msecs_to_jiffies(d->period_ms));
	else
		/*
		 * 先清 timer_on 再 del_timer_sync：
		 * 正在跑的回调会因为看到 false 而不再续期，
		 * del_timer_sync 负责等它跑完并删掉可能已重挂的定时器。
		 */
		vfifo_timer_delete_sync(&d->timer);

	return 0;
}

/* ------------------------------------------------------------------ */
/* file_operations                                                     */
/* ------------------------------------------------------------------ */
static int vfifo_open(struct inode *inode, struct file *filp)
{
	/*
	 * 一个 cdev 可能对应多个 inode，靠 inode->i_cdev 反查私有数据；
	 * d 也可能被多个 file 共享，因此它不能挂在 filp->private_data 之外。
	 */
	struct vfifo_dev *d = container_of(inode->i_cdev, struct vfifo_dev, cdev);

	if (READ_ONCE(d->removing))
		return -ENODEV;

	filp->private_data = d;
	atomic_inc(&d->open_count);
	pr_info("open   pid=%d comm=%s open_count=%d\n",
		current->pid, current->comm, atomic_read(&d->open_count));

	return 0;
}

static int vfifo_release(struct inode *inode, struct file *filp)
{
	struct vfifo_dev *d = filp->private_data;

	pr_info("release pid=%d comm=%s open_count=%d\n",
		current->pid, current->comm,
		atomic_read(&d->open_count) - 1);
	atomic_dec(&d->open_count);

	return 0;
}

static bool vfifo_ready(struct vfifo_dev *d)
{
	return READ_ONCE(d->removing) ||
	       vfifo_avail(d) >= READ_ONCE(d->watermark);
}

static ssize_t vfifo_read(struct file *filp, char __user *ubuf,
			  size_t len, loff_t *ppos)
{
	struct vfifo_dev *d = filp->private_data;
	struct vfifo_sample s;
	size_t done = 0;
	ssize_t err = 0;
	bool draining = false;

	if (len < sizeof(s))
		return -EINVAL;

	while (len >= sizeof(s)) {
		/*
		 * 两个阶段：
		 *   draining == false：等"就绪"（count >= watermark），
		 *                       之后把缓冲里已有的数据一次取完；
		 *   draining == true ：只要还有样本就继续取，不再按水位等，
		 *                       否则 count 掉到水位以下就会提前返回，
		 *                       明明是 64 字节的请求却只拿到 1 个样本。
		 *
		 * 字符设备语义是"有多少给多少"，取空即短读返回。
		 */
		if (!draining) {
			if (!vfifo_ready(d)) {
				if (filp->f_flags & O_NONBLOCK) {
					err = -EAGAIN;
					break;
				}
				/*
				 * 睡眠前必须再检查一次条件，且条件判断本身要拿锁
				 * （vfifo_avail 内部 spin_lock），否则会出现经典的
				 * "检查-睡眠" 丢失唤醒。
				 */
				if (wait_event_interruptible(d->readq, vfifo_ready(d))) {
					err = -ERESTARTSYS;
					break;
				}
			}
			if (READ_ONCE(d->removing))
				break;		/* 返回 0 表示 EOF */
			draining = true;
		}

		if (!vfifo_pop(d, &s)) {
			if (done)
				break;		/* 取空了，短读返回 */
			/*
			 * 刚被唤醒就被别的读者抢空：回到等待状态
			 * （不能再按 draining 继续，否则会返回 0 被当成 EOF）
			 */
			draining = false;
			continue;
		}

		if (copy_to_user(ubuf + done, &s, sizeof(s))) {
			/* 数据已出队，放不回去，只能报告部分成功 */
			if (!done)
				err = -EFAULT;
			break;
		}

		done += sizeof(s);
		len -= sizeof(s);
	}

	return done ? (ssize_t)done : err;
}

static ssize_t vfifo_write(struct file *filp, const char __user *ubuf,
			   size_t len, loff_t *ppos)
{
	struct vfifo_dev *d = filp->private_data;
	struct vfifo_sample s;
	size_t done = 0;
	ssize_t err = 0;

	while (len >= sizeof(s)) {
		if (copy_from_user(&s, ubuf + done, sizeof(s))) {
			if (!done)
				err = -EFAULT;
			break;
		}

		/* 用户态注入的数据同样过一遍输出模式变换，保证语义一致。
		 * mode 是标量且用 READ_ONCE/WRITE_ONCE 访问，热路径不必上锁。 */
		vfifo_apply_mode(d, &s);

		if (!vfifo_push(d, &s)) {
			if (!done)
				err = -ENOSPC;
			break;
		}

		done += sizeof(s);
		len -= sizeof(s);
	}

	return done ? (ssize_t)done : err;
}

static long vfifo_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct vfifo_dev *d = filp->private_data;
	void __user *uarg = (void __user *)arg;
	unsigned int val = 0;
	long ret = 0;

	/* 先做魔数/序号校验，_IOC_TYPE/_IOC_NR 由命令号编码而来 */
	if (_IOC_TYPE(cmd) != VFIFO_IOC_MAGIC)
		return -ENOTTY;
	if (_IOC_NR(cmd) > VFIFO_IOC_MAXNR)
		return -ENOTTY;

	/* 写方向的命令必须保证用户态地址可读 */
	if (_IOC_DIR(cmd) & _IOC_WRITE) {
		if (!access_ok(uarg, _IOC_SIZE(cmd)))
			return -EFAULT;
	}

	switch (cmd) {
	case VFIFO_IOC_RESET: {
		unsigned long flags;

		spin_lock_irqsave(&d->ring_lock, flags);
		d->head = d->tail = d->count = 0;
		d->samples_in = d->samples_out = d->overflows = 0;
		spin_unlock_irqrestore(&d->ring_lock, flags);
		pr_debug("ioctl RESET\n");
		break;
	}

	case VFIFO_IOC_GET_STATS: {
		struct vfifo_stats st;
		unsigned long flags;

		/*
		 * 必须清零：结构体若有填充字节，直接 copy_to_user 会把
		 * 内核栈残留泄漏给用户态（信息泄露，CVE 常见成因）。
		 */
		memset(&st, 0, sizeof(st));

		spin_lock_irqsave(&d->ring_lock, flags);
		st.samples_in = d->samples_in;
		st.samples_out = d->samples_out;
		st.overflows = d->overflows;
		st.capacity = d->capacity;
		st.count = d->count;
		spin_unlock_irqrestore(&d->ring_lock, flags);

		st.watermark = READ_ONCE(d->watermark);
		st.mode = READ_ONCE(d->mode);
		st.period_ms = READ_ONCE(d->period_ms);
		st.timer_on = READ_ONCE(d->timer_on) ? 1 : 0;

		if (copy_to_user(uarg, &st, sizeof(st)))
			ret = -EFAULT;
		break;
	}

	case VFIFO_IOC_SET_WATERMARK:
		if (copy_from_user(&val, uarg, sizeof(val)))
			return -EFAULT;
		ret = vfifo_set_watermark(d, val);
		break;

	case VFIFO_IOC_SET_MODE:
		if (copy_from_user(&val, uarg, sizeof(val)))
			return -EFAULT;
		ret = vfifo_set_mode(d, val);
		break;

	case VFIFO_IOC_SET_CAPACITY:
		if (copy_from_user(&val, uarg, sizeof(val)))
			return -EFAULT;
		ret = vfifo_set_capacity(d, val);
		break;

	case VFIFO_IOC_GET_CAPACITY:
		val = d->capacity;
		if (copy_to_user(uarg, &val, sizeof(val)))
			ret = -EFAULT;
		break;

	case VFIFO_IOC_SET_TIMER: {
		struct vfifo_timer_cfg cfg;

		if (copy_from_user(&cfg, uarg, sizeof(cfg)))
			return -EFAULT;
		ret = vfifo_set_timer(d, cfg.period_ms, cfg.enable ? true : false);
		break;
	}

	default:
		ret = -ENOTTY;
		break;
	}

	return ret;
}

#ifdef CONFIG_COMPAT
/*
 * 因为 ABI 全是定长类型，32 位进程的命令号与结构体布局和 64 位一致，
 * 直接转调即可。若结构体里含 long/指针，这里必须做一次真实转换。
 */
static long vfifo_compat_ioctl(struct file *filp, unsigned int cmd,
			       unsigned long arg)
{
	return vfifo_ioctl(filp, cmd, (unsigned long)compat_ptr(arg));
}
#endif

static __poll_t vfifo_poll(struct file *filp, struct poll_table_struct *wait)
{
	struct vfifo_dev *d = filp->private_data;
	__poll_t mask = 0;

	/*
	 * 先注册等待队列再加入判断：poll_wait 只把 wait 项挂到队列上，
	 * 真正的睡眠由 VFS/select 完成，所以顺序必须是 "挂队列 -> 查状态"，
	 * 反过来会丢事件。
	 */
	poll_wait(filp, &d->readq, wait);

	if (vfifo_avail(d) >= READ_ONCE(d->watermark))
		mask |= EPOLLIN | EPOLLRDNORM;
	if (READ_ONCE(d->removing))
		mask |= EPOLLHUP;

	return mask;
}

static const struct file_operations vfifo_fops = {
	.owner		= THIS_MODULE,
	.open		= vfifo_open,
	.release	= vfifo_release,
	.read		= vfifo_read,
	.write		= vfifo_write,
	.poll		= vfifo_poll,
	.unlocked_ioctl	= vfifo_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl	= vfifo_compat_ioctl,
#endif
	.llseek		= VFIFO_NO_LLSEEK,
};

/* ------------------------------------------------------------------ */
/* sysfs：一组属性，运行时改配置 / 看统计                              */
/*                                                                     */
/* sysfs 三条硬规则：                                                   */
/*   - 一个文件一个值（不要塞多行结构化数据，stats 是教学用的例外）    */
/*   - show/store 的 buf 只有一页（PAGE_SIZE），且必须 NUL 结尾         */
/*   - 不许在回调里做长时间阻塞操作（会拖住该 sysfs 的写者，但不影响    */
/*     其他 CPU，这点比 ioctl 宽松）                                   */
/* ------------------------------------------------------------------ */
static ssize_t capacity_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	struct vfifo_dev *d = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", d->capacity);
}

static ssize_t capacity_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct vfifo_dev *d = dev_get_drvdata(dev);
	unsigned int n;
	int ret;

	ret = kstrtouint(buf, 0, &n);
	if (ret)
		return ret;

	ret = vfifo_set_capacity(d, n);
	return ret ? ret : (ssize_t)count;
}
static DEVICE_ATTR_RW(capacity);

static ssize_t watermark_show(struct device *dev, struct device_attribute *attr,
			      char *buf)
{
	struct vfifo_dev *d = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", READ_ONCE(d->watermark));
}

static ssize_t watermark_store(struct device *dev, struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct vfifo_dev *d = dev_get_drvdata(dev);
	unsigned int n;
	int ret;

	ret = kstrtouint(buf, 0, &n);
	if (ret)
		return ret;

	ret = vfifo_set_watermark(d, n);
	return ret ? ret : (ssize_t)count;
}
static DEVICE_ATTR_RW(watermark);

static const char * const vfifo_mode_names[] = {
	[VFIFO_MODE_RAW] = "raw",
	[VFIFO_MODE_ABS] = "abs",
	[VFIFO_MODE_INVERT] = "invert",
};

static ssize_t mode_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	struct vfifo_dev *d = dev_get_drvdata(dev);
	unsigned int m = READ_ONCE(d->mode);

	return sysfs_emit(buf, "%s\n", vfifo_mode_names[m]);
}

static ssize_t mode_store(struct device *dev, struct device_attribute *attr,
			  const char *buf, size_t count)
{
	struct vfifo_dev *d = dev_get_drvdata(dev);
	unsigned int m;
	int ret;

	/* 同时接受 "abs" 这种语义写法与 "1" 这种数值写法 */
	if (sysfs_streq(buf, "raw")) {
		m = VFIFO_MODE_RAW;
	} else if (sysfs_streq(buf, "abs")) {
		m = VFIFO_MODE_ABS;
	} else if (sysfs_streq(buf, "invert")) {
		m = VFIFO_MODE_INVERT;
	} else {
		ret = kstrtouint(buf, 0, &m);
		if (ret)
			return ret;
	}

	ret = vfifo_set_mode(d, m);
	return ret ? ret : (ssize_t)count;
}
static DEVICE_ATTR_RW(mode);

static ssize_t timer_period_ms_show(struct device *dev,
				    struct device_attribute *attr, char *buf)
{
	struct vfifo_dev *d = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", READ_ONCE(d->period_ms));
}

static ssize_t timer_period_ms_store(struct device *dev,
				     struct device_attribute *attr,
				     const char *buf, size_t count)
{
	struct vfifo_dev *d = dev_get_drvdata(dev);
	unsigned int n;
	int ret;

	ret = kstrtouint(buf, 0, &n);
	if (ret)
		return ret;
	if (n < 1 || n > VFIFO_MAX_PERIOD_MS)
		return -EINVAL;

	/* 周期 0 = 保持当前值，这里显式传真实周期 */
	ret = vfifo_set_timer(d, n, READ_ONCE(d->timer_on));
	return ret ? ret : (ssize_t)count;
}
static DEVICE_ATTR_RW(timer_period_ms);

static ssize_t timer_enable_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	struct vfifo_dev *d = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", READ_ONCE(d->timer_on) ? 1 : 0);
}

static ssize_t timer_enable_store(struct device *dev,
				  struct device_attribute *attr,
				  const char *buf, size_t count)
{
	struct vfifo_dev *d = dev_get_drvdata(dev);
	bool on;
	int ret;

	ret = kstrtobool(buf, &on);
	if (ret)
		return ret;

	/* period 传 0：沿用当前周期 */
	ret = vfifo_set_timer(d, 0, on);
	return ret ? ret : (ssize_t)count;
}
static DEVICE_ATTR_RW(timer_enable);

static ssize_t stats_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	struct vfifo_dev *d = dev_get_drvdata(dev);
	unsigned long flags;
	u64 in, out, ovf;
	unsigned int cap, cnt;

	spin_lock_irqsave(&d->ring_lock, flags);
	in = d->samples_in;
	out = d->samples_out;
	ovf = d->overflows;
	cap = d->capacity;
	cnt = d->count;
	spin_unlock_irqrestore(&d->ring_lock, flags);

	return sysfs_emit(buf,
		"samples_in  : %llu\n"
		"samples_out : %llu\n"
		"overflows   : %llu\n"
		"capacity    : %u\n"
		"count       : %u\n"
		"watermark   : %u\n"
		"mode        : %s\n"
		"period_ms   : %u\n"
		"timer_on    : %u\n"
		"open_count  : %d\n",
		(unsigned long long)in,
		(unsigned long long)out,
		(unsigned long long)ovf,
		cap, cnt,
		READ_ONCE(d->watermark),
		vfifo_mode_names[READ_ONCE(d->mode)],
		READ_ONCE(d->period_ms),
		READ_ONCE(d->timer_on) ? 1 : 0,
		atomic_read(&d->open_count));
}
static DEVICE_ATTR_RO(stats);

static ssize_t samples_in_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct vfifo_dev *d = dev_get_drvdata(dev);
	unsigned long flags;
	u64 v;

	spin_lock_irqsave(&d->ring_lock, flags);
	v = d->samples_in;
	spin_unlock_irqrestore(&d->ring_lock, flags);

	return sysfs_emit(buf, "%llu\n", (unsigned long long)v);
}
static DEVICE_ATTR_RO(samples_in);

static ssize_t samples_out_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct vfifo_dev *d = dev_get_drvdata(dev);
	unsigned long flags;
	u64 v;

	spin_lock_irqsave(&d->ring_lock, flags);
	v = d->samples_out;
	spin_unlock_irqrestore(&d->ring_lock, flags);

	return sysfs_emit(buf, "%llu\n", (unsigned long long)v);
}
static DEVICE_ATTR_RO(samples_out);

static ssize_t overflows_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	struct vfifo_dev *d = dev_get_drvdata(dev);
	unsigned long flags;
	u64 v;

	spin_lock_irqsave(&d->ring_lock, flags);
	v = d->overflows;
	spin_unlock_irqrestore(&d->ring_lock, flags);

	return sysfs_emit(buf, "%llu\n", (unsigned long long)v);
}
static DEVICE_ATTR_RO(overflows);

static struct attribute *vfifo_attrs[] = {
	&dev_attr_capacity.attr,
	&dev_attr_watermark.attr,
	&dev_attr_mode.attr,
	&dev_attr_timer_period_ms.attr,
	&dev_attr_timer_enable.attr,
	&dev_attr_stats.attr,
	&dev_attr_samples_in.attr,
	&dev_attr_samples_out.attr,
	&dev_attr_overflows.attr,
	NULL,
};
ATTRIBUTE_GROUPS(vfifo);

/* ------------------------------------------------------------------ */
/* 模块初始化 / 卸载：错误路径统一走 goto 链，顺序与申请顺序相反      */
/* ------------------------------------------------------------------ */
static int __init vfifo_init(void)
{
	struct vfifo_dev *d;
	int ret;

	d = kzalloc(sizeof(*d), GFP_KERNEL);
	if (!d)
		return -ENOMEM;

	mutex_init(&d->cfg_lock);
	spin_lock_init(&d->ring_lock);
	init_waitqueue_head(&d->readq);
	atomic_set(&d->open_count, 0);
	d->lcg_state = 0x1234abcd;

	if (capacity < 2 || capacity > VFIFO_MAX_CAPACITY) {
		pr_warn("capacity=%u 非法，回退到默认 %u\n",
			capacity, VFIFO_DEF_CAPACITY);
		capacity = VFIFO_DEF_CAPACITY;
	}

	d->ring = kvcalloc(capacity, sizeof(*d->ring), GFP_KERNEL);
	if (!d->ring) {
		ret = -ENOMEM;
		goto err_free;
	}
	d->capacity = capacity;
	d->watermark = 1;		/* 默认 1：来一个样本就唤醒读者 */
	d->mode = VFIFO_MODE_RAW;
	d->period_ms = clamp(timer_period_ms, 1u, VFIFO_MAX_PERIOD_MS);

	/* 1) 申请设备号：让内核分配一个空闲的主设备号 */
	ret = alloc_chrdev_region(&d->devno, 0, 1, VFIFO_NAME);
	if (ret) {
		pr_err("alloc_chrdev_region failed: %d\n", ret);
		goto err_ring;
	}

	/* 2) 初始化并挂上 cdev：把 fops 和设备号绑起来 */
	cdev_init(&d->cdev, &vfifo_fops);
	d->cdev.owner = THIS_MODULE;
	ret = cdev_add(&d->cdev, d->devno, 1);
	if (ret) {
		pr_err("cdev_add failed: %d\n", ret);
		goto err_region;
	}

	/* 3) 建 class，udev/mdev 据此自动 mknod 出 /dev/vfifo0 */
	d->cls = vfifo_class_create();
	if (IS_ERR(d->cls)) {
		ret = PTR_ERR(d->cls);
		pr_err("class_create failed: %d\n", ret);
		goto err_cdev;
	}

	/* 4) 建 device，并顺带创建 sysfs 属性组 */
	d->dev = device_create_with_groups(d->cls, NULL, d->devno, d,
					   vfifo_groups, VFIFO_NAME "%d", 0);
	if (IS_ERR(d->dev)) {
		ret = PTR_ERR(d->dev);
		pr_err("device_create failed: %d\n", ret);
		goto err_class;
	}

	/* 5) 模拟采样源 */
	timer_setup(&d->timer, vfifo_timer_fn, 0);
	if (auto_start)
		vfifo_set_timer(d, 0, true);

	vfifo = d;

	pr_info("loaded: major=%d minor=%d capacity=%u period=%ums auto_start=%d\n",
		MAJOR(d->devno), MINOR(d->devno), d->capacity, d->period_ms,
		auto_start ? 1 : 0);
	pr_info("device node: /dev/%s0, sysfs: /sys/class/%s/%s0\n",
		VFIFO_NAME, VFIFO_NAME, VFIFO_NAME);
	return 0;

err_class:
	class_destroy(d->cls);
err_cdev:
	cdev_del(&d->cdev);
err_region:
	unregister_chrdev_region(d->devno, 1);
err_ring:
	kvfree(d->ring);
err_free:
	kfree(d);
	return ret;
}

static void __exit vfifo_exit(void)
{
	struct vfifo_dev *d = vfifo;

	if (!d)
		return;

	/* 顺序很关键：先停生产源，再叫醒阻塞的读者，最后拆注册 */
	WRITE_ONCE(d->timer_on, false);
	vfifo_timer_delete_sync(&d->timer);

	WRITE_ONCE(d->removing, true);
	wake_up_interruptible_all(&d->readq);

	device_destroy(d->cls, d->devno);
	class_destroy(d->cls);
	cdev_del(&d->cdev);
	unregister_chrdev_region(d->devno, 1);
	kvfree(d->ring);
	kfree(d);

	vfifo = NULL;
	pr_info("unloaded\n");
}

module_init(vfifo_init);
module_exit(vfifo_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("YG");
MODULE_DESCRIPTION("vfifo: 虚拟采样 FIFO 字符设备驱动 (cdev + ioctl + sysfs + 阻塞读)");
MODULE_VERSION("1.0");
