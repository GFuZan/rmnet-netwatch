#!/usr/bin/env bash
# 全量回归入口（在开发机上跑）：构建 → 推送 → 依次跑两个设备端用例集
#
#   tests/run_all.sh                 # 默认跑全套（热点用例含 SLOW，约 2 分钟）
#   HOTSPOT_SLOW=0 tests/run_all.sh  # 跳过热点 30s 自愈用例
#   SERIAL=emulator-5554 tests/run_all.sh
#   ADB=~/Library/Android/sdk/platform-tools/adb NDK=~/.../ndk/27.1.12297006 tests/run_all.sh
#
# 前置：设备已启动、`adb root` 可用（setprop/ip/iptables 需要 root）。
# 用例只动表 30 / 表 40 与 radio0、wlan0、lo，结束自动回滚，不碰表 10/20。
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
ADB=${ADB:-$HOME/Library/Android/sdk/platform-tools/adb}
NDK=${NDK:-$HOME/Library/Android/sdk/ndk/27.1.12297006}
SERIAL=${SERIAL:-}
HOTSPOT_SLOW=${HOTSPOT_SLOW:-1}
SLOWARG=""
[ "$HOTSPOT_SLOW" = "1" ] && SLOWARG="SLOW=1"

ADBQ="$ADB${SERIAL:+ -s $SERIAL}"
T=/data/local/tmp

PASS_SUITES=0
FAIL_SUITES=0
FAIL_NAMES=""

say() { printf '\n\033[1m%s\033[0m\n' "$*"; }

run_suite() {   # $1=名称  $2=设备端命令
    say "===== $1 ====="
    # shellcheck disable=SC2086
    $ADBQ shell "$2" 2>&1 | LC_ALL=C tr -d '\r'
    # shellcheck disable=SC2181
    if [ "${PIPESTATUS[0]}" = "0" ]; then
        PASS_SUITES=$((PASS_SUITES + 1))
    else
        FAIL_SUITES=$((FAIL_SUITES + 1))
        FAIL_NAMES="$FAIL_NAMES $1"
    fi
}

cd "$ROOT" || exit 1

say "构建"
make NDK="$NDK" all || { echo "构建失败"; exit 1; }

say "准备设备"
$ADBQ root >/dev/null 2>&1
$ADBQ wait-for-device
$ADBQ push bin/rmnet_netwatch-arm64 "$T/rnw_core" >/dev/null || exit 1
$ADBQ push bin/rmnet_netwatch-arm64 "$T/rnw_hs" >/dev/null || exit 1
$ADBQ push tests/core_test.sh "$T/core_test.sh" >/dev/null || exit 1
$ADBQ push tests/hotspot_nat_test.sh "$T/hotspot_nat_test.sh" >/dev/null || exit 1
$ADBQ shell "chmod 755 $T/rnw_core $T/rnw_hs $T/core_test.sh $T/hotspot_nat_test.sh"
echo "设备就绪：$($ADBQ shell getprop ro.product.model 2>/dev/null | LC_ALL=C tr -d '\r') (API $($ADBQ shell getprop ro.build.version.sdk 2>/dev/null | LC_ALL=C tr -d '\r'))"

run_suite "核心维护（76 项）" "BIN=$T/rnw_core sh $T/core_test.sh"
run_suite "热点兜底（20 项${SLOWARG:+，含 SLOW}）" "BIN=$T/rnw_hs UPLINK=radio0 AP_IF=wlan0 $SLOWARG sh $T/hotspot_nat_test.sh"

$ADBQ shell "rm -f $T/rnw_core $T/rnw_hs $T/core_test.sh $T/hotspot_nat_test.sh /dev/rmnet-netwatch.hs" >/dev/null 2>&1

say "汇总"
echo "用例集通过 ${PASS_SUITES} 个，失败 ${FAIL_SUITES} 个${FAIL_NAMES:+，失败集：${FAIL_NAMES}} "
[ "$FAIL_SUITES" -eq 0 ]
