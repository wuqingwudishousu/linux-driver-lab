#!/usr/bin/env bash
#
# vm-first-run.sh —— 在 Ubuntu 虚拟机里一条命令跑完全流程
#
#   用法（在虚拟机终端里）：
#       cd ~/linux-driver-lab
#       bash scripts/vm-first-run.sh
#
#   它会自动：装依赖 → 检查 Secure Boot → 编译 → 加载 → 跑测试 → 打印日志
#   幂等：重复运行安全（会先 rmmod 再 insmod）
#
set -uo pipefail

cd "$(dirname "$0")/.." || exit 1
PROJ=$(pwd)

C_OK=$'\033[1;32m'; C_ERR=$'\033[1;31m'; C_WARN=$'\033[1;33m'
C_HEAD=$'\033[1;36m'; C_OFF=$'\033[0m'

hr()  { printf '\n%s===== %s =====%s\n' "$C_HEAD" "$*" "$C_OFF"; }
ok()  { printf '%s[ OK ]%s %s\n' "$C_OK" "$C_OFF" "$*"; }
bad() { printf '%s[FAIL]%s %s\n' "$C_ERR" "$C_OFF" "$*"; }
warn(){ printf '%s[WARN]%s %s\n' "$C_WARN" "$C_OFF" "$*"; }

FAILED=0
# 交互运行时用普通 sudo；被 guestcontrol 这类非交互方式调用时，
# 用环境变量 SUDO_PASSWORD 提供密码（sudo -S 从 stdin 读）。
need_sudo() {
	if [ "$(id -u)" -eq 0 ]; then
		"$@"
	elif [ -n "${SUDO_PASSWORD:-}" ]; then
		printf '%s\n' "$SUDO_PASSWORD" | sudo -S -p '' "$@"
	else
		sudo "$@"
	fi
}

printf '%s\n' "vfifo 一键部署脚本"
printf '  项目目录: %s\n' "$PROJ"
printf '  内核版本: %s\n' "$(uname -r)"
printf '  发行版  : %s\n' "$( . /etc/os-release 2>/dev/null && echo "$PRETTY_NAME" )"

# ------------------------------------------------------------------
hr "1/6 检查并安装依赖"
# ------------------------------------------------------------------
need_sudo apt-get update -qq 2>/dev/null || warn "apt update 失败，继续尝试"

# linux-headers 的版本必须和当前运行内核严格一致
HDR="/lib/modules/$(uname -r)/build"
if [ -d "$HDR" ]; then
	ok "内核头文件已存在: $HDR"
else
	echo "  安装 linux-headers-$(uname -r) ..."
	need_sudo apt-get install -y "linux-headers-$(uname -r)" || {
		bad "装不上 linux-headers-$(uname -r)"
		echo "  可能原因：内核刚升级还没重启，或该版本头文件不在源里。"
		echo "  尝试：sudo apt install linux-generic && sudo reboot"
		FAILED=1
	}
fi

for pkg in build-essential gcc make; do
	command -v "${pkg%%-*}" >/dev/null 2>&1 || need_sudo apt-get install -y "$pkg" >/dev/null 2>&1
done
ok "编译工具链就绪: $(gcc --version | head -n1)"

# sparse 只是加分项，装不上不影响主流程
if command -v sparse >/dev/null 2>&1; then
	ok "sparse 已安装（可用于 make check）"
else
	need_sudo apt-get install -y sparse >/dev/null 2>&1 \
		&& ok "sparse 已安装" || warn "sparse 没装上，跳过静态检查（不影响）"
fi

# ------------------------------------------------------------------
hr "2/6 检查 Secure Boot"
# ------------------------------------------------------------------
# Secure Boot 开启时，未签名模块会被内核拒绝加载，表现是
#   insmod: ERROR: could not insert module: Operation not permitted
SB="unknown"
if command -v mokutil >/dev/null 2>&1; then
	if mokutil --sb-state 2>/dev/null | grep -qi 'enabled'; then
		SB="enabled"
	elif mokutil --sb-state 2>/dev/null | grep -qi 'disabled'; then
		SB="disabled"
	fi
elif [ -d /sys/firmware/efi ]; then
	SB="efi-no-mokutil"
fi

