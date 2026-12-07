#!/system/bin/sh
# Magisk 开机启动：等 boot_completed 后拉起守护进程；退出/崩溃了就 10 秒后再拉
#
# 只运行 C 版（bin/rmnet_netwatch-<abi>）：常态不 fork ip/getprop，直接走 netlink；
# 只有 HOTSPOT_NAT=1 的热点兜底会 fork iptables/ip。二进制缺失时打印错误并重试，不会静默失败。

MODDIR=${0%/*}

(
  until [ "$(getprop sys.boot_completed)" = "1" ]; do
    sleep 5
  done

  case "$(getprop ro.product.cpu.abi)" in
    arm64*) BIN="$MODDIR/bin/rmnet_netwatch-arm64" ;;
    *)      BIN="$MODDIR/bin/rmnet_netwatch-arm" ;;
  esac

  while :; do
    if [ -x "$BIN" ]; then
      CONF="$MODDIR/config.conf" "$BIN"
    else
      echo "rmnet-netwatch: $BIN missing, retry in 10s" >&2
    fi
    sleep 10
  done
)&
