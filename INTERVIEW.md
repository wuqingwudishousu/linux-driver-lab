# vfifo 项目 · 面试作战手册

> 用法：面试前一天把这篇文章读两遍。**第一遍背结构（1 分钟版 + 分层讲解），第二遍背 Q&A。**
> 面试时不背细节，讲结构和你的取舍，细节等对方追问再给 —— 这才是"了解驱动"的样子。

---

## 一、自我介绍用什么口径（背下来）

### 30 秒版（简历被扫到时）

> 我自己写了一个 Linux 字符设备驱动，虚拟一个采样传感器：设备注册成 `/dev/vfifo0`，
> `file_operations` 里实现了阻塞 `read`、`poll`、`ioctl` 和 `write`；
> 数据走内核态环形缓冲，用自旋锁保护、互斥锁管配置；
> 配置和统计通过 `ioctl` 与 sysfs 两条路径暴露；
> 另外写了用户态测试程序，验证阻塞唤醒、水位通知、溢出策略和错误路径。

### 2 分钟版（"讲讲你这个项目"）

按这 5 层讲，**每层一句，不要展开**：

1. **是什么**：一个字符设备驱动 `vfifo`，给虚拟采样传感器做数据缓冲，应用层用标准 `read()` 取样本。
2. **怎么注册的**：`alloc_chrdev_region` 拿动态主设备号 → `cdev_init/cdev_add` 绑定 `file_operations` → `class_create/device_create` 让 udev 自动生成 `/dev/vfifo0`。
3. **数据怎么流动**：定时器回调（模拟硬件中断）产生 16 字节采样点，进环形缓冲；`read()` 在缓冲为空时用 `wait_queue` 睡眠，有数据被唤醒；用户也可以用 `write()` 反向注入样本做回环测试。
4. **怎么控制**：`ioctl` 用 `_IO/_IOR/_IOW` 编码，提供复位、取统计、设水位、设模式、改容量、开关采样源六个命令；同时在 sysfs 上挂了一组 `DEVICE_ATTR` 属性，`cat` 就能看统计、`echo` 就能改配置。
5. **难点在哪**：并发。生产端在软中断上下文（定时器回调），消费端在进程上下文，所以缓冲用 `spin_lock_irqsave` 保护；配置路径要 `kmalloc` 可能睡眠，用 `mutex`；两把锁的边界就是整个驱动最容易写错的地方。

> 讲完这段停下来。面试官一定会挑一个点问，见下面 Q&A。

---

## 二、必答 Q&A（按被问概率排序）

### Q1. 字符设备驱动的注册流程？（最高频，必须流畅）

五步，顺序不能乱：

```c
alloc_chrdev_region(&devno, 0, 1, "vfifo");   /* 1. 申请设备号（内核分配主设备号） */
cdev_init(&cdev, &fops);                      /* 2. cdev 与 fops 绑定 */
cdev.owner = THIS_MODULE;
cdev_add(&cdev, devno, 1);                    /* 3. 加入内核，此后 open 能找到驱动 */
cls = class_create("vfifo");                  /* 4. 建 class */
device_create(cls, NULL, devno, NULL, "vfifo%d", 0);  /* 5. 建 device → udev mknod /dev/vfifo0 */
```

卸载严格反序：`device_destroy` → `class_destroy` → `cdev_del` → `unregister_chrdev_region`。

**追问：能不用 cdev 吗？** 能，`register_chrdev(0, "vfifo", &fops)` 一行搞定，但它会占掉主设备号下的 **全部 256 个次设备号**，且不返回 device 对象所以没法挂 sysfs、要自己 `mknod`。生产代码都用 cdev。

**追问：`misc_register` 呢？** 那是给"次要的、只有一个设备"的驱动用的捷径，主设备号固定 10、次设备号动态分配，本质也是 cdev 的封装。想省事可以用，但没法体现你懂注册流程 —— 面试别用。

### Q2. 主设备号、次设备号分别代表什么？

- **主设备号**：对应"哪一个驱动"（哪一个 `file_operations` 集合）。
- **次设备号**：对应"这个驱动管理的第几个设备实例"。

内核用 `dev_t`（32 位：12 位主 + 20 位次）索引 `cdev_map` 找到 `cdev`，再找到 `fops`。
我这个驱动只用一个设备（minor 0），但 `open()` 里用 `container_of(inode->i_cdev, ...)` 反查私有数据 —— 如果以后支持多实例，这段代码一行都不用改，这是写法上的前瞻性。

### Q3. `/dev/vfifo0` 这个节点是谁创建的？

不是我创建的。`device_create()` 会在 sysfs 里建 `/sys/devices/virtual/vfifo/vfifo0`，并向用户态发 **uevent**；udev（或嵌入式里的 mdev）收到后调用 `mknod` 创建设备节点。

