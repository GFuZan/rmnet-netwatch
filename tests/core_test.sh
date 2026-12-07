#!/system/bin/sh
# 设备端全量回归：核心维护逻辑（认领 / 让位 / 在线判定 / 模式 / 锁 / 日志 / 子命令）
# 热点兜底（HOTSPOT_NAT）见 hotspot_nat_test.sh，两者互不重叠。
#
# 用法（设备 / 模拟器，root）：
#   adb push bin/rmnet_netwatch-arm64 /data/local/tmp/rnw_core
#   adb push tests/core_test.sh /data/local/tmp/core_test.sh
#   adb shell "BIN=/data/local/tmp/rnw_core sh /data/local/tmp/core_test.sh"
#
# 约定：
#   - 作用表 TABLE=30（空闲表），APN 用现有网口 UPLINK=radio0，WiFi 用 WIFI=wlan0；
#   - 表 40 只用来伪造「WiFi 有上游」（default dev wlan0）和「WATCH_TABLES 旁路事件」；
#   - 「不唤醒」类用例靠改属性（不产生 netlink 事件）制造待修复状态，再用事件验证是否唤醒；
#   - 所有用例结束后回滚路由/地址/属性/锁/临时文件；不碰表 10/20。
set -u

BIN=${BIN:-/data/local/tmp/rnw_core}
NAME=rnw_core
TABLE=${TABLE:-30}
WIFI_TBL=${WIFI_TBL:-40}
UPLINK=${UPLINK:-radio0}
WIFI=${WIFI:-wlan0}
APN=${APN:-apn3}

TMP=/data/local/tmp/rnw_core_test
CONF=$TMP/core.conf
LOG=$TMP/core.log
OWN=$TMP/core.own
LOCK=/dev/core_test.lock.d

PASS=0
FAIL=0

ok()   { PASS=$((PASS + 1)); echo "  ok   - $1"; }
bad()  { FAIL=$((FAIL + 1)); echo "  FAIL - $1"; }
check_eq() { if [ "$2" = "$3" ]; then ok "$1 ($2)"; else bad "$1: 期望 $3，实际 $2"; fi; }

pids() { pidof "$NAME" 2>/dev/null; }
lc()   { c=$(grep -c -- "$1" "$LOG" 2>/dev/null); echo "${c:-0}"; }   # 日志行数
has()  { grep -q -- "$1" "$LOG" 2>/dev/null; }

wait_log() {
    i=0
    while [ $i -lt "$2" ]; do
        has "$1" && return 0
        sleep 0.2
        i=$((i + 1))
    done
    return 1
}

stop() {
    p=$(pids)
    [ -n "$p" ] && kill -TERM $p 2>/dev/null
    i=0
    while [ -n "$(pids)" ] && [ $i -lt 25 ]; do sleep 0.2; i=$((i + 1)); done
    p=$(pids)
    [ -n "$p" ] && kill -9 $p 2>/dev/null
    sleep 0.2
}

# start [额外配置行] [额外环境变量] [keeplog=保留原日志文件]
start() {
    stop
    rm -f "$OWN"
    [ "${3:-}" = "keeplog" ] || rm -f "$LOG"
    {
        echo "TABLE_VEH=$TABLE"
        echo "APN_VEH=$APN"
        echo "WIFI_IF=$WIFI"
        echo "LOG=$LOG"
        echo "LOCK_DIR=$LOCK"
        echo "OWN_FILE=$OWN"
        [ -n "${1:-}" ] && printf '%s\n' "$1"
    } > "$CONF"
    env ${2:-} CONF="$CONF" "$BIN" >/dev/null 2>&1 &
    wait_log "v2 start" 25 || bad "启动超时（$1）"
    sleep 0.5
}

ifname() { setprop "net.lte.$APN.ifname" "$1"; }          # 改属性：不产生 netlink 事件
apn_set() { ifname "$@"; }

# 触发一次相关事件：目标表里加/删一条非 default 路由
tick() {
    ip route add 10.99.0.0/16 dev "$UPLINK" table "$TABLE" 2>/dev/null
    sleep 0.6
    ip route del 10.99.0.0/16 dev "$UPLINK" table "$TABLE" 2>/dev/null
    sleep 0.6
}

r_count() { c=$(ip route show table "$TABLE" 2>/dev/null | grep -c '^default'); echo "${c:-0}"; }
r_dev()   { ip route show table "$TABLE" 2>/dev/null | awk '/^default/{for(i=1;i<=NF;i++) if($i=="dev"){print $(i+1); exit}}'; }
r_proto() { ip -d route show table "$TABLE" 2>/dev/null | awk '/^.*default /{for(i=1;i<=NF;i++) if($i=="proto"){print $(i+1); exit}}'; }
own_len() { if [ -f "$OWN" ]; then wc -c < "$OWN" | tr -d ' '; else echo 0; fi; }
own_val() { cat "$OWN" 2>/dev/null | tr -d '\r\n'; }