case "$SB" in
disabled) ok "Secure Boot 已关闭，模块可以直接加载" ;;
enabled)
	warn "Secure Boot 处于开启状态，未签名模块会被拒绝加载"
	echo "  两个解决办法（任选其一，都是虚拟机的设置，不用重装系统）："
	echo "    A. 关机 → 虚拟机设置 → 系统/主板 → 取消勾选『启用安全启动』→ 开机"
	echo "    B. 保留 Secure Boot，给模块签名（麻烦，不推荐入门阶段做）"
	FAILED=1
	;;
*)
	ok "未检测到开启的 Secure Boot（$SB），通常可以直接加载"
	;;
esac

# ------------------------------------------------------------------
hr "3/6 编译内核模块 + 用户态测试程序"
# ------------------------------------------------------------------
[ -f "$PROJ/vfifo.c" ] || { bad "找不到 vfifo.c，确认你在项目根目录"; exit 1; }

make clean >/dev/null 2>&1 || true
if make 2>&1 | tail -n 25; then
	if [ -f vfifo.ko ] && [ -x test/vfifo_test ]; then
		ok "产物: vfifo.ko ($(stat -c%s vfifo.ko) 字节), test/vfifo_test"
	else
		bad "编译命令成功但没看到产物，检查上面的输出"
		FAILED=1
	fi
else
	bad "编译失败，把上面的报错贴给我"
	exit 1
fi

# ------------------------------------------------------------------
hr "4/6 加载模块"
# ------------------------------------------------------------------
if lsmod | grep -q '^vfifo'; then
	warn "模块已加载，先卸载再重新加载"
	need_sudo rmmod vfifo || { bad "卸载失败，可能有进程占着 /dev/vfifo0"; exit 1; }
fi

if need_sudo insmod "$PROJ/vfifo.ko" capacity=64 auto_start=0; then
	ok "insmod 成功"
else
	bad "insmod 失败 —— 看 dmesg 最后几行"
	need_sudo dmesg | tail -n 8
	exit 1
fi

sleep 0.3
if [ -c /dev/vfifo0 ]; then
	ok "设备节点已由 udev 自动创建: $(ls -l /dev/vfifo0 | awk '{print $1, $5, $6, $7, $8, $9, $10}')"
else
	warn "/dev/vfifo0 不存在 —— 手动创建"
	MAJOR=$(awk '$2=="vfifo"{print $1}' /proc/devices)
	if [ -n "${MAJOR:-}" ]; then
		need_sudo mknod /dev/vfifo0 c "$MAJOR" 0 && need_sudo chmod 666 /dev/vfifo0
		ok "已手动创建 /dev/vfifo0 (major=$MAJOR)"
	else
		bad "连 /proc/devices 里都没有 vfifo，驱动没注册成功"
		FAILED=1
	fi
fi

# ------------------------------------------------------------------
hr "5/6 sysfs 属性 + 启动模拟采样源"
# ------------------------------------------------------------------
SYS=/sys/class/vfifo/vfifo0
if [ -d "$SYS" ]; then
	ok "sysfs 目录存在，属性如下："
	ls "$SYS" | tr '\n' ' '; echo
	need_sudo sh -c "echo 1 > $SYS/timer_enable; echo 10 > $SYS/timer_period_ms"
	sleep 0.5
	echo "--- stats ---"
	cat "$SYS/stats"
else
	warn "找不到 $SYS，跳过 sysfs 演示"
	FAILED=1
fi

# ------------------------------------------------------------------
hr "6/6 运行用户态验收测试"
# ------------------------------------------------------------------
need_sudo "$PROJ/test/vfifo_test"
TEST_RC=$?

echo
hr "内核日志（最近 12 行）"
need_sudo dmesg | tail -n 12

# ------------------------------------------------------------------
hr "总结"
# ------------------------------------------------------------------
if [ $TEST_RC -eq 0 ] && [ $FAILED -eq 0 ]; then
	ok "全部通过。模块仍然加载着，可以继续："
	echo "    cat $SYS/stats"
	echo "    echo abs | sudo tee $SYS/mode"
	echo "    sudo dmesg -w"
	echo "    sudo rmmod vfifo        # 玩完卸载"
else
	bad "有失败项（测试返回 $TEST_RC，前面告警 $FAILED 处），把输出整段贴给我"
	echo "  排查顺序："
	echo "    1) sudo dmesg | tail -n 30   —— 看内核对模块加载/运行的评价"
	echo "    2) ls -l /dev/vfifo0         —— 节点权限对不对"
	echo "    3) grep vfifo /proc/devices  —— 驱动有没有注册成功"
	exit 1
fi