**追问：没有 udev 的嵌入式系统怎么办？** 三条路：① 用 devtmpfs（`CONFIG_DEVTMPFS`），内核自己建节点；② 用 busybox 的 mdev 配合 `hotplug`；③ 在启动脚本里 `mknod /dev/vfifo0 c $MAJOR 0`，主设备号从 `/proc/devices` 读。

### Q4. `file_operations` 里你实现了哪些？为什么选这些？

```c
.owner          = THIS_MODULE,      /* 引用计数，防止使用中被 rmmod */
.open/.release  = ...               /* 记录打开计数、初始化私有数据 */
.read           = 阻塞读，取样本
.write          = 注入样本（测试用；真实硬件驱动通常不需要 write）
.poll           = 支持 select/poll/epoll
.unlocked_ioctl = 配置与统计
.compat_ioctl   = 32 位进程兼容
.llseek         = no_llseek         /* 流式设备不支持定位 */
```

**注意 `.owner = THIS_MODULE` 不是摆设**：`chrdev_open` 会 `try_module_get(cdev->owner)`，所以在有 fd 打开时 `rmmod` 会失败 —— README 4.5 有现场演示。

### Q5. `copy_to_user` 为什么不能直接 `*ubuf = x`？

三个理由，答出两个就算过：

1. **用户地址空间和内核地址空间不是一套页表**（哪怕在同一个进程上下文里），内核直接解引用用户指针会访问到错误的物理内存，或者触发缺页 oops。
2. 用户指针可能是**恶意/错误的**（野指针、内核地址）。`copy_*_user` 内部走 `access_ok` + 异常表修复（`extable`），出错只返回未拷贝字节数，不会 oops。
3. 有些平台（ARMv7+/x86 SMAP）**硬件禁止内核访问用户页**，只有 `copy_*_user` 里临时打开 `AC` 标志才行。

**我这个项目里的具体体现**：ioctl 里先用 `access_ok(uarg, _IOC_SIZE(cmd))` 粗校验，再 `copy_from_user`；`GET_STATS` 的结构体先 `memset` 清零 —— 因为结构体可能有填充字节，不清零就把内核栈残留拷给用户态了，这是真实 CVE 的常见成因。

### Q6. ioctl 命令号是怎么编码的？为什么不随便定个数字？

32 位里分四段：

```
 31 30 | 29 ... 16 | 15 ... 8 | 7 ... 0
 dir   |   size    |   type   |  nr
```

- `dir`：方向，`_IOC_NONE/_IOC_READ/_IOC_WRITE/_IOC_READ|WRITE`
- `size`：参数结构体大小（13 位，最大 16KB）
- `type`：魔数，一个字符，我用的 `'V'`
- `nr`：序号，0..255

好处：
1. **不会撞号**：魔数隔离不同驱动。我用 `'V'`，别的驱动用 `'T'`，同一个 fd 上误传别人的命令也能识别。
2. **方向自带**：`_IOR` 表示内核→用户，`_IOW` 表示用户→内核。我的 ioctl 里用 `if (_IOC_DIR(cmd) & _IOC_WRITE) access_ok(...)` 统一处理。
3. **可校验**：`_IOC_TYPE(cmd)` 不等于自己的魔数、`_IOC_NR(cmd)` 超过最大值，直接返回 `-ENOTTY`（测试程序第 1 项就在验这个）。

**方向搞反是经典 bug**：`_IOR` 却往里写数据，用户态传 const 指针就崩了。判断口诀："站在用户态看"：`_IOR` = 用户 read（内核写出去）。

### Q7. `unlocked_ioctl` 和老的 `ioctl` 有什么区别？

老的 `ioctl`（`.ioctl`）进来时内核持有 **BKL（大内核锁）**，等于全局串行化，2.6.36 之后被移除。`unlocked_ioctl` 不加任何锁，**并发安全由你自己负责** —— 所以我在里面动共享状态时都走 `cfg_lock` / `ring_lock`。

### Q8. 32 位程序跑在 64 位内核上，ioctl 会出什么问题？你怎么处理的？

问题：`unsigned long` 是 4 字节 vs 8 字节，结构体里如果有 `long` 或指针，布局就不一样，内核直接把用户态结构体按 64 位解释就错位了。

我的处理：**从根上避免** —— ABI 头文件里只用 `__u32/__s32/__u64`，不用 `long`、不用指针。这样 32/64 位布局一致，`compat_ioctl` 直接转调：

```c
static long vfifo_compat_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
    return vfifo_ioctl(f, cmd, (unsigned long)compat_ptr(arg));
}
```