cleanup() {
    stop
    ip route flush table "$TABLE" 2>/dev/null
    ip route flush table "$WIFI_TBL" 2>/dev/null
    ip route flush table 99 2>/dev/null
    ip addr del 192.168.99.1/24 dev "$WIFI" 2>/dev/null
    ip addr del 127.0.0.2/8 dev lo 2>/dev/null
    ip -6 addr del fd00:77::1/128 dev lo 2>/dev/null
    setprop "net.lte.$APN.ifname" "" 2>/dev/null
    rm -f "$CONF" "$LOG" "$OWN"
    rm -rf "$LOCK" "$TMP"
}
trap cleanup EXIT INT TERM

# ---------------- 准备 ----------------
[ -x "$BIN" ] || { echo "找不到可执行文件 $BIN"; exit 1; }
mkdir -p "$TMP"
ip route flush table "$TABLE" 2>/dev/null
ip route flush table "$WIFI_TBL" 2>/dev/null
ip addr del 192.168.99.1/24 dev "$WIFI" 2>/dev/null
ip -4 addr show "$UPLINK" | grep -q "inet " || { echo "上行 $UPLINK 没有 IPv4 地址，无法测试"; exit 1; }

echo "== 环境：表 $TABLE（旁路表 $WIFI_TBL）/ APN 上行 $UPLINK / WiFi $WIFI =="

echo "== 1. 启动即收敛：写 default 并认领 =="
apn_set "$UPLINK"
start
check_eq "表 $TABLE default 条数" "$(r_count)" 1
check_eq "default dev"           "$(r_dev)"   "$UPLINK"
check_eq "default proto"         "$(r_proto)" static
check_eq "认领文件内容"          "$(own_val)" "$UPLINK"
has "SET ta$TABLE -> $UPLINK" && ok "日志有 SET ta$TABLE" || bad "日志缺 SET"
has "why=ok" && ok "日志 why=ok" || bad "日志缺 why=ok"

