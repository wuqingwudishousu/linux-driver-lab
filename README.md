# vfifo — 虚拟采样 FIFO 字符设备驱动

> 一个能讲 20 分钟的 Linux 内核驱动项目：字符设备 + ioctl + sysfs + 阻塞读/poll + 并发保护。
> 目标不是"能跑"，而是面试官问任何一层你都能答上来。

---

## 0. 执行路线（4 个晚上，每晚 2 小时）

| 晚上 | 干什么 | 验收标准 |
|---|---|---|
| **D1** | 装虚拟机 + 装头文件 + `make` 出 `vfifo.ko` + `insmod` 看到 dmesg + `ls -l /dev/vfifo0` | 能加载/卸载，节点自动出现 |
| **D2** | 跑 `test/vfifo_test`，改 `capacity`/`watermark`/`mode` 看行为变化；用 `dmesg -w` 对着日志走一遍 ioctl 流程 | 38 项全过，能手画数据流 |
| **D3** | 读 `vfifo.c`，把 INTERVIEW.md 的 Q1/Q9/Q12 自问自答一遍；故意改坏两处（把 `if (done) break;` 删掉、把 `spin_lock_irqsave` 换成 `spin_lock`）看现象 | 能讲清每个 bug 的成因 |
| **D4** | 加一个自己想的 feature（推荐：多实例 / `mmap` / `platform driver` 三选一），写进简历 | 简历条目定稿，能讲 2 分钟 |

> 只做 D1+D2 也够面试用了；D3 决定你能不能扛住追问；D4 决定简历有没有区分度。

---

## 1. 它解决什么问题

真实嵌入式板子上，传感器（ADC/IMU/编码器）通过硬件中断或 DMA 往内核里送采样点，
应用层用 `read()` 取数据。这个项目把"硬件"换成一个内核定时器，其余全是真实驱动写法：

```
   用户态                                 内核态
┌──────────────┐   open/ioctl/read/write  ┌──────────────────────────────────┐
│ vfifo_test   │ ───────────────────────► │ VFS  (sys_read / sys_ioctl ...)  │
│ (测试程序)   │                          │   │                              │
│ 或 cat/echo  │ ◄─────────────────────── │   ▼                              │
└──────────────┘      copy_to_user        │ file_operations (vfifo_fops)     │
       ▲                                  │   ├── read   ← wait_queue 阻塞   │
       │                                  │   ├── write  → 注入样本          │
   sysfs 属性                             │   ├── poll   → epoll 就绪        │
┌──────────────┐                          │   └── unlocked_ioctl = 配置/统计 │
│ /sys/class/  │ ◄── DEVICE_ATTR_RW/RO ── │        │                         │
│  vfifo/      │                          │        ▼                         │
│  vfifo0/     │                          │  ┌───────────────────┐           │
│  stats ...   │                          │  │ 环形缓冲 (ring)   │           │
└──────────────┘                          │  │ head/tail/count   │           │
                                          │  └─────▲──────┬──────┘           │
                                          │        │      │                  │
                                          │  spinlock_irqsave                │
                                          │        │      │                  │
                                          │  timer_list 回调（软中断上下文） │
                                          │  = 模拟硬件采样中断              │
                                          └──────────────────────────────────┘
```

一个 16 字节的采样点 `{ u64 timestamp_ns; s32 channel; s32 value; }` 在
`硬件/定时器 → 环形缓冲 → 用户态` 之间流动，`ioctl` 管配置、`sysfs` 管观测。

---

## 2. 目录结构

```
linux-driver-lab/
├── vfifo.c              # 驱动主体（~990 行，分 8 个带注释的段落）
├── vfifo_uapi.h         # 内核/用户态共享 ABI（定长类型 + ioctl 编码）
├── Makefile             # kbuild 封装：module / userspace / check / load
├── SETUP-WIN11.md       # Windows 宿主机从零搭环境的专属步骤（先看这个）
├── test/
│   ├── vfifo_test.c     # 用户态验收测试：8 组场景 38 项断言
│   └── Makefile
├── scripts/
│   ├── vm-first-run.sh  # 虚拟机里一条命令：装依赖→编译→加载→测试
│   └── demo.sh          # 演示脚本（面试现场照着敲）
├── README.md            # 本文：环境搭建 + 逐条验收
└── INTERVIEW.md         # 面试问答手册（30 问 + 简历写法 + 追问防御）
```