`compat_ptr()` 的作用是把 32 位指针安全地扩成 64 位（会检查高 32 位为 0）。

**如果结构体里真有指针/`long`**：必须在 `compat_ioctl` 里做一次字段级转换（`compat_ptr`、`compat_uptr_t`、`compat_time_t`），这是很多驱动出漏洞的地方。

### Q9. 阻塞读是怎么实现的？为什么会"丢失唤醒"？

```c
wait_event_interruptible(d->readq, vfifo_ready(d));
```

`wait_event_interruptible` 展开后是：

```c
prepare_to_wait(&wq, &wait, TASK_INTERRUPTIBLE);  /* 1. 进程状态置为可中断睡眠，挂到 wq */
if (!condition)                                    /* 2. 再检查一次条件 */
    schedule();                                    /* 3. 主动让出 CPU */
finish_wait(&wq, &wait);                           /* 4. 摘链、恢复 TASK_RUNNING */
```

**关键在"1 和 2 的顺序"**：先把 wait 项挂到队列，再判断条件。如果反过来（先判条件、再挂队列），中间那一瞬间生产者写入数据并唤醒 —— 唤醒发生在挂队列之前，这个唤醒就丢了，进程睡下去没人再叫它，永久阻塞。

**我的条件判断本身带锁**：`vfifo_ready()` → `vfifo_avail()` 内部 `spin_lock_irqsave`。这样"读 count"和"生产者改 count 并唤醒"之间不会插进来。

**另一个坑：我实现了"短读立即返回"**。最初的版本是循环里一直等凑满用户缓冲区，结果读完最后一批数据后会永久阻塞。改成 `if (done) break;` —— 已经有数据就交出去。这条我在 INTERVIEW 里专门留着当"踩过的坑"讲。

### Q10. `O_NONBLOCK` 在这里是什么语义？

打开时带 `O_NONBLOCK`，缓冲没数据就立刻返回 `-EAGAIN`（不是 `-1/EWOULDBLOCK` 吗？同一个值，`EAGAIN == EWOULDBLOCK`），调用者（比如事件循环）会去 `poll` 等。

实现上就是检查 `filp->f_flags & O_NONBLOCK`，不睡眠直接返回。

### Q11. poll/select/epoll 在驱动侧怎么支持？

```c
static __poll_t vfifo_poll(struct file *filp, struct poll_table_struct *wait)
{
    __poll_t mask = 0;

    poll_wait(filp, &d->readq, wait);       /* 1. 只登记，不睡眠 */
    if (vfifo_avail(d) >= READ_ONCE(d->watermark))
        mask |= EPOLLIN | EPOLLRDNORM;      /* 2. 返回当前就绪状态 */
    if (READ_ONCE(d->removing))
        mask |= EPOLLHUP;
    return mask;
}
```

三个要点：

1. **`poll_wait` 不睡觉**，它只是把当前进程的 wait 项挂到你的等待队列上，真正的睡眠由 VFS 层（`do_select`/`ep_poll`）完成。
2. **顺序必须是"先挂队列、再查状态"**，和 Q9 同一个道理。
3. **返回值是位掩码**，不是错误码；`EPOLLIN`（=`POLLIN`）可读，`EPOLLOUT` 可写，`EPOLLHUP` 对端关闭，`EPOLLERR` 出错。

**epoll 为什么比 select 高效？** select/poll 每次调用都要把整个 fd 集合从用户态拷进内核并线性轮询；epoll 把注册（`epoll_ctl`）和等待（`epoll_wait`）分开，就绪的 fd 由回调放进 ready list，`epoll_wait` 只取就绪链表，复杂度 O(就绪数) 而不是 O(监控数)。

**追问：`EPOLLET` 边沿触发要注意什么？** 就绪通知只来一次，必须一次读到 `EAGAIN` 为止（"读干净"），否则事件永远丢失。我的驱动配合 `O_NONBLOCK` 使用即可。

### Q12. 为什么用自旋锁，不用互斥锁？（并发设计必问）

看我代码里的两把锁：

| 锁 | 用在哪 | 为什么 |
|---|---|---|
| `spinlock_t ring_lock` | 环形缓冲的 head/tail/count/统计 | **生产端在定时器回调里（软中断上下文），不能睡眠**，所以只能自旋锁 |
| `struct mutex cfg_lock` | 改容量、改水位、改模式、开关采样源 | 这些要 `kvcalloc`（可能睡眠），**mutex 才能睡眠**；软中断路径不碰它，所以不违反"中断上下文不能用 mutex" |

**核心判据：这段代码会不会在中断/软中断上下文执行？会 → 只能 spinlock 或 atomic；不会且可能睡眠 → mutex。**

