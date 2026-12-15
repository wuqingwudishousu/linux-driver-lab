# 从零到跑通：你的机器专属步骤

> **2026-12-15 更新：本机的虚拟机环境已经实际装好并跑通了**，
> 实际采用的是「VirtualBox + Windows Hypervisor Platform + Ubuntu Server 22.04 + SSH」路线，
> 见 `F:\vm\HOW-TO-USE.md`。本文描述的是**手动装 Desktop 版**的通用步骤，留作参考/重装时用。
>
> 以下为 2026-12-15 的探测结果：
>
> | 项目 | 探测结果 | 影响 |
> |---|---|---|
> | 系统 | Windows 11 **家庭版** Build 26300 | 没有 Hyper-V 管理器，只能用 VirtualBox / VMware |
> | 内存 | 15.2 GB | 分 4 GB 给虚拟机很宽裕 |
> | CPU | 16 逻辑核 | **建议先给 1 核**：在 VBS/WHPX 的 NEM 模式下 2 核 + KVM paravirt 实测会卡死在 initramfs |
> | 磁盘 | C 57G / D 93G / E 118G / **F 421G** | 虚拟机放 F 盘 |
> | VirtualBox | 未安装 | 需要装 |
> | VMware | 未安装 | — |
> | **虚拟化平台(VMP)** | **已启用** | ⚠️ 见下面第 0 步，这是坑 |
> | **Windows 虚拟机监控程序平台(WHPX)** | **未启用** | ⚠️ 同上 |
> | WSL | 已禁用 | 不用管 |

---

## 第 0 步（必做，5 分钟）：先解决虚拟化冲突

你现在处于一个**"半开"状态**：`VirtualMachinePlatform` 开着（所以 Hyper-V 那一层的
hypervisor 已经在跑了，`HypervisorPresent = True`），但 `HypervisorPlatform`（WHPX）没开。

后果很直接：**VirtualBox 一启动 64 位虚拟机就会报错**，典型报错是

```
VT-x is not available (VERR_VMX_NO_VMX)
或  Raw-mode is unavailable courtesy of Hyper-V
```

三条路，选一条：

### 方案 A（推荐，性能最好）：关掉 VMP，把 VT-x 完整交给 VirtualBox

你的 WSL 本来就是禁用状态，关掉 VMP 不影响你现在的任何使用。

**以管理员身份**打开 PowerShell（开始菜单 → 输入 `powershell` → 右键"以管理员身份运行"），执行：

```powershell
DISM /Online /Disable-Feature /FeatureName:VirtualMachinePlatform /All /NoRestart
```

然后**重启电脑**。重启后验证：

```powershell
(Get-CimInstance Win32_ComputerSystem).HypervisorPresent
```

必须是 `False`。如果是 `True`，说明还有别的东西占着虚拟化，去
**Windows 安全中心 → 设备安全性 → 内核隔离 → 内存完整性**，关掉它再重启。

> 以后想用 WSL2 了，反向执行 `DISM /Online /Enable-Feature /FeatureName:VirtualMachinePlatform /All` 再重启即可。

### 方案 B（不想动系统设置）：开启 WHPX，让 VirtualBox 借道跑

```powershell
DISM /Online /Enable-Feature /FeatureName:HypervisorPlatform /All /NoRestart
```

重启，然后 VirtualBox 7.1+ 会自动走 WHPX。**能用，但 CPU 性能掉 20~40%**。
对这个项目（编译一个 1000 行的模块 + 跑 ioctl 测试）影响不大，编译从 3 秒变 5 秒而已。

### 方案 C：改用 VMware Workstation Pro

现在个人免费。它对 Hyper-V 共存的支持做得比 VirtualBox 稳。装完直接建虚拟机，不用改系统功能。
缺点是注册 Broadcom 账号略麻烦。

> **怎么选**：想省事、能接受慢一点 → 方案 B。
> 想要最流畅、以后还要跑更多内核实验 → 方案 A（重启一次，一劳永逸）。

---

## 第 1 步（15 分钟）：下载两个文件

只需要手动下载这两个，其余脚本帮你搞定。

### 1.1 VirtualBox

https://www.virtualbox.org/wiki/Downloads → 选 **Windows hosts** → 下载 `VirtualBox-7.1.x-xxx-Win.exe`

> 如果走了方案 C，就下 VMware Workstation Pro 而不是这个。

### 1.2 Ubuntu 22.04 LTS 桌面版 ISO（约 5.7 GB）

https://releases.ubuntu.com/22.04/ → 下载 `ubuntu-22.04.5-desktop-amd64.iso`

> **为什么是 22.04 而不是 24.04？** 22.04 的内核是 **5.15**，这正是很多嵌入式开发板
> （RK3568 / i.MX8 / Jetson 等）在跑的内核版本线。写在 5.15 上验证过的驱动，
> 跟面试官聊"板子上跑的内核"时对得上。24.04 是 6.8，本项目也兼容，但 5.15 更贴近嵌入式现场。
>
> **别下 Server 版**：没有图形界面，装 VirtualBox 增强功能、开共享文件夹都更折腾。

