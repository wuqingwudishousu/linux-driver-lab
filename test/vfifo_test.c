/*
 * vfifo_test.c - vfifo 驱动用户态验收测试
 *
 * 覆盖 8 组场景，正好对应面试会被追问的点：
 *   1. ioctl 双向数据（GET_STATS 出、SET_* 入）+ 命令号校验
 *   2. write → 环形缓冲 → read 的完整数据通路（copy_*_user 正确性）
 *   3. 阻塞读 + watermark 水位 + poll/epoll 就绪通知
 *   4. 缓冲溢出策略（丢新 + overflows 计数）与 short write
 *   5. 运行时改容量（-EBUSY / -EINVAL 错误路径）
 *   6. 输出模式变换（raw/abs/invert）
 *
 * 编译： make -C test      或 gcc -O2 -Wall -I.. -o vfifo_test vfifo_test.c
 * 运行： sudo ./vfifo_test  （或先给 /dev/vfifo0 加 udev 规则免 sudo）
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include "vfifo_uapi.h"

#define DEV_PATH "/dev/vfifo0"

static int failures;
static int checks;

#define CHECK(cond, fmt, ...)						\
	do {								\
		checks++;						\
		if (cond) {						\
			printf("  [ OK ] " fmt "\n", ##__VA_ARGS__);	\
		} else {						\
			printf("  [FAIL] " fmt "  (errno=%d %s)\n",	\
			       ##__VA_ARGS__, errno, strerror(errno));	\
			failures++;					\
		}							\
	} while (0)

static int get_stats(int fd, struct vfifo_stats *st)
{
	memset(st, 0xAA, sizeof(*st));	/* 脏数据：验证内核是否真的写满 */
	return ioctl(fd, VFIFO_IOC_GET_STATS, st);
}

static int set_u32(int fd, unsigned long req, unsigned int v)
{
	return ioctl(fd, req, &v);
}

static long ms_since(const struct timespec *t0)
{
	struct timespec t1;

	clock_gettime(CLOCK_MONOTONIC, &t1);
	return (t1.tv_sec - t0->tv_sec) * 1000L +
	       (t1.tv_nsec - t0->tv_nsec) / 1000000L;
}