`spin_lock_irqsave` 而不是 `spin_lock`：因为进程上下文里拿锁时如果不关本地中断，中断（或软中断）里同一把锁会死锁 —— 自旋锁在同一 CPU 上不可重入。

```c
spin_lock_irqsave(&d->ring_lock, flags);   /* 关本地中断 + 拿锁 */
...
spin_unlock_irqrestore(&d->ring_lock, flags);
```

**追问：一次性/单核能不能不关中断？** 单核也有软中断抢占，timer 回调正好是软中断（`TIMER_SOFTIRQ`），所以照样要关。

### Q13. 中断上下文为什么不能睡眠？

因为调度器不能在一个"没有 task_struct 关联"的上下文里切换 —— 更准确地说：

1. 软中断/硬中断处理时，当前进程被强行打断，它的 `task_struct` 还在栈上（`current` 指向它，但状态不是它自己的），睡眠会污染那个进程的状态。
2. 硬中断处理时本地中断被关，睡眠需要开中断等事件，物理上等不到 → 死锁。
3. 中断上下文可能持有 rq lock（调度器运行队列锁），睡眠唤醒路径又要拿 rq lock → 死锁。

所以 `kmalloc(GFP_KERNEL)`、`mutex_lock`、`copy_to_user`（可能缺页）在中断上下文都是 BUG。**我只在 timer 回调里 push 数据 + `wake_up_interruptible`，这两件事都不睡眠。**

### Q14. `GFP_KERNEL` 和 `GFP_ATOMIC` 怎么选？

- `GFP_KERNEL`：可以睡眠等待内存回收，只能在进程上下文用。
- `GFP_ATOMIC`：不睡眠，从紧急预留池里抢，可能失败，只在中断上下文/持锁时用。

**我的用法**：初始化、扩容用 `GFP_KERNEL`（进程上下文，允许等）；热路径根本不分配内存 —— 环形缓冲是预分配的，实时路径里做内存分配是驱动大忌（可能阻塞、可能失败、延迟不可控）。

### Q15. `kmalloc` / `vmalloc` / `kvcalloc` 有什么区别？

- `kmalloc`：物理连续，上限通常 4MB（`KMALLOC_MAX_SIZE`），适合 DMA。
- `vmalloc`：虚拟连续、物理可不连续，适合大块，但不能 DMA。
- `kvmalloc/kvcalloc`：先试 `kmalloc`，失败自动退到 `vmalloc`。我用它是因为容量可配到 8192 个样本 × 16 字节 = 128KB，`kmalloc` 大概率成功但大页配置下可能失败。

**追问：为什么用 `kvcalloc` 不用 `kvmalloc`？** 要清零。缓冲里绝不能有前一个用户的内核内存残留 —— 那也是信息泄露。顺带一提 `kvfree()` 可能睡眠（vmalloc 段要拆页表），所以我把 `kvfree(old)` 放在自旋锁外。

### Q16. sysfs 属性怎么写？`DEVICE_ATTR_RW` 展开成什么？

```c
static ssize_t watermark_show(struct device *dev, struct device_attribute *attr, char *buf);
static ssize_t watermark_store(struct device *dev, struct device_attribute *attr,
                               const char *buf, size_t count);
static DEVICE_ATTR_RW(watermark);
```

宏展开成 `struct device_attribute dev_attr_watermark`，其中 `.show = watermark_show, .store = watermark_store`，权限 0644（RW）；`DEVICE_ATTR_RO` 是 0444 只有 show。

然后组成属性组：

```c
static struct attribute *vfifo_attrs[] = { &dev_attr_watermark.attr, ..., NULL };
ATTRIBUTE_GROUPS(vfifo);            /* 生成 vfifo_groups[] */
device_create_with_groups(cls, NULL, devno, d, vfifo_groups, "vfifo%d", 0);
```

**sysfs 三条规矩**（能说出来很加分）：

1. **一个文件一个值**。别塞多行结构化数据（我的 `stats` 是多行，那是教学例外，生产应该用 debugfs）。
2. **buf 只有一页（`PAGE_SIZE`）**，show 必须返回写入的字节数且以 `\n` 结尾；用 `sysfs_emit()` 而不是 `sprintf()`（它知道缓冲区边界，防溢出）。
3. **show/store 里不能做长时间阻塞操作**，也不能回调用户态。而且同一个属性的 show/store 是**串行化**的（kernfs 层有锁）。

**追问：`sysfs_emit` 和 `scnprintf` 区别？** `sysfs_emit` 会检查当前偏移（`PAGE_SIZE` 内），语义上更安全，5.10 引入。我在代码里给老内核做了兼容宏。