---

## 3. 环境搭建：VirtualBox + Ubuntu 22.04

> **Windows 用户先看 [SETUP-WIN11.md](SETUP-WIN11.md)** —— 里面是按你机器实际配置探测后写的
> 分步指引，含 VirtualBox 与 Windows 虚拟化平台的冲突处理、虚拟机参数、最容易卡住的 5 个点。
>
> WSL2 不行：它没有匹配的 `linux-headers`，也不允许随便 `insmod`。老老实实开虚拟机。

### 3.1 装虚拟机

| 项 | 建议值 | 说明 |
|---|---|---|
| 虚拟机软件 | VirtualBox 7.x / VMware Workstation | 都行 |
| 系统 | Ubuntu 22.04.4 LTS Desktop | 内核 5.15，本项目的主验证环境 |
| 内存 | 4096 MB | 编译内核模块很吃内存 |
| CPU | 2 核，开启 VT-x/AMD-V + 嵌套分页 | 否则编译慢到怀疑人生 |
| 磁盘 | 25 GB | 动态分配即可 |

### 3.2 装编译环境

```bash
sudo apt update
sudo apt install -y build-essential linux-headers-$(uname -r) git vim
uname -r                                   # 记住这个版本
ls /lib/modules/$(uname -r)/build/Makefile # 存在就说明头文件装好了
```

### 3.3 把代码弄进虚拟机（三种方式任选）

```bash
# A. VirtualBox 共享文件夹（推荐，改代码不用来回拷）
#    设备 → 共享文件夹 → 添加 F:\Deepseek → 勾选"自动挂载"
sudo mkdir -p /mnt/host && sudo mount -t vboxsf Deepseek /mnt/host
cp -r /mnt/host/linux-driver-lab ~/ && cd ~/linux-driver-lab

# B. scp（虚拟机上装 openssh-server，桥接网络）
scp -r linux-driver-lab user@<VM_IP>:~/

# C. 最土但最快：直接把 vfifo-driver-lab.zip 拖进虚拟机桌面再解压
```

### 3.4 编译

```bash
cd ~/linux-driver-lab
make                 # 产出 vfifo.ko + test/vfifo_test
file vfifo.ko        # 应显示 "ELF 64-bit LSB relocatable ... relocatable"
modinfo ./vfifo.ko   # 看 license / parm / description
```

---

## 4. 验收流程（按顺序敲，每步都有"应该看到什么"）

### 4.1 加载模块

```bash
sudo insmod vfifo.ko capacity=64 auto_start=0
lsmod | grep vfifo
sudo dmesg | tail -n 3
```

期望日志：

```
vfifo: loaded: major=511 minor=0 capacity=64 period=100ms auto_start=0
vfifo: device node: /dev/vfifo0, sysfs: /sys/class/vfifo/vfifo0
```

> 主设备号是内核动态分配的，你机器上不一定是 511。

### 4.2 确认设备节点（udev 自动建）

```bash
ls -l /dev/vfifo0
cat /proc/devices | grep vfifo
```

期望：`crw------- 1 root root 511, 0 ... /dev/vfifo0`

普通用户要免 sudo，加 udev 规则：

```bash
echo 'KERNEL=="vfifo*", SUBSYSTEM=="vfifo", MODE="0666"' | \
  sudo tee /etc/udev/rules.d/99-vfifo.rules
sudo udevadm control --reload && sudo udevadm trigger
```

### 4.3 sysfs：改配置 + 看统计

```bash
S=/sys/class/vfifo/vfifo0
ls $S
# capacity  mode  overflows  samples_in  samples_out  stats
# timer_enable  timer_period_ms  watermark

echo 1  | sudo tee $S/timer_enable      # 启动模拟采样源
echo 10 | sudo tee $S/timer_period_ms   # 10ms 一个样本
sleep 0.5
cat $S/stats
```

