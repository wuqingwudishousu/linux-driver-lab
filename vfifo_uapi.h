/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * vfifo_uapi.h - 内核态与用户态共享的 ABI 定义
 *
 * 设计约定（面试会问）：
 *   1. 只使用定长类型 __u8/__u32/__s32/__u64，不用 int/long/指针。
 *      这样 32 位用户态程序与 64 位内核看到的结构体布局完全一致，
 *      驱动不需要再为 compat_ioctl 写一份结构体转换代码。
 *   2. 结构体保持 8 字节对齐、显式无空洞（或用 memset 清零后再拷贝，
 *      避免内核栈上的填充字节泄漏到用户态）。
 *   3. ioctl 命令号按 _IO/_IOR/_IOW 编码，自带方向与大小，
 *      内核可用 _IOC_DIR/_IOC_SIZE 做基本校验。
 */
#ifndef _VFIFO_UAPI_H
#define _VFIFO_UAPI_H

#include <linux/types.h>
#include <linux/ioctl.h>

#define VFIFO_IOC_MAGIC   'V'
#define VFIFO_IOC_MAXNR   7

/* 一次采样：固定 16 字节 */
struct vfifo_sample {
	__u64 timestamp_ns;	/* 采样时刻，ktime_get_ns() 的单调纳秒 */
	__s32 channel;		/* 通道号 0..3 */
	__s32 value;		/* 采样值 -512..511 */
};

/* 运行时统计快照 */
struct vfifo_stats {
	__u64 samples_in;	/* 进入驱动并被写入环形缓冲的样本数 */
	__u64 samples_out;	/* 被用户态读走的样本数 */
	__u64 overflows;	/* 缓冲满而被驱动丢弃的样本写入次数（write 短写不算剩余用户样本） */
	__u32 capacity;		/* 环形缓冲深度（样本个数） */
	__u32 count;		/* 当前缓冲内样本数 */
	__u32 watermark;	/* 就绪水位：count >= watermark 时读写端被唤醒 */
	__u32 mode;		/* enum vfifo_mode */
	__u32 period_ms;	/* 模拟采样源周期，毫秒 */
	__u32 timer_on;		/* 模拟采样源是否使能 */
};

/* 模拟采样源（对应真实硬件的采样中断）配置 */
struct vfifo_timer_cfg {
	__u32 period_ms;	/* 0 表示保持当前周期 */
	__u32 enable;		/* 1 启动，0 停止 */
};

enum vfifo_mode {
	VFIFO_MODE_RAW = 0,	/* 原样输出 */
	VFIFO_MODE_ABS = 1,	/* 取绝对值 */
	VFIFO_MODE_INVERT = 2,	/* 取反 */
};

#define VFIFO_IOC_RESET         _IO(VFIFO_IOC_MAGIC, 1)
#define VFIFO_IOC_GET_STATS     _IOR(VFIFO_IOC_MAGIC, 2, struct vfifo_stats)
#define VFIFO_IOC_SET_WATERMARK _IOW(VFIFO_IOC_MAGIC, 3, __u32)
#define VFIFO_IOC_SET_MODE      _IOW(VFIFO_IOC_MAGIC, 4, __u32)
#define VFIFO_IOC_SET_CAPACITY  _IOW(VFIFO_IOC_MAGIC, 5, __u32)
#define VFIFO_IOC_GET_CAPACITY  _IOR(VFIFO_IOC_MAGIC, 6, __u32)
#define VFIFO_IOC_SET_TIMER     _IOW(VFIFO_IOC_MAGIC, 7, struct vfifo_timer_cfg)

#endif /* _VFIFO_UAPI_H */