**追问：sysfs 属性能不能删？** 能，`device_remove_file()`；但正确做法是把属性挂进 group 交给 `device_destroy` 自动清理，否则容易漏删导致 UAF。

### Q17. sysfs 和 ioctl 都能改配置，为什么两个都做？

好问题，这是我在项目里刻意设计的对比：

| | ioctl | sysfs |
|---|---|---|
| 适合 | 结构化数据、批量、二进制 | 单个标量、人可读、脚本可改 |
| 原子性 | 一次调用一个操作 | 一个属性一个值，多条命令不原子 |
| 调试 | 要写程序 | `cat`/`echo` 就行 |
| ABI 稳定性 | 命令号 + 结构体，改起来要小心 | 属性名一旦暴露就是 ABI |
| 性能 | 高（一次系统调用） | 每次写都要走 kernfs，有锁 |

结论：**数据面走 read/write/ioctl，控制面和观测面走 sysfs**。这也是内核社区的普遍实践（LED、hwmon、IIO 都这么干）。

### Q18. 环形缓冲怎么判断空和满？

两种做法：

1. **留一个空位**：`head == tail` 空，`(head+1)%cap == tail` 满，容量浪费 1。
2. **加 count 变量**（我用的）：`count == 0` 空，`count == capacity` 满。不浪费空间，读写都能 O(1) 判断，代价是多维护一个变量（在锁保护下，没问题）。

**追问：head/tail 会不会溢出？** 用 `% capacity` 就永远在 `[0, capacity)` 内，不会溢出。另一个流派是用无符号自增 + 掩码（要求容量是 2 的幂），省掉取模的除法开销 —— 高频采样场景值得。

### Q19. 缓冲满了怎么办？你的策略是什么？

三种策略：**丢新（我选的）**、**覆盖最旧**、**阻塞生产者**。

- 丢新 + `overflows++`：保持已缓冲数据的时序连续性，应用层能从计数器知道丢了数据。传感器场景合理。
- 覆盖最旧：总是拿到最新数据，适合"只要当前值"的场景（比如按键状态）。
- 阻塞生产者：实时路径上绝不可以（生产者可能在中断里）。

**面试可以主动补一句**：策略应该由使用场景决定，所以更好的设计是把它做成可配置项（我留了 TODO）。

### Q20. 模块卸载时如果有进程还开着设备，会发生什么？

`chrdev_open` 时 `try_module_get(cdev->owner)` 增加了模块引用计数，所以 `rmmod` 会失败并报 `Module vfifo is in use`。这是内核保护机制 —— 否则模块代码被卸载、进程还在调它的 `read`，直接 oops。

**我额外做的**：`removing` 标志 + `wake_up_interruptible_all()`。卸载时先置标志再唤醒所有阻塞读者，让它们从 `wait_event_interruptible` 里醒来并返回（EOF 或 `-ENODEV`），而不是永久卡在睡眠里。这是个很多教学代码会漏掉的细节。

**追问：那 `rmmod -f` 呢？** 强制卸载，内核会检查引用计数为 0 才真正卸载，否则依然失败。别用。

### Q21. 驱动里有哪些竞态来源？

五类，全说出来：

1. **多进程/多线程**同时 `read`/`write`/`ioctl`。
2. **中断/软中断**与进程上下文并发（我的 timer 回调 vs `read`）。
3. **SMP 多核**：同一时刻两个 CPU 都在临界区。
4. **抢占**：进程在临界区被抢占，同一个 CPU 上另一个进程进来。
5. **热插拔/卸载**：`rmmod` 与正在进行的操作并发。

我的对策：`spin_lock_irqsave` 一次性解决 1/2/3/4（关本地中断 + 自旋保护跨核）；`removing` 标志 + 唤醒处理 5。

### Q22. 你的驱动在 SMP 上会不会有可见性问题？

`spin_lock` 自带内存屏障（acquire/release 语义），临界区内的写入对其他 CPU 是可见的。对**不加锁的标量**（`mode`、`watermark`、`timer_on`）我用 `READ_ONCE`/`WRITE_ONCE`，防止编译器把它缓存在寄存器里或做重排。

**追问：为什么不都用 atomic？** `atomic_t` 只保证单个变量的原子性，保护不了"多个字段的一致性"（比如 head 和 count 必须一起改）。复合状态必须靠锁。

### Q23. `container_of` 在这里怎么用的？原理是什么？

```c
struct vfifo_dev *d = container_of(inode->i_cdev, struct vfifo_dev, cdev);
```

原理：用一个"成员指针"减去该成员在结构体内的偏移，得到结构体首地址：

```c
#define container_of(ptr, type, member) \
    ((type *)((char *)(ptr) - offsetof(type, member)))
```

