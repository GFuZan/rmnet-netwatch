#!/system/bin/sh
# 设备端功能测试：HOTSPOT_NAT 热点共享兜底（需要 root）
#
# 用法（在设备 / 模拟器上，root shell 或 adb root）：
#   adb push bin/rmnet_netwatch-arm64 /data/local/tmp/rnw_hs
#   adb shell "BIN=/data/local/tmp/rnw_hs UPLINK=eth0 AP_IF=dummy0 sh /data/local/tmp/hotspot_nat_test.sh"
#
# 说明：
#   - 用 TABLE_VEH=30（默认空闲表）做实验，不碰 20/10；
#   - AP_IF 需要能被 root 加地址（模拟器可用 dummy0）；UPLINK 是充当「APN 上行」的现有网口；
#   - 结束时全部回滚（路由、地址、属性、iptables 链、ip rule、进程、临时文件）；
#   - SLOW=1 时额外验证「跳转被外部删除后 30s 内自动补回」。
set -u

BIN=${BIN:-/data/local/tmp/rnw_hs}
UPLINK=${UPLINK:-eth0}
AP_IF=${AP_IF:-dummy0}
AP_CIDR=${AP_CIDR:-192.168.77.1/24}
AP_SUBNET=${AP_SUBNET:-192.168.77.0/24}
DNS=${DNS:-9.9.9.9}
TABLE=${TABLE:-30}
SLOW=${SLOW:-0}

CONF=/data/local/tmp/hs_test.conf
LOG=/data/local/tmp/hs_test.log
OWN=/data/local/tmp/hs_test.own
LOCK=/dev/hs_test.lock.d

PASS=0
FAIL=0

ok()   { PASS=$((PASS + 1)); echo "  ok   - $1"; }
bad()  { FAIL=$((FAIL + 1)); echo "  FAIL - $1"; }
check_eq() { if [ "$2" = "$3" ]; then ok "$1 ($2)"; else bad "$1: 期望 $3，实际 $2"; fi; }

cleanup() {
    kill -TERM "$(pidof rnw_hs 2>/dev/null)" 2>/dev/null
    sleep 1
    iptables -t nat -D POSTROUTING -j rnw_hs_post 2>/dev/null
    iptables -t nat -D PREROUTING -i "$AP_IF" -j rnw_hs_pre 2>/dev/null
    iptables -t filter -D FORWARD -j rnw_hs_fwd 2>/dev/null
    iptables -t nat -F rnw_hs_post 2>/dev/null; iptables -t nat -X rnw_hs_post 2>/dev/null
    iptables -t nat -F rnw_hs_pre  2>/dev/null; iptables -t nat -X rnw_hs_pre  2>/dev/null
    iptables -t filter -F rnw_hs_fwd 2>/dev/null; iptables -t filter -X rnw_hs_fwd 2>/dev/null
    ip rule del iif "$AP_IF" lookup "$TABLE" pref 15000 2>/dev/null
    ip -4 route del "$AP_SUBNET" dev "$AP_IF" table "$TABLE" 2>/dev/null
    ip route flush table "$TABLE" 2>/dev/null
    ip addr del "$AP_CIDR" dev "$AP_IF" 2>/dev/null
    setprop net.lte.apn3.ifname "" 2>/dev/null
    setprop "net.$UPLINK.dns1" "" 2>/dev/null
    rm -f "$CONF" "$LOG" "$OWN"
    rmdir "$LOCK" 2>/dev/null
    rm -f "$LOCK/pid" 2>/dev/null
}
trap cleanup EXIT INT TERM

tick() {   # 触发一次相关事件（表 30 里加/删一条无关路由）
    ip route add 10.99.0.0/16 dev "$UPLINK" table "$TABLE" 2>/dev/null
    sleep 1
    ip route del 10.99.0.0/16 dev "$UPLINK" table "$TABLE" 2>/dev/null
    sleep 1
}

n_post() { iptables -t nat -S rnw_hs_post 2>/dev/null | grep -c -- "-o $UPLINK -j MASQUERADE"; }
n_dns()  { iptables -t nat -S rnw_hs_pre 2>/dev/null | grep -c -- "--dport 53"; }
n_fwd()  { iptables -t filter -S rnw_hs_fwd 2>/dev/null | grep -c -- "-j ACCEPT"; }
n_rule() { ip rule show 2>/dev/null | grep -c "iif $AP_IF lookup $TABLE"; }
n_route() { ip -4 route show table "$TABLE" 2>/dev/null | grep -c "^$AP_SUBNET dev $AP_IF"; }

echo "== 准备环境（$AP_IF $AP_CIDR / 上行 $UPLINK / 表 $TABLE）=="
[ -x "$BIN" ] || { echo "找不到可执行文件 $BIN"; exit 1; }
ip addr add "$AP_CIDR" dev "$AP_IF" 2>/dev/null
ip addr show "$AP_IF" 2>/dev/null | grep -q "inet " || { echo "无法给 $AP_IF 配地址"; exit 1; }
setprop net.lte.apn3.ifname "$UPLINK"
setprop "net.$UPLINK.dns1" "$DNS"