期望 `stats` 里 `samples_in` 已经 40 多，`count` 逼近 capacity（因为没人读）。

```bash
echo abs | sudo tee $S/mode    # 输出取绝对值
cat $S/mode                    # abs
echo 128 | sudo tee $S/capacity 2>/dev/null || echo "容量非空时会 -EBUSY，符合设计"
```

### 4.4 跑用户态测试

```bash
make -C test          # 或 make 一起编
sudo ./test/vfifo_test
```

期望结尾：

```
===== 结果: 38 项检查, 0 项失败 =====
全部通过 —— 驱动行为符合设计
```

逐项看它在验什么：

| 序号 | 验证点 | 对应内核知识 |
|---|---|---|
| 1 | `GET_STATS` 双向拷贝、非法命令返回 `ENOTTY` | ioctl 命令号编码 `_IOC_TYPE/_IOC_NR` |
| 2 | 写 8 个样本读回逐字节一致 | `copy_from_user` / `copy_to_user` |
| 3 | `watermark=4` + `poll()` 在 4 个样本后返回 | `wait_queue` + `poll_wait` + `EPOLLIN` |
| 4 | 容量 8 写 32 → short write，`overflows==2` | 满缓冲策略、`-ENOSPC` |
| 5 | 非空时改容量 `EBUSY`，越界 `EINVAL` | 错误路径设计、`EINVAL` 约定 |
| 6 | `abs`/`invert` 模式变换 | 配置项与数据通路的耦合 |

### 4.5 卸载

```bash
sudo rmmod vfifo
sudo dmesg | tail -n 2
```

验证引用计数（这是加分演示）：

```bash
sudo insmod vfifo.ko
sudo cat /dev/vfifo0 &     # 后台占住一个 fd（会阻塞在 read 上）
sudo rmmod vfifo           # 报 "Module vfifo is in use"
kill %1
sudo rmmod vfifo           # 这次成功
```

### 4.6 一次性演示脚本

```bash
bash scripts/vm-first-run.sh   # 首次部署：装依赖→编译→加载→测试 一条龙
bash scripts/demo.sh           # 全流程演示 + 自动卸载
bash scripts/demo.sh keep      # 演示完留着，自己继续 play
```

---

## 5. 设计决策（面试被问"为什么这么写"时的答案）

| 决策 | 选择 | 理由 |
|---|---|---|
| 设备注册 | `alloc_chrdev_region` + `cdev_init/cdev_add` | 现代写法；`register_chrdev` 是 2.6 前老接口，占满 256 个次设备号 |
| 设备节点 | `class_create` + `device_create_with_groups` | 交给 udev/mdev 建节点，驱动不碰 `/dev`；顺手挂 sysfs 属性组 |
| ABI | `__u64/__s32` 定长类型 | 32/64 位布局一致，免写 `compat_ioctl` 的结构体转换 |
| ioctl 编码 | `_IO/_IOR/_IOW` + 魔数 `'V'` | 命令号自带方向与大小，可用 `_IOC_DIR/_IOC_SIZE` 做合法性校验 |
| 缓冲结构 | 环形队列 + `count` 变量 | `count` 区分空/满，避免"留一个空位"法的容量浪费 |
| 满策略 | 丢新 + `overflows++` | 传感器场景宁可丢新也不要把旧数据踩掉（时序分析要连续）；`write` 满时短写返回，不吞掉用户剩下的数据 |
| 热路径锁 | `spinlock_irqsave` | 生产端在软中断上下文（timer），消费端在进程上下文，必须关本地中断 |
| 配置锁 | `mutex` | 扩容要 `kvcalloc`（可能睡眠），软中断路径不碰它，无死锁 |
| 唤醒策略 | `watermark` 水位 | 高频小样本时批量唤醒，减少调度开销；默认 1 保持低延迟 |
| 短读语义 | 有数据立即返回 | 字符设备语义"有多少给多少"，凑满用户缓冲区会永久阻塞 |
| 读模式 | 阻塞 + `O_NONBLOCK` | 阻塞读是 `read()` 最自然的语义；非阻塞给事件循环用 |