int main(void)
{
	struct vfifo_sample in[32], out[32];
	struct vfifo_timer_cfg tc;
	struct vfifo_stats st;
	struct pollfd pfd;
	struct timespec t0;
	int fd, ret, i;
	ssize_t n;

	setvbuf(stdout, NULL, _IONBF, 0);

	printf("===== vfifo 驱动用户态测试 =====\n");

	/* ---------- 0. open ---------- */
	fd = open(DEV_PATH, O_RDWR);
	if (fd < 0) {
		printf("[FATAL] open %s 失败: %s\n", DEV_PATH, strerror(errno));
		printf("        检查: lsmod | grep vfifo ; ls -l /dev/vfifo0 ; dmesg | tail\n");
		return 1;
	}
	CHECK(fd >= 0, "open(\"%s\", O_RDWR) = %d", DEV_PATH, fd);

	/* ---------- 1. ioctl 出方向：GET_STATS ---------- */
	printf("\n-- 1. ioctl GET_STATS（内核 -> 用户）--\n");
	ret = get_stats(fd, &st);
	CHECK(ret == 0, "ioctl(GET_STATS) = %d", ret);
	printf("         capacity=%u count=%u watermark=%u mode=%u period_ms=%u timer_on=%u\n",
	       st.capacity, st.count, st.watermark, st.mode, st.period_ms,
	       st.timer_on);
	CHECK(st.capacity >= 2 && st.capacity <= 8192,
	      "capacity=%u 在合法区间", st.capacity);
	CHECK(st.mode <= VFIFO_MODE_INVERT, "mode=%u 合法", st.mode);

	/* 非法命令号应返回 ENOTTY（_IOC_TYPE 校验生效） */
	errno = 0;
	ret = ioctl(fd, _IO('X', 1), NULL);
	CHECK(ret == -1 && errno == ENOTTY,
	      "非法命令 _IO('X',1) 被拒绝 → ENOTTY (ret=%d errno=%d)", ret, errno);

	/* ---------- 2. 先停掉模拟采样源，保证后面是确定性的 ---------- */
	printf("\n-- 2. 关闭模拟采样源 + 复位 --\n");
	tc.period_ms = 0;
	tc.enable = 0;
	ret = ioctl(fd, VFIFO_IOC_SET_TIMER, &tc);
	CHECK(ret == 0, "ioctl(SET_TIMER disable) = %d", ret);
	ret = ioctl(fd, VFIFO_IOC_RESET, NULL);
	CHECK(ret == 0, "ioctl(RESET) = %d", ret);
	ret = set_u32(fd, VFIFO_IOC_SET_WATERMARK, 1);
	CHECK(ret == 0, "ioctl(SET_WATERMARK=1) = %d", ret);

	/* ---------- 3. write -> ring -> read 数据通路 ---------- */
	printf("\n-- 3. write/read 数据通路往返校验 --\n");
	for (i = 0; i < 8; i++) {
		in[i].timestamp_ns = 1000000ULL + (unsigned)i * 1000;
		in[i].channel = i % 4;
		in[i].value = i * 10 - 35;
	}
	n = write(fd, in, 8 * sizeof(in[0]));
	CHECK(n == (ssize_t)(8 * sizeof(in[0])),
	      "write(8 个样本) = %zd 字节 (期望 %zu)", n, 8 * sizeof(in[0]));

	ret = get_stats(fd, &st);
	CHECK(ret == 0 && st.count == 8, "写入后 count=%u (期望 8)", st.count);

	n = read(fd, out, sizeof(out));
	CHECK(n == (ssize_t)(8 * sizeof(out[0])),
	      "read = %zd 字节 (期望 %zu)", n, 8 * sizeof(out[0]));
	CHECK(memcmp(in, out, 8 * sizeof(in[0])) == 0,
	      "读回数据与写入完全一致（copy_to_user/copy_from_user 无误）");
	CHECK(out[0].value == -35 && out[7].value == 35,
	      "边界样本值正确: out[0]=%d out[7]=%d", out[0].value, out[7].value);

	/* ---------- 4. 阻塞读 + watermark + poll ---------- */
	printf("\n-- 4. watermark + poll 就绪通知 --\n");
	ret = set_u32(fd, VFIFO_IOC_SET_WATERMARK, 4);
	CHECK(ret == 0, "ioctl(SET_WATERMARK=4) = %d", ret);

	tc.period_ms = 5;		/* 5ms 一个样本，4 个约 20ms */
	tc.enable = 1;
	ret = ioctl(fd, VFIFO_IOC_SET_TIMER, &tc);
	CHECK(ret == 0, "ioctl(SET_TIMER period=5ms enable) = %d", ret);

	pfd.fd = fd;
	pfd.events = POLLIN;
	pfd.revents = 0;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	ret = poll(&pfd, 1, 1000);
	CHECK(ret == 1 && (pfd.revents & POLLIN),
	      "poll(POLLIN) 返回 %d, revents=0x%x，耗时 %ldms",
	      ret, pfd.revents, ms_since(&t0));

	n = read(fd, out, 4 * sizeof(out[0]));
	CHECK(n == (ssize_t)(4 * sizeof(out[0])),
	      "count 达到 watermark 后 read 一次取走 4 个样本 (%zd 字节)", n);
	CHECK(out[0].timestamp_ns <= out[3].timestamp_ns,
	      "样本时间戳单调不减（%.0f <= %.0f）",
	      (double)out[0].timestamp_ns, (double)out[3].timestamp_ns);

	/* ---------- 5. 溢出策略：丢新 + overflows 计数 ---------- */
	printf("\n-- 5. 缓冲溢出策略 --\n");
	tc.enable = 0;
	ioctl(fd, VFIFO_IOC_SET_TIMER, &tc);
	ioctl(fd, VFIFO_IOC_RESET, NULL);

	ret = set_u32(fd, VFIFO_IOC_SET_CAPACITY, 8);
	CHECK(ret == 0, "ioctl(SET_CAPACITY=8) = %d", ret);

	ret = set_u32(fd, VFIFO_IOC_SET_WATERMARK, 1);
	CHECK(ret == 0, "ioctl(SET_WATERMARK=1) = %d", ret);

	memset(in, 0, sizeof(in));
	n = write(fd, in, 32 * sizeof(in[0]));
	CHECK(n == (ssize_t)(8 * sizeof(in[0])),
	      "容量 8 时写 32 个样本 → short write %zd 字节（丢新策略）", n);

	errno = 0;
	n = write(fd, in, sizeof(in[0]));
	CHECK(n == -1 && errno == ENOSPC,
	      "缓冲满后 write → -1/ENOSPC (ret=%zd errno=%d)", n, errno);

	ret = get_stats(fd, &st);
	/*
	 * overflows 统计的是"被驱动丢弃的写入尝试"：write 一遇到满就短写返回，
	 * 用户态剩下的 24 个样本并没有交给驱动（由应用负责重试），不算丢弃。
	 * 所以这里只会有 2 次：32 样本那次 write 的首次失败 + 紧接着的 1 次失败写。
	 */
	CHECK(ret == 0 && st.overflows == 2,
	      "overflows=%llu（期望 2：短写只尝试到第一个满样本；再追加 1 次失败写）",
	      (unsigned long long)st.overflows);
	CHECK(st.count == 8, "count=%u（期望 8）", st.count);

	/* ---------- 6. 运行时改容量：错误路径 ---------- */
	printf("\n-- 6. 改容量的错误路径 --\n");
	errno = 0;
	ret = set_u32(fd, VFIFO_IOC_SET_CAPACITY, 16);
	CHECK(ret == -1 && errno == EBUSY,
	      "缓冲非空时改容量 → -1/EBUSY (ret=%d errno=%d)", ret, errno);

	ioctl(fd, VFIFO_IOC_RESET, NULL);
	errno = 0;
	ret = set_u32(fd, VFIFO_IOC_SET_CAPACITY, 0);
	CHECK(ret == -1 && errno == EINVAL,
	      "容量 0 → -1/EINVAL (ret=%d errno=%d)", ret, errno);

	errno = 0;
	ret = set_u32(fd, VFIFO_IOC_SET_CAPACITY, 999999);
	CHECK(ret == -1 && errno == EINVAL,
	      "容量 999999 超上限 → -1/EINVAL (ret=%d errno=%d)", ret, errno);

	ret = set_u32(fd, VFIFO_IOC_SET_CAPACITY, 16);
	CHECK(ret == 0, "缓冲已空 → 改容量成功 = %d", ret);
	ret = get_stats(fd, &st);
	CHECK(ret == 0 && st.capacity == 16, "capacity 现为 %u（期望 16）", st.capacity);

	/* ---------- 7. 输出模式变换 ---------- */
	printf("\n-- 7. 输出模式变换（raw/abs/invert）--\n");
	ioctl(fd, VFIFO_IOC_RESET, NULL);
	set_u32(fd, VFIFO_IOC_SET_WATERMARK, 1);

	ret = set_u32(fd, VFIFO_IOC_SET_MODE, VFIFO_MODE_ABS);
	CHECK(ret == 0, "ioctl(SET_MODE=ABS) = %d", ret);
	in[0].timestamp_ns = 42;
	in[0].channel = 0;
	in[0].value = -123;
	n = write(fd, in, sizeof(in[0]));
	CHECK(n == (ssize_t)sizeof(in[0]), "ABS 模式写入返回 %zd 字节", n);
	n = read(fd, out, sizeof(out[0]));
	CHECK(n == (ssize_t)sizeof(out[0]) && out[0].value == 123,
	      "ABS 模式: 写入 -123 → 读出 %d", out[0].value);

	ret = set_u32(fd, VFIFO_IOC_SET_MODE, VFIFO_MODE_INVERT);
	CHECK(ret == 0, "ioctl(SET_MODE=INVERT) = %d", ret);
	in[0].value = 123;		/* 换一个能区分两种模式的值 */
	n = write(fd, in, sizeof(in[0]));
	n = read(fd, out, sizeof(out[0]));
	CHECK(n == (ssize_t)sizeof(out[0]) && out[0].value == -123,
	      "INVERT 模式: 写入 123 → 读出 %d", out[0].value);

	ret = set_u32(fd, VFIFO_IOC_SET_MODE, VFIFO_MODE_RAW);
	CHECK(ret == 0, "恢复 RAW 模式 = %d", ret);
	errno = 0;
	ret = set_u32(fd, VFIFO_IOC_SET_MODE, 99);
	CHECK(ret == -1 && errno == EINVAL, "mode=99 非法 → -1/EINVAL (ret=%d)", ret);

	/* ---------- 8. 收尾 ---------- */
	printf("\n-- 8. 收尾 --\n");
	ret = ioctl(fd, VFIFO_IOC_RESET, NULL);
	CHECK(ret == 0, "ioctl(RESET) = %d", ret);
	CHECK(close(fd) == 0, "close(fd) = 0");

	printf("\n===== 结果: %d 项检查, %d 项失败 =====\n",
	       checks, failures);
	printf("%s\n", failures ? "存在失败项，请看上面的 [FAIL] 行与 dmesg" :
				 "全部通过 —— 驱动行为符合设计");

	return failures ? 1 : 0;
}