`offsetof` 是编译期常量，所以零运行时开销。这是 Linux 内核"面向对象"的核心技巧 —— 相当于手写 C 的继承（`cdev` 相当于基类，`vfifo_dev` 是子类，`container_of` 相当于向下转型）。

**追问：为什么不用 `filp->private_data` 存？** 我两个都用：`open` 里从 `inode->i_cdev` 反查（因为一个 cdev 可能被多个 inode 引用），存进 `filp->private_data` 给 `read/write/ioctl` 用。

### Q24. 设备号是动态分配的，用户态怎么知道？

三条路：① 读 `/proc/devices`（名字 → 主设备号）；② 读 `/sys/class/vfifo/vfifo0/dev`（格式 `major:minor`）；③ 什么都别管，等 udev 把 `/dev/vfifo0` 建好直接用。

嵌入式里没 udev 就用 ②③ 的 shell 组合：

```sh
MAJOR=$(cat /sys/class/vfifo/vfifo0/dev | cut -d: -f1)
mknod /dev/vfifo0 c $MAJOR 0
```

### Q25. 驱动里怎么做错误处理？

统一用 **goto 链**，且**清理顺序与申请顺序相反**：

```c
ret = alloc_chrdev_region(...);  if (ret) goto err_free;
ret = cdev_add(...);             if (ret) goto err_region;
cls = class_create(...);         if (IS_ERR(cls)) { ret = PTR_ERR(cls); goto err_cdev; }
...
err_class:  class_destroy(cls);
err_cdev:   cdev_del(&cdev);
err_region: unregister_chrdev_region(devno, 1);
err_free:   kfree(d);
return ret;
```

要点：
- 内核风格的返回值是**负 errno**（`-ENOMEM`），不是 `-1` + `errno`。
- 指针型返回用 `ERR_PTR()/IS_ERR()/PTR_ERR()` 三件套，`class_create`/`device_create` 就返回这种。
- **每一条错误路径都必须在真机上跑过** —— 我的测试程序专门测了 `EINVAL/EBUSY/ENOSPC/ENOTTY/ENODEV` 五种错误。

### Q26. 你怎么调试内核模块？

按顺序说，显得有体系：

1. **`printk` 分级**：`pr_info/pr_warn/pr_err`，`pr_fmt` 统一加前缀便于 `grep`。`dmesg -w` 实时看，`dmesg -C` 先清空。
2. **dynamic debug**：`echo 'module vfifo +p' > /sys/kernel/debug/dynamic_debug/control`，`pr_debug` 免重编译打开。
3. **`printk` 的坑**：默认 `console_loglevel` 可能把 `pr_debug` 吞掉；中断上下文里 `printk` 走 lockless 缓冲，别刷屏（会拖慢系统）。
4. **ftrace / trace-cmd**：`trace-cmd record -p function -l 'vfifo_*'` 看函数调用时序，比 printk 无侵入。
5. **静态检查**：`make C=1`（sparse）抓 `__user` 指针误用、锁上下文；`make W=1` 抓编译告警。
6. **运行时检查**：`CONFIG_DEBUG_ATOMIC_SLEEP`（在原子上下文睡眠立刻报）、`lockdep`（锁序死锁）、`KASAN`（越界/UAF）、`KMEMLEAK`。
7. **oops 分析**：看 `RIP` 寄存器 + `Call Trace`，`addr2line -e vfifo.ko <offset>` 定位到行（有 `CONFIG_DEBUG_INFO` 更准）。

### Q27. 如果给你一块真实硬件的采样芯片，你要改哪里？

这题是分水岭，答得出来说明你懂"真驱动"。

1. **注册方式**：改成 `platform_driver` + 设备树 `of_match_table`（或 I2C/SPI 客户端驱动 `i2c_driver`/`spi_driver`）。
2. **中断**：`platform_get_irq()` + `request_irq()`。上半部（hardirq）只做"读状态寄存器 + 时间戳 + 把数据丢进环形缓冲 + 唤醒"，其余（批量处理、上报）放**下半部**：`tasklet`（原子上下文）、`workqueue`（可睡眠）、或 `threaded irq`（`request_threaded_irq`，最现代，可以直接睡眠）。
3. **寄存器访问**：`regmap`（带缓存、位域、总线无关），比裸 `readl/writel` 或 `i2c_smbus_read_byte_data` 干净得多。
4. **DMA**：`dma_alloc_coherent` 分配一致性内存，`dmaengine` 框架配置循环传输，中断里只搬 index。
5. **时钟/电源**：`clk_get/enable`、`regulator`、runtime PM（`pm_runtime_get_sync`）—— 会直接影响功耗指标。
6. **框架选择**：如果是标准传感器，**别自己造字符设备**，用 **IIO 子系统**（`iio_dev` + `iio_chan_spec` + trigger/buffer），用户态直接 `/dev/iio:device0` + `/sys/bus/iio/`。面试官听到你说"该用框架就用框架"会很加分。
7. **`mmap`**：高吞吐场景把 DMA 缓冲 `remap_pfn_range` 映射给用户态，彻底去掉拷贝。