下载放 F 盘，例如 `F:\vm\`。

---

## 第 2 步（10 分钟）：装 VirtualBox 并建虚拟机

1. 双击 `VirtualBox-7.1.x-Win.exe`，一路下一步（中途会断网几秒，正常）
2. 打开 VirtualBox → **新建**
3. 按下面填：

| 项 | 值 |
|---|---|
| 名称 | `ubuntu-driver` |
| 类型 / 版本 | Linux / **Ubuntu (64-bit)** |
| 内存 | **4096 MB**（你 15G，给 4G 很安全） |
| 处理器 | **2 核**（给多了宿主机会卡） |
| 硬盘 | 现在创建 → **VDI** → **动态分配** → **40 GB** |
| 硬盘位置 | **`F:\vm\ubuntu-driver\ubuntu-driver.vdi`**（F 盘还有 421G） |

4. 选中虚拟机 → **设置**：
   - **系统 → 处理器**：确认"启用嵌套分页"勾着
   - **显示 → 显存**：拉到 **128 MB**（不然桌面卡）
   - **共享文件夹**：先别加，等系统装完
5. **启动** → 选择你下载的 ISO → 进入安装

---

## 第 3 步（15 分钟）：装 Ubuntu

安装向导里只有三处要留意：

| 页面 | 怎么选 |
|---|---|
| 更新和其他软件 | 选**最小安装**；"安装时下载更新"**取消勾选**（省时间，装完再手动更新） |
| 安装类型 | **清除整个磁盘并安装**（这是虚拟机的虚拟磁盘，不会碰你 Windows 的文件） |
| 用户名/密码 | 起个简单的，比如用户 `dev`、密码 `dev` —— 后面要敲几十次 `sudo` |

装完重启，进桌面。

---

## 第 4 步（5 分钟）：装编译环境

打开终端（`Ctrl+Alt+T`），粘贴：

```bash
sudo apt update
sudo apt install -y build-essential linux-headers-$(uname -r) unzip vim
uname -r
ls /lib/modules/$(uname -r)/build/Makefile
```

最后一行能打印出路径，就说明**内核头文件装好了**，这是编译内核模块的前提。

> 如果 `linux-headers-$(uname -r)` 报"无法定位软件包"：说明你装系统后内核升级过但没重启。
> `sudo reboot` 重启一次再来。

---

## 第 5 步（3 分钟）：把项目弄进虚拟机

**最简单的方式**：VirtualBox 窗口顶部菜单 → **设备 → 拖放** 设为"双向"，
然后直接把 Windows 上的 `F:\Deepseek\vfifo-driver-lab.zip` 拖进虚拟机桌面。

或者用共享文件夹（适合以后频繁改代码）：

```bash
# 先在 VirtualBox 设置 → 共享文件夹 里添加 F:\Deepseek（勾选自动挂载）
sudo usermod -aG vboxsf $USER    # 然后注销重新登录
ls /media/sf_Deepseek/
```

解开压缩包：

```bash
cd ~
unzip -o ~/Desktop/vfifo-driver-lab.zip
cd linux-driver-lab
```

---

## 第 6 步（2 分钟）：一条命令跑通全部

```bash
bash scripts/vm-first-run.sh
```

这个脚本会依次做 6 件事，任何一步失败都会明确告诉你卡在哪：

1. 装依赖 + 检查内核头文件
2. **检查 Secure Boot**（这一步最容易踩坑，见下）
3. 编译 `vfifo.ko` 和 `test/vfifo_test`
4. `insmod` 加载 + 检查 `/dev/vfifo0` 是否由 udev 自动创建
5. 启动模拟采样源 + `cat` sysfs 统计
6. 跑 38 项断言的验收测试 + 打印 dmesg

**期望看到**：一路绿色 `[ OK ]`，最后

```
===== 结果: 38 项检查, 0 项失败 =====
全部通过 —— 驱动行为符合设计
```

---

## 最容易卡住的地方（按概率排序）

### ① Secure Boot 拦住了模块加载

现象：

```
insmod: ERROR: could not insert module vfifo.ko: Operation not permitted
```

`dmesg` 里会有 `Loading of unsigned module is rejected` 或 `Key was rejected by service`。

**原因**：Ubuntu 在 UEFI + Secure Boot 下，只允许加载**有签名**的内核模块。

**解决**（虚拟机的 Secure Boot 是独立的，改它不影响你 Windows）：

1. 虚拟机**关机**
2. VirtualBox → 设置 → **系统 → 主板** → 取消勾选 **"启用安全启动"**
3. 开机，重新跑脚本

脚本第 2 步会提前用 `mokutil --sb-state` 帮你检查，省得你撞墙。

### ② VirtualBox 启动就报 VT-x 不可用

回到了第 0 步的问题。说明 VMP 没关干净，或者"内存完整性"还开着。

### ③ 编译报 `No such file or directory: /lib/modules/.../build`

内核头文件没装，或装的是别的版本。`sudo apt install linux-headers-$(uname -r)` 后重试。

### ④ 复制粘贴进终端没反应

VirtualBox 的剪贴板共享没开：**设备 → 共享剪贴板 → 双向**。
（装完系统后需要装增强功能包，Ubuntu 22.04 一般自动就有了。）

### ⑤ 虚拟机里中文输入法不可用

用不着中文输入法。写代码全英文，注释用英文或者拼音都行 —— 面试时看的是代码。

---

## 时间预算

| 步骤 | 时间 | 可否跳过 |
|---|---|---|
| 0. 关闭 VMP + 重启 | 5 min | 走方案 B 可跳过 |
| 1. 下载两个文件 | 15 min（看网速） | 不行 |
| 2. 装 VirtualBox + 建虚拟机 | 10 min | 不行 |
| 3. 装 Ubuntu | 15 min | 不行 |
| 4. 装编译环境 | 5 min | 不行 |
| 5. 项目拷进去 | 3 min | 不行 |
| **6. 一条命令跑通** | **2 min** | 不行 |

**今晚总共约 55 分钟**，跑通之后你的简历上就有一条能讲 20 分钟的项目了。

后面三步（`README.md` 第 0 节的 D2/D3/D4）才是真正拉开差距的部分 ——
跑通只是入场券，能讲清楚才是本事。
