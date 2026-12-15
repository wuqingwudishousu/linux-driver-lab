#!/usr/bin/env bash
#
# demo.sh - 一条命令跑完整个演示流程（面试现场可以照着敲）
#
#   bash scripts/demo.sh          完整演示（编译 → 加载 → 演示 → 卸载）
#   bash scripts/demo.sh keep     演示完不卸载，方便自己继续 play
#
set -euo pipefail

cd "$(dirname "$0")/.."
DEV=/dev/vfifo0
SYS=/sys/class/vfifo/vfifo0
KEEP=${1:-}

hr() { printf '\n\033[1;36m===== %s =====\033[0m\n' "$*"; }

hr "0. 编译内核模块 + 用户态测试程序"
make -s
ls -l vfifo.ko test/vfifo_test

hr "1. 加载模块（capacity=64，模拟采样源先不启动）"
sudo insmod vfifo.ko capacity=64 auto_start=0
sleep 0.2
lsmod | grep -E '^vfifo' || true
echo "--- 内核日志 ---"
sudo dmesg | tail -n 3

hr "2. 设备节点由 udev 自动创建"
ls -l "$DEV"
echo "--- /proc/devices ---"
grep vfifo /proc/devices || true

hr "3. sysfs 属性列表"
ls -l "$SYS/"

hr "4. 启动模拟采样源：10ms 一个样本"
echo 1  | sudo tee "$SYS/timer_enable"    >/dev/null
echo 10 | sudo tee "$SYS/timer_period_ms" >/dev/null
sleep 0.5

hr "5. 读 sysfs 看运行时统计（此时没人 read，缓冲应该快满了）"
cat "$SYS/stats"

hr "6. 用 sysfs 改配置：输出取绝对值"
echo abs | sudo tee "$SYS/mode" >/dev/null
cat "$SYS/mode"

hr "7. 用户态测试程序（ioctl / 阻塞读 / poll / 溢出 / 模式变换）"
sudo ./test/vfifo_test

hr "8. 引用计数：占住一个 fd 时 rmmod 会被内核拒绝"
# 后台开一个 fd 占住设备（open 不会阻塞，read 才会）
sudo sh -c 'exec 3<>/dev/vfifo0; sleep 2' &
HOLDER=$!
sleep 0.4
if sudo rmmod vfifo 2>/dev/null; then
	echo "意外：居然卸载成功了（不应该发生）"
	RELOAD=1
else
	echo "rmmod 被拒绝：Module vfifo is in use —— 符合预期（try_module_get 提高了引用计数）"
	RELOAD=0
fi
# 收掉占位进程，确保 fd 关闭，否则第 9 步卸载会失败
wait "$HOLDER" 2>/dev/null || true
if [ "$RELOAD" = "1" ]; then
	sudo insmod vfifo.ko capacity=64 auto_start=0
fi

if [[ "$KEEP" == "keep" ]]; then
	hr "保留模块，自行 play："
	echo "  cat $SYS/stats"
	echo "  echo 1 | sudo tee $SYS/timer_enable"
	echo "  sudo dmesg -w"
	echo "  sudo rmmod vfifo          # 玩完记得卸"
else
	hr "9. 卸载"
	sudo rmmod vfifo || { echo "卸载失败，重试一次"; sleep 1; sudo rmmod vfifo; }
	sudo dmesg | tail -n 2
fi