### Q28. 你的环形缓冲是线程安全的，那"多个读者"呢？

我的实现支持多个读者同时 `read`：`vfifo_pop` 在锁内完成"取数据 + 移动 tail + count--"，天然互斥；某个读者抢不到数据就 `continue` 重新等。代价是**没有公平性保证**（可能一个读者抢光）。

**如果要公平**：改成 `wait_event_interruptible_exclusive` + 独占等待队列（`wq_flag`），或者每个 fd 一个私有队列。这是典型的"简单正确 vs 复杂公平"取舍，讲出来就行。

### Q29. 为什么 `read` 的返回值可能是"短读"？

字符设备语义：`read` 返回**实际读到的字节数**，可以小于请求的长度。三种情况会短读：① 缓冲里的数据不够；② 被信号打断（返回已读部分）；③ 拷贝中途用户缓冲区出错。

用户态必须循环读（我的测试程序就是按"读多少算多少"来校验的）。**反过来，如果 `read` 返回 `< 请求长度` 但你确定还有数据，那是驱动的 bug**（可能没正确报告可读）。

### Q30. 这个项目你觉得最大的不足是什么？

（诚实 + 有改进方向，别装完美。）

1. **没有真实硬件的时序约束**：定时器造数据，没有 DMA 半满中断、没有 double buffering，真实的延迟/抖动问题在这里体现不出来。
2. **单实例**：只支持一个设备，多实例要改成 `ida` 分配次设备号 + 每个实例一份私有数据 + 一个 class 下多个 device。
3. **没接 IIO 框架**：自己造轮子，用户在面试官眼里可能是"不知道有现成的"。
4. **没做压力测试**：应该加一个多线程 + 高频 timer 的压测，配合 KASAN/lockdep 跑几小时。

---

## 三、"你踩过什么坑" —— 真故事优先，别编

> **诚实原则**：面试官问这题是在验"是不是你自己写的"。
> 下面故事 1 是实际跑测试时**真的发生并修掉**的；故事 2/3 是编码时**主动规避**的典型坑，
> 讲的时候要说"我提前考虑过/我设计时避开了"，不要说"我遇到过"。

### 故事 1（真实发生）：watermark 导致 read 只返回 1 个样本

- **现象**：首次把驱动跑起来，37 项测试挂 3 项。`poll()` 正确返回可读，但 `read(fd, buf, 64)` 只拿到 16 字节（1 个样本），
  紧接着的时间戳单调性检查也失败（读到的仍是上一轮残留的数组内容），`overflows` 也和预期不符。
- **定位**：`read` 的循环每一轮都用 `vfifo_ready()` 判断，而这个函数要求 `count >= watermark`。
  watermark 设的是 4、缓冲里正好 4 个样本时，读走 1 个后 `count=3 < 4`，循环以为"还不够"就 `break` 了。
- **原因**：把**唤醒水位**当成了**继续出队的条件**。watermark 是给 poll/阻塞唤醒用的阈值，
  一旦被唤醒，应该把缓冲里已有的数据都取给用户（字符设备语义"有多少给多少"）。
- **修法**：拆成两个阶段 —— `draining == false` 时按 watermark 等就绪；
  就绪后置 `draining = true`，只要 `vfifo_pop()` 还成功就继续取，取空或用户缓冲区满才停。
  另外处理了"刚唤醒就被另一个读者抢空"的情况（回到等待，不能返回 0 被当成 EOF）。
- **收获**：一个阈值/水位参数会同时在多个路径被引用，**语义要处处一致**；
  这个 bug 只有把 poll + read + 真实数据流放在一起跑才会暴露，光看代码很难发现。

### 故事 2（主动规避）：扩容时不能把 `kvfree` 放进自旋锁

- **要点**：`kvfree()` 对大块内存会走 `vfree()`，要拆页表、**可能睡眠**。
  如果图省事写在 `spin_lock_irqsave` 临界区里，开 `CONFIG_DEBUG_ATOMIC_SLEEP` 就会报
  `BUG: sleeping function called from invalid context`，不开启则是随机卡死。
- **我的做法**：锁内只做指针交换（`d->ring = nbuf; d->capacity = new_cap;`），
  `kvfree(old)` 放到锁外；整个函数持有 `cfg_lock` 保证没有第二个扩容者。
- **收获**："临界区里只做必要的、绝不可能睡眠的事"，这条原则能挡掉一大类 bug。