---

## 6. 踩坑清单（真跑的时候大概率会遇到）

| 现象 | 原因 | 解决 |
|---|---|---|
| VirtualBox 启动报 `VT-x is not available (VERR_VMX_NO_VMX)` | Windows 的 VMP/Hyper-V 占着虚拟化 | 见 [SETUP-WIN11.md](SETUP-WIN11.md) 第 0 步 |
| `insmod: ERROR: ... Operation not permitted`，dmesg 提示 `Loading of unsigned module is rejected` | 客户机开了 Secure Boot，未签名模块被拒 | 关虚拟机 → 设置 → 系统 → 主板 → 取消"启用安全启动" |
| `make` 报 `/lib/modules/.../build: No such file` | 没装内核头文件 | `sudo apt install linux-headers-$(uname -r)` |
| `insmod: ERROR: could not insert module: Invalid parameters` | 模块参数类型/范围不对 | 检查 `insmod vfifo.ko capacity=64`；容量非法会 `pr_warn` 回退默认值 |
| `modprobe vfifo` 报 not found | 模块不在 `/lib/modules/.../` 下 | 用 `sudo insmod ./vfifo.ko`，或 `make install` 后再 `depmod -a` |
| `/dev/vfifo0` 不存在 | udev 没跑 / 内核里 `device_create` 失败 | `sudo dmesg | tail`；虚拟机装的是 server 版可能没 udev，装 `udev` 或用 `mknod` 手动建 |
| 升级内核后编译报错一堆 | 头文件版本和运行内核不匹配 | `sudo apt install linux-headers-$(uname -r)` 然后**重启** |
| 测试程序 `Permission denied` | 节点权限 0600 | 加 udev 规则，或 `sudo ./vfifo_test` |
| `rmmod: ERROR: Module vfifo is in use` | 还有进程占着 fd | `sudo lsof /dev/vfifo0` 找到并退出 |
| 读不到数据，一直卡住 | 模拟采样源没启动 | `echo 1 > timer_enable`，或 `cat stats` 看 `samples_in` |
| 内核 oops / 卡死 | 大概率是锁用错（在软中断里睡眠） | 开 `CONFIG_DEBUG_ATOMIC_SLEEP`、`lockdep` 复现 |

---

## 7. 自测与静态检查（加分项，面试可以主动说）

```bash
# 0. 先装静态检查工具（一次就够）
sudo apt install -y sparse

# 1. sparse 静态检查（抓 __user 指针误用、锁上下文问题）
make check

# 2. 用 lockdep + KASAN 跑一遍（Ubuntu 发行内核已带 lockdep）
sudo dmesg -C
sudo insmod vfifo.ko && sudo ./test/vfifo_test && sudo rmmod vfifo
sudo dmesg | grep -iE 'BUG|WARNING|possible|deadlock' || echo "无告警"

# 3. dynamic debug 打开 pr_debug
echo 'module vfifo +p' | sudo tee /sys/kernel/debug/dynamic_debug/control

# 4. 观测 ioctl 路径（ftrace）
sudo trace-cmd record -p function -l 'vfifo_*' ./test/vfifo_test
```

---

## 8. 接下来可以加的feature（按性价比排序）

1. **`mmap` 零拷贝**：把环形缓冲直接映射给用户态，去掉 `copy_to_user`。会引出 `remap_pfn_range`、`vm_operations_struct`。
2. **改写成 platform driver + 设备树**：`of_match_table`、`platform_get_irq`、`request_irq` + 上半部/下半部（`tasklet`/`workqueue`/`threaded irq`）。这一步最像"真驱动"。
3. **接 IIO 框架**：`iio_dev` + `iio_chan_spec`，把 `read()` 换成 `iio_buffer`。这会让你在面试里能聊"为什么不该自己造轮子"。
4. **debugfs 节点**：直接 dump 环形缓冲内容，比 sysfs 适合大块数据。
5. **KUnit 单元测试**：把环形缓冲逻辑抽出来做纯函数测试，展示测试意识。