echo "== 2. 幂等：重复事件不重复下发 =="
sets0=$(lc "SET ta$TABLE")
tick
check_eq "default 条数仍为 1" "$(r_count)" 1
check_eq "SET 次数不变"       "$(lc "SET ta$TABLE")" "$sets0"
check_eq "没有误删"           "$(lc "DEL ta$TABLE")" 0
check_eq "没有 FAIL"          "$(lc "FAIL(")" 0

echo "== 3. WiFi 让位与补回 =="
ip route add default dev "$WIFI" table "$WIFI_TBL" 2>/dev/null   # 伪造 WiFi 上游（事件）
sleep 2
check_eq "让位后 default 条数" "$(r_count)" 0
has "why=wifi-up" && ok "日志 why=wifi-up" || bad "日志缺 why=wifi-up"
has "DEL ta$TABLE" && ok "日志有 DEL" || bad "日志缺 DEL"
ip route del default dev "$WIFI" table "$WIFI_TBL" 2>/dev/null    # WiFi 断开（事件）
sleep 2
check_eq "WiFi 断开后补回"  "$(r_count)" 1
check_eq "补回 dev"         "$(r_dev)"   "$UPLINK"

echo "== 4. 认领保护：不该自己管的 default 不删（KEEP 只记一次）=="
apn_set ""                       # 属性变化不产生事件
ip route flush table "$TABLE" 2>/dev/null
sleep 0.5
ip route add default dev lo table "$TABLE" 2>/dev/null            # 别人的 default
sleep 2
check_eq "别人 default 未被动" "$(r_dev)" lo
check_eq "KEEP 不删提示条数"   "$(lc "不是本模块写的，不删")" 1
tick
check_eq "KEEP 提示不重复"     "$(lc "不是本模块写的，不删")" 1

echo "== 5. proto 非 static：跳过 / 不认领 =="
ip route flush table "$TABLE" 2>/dev/null
ip route add default dev "$UPLINK" table "$TABLE" proto boot 2>/dev/null
sleep 2
check_eq "proto=boot 路由未被删" "$(r_dev)" "$UPLINK"
check_eq "proto 仍为 boot"       "$(r_proto)" boot
check_eq "proto 不匹配提示条数"  "$(lc "proto=3 非本模块所写，跳过")" 1
apn_set "$UPLINK"                # want 与现路由同 dev，但 proto 不是 static
tick
check_eq "同 dev 不认领提示" "$(lc "但 proto=3 非本模块所写，不认领")" 1
check_eq "路由仍未被改写"    "$(r_proto)" boot

echo "== 6. APN 掉线（ifname 清空）：撤默认并清认领 =="
apn_set "$UPLINK"
start                             # 干净重启，表里仍留着 proto=boot 的旧路由
ip route flush table "$TABLE" 2>/dev/null
tick
check_eq "重新接管"        "$(r_dev)" "$UPLINK"
apn_set ""
tick
check_eq "掉线后 default 条数" "$(r_count)" 0
check_eq "掉线后认领文件字节"  "$(own_len)" 0
has "why=no-ifname" && ok "日志 why=no-ifname" || bad "日志缺 why=no-ifname"

echo "== 7. 接口消失：按认领删过期 default =="
apn_set "$UPLINK"
tick
check_eq "恢复 default" "$(r_dev)" "$UPLINK"
apn_set rnwghost0                 # 不存在的网口
tick
check_eq "接口消失后条数" "$(r_count)" 0
has "why=if-gone" && ok "日志 why=if-gone" || bad "日志缺 why=if-gone"
has "DEL ta$TABLE" && ok "按认领删掉过期 default" || bad "未删过期 default"

echo "== 8. 在线判定 = 接口有 IPv4（由地址事件驱动）=="
apn_set "$WIFI"                   # 存在的网口，但没配 IPv4
tick
check_eq "无 IPv4 时不下发" "$(r_count)" 0
has "why=apn-down" && ok "日志 why=apn-down" || bad "日志缺 why=apn-down"
ip addr add 192.168.99.1/24 dev "$WIFI" 2>/dev/null               # 地址事件 → 自动 tick
sleep 2
check_eq "拿到 IPv4 后自动下发" "$(r_dev)" "$WIFI"
ip addr del 192.168.99.1/24 dev "$WIFI" 2>/dev/null               # 地址消失 → 自动撤回
sleep 2
check_eq "地址被清后自动撤回" "$(r_count)" 0
apn_set "$UPLINK"
tick

echo "== 9. SET_MODE=add：不覆盖别人的 default =="
stop
ip route flush table "$TABLE" 2>/dev/null
ip route add default dev lo table "$TABLE" 2>/dev/null
start "SET_MODE=add"
check_eq "别人 default 保留"   "$(r_dev)" lo
check_eq "KEEP 不覆盖提示条数" "$(lc "不覆盖（add 模式）")" 1
tick
check_eq "KEEP 不覆盖不重复"   "$(lc "不覆盖（add 模式）")" 1
ip route flush table "$TABLE" 2>/dev/null
tick
check_eq "空表时 add 成功" "$(r_dev)" "$UPLINK"

echo "== 10. FORCE_DEL=1：撤默认时不看认领，强删 proto=static 的残留 =="
stop
ip route flush table "$TABLE" 2>/dev/null
apn_set ""
ip route add default dev lo table "$TABLE" proto static 2>/dev/null
start "FORCE_DEL=1"
has "DEL ta$TABLE (dev lo, force)" && ok "日志有强制删除" || bad "日志缺强制删除"
check_eq "无认领也删掉" "$(r_count)" 0
apn_set "$UPLINK"
tick
check_eq "恢复后由自己接管" "$(r_dev)" "$UPLINK"

echo "== 10b. 已知限制：proto 非 static 的 default 删不掉（内核按 protocol 匹配）=="
stop
ip route flush table "$TABLE" 2>/dev/null
apn_set ""
ip route add default dev lo table "$TABLE" 2>/dev/null          # 默认 proto=boot
start "FORCE_DEL=1"
has "FAIL(-3): ip route delete default dev lo table $TABLE" \
    && ok "记 FAIL(-3)（ESRCH）" || bad "未记录删除失败"
check_eq "proto=boot 的 default 仍在" "$(r_dev)" lo
ip route flush table "$TABLE" 2>/dev/null

echo "== 11. DRY=1：只打计划不落盘 =="
stop
apn_set "$UPLINK"
ip route flush table "$TABLE" 2>/dev/null
start "DRY=1"
tick
has "\[dry\] ip route replace default dev $UPLINK" && ok "日志有 dry 计划" || bad "日志缺 dry 计划"
check_eq "DRY 下不写路由"    "$(r_count)" 0
check_eq "DRY 下不写认领文件" "$(own_len)" 0

echo "== 12. 事件过滤：无关表/无关网口不唤醒 =="
apn_set "$UPLINK"
start
tick
apn_set ""                                    # 制造待修复状态（无事件）
ip route add 10.88.0.0/16 dev lo table "$WIFI_TBL" 2>/dev/null   # 无关表、无关网口
sleep 2
check_eq "无关事件未唤醒" "$(r_count)" 1
ip route del 10.88.0.0/16 dev lo table "$WIFI_TBL" 2>/dev/null
tick
check_eq "相关事件才修复" "$(r_count)" 0

echo "== 13. WATCH_TABLES：被监听表的事件会唤醒 =="
apn_set "$UPLINK"
start "WATCH_TABLES=$WIFI_TBL"
tick
check_eq "先正常下发" "$(r_dev)" "$UPLINK"
apn_set ""
ip route add 10.88.0.0/16 dev lo table "$WIFI_TBL" 2>/dev/null
sleep 2
check_eq "监听表事件唤醒并修复" "$(r_count)" 0
ip route del 10.88.0.0/16 dev lo table "$WIFI_TBL" 2>/dev/null

echo "== 14. 地址事件只看 IPv4 =="
apn_set "$UPLINK"
tick
check_eq "再次下发" "$(r_dev)" "$UPLINK"
apn_set ""
ip -6 addr add fd00:77::1/128 dev lo 2>/dev/null                 # IPv6 事件
sleep 2
check_eq "IPv6 地址事件未唤醒" "$(r_count)" 1
ip addr add 127.0.0.2/8 dev lo 2>/dev/null                       # IPv4 事件
sleep 2
check_eq "IPv4 地址事件唤醒并修复" "$(r_count)" 0
ip addr del 127.0.0.2/8 dev lo 2>/dev/null
ip -6 addr del fd00:77::1/128 dev lo 2>/dev/null

echo "== 15. 单实例锁 =="
apn_set "$UPLINK"
start
OUT=$(CONF="$CONF" "$BIN" 2>&1); RC=$?
check_eq "第二个实例输出"   "$OUT" "another instance is running"
check_eq "第二个实例退出码" "$RC"  0
check_eq "原实例仍在运行"   "$(pids | wc -w | tr -d ' ')" 1

kill -9 $(pids) 2>/dev/null    # 模拟异常退出：锁目录残留
sleep 1
if [ -d "$LOCK" ]; then ok "残留锁存在（预期）"; else bad "没有残留锁，用例无效"; fi
start
has "接管残留锁" && ok "日志有接管残留锁" || bad "未接管残留锁"
check_eq "接管后正常下发" "$(r_dev)" "$UPLINK"

echo "== 16. 锁目录建不了：报 ERROR 并退出 1 =="
stop
rm -f "$LOG"
NOARG=$(env LOG="$LOG" LOCK_DIR=/dev/null/nope "$BIN" 2>&1); RC=$?
check_eq "退出码"      "$RC"    1
check_eq "stdout 提示" "$NOARG" "lock init failed, see $LOG"
has "ERROR: 建锁目录" && ok "日志有 ERROR" || bad "日志缺 ERROR"

echo "== 17. 日志超 1MB 启动时截断 =="
stop
dd if=/dev/zero of="$LOG" bs=1024 count=1200 2>/dev/null
start "" "" keeplog
SZ=$(wc -c < "$LOG" 2>/dev/null | tr -d ' ')
if [ "${SZ:-0}" -lt 100000 ]; then ok "日志已截断（$SZ 字节）"; else bad "日志未截断（$SZ 字节）"; fi
head -n 1 "$LOG" | grep -q "v2 start" && ok "截断后从启动行开始" || bad "截断后首行异常"

echo "== 18. 子命令 =="
"$BIN" --help 2>&1 | grep -q "用法:" && ok "--help 输出用法" || bad "--help 异常"
CONF="$CONF" "$BIN" --help >/dev/null 2>&1; check_eq "--help 退出码" "$?" 0
CONF="$CONF" "$BIN" status > "$TMP/status.txt" 2>&1; check_eq "status 退出码" "$?" 0
grep -q -- "---- status (dry=" "$TMP/status.txt" && ok "status 打印体检" || bad "status 输出异常"
grep -q -- "target ta$TABLE" "$TMP/status.txt" && ok "status 含目标表" || bad "status 缺目标表"
CONF="$CONF" "$BIN" bogus >/dev/null 2>&1; check_eq "非法参数退出码" "$?" 2

echo "== 19. 环境变量优先于配置文件 =="
start "TABLE_VEH=99" "TABLE_VEH=$TABLE"
check_eq "落到环境变量指定的表" "$(r_dev)" "$UPLINK"
check_eq "配置文件里的表未被动" "$(ip route show table 99 2>/dev/null | grep -c '^default')" 0

echo "== 20. 退出清理 =="
stop
check_eq "进程已退出" "$(pids | wc -w | tr -d ' ')" 0
has "==== stop ====" && ok "日志有 stop" || bad "日志缺 stop"
if [ -d "$LOCK" ]; then bad "锁目录残留"; else ok "锁目录已清理"; fi

echo
echo "结果：通过 $PASS 项，失败 $FAIL 项"
[ "$FAIL" -eq 0 ]