### 故事 3（主动规避）：结构体填充字节泄露内核栈

- **要点**：结构体对齐全产生填充字节，逐个给成员赋值再 `copy_to_user`，填充字节里是内核栈残留。
- **我的做法**：`memset(&st, 0, sizeof(st))` 再赋值；`vfifo_sample` 只有 `u64 + s32 + s32` 共 16 字节，无填充。
- **收获**：`copy_to_user` 前先清零，是所有内核 ABI 的铁律。

---

## 四、简历怎么写（直接抄，改数字）

> **Linux 字符设备驱动 vfifo（个人项目）** 2025.xx
> - 独立实现基于 `cdev` 的字符设备驱动（动态主设备号 + `class_create`/`device_create` 自动创建 `/dev` 节点），
>   暴露 `open/read/write/poll/ioctl` 全套 `file_operations` 接口；
> - 设计 16 字节定长采样点的**环形缓冲**（容量运行时可配 2~8192），生产端由 `timer_list` 模拟硬件采样中断、
>   消费端实现 `wait_queue` 阻塞读 + `watermark` 水位批量唤醒 + `O_NONBLOCK`/`poll` 非阻塞语义；
> - 并发上按上下文分层加锁：软中断热路径用 `spin_lock_irqsave`，配置/扩容路径用 `mutex`，
>   通过 lockdep / `CONFIG_DEBUG_ATOMIC_SLEEP` 验证无睡眠违规与锁序问题；
> - ioctl 命令按 `_IO/_IOR/_IOW` 编码并做 `_IOC_TYPE/_IOC_NR` 校验，ABI 全部使用定长类型（32/64 位兼容，无需结构体转换）；
> - 通过 sysfs `DEVICE_ATTR_RW/RO` 暴露 9 个属性（统计计数、水位、模式、采样周期），支持 `cat`/`echo` 运行时观测与控制；
> - 编写用户态测试程序（38 项断言）覆盖数据往返、阻塞唤醒、poll 就绪、缓冲溢出策略与 5 类错误路径，
>   全部通过；`sparse`/`W=1` 静态检查零告警。

**关键：数字要真。** 面试官会问"38 项断言都测了什么"，你必须张口就来（见 README 4.4 的表格）。

---

## 五、防"被问穿"的三个姿势

### 1. 面试官说"虚拟设备没意义"

> 我同意它没有真实硬件的时序约束，所以我刻意把**与硬件无关的部分**做扎实了：设备注册的生命周期、
> 阻塞唤醒的竞态、ioctl ABI 的设计、sysfs 与 ioctl 的职责划分、错误路径 —— 这些换成真实芯片一行都不用改。
> 真要接硬件，改动集中在三处：`platform_driver`/设备树注册、`request_irq` 的上半部/下半部拆分、`regmap` 访问寄存器。
> 这也是我下一步要做的（如果时间允许，会改成 platform driver + 设备树）。

### 2. 面试官说"这些都是照着教程抄的吧"

> 教程通常只到"能 `cat` 出数据"就结束了。我额外做的三件事教程里没有：
> ① 支持多读者并发 + 卸载时唤醒阻塞读者（`removing` 标志）；
> ② 缓冲满的策略与 `overflows` 计数、short write 的语义；
> ③ 用户态 38 项断言的验收测试，把 `EBUSY/EINVAL/ENOSPC/ENOTTY` 这些错误路径真的跑了一遍。
> 我踩的三个坑在第三节，其中扩容时在自旋锁里 `kvfree` 那个，是靠 `CONFIG_DEBUG_ATOMIC_SLEEP` 才抓到的。

### 3. 面试官往深处问，你答不上来

> 这一步我还没做到（诚实）。我的理解是……（给出你的推理），
> 回去我会用 ftrace 验证一下 / 去读一下 `drivers/iio` 里的同类实现。

**永远不要硬编。** 表达"我知道边界在哪、知道怎么去查"，比瞎猜更加分。

---

## 六、面试前 3 天行动清单

- [ ] 在虚拟机里把 README 第 4 节走 3 遍，直到不看文档也能一次通过
- [ ] 故意制造 3 个 bug 再修好（改错锁、去掉 memset、删掉 `if (done) break`），确认你能看懂报错
- [ ] 用 `dmesg -w` 一边跑测试一边看日志，能对着日志讲清楚每个 `open/ioctl` 的顺序
- [ ] 打开 `vfifo.c` 从头到尾讲一遍（不看注释），卡住的地方就是你的薄弱点
- [ ] 背熟 Q1（注册流程）、Q9（阻塞唤醒）、Q12（锁选择）、Q27（真硬件改造）—— 这四题命中率最高