cat > "$CONF" <<EOF
TABLE_VEH=$TABLE
APN_VEH=apn3
WIFI_YIELD=0
HOTSPOT_NAT=1
HOTSPOT_IF=$AP_IF
HOTSPOT_RULE=1
HOTSPOT_ROUTE=1
LOG=$LOG
LOCK_DIR=$LOCK
OWN_FILE=$OWN
EOF

rm -f "$LOG"
nohup env CONF="$CONF" "$BIN" >/dev/null 2>&1 &
sleep 2
tick

echo "== 场景 1：开启后应下发 SNAT / DNS / FORWARD / ip rule / 回程路由 =="
check_eq "MASQUERADE 条数" "$(n_post)" 1
check_eq "DNS 劫持条数"   "$(n_dns)"  2
check_eq "FORWARD ACCEPT" "$(n_fwd)"  2
check_eq "ip rule 条数"   "$(n_rule)" 1
check_eq "回程路由条数"   "$(n_route)" 1
grep -q "HOTSPOT on:" "$LOG" && ok "日志有 HOTSPOT on" || bad "日志缺 HOTSPOT on"
grep -q "HOTSPOT route: $AP_SUBNET dev $AP_IF table $TABLE" "$LOG" \
    && ok "日志有 HOTSPOT route" || bad "日志缺 HOTSPOT route"

echo "== 场景 2：重复 tick 不应产生重复规则 =="
tick
check_eq "MASQUERADE 条数" "$(n_post)" 1
check_eq "DNS 劫持条数"   "$(n_dns)"  2
check_eq "FORWARD ACCEPT" "$(n_fwd)"  2
check_eq "ip rule 条数"   "$(n_rule)" 1
check_eq "回程路由条数"   "$(n_route)" 1

echo "== 场景 3：DNS 变化应重建劫持规则且只剩新地址 =="
setprop "net.$UPLINK.dns1" 1.1.1.1
tick
check_eq "DNS 劫持条数" "$(n_dns)" 2
iptables -t nat -S rnw_hs_pre | grep -q -- "--to-destination 1.1.1.1" \
    && ok "已切到新 DNS" || bad "DNS 未更新"

echo "== 场景 4：APN 掉线应整链撤回 =="
setprop net.lte.apn3.ifname ""
tick
check_eq "nat 链残留"    "$(iptables -t nat -S 2>/dev/null | grep -c rnw_hs)" 0
check_eq "filter 链残留" "$(iptables -t filter -S 2>/dev/null | grep -c rnw_hs)" 0
check_eq "ip rule 残留"  "$(n_rule)" 0
check_eq "回程路由残留"  "$(n_route)" 0

if [ "$SLOW" = "1" ]; then
    echo "== 场景 5（SLOW）：跳转被外部删除后 30s 内自愈 =="
    setprop net.lte.apn3.ifname "$UPLINK"
    tick
    iptables -t nat -D POSTROUTING -j rnw_hs_post 2>/dev/null
    check_eq "人工删除后跳转数" "$(iptables -t nat -S POSTROUTING | grep -c rnw_hs_post)" 0
    sleep 34
    check_eq "30s 后跳转数" "$(iptables -t nat -S POSTROUTING | grep -c rnw_hs_post)" 1

    echo "== 场景 5b（SLOW）：DNS 规则被清空后应自愈 =="
    iptables -t nat -F rnw_hs_pre 2>/dev/null
    check_eq "人工清空后 DNS 规则数" "$(n_dns)" 0
    sleep 32
    check_eq "复核后 DNS 规则数" "$(n_dns)" 2

    echo "== 场景 5c（SLOW）：回程路由被删除后应自愈 =="
    ip -4 route del "$AP_SUBNET" dev "$AP_IF" table "$TABLE" 2>/dev/null
    check_eq "人工删除后回程路由数" "$(n_route)" 0
    sleep 32
    check_eq "复核后回程路由数" "$(n_route)" 1
fi

echo "== 场景 6：进程退出应清理干净 =="
kill -TERM "$(pidof rnw_hs 2>/dev/null)" 2>/dev/null
sleep 1
check_eq "nat 链残留"    "$(iptables -t nat -S 2>/dev/null | grep -c rnw_hs)" 0
check_eq "ip rule 残留"  "$(n_rule)" 0
check_eq "回程路由残留"  "$(n_route)" 0

echo "== 场景 7：HOTSPOT_ROUTE=0 时不应写入回程路由 =="
rm -f "$LOG"
nohup env CONF="$CONF" HOTSPOT_ROUTE=0 "$BIN" >/dev/null 2>&1 &
sleep 2
tick
check_eq "关闭后 MASQUERADE 条数" "$(n_post)" 1
check_eq "关闭后回程路由条数"     "$(n_route)" 0
kill -TERM "$(pidof rnw_hs 2>/dev/null)" 2>/dev/null
sleep 1
check_eq "关闭后退出无路由残留"   "$(n_route)" 0

echo
echo "结果：通过 $PASS 项，失败 $FAIL 项"
[ "$FAIL" -eq 0 ]
