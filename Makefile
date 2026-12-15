#
# 内核模块 Makefile 要点（面试可以聊）：
#
#   1. obj-m += vfifo.o      -> kbuild 把 vfifo.c 编译成 vfifo.ko
#   2. KDIR 指向内核源码树   -> /lib/modules/$(uname -r)/build 是个符号链接，
#                               指到 /usr/src/linux-headers-$(uname -r)/
#   3. M=$(PWD)              -> "在外部目录编译模块"（out-of-tree）
#   4. M=... modules         -> 唯一正确的调用方式；别指望用 gcc 直接编内核模块
#
# 用法：
#   make                编译内核模块 + 用户态测试程序
#   make module         只编内核模块
#   make userspace      只编用户态测试程序
#   make check          sparse 静态检查（需 apt install sparse）
#   make load           insmod（CAP/AUTO 可覆盖默认参数）
#   make unload         rmmod
#   make clean          清理全部产物
#
obj-m += vfifo.o

# 让 vfifo.c 能 #include "vfifo_uapi.h"（与源码同目录）
ccflags-y += -I$(src)

KDIR ?= /lib/modules/$(shell uname -r)/build
# $(CURDIR) 是 make 的真实工作目录，比 $(shell pwd) 在 -C 场景下更可靠
PWD  := $(CURDIR)

CAP  ?= 64
AUTO ?= 0

.PHONY: all module userspace test clean check load unload info

all: module userspace

module:
	@test -d $(KDIR) || { \
		echo "缺少内核头文件: $(KDIR)"; \
		echo "请执行: sudo apt install linux-headers-$$(uname -r)"; \
		exit 1; }
	$(MAKE) -C $(KDIR) M=$(PWD) modules

userspace:
	$(MAKE) -C test

# 兼容手滑写成 make test 的情况
test: userspace

check:
	$(MAKE) -C $(KDIR) M=$(PWD) C=1 W=1 modules

load:
	sudo insmod vfifo.ko capacity=$(CAP) auto_start=$(AUTO)
	@lsmod | grep '^vfifo' || true
	@ls -l /dev/vfifo0 || true

unload:
	-sudo rmmod vfifo

info:
	modinfo ./vfifo.ko

clean:
	-$(MAKE) -C $(KDIR) M=$(PWD) clean
	-$(MAKE) -C test clean
	rm -f *.ko *.o *.mod *.mod.c modules.order Module.symvers
	rm -rf .tmp_versions .*.cmd
